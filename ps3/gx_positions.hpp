#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include <dolphin/gx/GXEnum.h>

struct RsxVertex {
    float x;
    float y;
    float z;
    std::uint32_t rgba;
};

struct GxPositionLayout {
    std::size_t vertexStride = 0;
    std::size_t positionOffset = 0;
    GXAttrType mode = GX_NONE;
    GXCompCnt components = GX_POS_XYZ;
    GXCompType componentType = GX_F32;
    std::uint8_t fractionalBits = 0;
    std::span<const std::byte> positionArray{};
    std::size_t positionStride = 0;
    bool positionArrayLittleEndian = false;
    std::optional<GXCompType> directColor;
};

std::size_t gxPositionBytes(const GxPositionLayout& layout);
std::size_t gxDirectColorBytes(GXCompType type);

// Unpacks GX position and color attributes. Transform math stays on RSX.
std::optional<std::vector<RsxVertex>> decodeGxVertices(std::span<const std::byte> vertices,
                                                       std::uint16_t count, const GxPositionLayout& layout);
