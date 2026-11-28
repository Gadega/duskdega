#pragma once

#include <array>
#include <cstdint>
#include <span>

#include <cell/gcm.h>

#include "gx_draw_stream.hpp"

// Owned by the render worker. The caller waits for presentation before replacing its vertex data.
class RsxGeometry {
public:
    bool initialize();
    bool upload(GxDrawStream&& stream);
    void draw(gcmContextData* context) const;

private:
    CGprogram vertexProgram_{};
    CGprogram fragmentProgram_{};
    CGparameter modelView_{};
    CGparameter projection_{};
    void* vertexCode_ = nullptr;
    std::uint32_t fragmentOffset_ = 0;
    void* vertexBuffer_ = nullptr;
    std::size_t vertexCapacity_ = 0;
    std::uint32_t vertexOffset_ = 0;
    std::vector<GxDrawRange> draws_;
    std::uint8_t positionIndex_ = 0;
    std::uint8_t colorIndex_ = 0;
};
