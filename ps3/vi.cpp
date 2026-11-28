#include <atomic>
#include <utility>

#include <dolphin/vi.h>
#include <unistd.h>

#include "app_files.hpp"
#include "debug_menu.hpp"
#include "aurora_gx_fifo.hpp"
#include "reference_gx.h"

namespace {
std::atomic<u32> vblanks{0};
u32 retraceCount = 0;
u32 tvFormat = 0;
void* nextFramebuffer = nullptr;
void* queuedFramebuffer = nullptr;
void* currentFramebuffer = nullptr;
bool black = true;
VIRetraceCallback preRetrace = nullptr;
VIRetraceCallback postRetrace = nullptr;

void onVBlank() {
    vblanks.fetch_add(1, std::memory_order_relaxed);
}
}

void VIInit() {
    ps3_gx_set_vblank_callback(onVBlank);
    retraceCount = vblanks.load(std::memory_order_relaxed);
}

void VIConfigure(const GXRenderModeObj* mode) {
    tvFormat = mode ? mode->viTVmode >> 2 : 0;
}

namespace {
u32 lastPaced = 0;

// What a retrace does once the wait is over: XMB events, the profiler, the game's retrace callbacks, the present.
void afterRetrace(u32 count) {
    retraceCount = count;
    ps3::app::poll();
    ps3_perf_heartbeat();
    ps3::menu::frame();

    // Game callbacks can write GX commands, so invoke them on the FIFO producer.
    if (preRetrace) {
        preRetrace(count);
    }
    if (auto* framebuffer = std::exchange(queuedFramebuffer, nullptr); framebuffer && !black) {
        ps3::gx::submitRecording();
        ps3_gx_present(framebuffer);
        currentFramebuffer = framebuffer;
    }
    if (postRetrace) {
        postRetrace(count);
    }
}
}  // namespace

void VIWaitForRetrace() {
    const auto waitStart = ps3_perf_now();
    const auto start = vblanks.load(std::memory_order_relaxed);
    u32 count;
    while ((count = vblanks.load(std::memory_order_relaxed)) == start) {
        usleep(250);
    }
    ps3_perf_add(PS3_PERF_VBLANK, waitStart);
    lastPaced = count;
    afterRetrace(count);
}

// The main loop's only frame limiter: waits until `interval` vblanks have passed since the last paced frame
// (2: 30 fps, 1: 60 fps, 0: no wait). A frame that ran long does not wait for one more vblank on top.
void ps3_vi_pace(u32 interval) {
    const auto waitStart = ps3_perf_now();
    u32 count = vblanks.load(std::memory_order_relaxed);
    while (interval != 0 && count - lastPaced < interval) {
        usleep(250);
        count = vblanks.load(std::memory_order_relaxed);
    }
    ps3_perf_add(PS3_PERF_VBLANK, waitStart);
    lastPaced = count;
    afterRetrace(count);
}

void VIFlush() { queuedFramebuffer = nextFramebuffer; }
void VISetBlack(BOOL value) { black = value != 0; }
void VISetNextFrameBuffer(void* framebuffer) { nextFramebuffer = framebuffer; }
void* VIGetNextFrameBuffer() { return nextFramebuffer; }
void* VIGetCurrentFrameBuffer() { return currentFramebuffer; }
u32 VIGetRetraceCount() { return retraceCount; }
u32 VIGetTvFormat() { return tvFormat; }
u32 VIGetNextField() { return 0; }
u32 VIGetDTVStatus() { return 0; }

VIRetraceCallback VISetPreRetraceCallback(VIRetraceCallback callback) {
    return std::exchange(preRetrace, callback);
}

VIRetraceCallback VISetPostRetraceCallback(VIRetraceCallback callback) {
    return std::exchange(postRetrace, callback);
}
