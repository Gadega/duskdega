#include "aurora_gx_fifo.hpp"

#include <algorithm>
#include <memory>
#include <new>
#include <unordered_map>
#include <bit>
#include <cstdio>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <vector>

#include <aurora/aurora.h>
#include "lib/dolphin/gx/__gx.h"
#include "reference_gx.h"
#include "JSystem/JKernel/JKRHeap.h"

extern "C" volatile int ps3_opt_latesync;
extern "C" volatile int ps3_opt_gxbatch;

namespace {
std::vector<std::uint8_t> storage;
std::size_t submittedBytes = 0;
aurora::gx::fifo::DrawDoneCallback drawDoneCallback = nullptr;
}

bool aurora_begin_frame() {
    ps3::gx::beginRecording();
    return true;
}

void aurora_end_frame() {
    ps3::gx::submitRecording();
}

namespace aurora::gx::fifo {
namespace detail {
std::uint8_t* sBufferData = nullptr;
std::uint32_t sBufferSize = 0;
std::uint32_t sBufferCapacity = 0;
bool sInDisplayList = false;
std::uint8_t* sDlBuffer = nullptr;
std::uint32_t sDlSize = 0;
std::uint32_t sDlWritePos = 0;
bool sDlOverflow = false;
}

void write_data_grow(const void* data, std::uint32_t length) {
    const auto required = static_cast<std::size_t>(detail::sBufferSize) + length;
    constexpr auto MaxFifoBytes = std::numeric_limits<std::uint32_t>::max();
    if (required > MaxFifoBytes) {
        throw std::length_error("GX FIFO exceeds the command address space");
    }
    const auto doubled = static_cast<std::size_t>(detail::sBufferCapacity) * 2;
    storage.resize(std::min<std::size_t>(MaxFifoBytes, std::max({required, doubled, std::size_t{4096}})));
    detail::sBufferData = storage.data();
    detail::sBufferCapacity = storage.size();
    std::memcpy(detail::sBufferData + detail::sBufferSize, data, length);
    detail::sBufferSize = required;
}

void patch_u32(std::uint32_t offset, std::uint32_t value) {
    if (offset > detail::sBufferSize || sizeof(value) > detail::sBufferSize - offset) {
        throw std::out_of_range("GX FIFO patch is outside the recorded commands");
    }
    const auto encoded = detail::fifo_big_endian(value);
    std::memcpy(detail::sBufferData + offset, &encoded, sizeof(encoded));
}

std::uint32_t get_buffer_size() { return detail::sBufferSize; }
void patch_u16(std::uint32_t offset, std::uint16_t value) {
    if (offset > detail::sBufferSize || sizeof(value) > detail::sBufferSize - offset || offset < submittedBytes) {
        throw std::out_of_range("GX FIFO patch is outside unpublished commands");
    }
    const auto encoded = detail::fifo_big_endian(value);
    std::memcpy(detail::sBufferData + offset, &encoded, sizeof(encoded));
}
bool in_display_list() { return detail::sInDisplayList; }

void begin_display_list(std::uint8_t* data, std::uint32_t size) {
    if (detail::sInDisplayList || !data || size == 0 || size % 32 != 0) {
        throw std::logic_error("GX display lists require a nonempty, 32-byte padded buffer and cannot be nested");
    }
    detail::sInDisplayList = true;
    detail::sDlBuffer = data;
    detail::sDlSize = size;
    detail::sDlWritePos = 0;
    detail::sDlOverflow = false;
}

std::uint32_t end_display_list() {
    if (!detail::sInDisplayList) {
        throw std::logic_error("GXEndDisplayList called without GXBeginDisplayList");
    }
    const auto bytes = detail::sDlWritePos;
    const auto padded = bytes + ((32 - bytes % 32) % 32);
    std::memset(detail::sDlBuffer + bytes, 0, padded - bytes);
    // The GP reads called lists from memory: a list recorded again at the same place must not stay cached.
    ps3_gx_mark_written(detail::sDlBuffer, padded);
    detail::sInDisplayList = false;
    detail::sDlBuffer = nullptr;
    detail::sDlSize = 0;
    detail::sDlWritePos = 0;
    return detail::sDlOverflow ? 0 : padded;
}

void publish() noexcept {
    ps3::gx::submitRecording();
}

void publish_list() noexcept {
    if (detail::sBufferSize - submittedBytes >= static_cast<std::size_t>(ps3_opt_gxbatch)) {
        ps3::gx::submitRecording();
    }
}

DrawDoneCallback set_draw_done_callback(DrawDoneCallback callback) noexcept {
    const auto previous = drawDoneCallback;
    drawDoneCallback = callback;
    return previous;
}

void drain() {
    publish();
    ps3_gx_wait();
}

void native_draw_done() {
    // Late sync (lab A/B): the frame's commands are published and the GP renders them while the game runs its
    // objects; the present at the next frame's start waits for the GP as it always did.
    if (ps3_opt_latesync) {
        publish();
    } else {
        drain();
    }
    if (drawDoneCallback) {
        drawDoneCallback();
    }
}

// Recording publishes at the frame handoff, after the producer finishes a batch.
void finish_draw() noexcept {}
std::uint32_t native_array_base(const void* data, std::uint32_t size, bool littleEndian) {
    if (!data) {
        return 0;
    }
    // The flag marks arrays in CPU-native order (computed at runtime). On the big-endian Cell that is
    // already the GX order, so they are used as-is.
    static_assert(std::endian::native == std::endian::big);
    littleEndian = false;
    const auto address = ps3_gx_data_address(data, size);
    if (address == 0) {
        // Hardware would fetch whatever RAM sits there. Point the GPU at zeroed, mapped memory instead
        // so the backend never dereferences a bogus address.
        static unsigned reported = 0;
        if (reported < 6) {
            ++reported;
            std::printf("Dusklight PS3: GX data %p (+%u bytes) is outside mapped memory; callers %p %p %p %p\n",
                        data, size, __builtin_return_address(0), __builtin_return_address(1),
                        __builtin_return_address(2), __builtin_return_address(3));
        }
        constexpr std::uint32_t DummyBytes = 64 * 1024;
        alignas(128) static std::uint8_t dummy[DummyBytes];
        static bool dummyMarked = false;
        if (!dummyMarked) {
            dummyMarked = true;
            ps3_gx_mark_written(dummy, DummyBytes);
        }
        return ps3_gx_data_address(dummy, std::min(size, DummyBytes));
    }
    return address;
}
}

namespace ps3::gx {
void beginRecording() {
    // Commands recorded outside a frame (GXInit, render-mode and scissor-offset setup during boot)
    // must reach the GPU before the buffer is reused.
    submitRecording();
    aurora::gx::fifo::detail::sBufferSize = 0;
    submittedBytes = 0;
}

void submitRecording() {
    const auto size = aurora::gx::fifo::detail::sBufferSize;
    if (!aurora::gx::fifo::in_display_list() && size > submittedBytes) {
        ps3_gx_submit(storage.data() + submittedBytes, size - submittedBytes);
        submittedBytes = size;
    }
}
}

namespace {
// GX image bases drop the low 5 address bits. Desktop-side allocations are not always 32-byte
// aligned, so unaligned texture data is mirrored into an aligned copy that follows the source.
// Mirrors come from the JSystem system heap, which lives in the RSX-mapped arena (libc's malloc
// can return memory outside every mapped region).
struct AlignedMirror {
    std::uint8_t* data = nullptr;
    std::uint32_t size = 0;
};
std::unordered_map<const void*, AlignedMirror> alignedMirrors;
unsigned reportedUnaligned = 0;
}

extern "C" std::uint32_t ps3_gx_texture_address(const void* data, std::uint32_t size) {
    data = ps3_gx_resolve_copy_target(data, size);
    const auto address = aurora::gx::fifo::native_array_base(data, size, false);
    if ((address & 31u) == 0 || size == 0) {
        return address;
    }
    if (reportedUnaligned < 8) {
        ++reportedUnaligned;
        std::printf("Dusklight PS3: staging unaligned texture %p (+%u bytes)\n", data, size);
    }
    auto& mirror = alignedMirrors[data];
    const bool grown = mirror.size < size;
    if (grown) {
        auto* heap = JKRHeap::getSystemHeap();
        if (mirror.data) {
            heap->free(mirror.data);
        }
        mirror.data = static_cast<std::uint8_t*>(heap->alloc(size, 32));
        mirror.size = mirror.data ? size : 0;
        if (!mirror.data) {
            throw std::bad_alloc();
        }
    }
    if (grown || std::memcmp(mirror.data, data, size) != 0) {
        std::memcpy(mirror.data, data, size);
        ps3_gx_mark_written(mirror.data, size);
    }
    return aurora::gx::fifo::native_array_base(mirror.data, size, false);
}

namespace {
constexpr std::uintptr_t MaxCopyTargetId = 0x10000;
// Copy targets need RSX-mapped memory and the JSystem heaps are fully committed, so they come
// from a static pool in .bss (mapped with the executable's data segment).
constexpr std::uint32_t CopyPoolBytes = 6u << 20;
alignas(128) std::uint8_t copyPool[CopyPoolBytes];
std::uint32_t copyPoolUsed = 0;
struct CopyTarget {
    std::uint8_t* data = nullptr;
    std::uint32_t capacity = 0;
};
std::unordered_map<std::uintptr_t, CopyTarget> copyTargets;
}

extern "C" void* ps3_gx_resolve_copy_target(const void* data, std::uint32_t size) {
    const auto id = reinterpret_cast<std::uintptr_t>(data);
    if (id == 0 || id >= MaxCopyTargetId) {
        return const_cast<void*>(data);
    }
    auto& target = copyTargets[id];
    if (target.capacity < size) {
        const std::uint32_t bytes = (size + 127u) & ~127u;
        if (bytes > CopyPoolBytes - copyPoolUsed) {
            std::printf("Dusklight PS3: copy texture pool exhausted (id %u, %u bytes)\n",
                        static_cast<unsigned>(id), size);
            return target.data;
        }
        target.data = copyPool + copyPoolUsed;
        target.capacity = bytes;
        copyPoolUsed += bytes;
    }
    return target.data;
}
