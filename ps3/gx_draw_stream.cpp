#include "gx_draw_stream.hpp"

#include <bit>
#include <limits>

#include <dolphin/gx/GXAurora.h>
#include <dolphin/gx/GXCommandList.h>

namespace {
constexpr unsigned PositionShift = 9;
constexpr unsigned PositionMask = 3u << PositionShift;
constexpr unsigned ColorShift = 13;
constexpr unsigned ColorMask = 3u << ColorShift;

std::uint32_t readBigEndian(std::span<const std::byte> bytes) {
    std::uint32_t value = 0;
    for (const auto byte : bytes) {
        value = (value << 8) | std::to_integer<std::uint32_t>(byte);
    }
    return value;
}

bool selectPositionMatrix(GxVertexState& state, std::uint32_t value) {
    const auto index = value & 63u;
    if (index % 3 != 0 || index / 3 >= state.positionMatrices.size()) {
        return false;
    }
    state.currentMatrix = index / 3;
    return true;
}

bool loadBpRegister(GxVertexState& state, std::uint32_t word) {
    const auto address = word >> 24;
    const auto value = word & 0xffffff;
    if (address == 0xfe) {
        state.bpMask = value;
        return true;
    }
    std::uint32_t* destination;
    switch (address) {
    case 0x40:
        destination = &state.pixel.depth;
        break;
    case 0x41:
        destination = &state.pixel.colorMode;
        break;
    default:
        return false;
    }
    *destination = (*destination & ~state.bpMask) | (value & state.bpMask);
    state.bpMask = 0xffffff;
    return true;
}

bool loadCpRegister(GxVertexState& state, std::span<const std::byte, 5> payload) {
    const auto address = std::to_integer<unsigned>(payload[0]);
    const auto value = readBigEndian(payload.last<4>());
    constexpr unsigned VatStart = GX_CP_REG_VAT_GRP0;
    if (address >= VatStart && address < VatStart + GX_MAX_VTXFMT) {
        state.vatA[address - VatStart] = value;
        return true;
    }
    switch (address) {
    case GX_CP_REG_MTXIDXA:
        return selectPositionMatrix(state, value);
    case GX_CP_REG_VCD_LO:
        state.descriptorLow = value;
        return true;
    case GX_CP_REG_VCD_HI:
        state.descriptorHigh = value;
        return true;
    case GX_CP_REG_ARRAYSTRIDE:
        state.positionStride = value & 0xff;
        return true;
    default:
        return false;
    }
}

bool loadXfRegisters(GxVertexState& state, unsigned address, std::span<const std::byte> words) {
    const auto value = [&](std::size_t i) { return readBigEndian(words.subspan(i * 4, 4)); };
    const auto scalar = [&](std::size_t i) { return std::bit_cast<float>(value(i)); };
    if (address == 0x1018 && words.size() == 4) {
        return selectPositionMatrix(state, value(0));
    }
    if (address == 0x1020 && words.size() == 28) {
        const auto type = value(6);
        if (type != GX_ORTHOGRAPHIC && type != GX_PERSPECTIVE) {
            return false;
        }
        const bool ortho = type == GX_ORTHOGRAPHIC;
        state.projection = {
            scalar(0), 0.0f, ortho ? 0.0f : scalar(1), ortho ? scalar(1) : 0.0f,
            0.0f, scalar(2), ortho ? 0.0f : scalar(3), ortho ? scalar(3) : 0.0f,
            0.0f, 0.0f, scalar(4), scalar(5),
            0.0f, 0.0f, ortho ? 0.0f : -1.0f, ortho ? 1.0f : 0.0f,
        };
        return true;
    }
    if (words.size() == 48 && address % 12 == 0 && address / 12 < state.positionMatrices.size()) {
        auto matrix = GxIdentity;
        for (unsigned i = 0; i < 12; ++i) {
            matrix[i] = scalar(i);
        }
        state.positionMatrices[address / 12] = matrix;
        return true;
    }
    return false;
}

std::optional<GxPositionLayout> resolveLayout(const GxVertexState& state, unsigned format) {
    const auto vat = state.vatA[format];
    if (!vat || (state.descriptorLow & ~(PositionMask | ColorMask)) != 0 || state.descriptorHigh != 0) {
        return std::nullopt;
    }
    GxPositionLayout layout{
        .mode = static_cast<GXAttrType>((state.descriptorLow & PositionMask) >> PositionShift),
        .components = static_cast<GXCompCnt>(*vat & 1),
        .componentType = static_cast<GXCompType>((*vat >> 1) & 7),
        .fractionalBits = static_cast<std::uint8_t>((*vat >> 4) & 31),
        .positionArray = state.positionArray,
        .positionStride = state.positionStride,
        .positionArrayLittleEndian = state.positionArrayLittleEndian,
    };
    switch (layout.mode) {
    case GX_DIRECT:
        layout.vertexStride = gxPositionBytes(layout);
        break;
    case GX_INDEX8:
        layout.vertexStride = 1;
        break;
    case GX_INDEX16:
        layout.vertexStride = 2;
        break;
    default:
        return std::nullopt;
    }
    const auto colorMode = (state.descriptorLow & ColorMask) >> ColorShift;
    if (colorMode == GX_DIRECT) {
        layout.directColor = static_cast<GXCompType>((*vat >> 14) & 7);
        const auto colorBytes = gxDirectColorBytes(*layout.directColor);
        if (colorBytes == 0) {
            return std::nullopt;
        }
        layout.vertexStride += colorBytes;
    } else if (colorMode != GX_NONE) {
        return std::nullopt;
    }
    return layout;
}

bool validPrimitive(unsigned opcode, unsigned count) {
    switch (opcode) {
    case GX_QUADS:
        return count >= 4 && count % 4 == 0;
    case GX_TRIANGLES:
        return count >= 3 && count % 3 == 0;
    case GX_TRIANGLESTRIP:
    case GX_TRIANGLEFAN:
        return count >= 3;
    case GX_LINES:
        return count >= 2 && count % 2 == 0;
    case GX_LINESTRIP:
        return count >= 2;
    case GX_POINTS:
        return count != 0;
    default:
        return false;
    }
}
}

std::optional<GxDrawStream> decodeGxDrawStream(std::span<const std::byte> fifo, GxVertexState& state) {
    constexpr std::size_t HeaderBytes = 3;
    constexpr std::size_t CpCommandBytes = 6;
    constexpr std::size_t ArrayCommandBytes = 16;
    auto pendingState = state;
    GxDrawStream stream;
    while (!fifo.empty()) {
        const auto command = std::to_integer<unsigned>(fifo.front());
        if (command == GX_NOP) {
            fifo = fifo.subspan(1);
            continue;
        }
        if (command == GX_LOAD_CP_REG) {
            if (fifo.size() < CpCommandBytes || !loadCpRegister(pendingState, fifo.subspan<1, 5>())) {
                return std::nullopt;
            }
            fifo = fifo.subspan(CpCommandBytes);
            continue;
        }
        if (command == GX_LOAD_XF_REG) {
            constexpr std::size_t XfHeaderBytes = 5;
            if (fifo.size() < XfHeaderBytes) {
                return std::nullopt;
            }
            const auto header = readBigEndian(fifo.subspan<1, 4>());
            const auto bytes = ((header >> 16) + 1) * 4;
            fifo = fifo.subspan(XfHeaderBytes);
            if (bytes > fifo.size() || !loadXfRegisters(pendingState, header & 0xffff, fifo.first(bytes))) {
                return std::nullopt;
            }
            fifo = fifo.subspan(bytes);
            continue;
        }
        if (command == GX_LOAD_BP_REG) {
            constexpr std::size_t BpCommandBytes = 5;
            if (fifo.size() < BpCommandBytes || !loadBpRegister(pendingState, readBigEndian(fifo.subspan<1, 4>()))) {
                return std::nullopt;
            }
            fifo = fifo.subspan(BpCommandBytes);
            continue;
        }
        if (command == GX_AURORA) {
            if (fifo.size() < ArrayCommandBytes || readBigEndian(fifo.subspan<1, 2>()) != GX_AURORA_LOAD_ARRAYBASE) {
                return std::nullopt;
            }
            const auto address = readBigEndian(fifo.subspan<3, 8>());
            const auto bytes = readBigEndian(fifo.subspan<11, 4>());
            const auto endian = std::to_integer<unsigned>(fifo[15]);
            // The producer's array must be registered with this batch. Never dereference a pointer from FIFO data.
            if (address != reinterpret_cast<std::uintptr_t>(pendingState.positionArray.data()) ||
                bytes > pendingState.positionArray.size() || endian > 1) {
                return std::nullopt;
            }
            pendingState.positionArray = pendingState.positionArray.first(bytes);
            pendingState.positionArrayLittleEndian = endian == 1;
            fifo = fifo.subspan(ArrayCommandBytes);
            continue;
        }
        if (fifo.size() < HeaderBytes) {
            return std::nullopt;
        }
        const auto opcode = command & GX_OPCODE_MASK;
        const auto count = static_cast<std::uint16_t>(readBigEndian(fifo.subspan<1, 2>()));
        const auto layout = resolveLayout(pendingState, command & GX_VAT_MASK);
        fifo = fifo.subspan(HeaderBytes);
        if (!validPrimitive(opcode, count) || !layout || layout->vertexStride == 0 ||
            count > fifo.size() / layout->vertexStride ||
            stream.vertices.size() > std::numeric_limits<std::uint32_t>::max() - count) {
            return std::nullopt;
        }

        const auto bytes = count * layout->vertexStride;
        const auto vertices = decodeGxVertices(fifo.first(bytes), count, *layout);
        if (!vertices) {
            return std::nullopt;
        }
        stream.draws.push_back({
            static_cast<GXPrimitive>(opcode),
            static_cast<std::uint32_t>(stream.vertices.size()),
            count,
            pendingState.positionMatrices[pendingState.currentMatrix].value_or(GxIdentity),
            pendingState.projection,
            pendingState.pixel,
        });
        stream.vertices.insert(stream.vertices.end(), vertices->begin(), vertices->end());
        fifo = fifo.subspan(bytes);
    }
    state = pendingState;
    return stream;
}
