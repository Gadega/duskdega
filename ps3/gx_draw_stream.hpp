#pragma once

#include <array>

#include "gx_positions.hpp"

using GxMatrix = std::array<float, 16>;

inline constexpr GxMatrix GxIdentity{
    1.0f, 0.0f, 0.0f, 0.0f,
    0.0f, 1.0f, 0.0f, 0.0f,
    0.0f, 0.0f, 1.0f, 0.0f,
    0.0f, 0.0f, 0.0f, 1.0f,
};

struct GxPixelState {
    std::uint32_t depth = 0;
    std::uint32_t colorMode = 0x18;
};

struct GxDrawRange {
    GXPrimitive primitive;
    std::uint32_t first;
    std::uint16_t count;
    GxMatrix modelView;
    GxMatrix projection;
    GxPixelState pixel;
};

struct GxDrawStream {
    std::vector<RsxVertex> vertices;
    std::vector<GxDrawRange> draws;
};

struct GxVertexState {
    std::uint32_t descriptorLow = 0;
    std::uint32_t descriptorHigh = 0;
    std::array<std::optional<std::uint32_t>, GX_MAX_VTXFMT> vatA{};
    std::span<const std::byte> positionArray{};
    std::size_t positionStride = 0;
    bool positionArrayLittleEndian = false;
    std::array<std::optional<GxMatrix>, 10> positionMatrices{};
    unsigned currentMatrix = 0;
    GxMatrix projection = GxIdentity;
    GxPixelState pixel;
    std::uint32_t bpMask = 0xffffff;
};

// Reads supported CP vertex state and draw commands. State advances only on success.
std::optional<GxDrawStream> decodeGxDrawStream(std::span<const std::byte> fifo, GxVertexState& state);
