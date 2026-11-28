#include "rsx_geometry.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <rsx/rsx.h>

#include "position_vpo.h"
#include "vertex_color_fpo.h"

namespace {
std::uint8_t rsxPrimitive(GXPrimitive primitive) {
    switch (primitive) {
    case GX_QUADS: return GCM_TYPE_QUADS;
    case GX_TRIANGLES: return GCM_TYPE_TRIANGLES;
    case GX_TRIANGLESTRIP: return GCM_TYPE_TRIANGLE_STRIP;
    case GX_TRIANGLEFAN: return GCM_TYPE_TRIANGLE_FAN;
    case GX_LINES: return GCM_TYPE_LINES;
    case GX_LINESTRIP: return GCM_TYPE_LINE_STRIP;
    case GX_POINTS: return GCM_TYPE_POINTS;
    }
    return 0;
}

void setPixelState(gcmContextData* context, const GxPixelState& state) {
    constexpr std::array<u16, 8> sourceFactors{
        GCM_ZERO, GCM_ONE, GCM_DST_COLOR, GCM_ONE_MINUS_DST_COLOR, GCM_SRC_ALPHA,
        GCM_ONE_MINUS_SRC_ALPHA, GCM_DST_ALPHA, GCM_ONE_MINUS_DST_ALPHA,
    };
    constexpr std::array<u16, 8> destinationFactors{
        GCM_ZERO, GCM_ONE, GCM_SRC_COLOR, GCM_ONE_MINUS_SRC_COLOR, GCM_SRC_ALPHA,
        GCM_ONE_MINUS_SRC_ALPHA, GCM_DST_ALPHA, GCM_ONE_MINUS_DST_ALPHA,
    };
    const auto colorMode = state.colorMode;
    const bool subtract = (colorMode & 0x800) != 0;
    const bool blend = subtract || (colorMode & 1) != 0;
    const bool logic = !blend && (colorMode & 2) != 0;
    rsxSetBlendEnable(context, blend);
    rsxSetLogicOpEnable(context, logic);
    if (blend) {
        const u16 equation = subtract ? GCM_FUNC_REVERSE_SUBTRACT : GCM_FUNC_ADD;
        const u16 src = subtract ? GCM_ONE : sourceFactors[(colorMode >> 8) & 7];
        const u16 dst = subtract ? GCM_ONE : destinationFactors[(colorMode >> 5) & 7];
        rsxSetBlendEquation(context, equation, equation);
        rsxSetBlendFunc(context, src, dst, src, dst);
    } else if (logic) {
        rsxSetLogicOp(context, GCM_CLEAR + ((colorMode >> 12) & 15));
    }
    const auto rgb = (colorMode & 8) ? GCM_COLOR_MASK_R | GCM_COLOR_MASK_G | GCM_COLOR_MASK_B : 0;
    const auto alpha = (colorMode & 16) ? GCM_COLOR_MASK_A : 0;
    rsxSetColorMask(context, rgb | alpha);
    rsxSetDitherEnable(context, (colorMode & 4) != 0);
    rsxSetDepthTestEnable(context, (state.depth & 1) != 0);
    rsxSetDepthFunc(context, GCM_NEVER + ((state.depth >> 1) & 7));
    rsxSetDepthWriteEnable(context, (state.depth & 16) != 0);
}
}

bool RsxGeometry::initialize() {
    vertexProgram_ = (CGprogram)position_vpo;
    fragmentProgram_ = (CGprogram)vertex_color_fpo;
    cellGcmCgInitProgram(vertexProgram_);
    cellGcmCgInitProgram(fragmentProgram_);

    modelView_ = cellGcmCgGetNamedParameter(vertexProgram_, "modelView");
    projection_ = cellGcmCgGetNamedParameter(vertexProgram_, "projection");
    const auto position = cellGcmCgGetNamedParameter(vertexProgram_, "position");
    const auto color = cellGcmCgGetNamedParameter(vertexProgram_, "color");
    if (!modelView_ || !projection_ || !position || !color) {
        return false;
    }
    const auto resource = cellGcmCgGetParameterResource(vertexProgram_, position);
    const auto colorResource = cellGcmCgGetParameterResource(vertexProgram_, color);
    if (resource < CG_ATTR0 || resource > CG_ATTR15 ||
        colorResource < CG_ATTR0 || colorResource > CG_ATTR15) {
        return false;
    }
    positionIndex_ = resource - CG_ATTR0;
    colorIndex_ = colorResource - CG_ATTR0;

    void* fragmentCode = nullptr;
    std::uint32_t vertexBytes = 0;
    std::uint32_t fragmentBytes = 0;
    cellGcmCgGetUCode(vertexProgram_, &vertexCode_, &vertexBytes);
    cellGcmCgGetUCode(fragmentProgram_, &fragmentCode, &fragmentBytes);
    if (!vertexCode_ || !vertexBytes || !fragmentCode || !fragmentBytes) {
        return false;
    }

    auto* fragment = rsxMemalign(64, fragmentBytes);
    if (!fragment || rsxAddressToOffset(fragment, &fragmentOffset_) != 0) {
        return false;
    }
    std::memcpy(fragment, fragmentCode, fragmentBytes);
    return true;
}

bool RsxGeometry::upload(GxDrawStream&& stream) {
    constexpr std::size_t MaxVertexBytes = 4 * 1024 * 1024;
    const auto vertices = std::span{stream.vertices};
    if (vertices.empty() != stream.draws.empty() || vertices.size_bytes() > MaxVertexBytes) {
        return false;
    }
    for (const auto& draw : stream.draws) {
        if (rsxPrimitive(draw.primitive) == 0 || draw.count == 0 || draw.first >= vertices.size() ||
            draw.count > vertices.size() - draw.first) {
            return false;
        }
    }
    if (vertices.size_bytes() > vertexCapacity_) {
        const auto capacity = std::min(MaxVertexBytes, std::max(vertices.size_bytes(), vertexCapacity_ * 2));
        auto* buffer = rsxMemalign(128, capacity);
        u32 offset = 0;
        if (!buffer) {
            return false;
        }
        if (rsxAddressToOffset(buffer, &offset) != 0) {
            rsxFree(buffer);
            return false;
        }
        if (vertexBuffer_) {
            rsxFree(vertexBuffer_);
        }
        vertexBuffer_ = buffer;
        vertexCapacity_ = capacity;
        vertexOffset_ = offset;
    }
    // Use aligned word stores for vertex writes into RSX-local memory.
    auto* destination = static_cast<volatile RsxVertex*>(vertexBuffer_);
    for (const auto& vertex : vertices) {
        destination->x = vertex.x;
        destination->y = vertex.y;
        destination->z = vertex.z;
        destination->rgba = vertex.rgba;
        ++destination;
    }
    draws_ = std::move(stream.draws);
    return true;
}

void RsxGeometry::draw(gcmContextData* rsxContext) const {
    if (draws_.empty()) {
        return;
    }
    // PS3DK's two public GCM context types share the same command buffer layout.
    static_assert(sizeof(CellGcmContextData) == sizeof(gcmContextData));
    auto* context = reinterpret_cast<CellGcmContextData*>(rsxContext);
    cellGcmSetCullFaceEnable(context, GCM_FALSE);
    cellGcmSetVertexProgram(context, vertexProgram_, vertexCode_);
    cellGcmSetVertexDataArray(context, positionIndex_, 0, sizeof(RsxVertex), 3,
                             CELL_GCM_VERTEX_F, CELL_GCM_LOCATION_LOCAL, vertexOffset_);
    cellGcmSetVertexDataArray(context, colorIndex_, 0, sizeof(RsxVertex), 4,
                             CELL_GCM_VERTEX_UB, CELL_GCM_LOCATION_LOCAL, vertexOffset_ + offsetof(RsxVertex, rgba));
    cellGcmSetFragmentProgram(context, fragmentProgram_, fragmentOffset_);
    for (const auto& draw : draws_) {
        setPixelState(rsxContext, draw.pixel);
        cellGcmSetVertexProgramParameter(context, modelView_, draw.modelView.data());
        cellGcmSetVertexProgramParameter(context, projection_, draw.projection.data());
        cellGcmSetDrawArrays(context, rsxPrimitive(draw.primitive), draw.first, draw.count);
    }
}
