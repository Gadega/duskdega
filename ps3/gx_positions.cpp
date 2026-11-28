#include "gx_positions.hpp"

#include <bit>
#include <limits>

namespace {
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
static_assert(sizeof(RsxVertex) == 4 * sizeof(float));

std::uint32_t readBits(std::span<const std::byte> bytes, bool littleEndian = false) {
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        const auto index = littleEndian ? bytes.size() - 1 - i : i;
        value = (value << 8) | std::to_integer<std::uint32_t>(bytes[index]);
    }
    return value;
}

std::size_t componentSize(GXCompType type) {
    switch (type) {
    case GX_U8:
    case GX_S8:
        return 1;
    case GX_U16:
    case GX_S16:
        return 2;
    case GX_F32:
        return 4;
    default:
        return 0;
    }
}

float readComponent(std::span<const std::byte> bytes, GXCompType type, bool littleEndian, float scale) {
    const auto bits = readBits(bytes, littleEndian);
    switch (type) {
    case GX_S8:
        return std::bit_cast<std::int8_t>(static_cast<std::uint8_t>(bits)) * scale;
    case GX_S16:
        return std::bit_cast<std::int16_t>(static_cast<std::uint16_t>(bits)) * scale;
    case GX_F32:
        return std::bit_cast<float>(bits);
    default:
        return bits * scale;
    }
}
}

std::size_t gxPositionBytes(const GxPositionLayout& layout) {
    switch (layout.components) {
    case GX_POS_XY:
        return 2 * componentSize(layout.componentType);
    case GX_POS_XYZ:
        return 3 * componentSize(layout.componentType);
    default:
        return 0;
    }
}

std::size_t gxDirectColorBytes(GXCompType type) {
    switch (type) {
    case GX_RGB8:
        return 3;
    case GX_RGBX8:
    case GX_RGBA8:
        return 4;
    default:
        return 0;
    }
}

std::optional<std::vector<RsxVertex>> decodeGxVertices(std::span<const std::byte> vertices,
                                                       std::uint16_t count, const GxPositionLayout& draw) {
    const auto positionBytes = gxPositionBytes(draw);
    if (positionBytes == 0 || draw.fractionalBits > 31) {
        return std::nullopt;
    }
    const bool hasZ = draw.components == GX_POS_XYZ;
    const auto componentBytes = positionBytes / (hasZ ? 3 : 2);
    std::size_t fieldBytes;
    switch (draw.mode) {
    case GX_DIRECT:
        fieldBytes = positionBytes;
        break;
    case GX_INDEX8:
        fieldBytes = 1;
        break;
    case GX_INDEX16:
        fieldBytes = 2;
        break;
    default:
        return std::nullopt;
    }

    const bool indexed = draw.mode != GX_DIRECT;
    const auto colorBytes = draw.directColor ? gxDirectColorBytes(*draw.directColor) : 0;
    const auto attributesBytes = fieldBytes + colorBytes;
    if ((draw.directColor && colorBytes == 0) || count == 0 || draw.vertexStride < attributesBytes ||
        draw.positionOffset > draw.vertexStride - attributesBytes ||
        count > vertices.size() / draw.vertexStride ||
        (indexed && (draw.positionStride < positionBytes || draw.positionArray.size() < positionBytes))) {
        return std::nullopt;
    }

    std::vector<RsxVertex> positions;
    positions.reserve(count);
    const float scale = 1.0f / static_cast<float>(std::uint32_t{1} << draw.fractionalBits);
    for (std::size_t vertex = 0; vertex < count; ++vertex) {
        const auto attributes = vertices.subspan(vertex * draw.vertexStride + draw.positionOffset, attributesBytes);
        auto field = attributes.first(fieldBytes);
        if (indexed) {
            const auto index = readBits(field);
            if (index > (draw.positionArray.size() - positionBytes) / draw.positionStride) {
                return std::nullopt;
            }
            field = draw.positionArray.subspan(index * draw.positionStride, positionBytes);
        }
        const bool littleEndian = indexed && draw.positionArrayLittleEndian;
        const auto component = [&](std::size_t i) {
            return readComponent(field.subspan(i * componentBytes, componentBytes), draw.componentType,
                                 littleEndian, scale);
        };
        std::uint32_t rgba = 0x33a6d1ff;
        if (draw.directColor) {
            const auto color = attributes.last(colorBytes);
            rgba = readBits(color.first<3>()) << 8;
            rgba |= *draw.directColor == GX_RGBA8 ? std::to_integer<std::uint32_t>(color[3]) : 0xff;
        }
        positions.push_back({component(0), component(1), hasZ ? component(2) : 0.0f, rgba});
    }
    return positions;
}
