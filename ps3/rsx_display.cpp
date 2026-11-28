#include "rsx_display.hpp"

#include <lv2/systime.h>
#include <malloc.h>
#include <sysutil/video.h>
#include <unistd.h>

namespace {
constexpr unsigned Width = 1280;
constexpr unsigned Height = 720;
constexpr unsigned Pitch = Width * 4;
constexpr unsigned HostBytes = 1 << 20;
constexpr unsigned CommandBytes = 64 << 10;
constexpr unsigned DepthAlignment = 64 << 10;
constexpr unsigned DepthBytes = (Pitch * ((Height + 63) & ~63u) + DepthAlignment - 1) & ~(DepthAlignment - 1);
constexpr std::int64_t FrameIntervalUs = 1000000 / 30;
}

bool RsxDisplay::initialize() {
    if (videoGetResolutionAvailability(VIDEO_PRIMARY, VIDEO_RESOLUTION_720, VIDEO_ASPECT_AUTO, 0) != 1) {
        return false;
    }

    void* host = memalign(HostBytes, HostBytes);
    if (!host || rsxInit(&context_, CommandBytes, HostBytes, host) != 0 || !context_) {
        return false;
    }

    videoConfiguration config{};
    config.resolution = VIDEO_RESOLUTION_720;
    config.format = VIDEO_BUFFER_FORMAT_XRGB;
    config.aspect = VIDEO_ASPECT_AUTO;
    config.pitch = Pitch;
    if (videoConfigure(VIDEO_PRIMARY, &config, nullptr, 0) != 0) {
        return false;
    }

    for (unsigned index = 0; index < 2; ++index) {
        void* color = rsxMemalign(64, Pitch * Height);
        if (!color || rsxAddressToOffset(color, &colorOffsets_[index]) != 0 ||
            gcmSetDisplayBuffer(index, colorOffsets_[index], Pitch, Width, Height) != 0) {
            return false;
        }
    }
    void* depth = rsxMemalign(DepthAlignment, DepthBytes);
    if (!depth || rsxAddressToOffset(depth, &depthOffset_) != 0) {
        return false;
    }

    gcmSetFlipMode(GCM_FLIP_VSYNC);
    ready_ = true;
    return true;
}

gcmContextData* RsxDisplay::beginFrame(std::uint32_t argb) {
    if (!ready_ || frameOpen_) {
        return nullptr;
    }

    gcmSurface surface{};
    surface.colorFormat = GCM_SURFACE_A8R8G8B8;
    surface.colorTarget = GCM_SURFACE_TARGET_0;
    for (unsigned index = 0; index < 4; ++index) {
        surface.colorLocation[index] = GCM_LOCATION_RSX;
        surface.colorPitch[index] = 64;
    }
    surface.colorOffset[0] = colorOffsets_[backBuffer_];
    surface.colorPitch[0] = Pitch;
    surface.depthFormat = GCM_SURFACE_ZETA_Z24S8;
    surface.depthLocation = GCM_LOCATION_RSX;
    surface.depthOffset = depthOffset_;
    surface.depthPitch = Pitch;
    surface.type = GCM_SURFACE_TYPE_LINEAR;
    surface.antiAlias = GCM_SURFACE_CENTER_1;
    surface.width = Width;
    surface.height = Height;
    rsxSetSurface(context_, &surface);
    const float scale[4]{Width * 0.5f, Height * -0.5f, 0.5f, 0.0f};
    const float offset[4]{Width * 0.5f, Height * 0.5f, 0.5f, 0.0f};
    rsxSetViewport(context_, 0, 0, Width, Height, 0.0f, 1.0f, scale, offset);
    rsxSetScissor(context_, 0, 0, Width, Height);
    rsxSetColorMask(context_, GCM_COLOR_MASK_R | GCM_COLOR_MASK_G | GCM_COLOR_MASK_B | GCM_COLOR_MASK_A);
    rsxSetDepthWriteEnable(context_, GCM_TRUE);
    rsxSetClearColor(context_, argb);
    rsxSetClearDepthStencil(context_, 0xffffff00);
    rsxClearSurface(context_, GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B | GCM_CLEAR_A | GCM_CLEAR_Z | GCM_CLEAR_S);
    frameOpen_ = true;
    return context_;
}

bool RsxDisplay::present() {
    if (!frameOpen_) {
        return false;
    }
    frameOpen_ = false;

    // Let RSX execute the draw while the render thread waits to queue the flip.
    rsxFlushBuffer(context_);
    auto now = sysGetSystemTime();
    while (now < nextFlipSubmitTime_) {
        usleep(nextFlipSubmitTime_ - now);
        now = sysGetSystemTime();
    }
    if (nextFlipSubmitTime_ == 0 || now - nextFlipSubmitTime_ >= FrameIntervalUs) {
        nextFlipSubmitTime_ = now;
    }
    nextFlipSubmitTime_ += FrameIntervalUs;

    gcmResetFlipStatus();
    if (gcmSetFlip(context_, backBuffer_) != 0) {
        ready_ = false;
        return false;
    }
    rsxFlushBuffer(context_);

    const auto flipStarted = sysGetSystemTime();
    while (gcmGetFlipStatus() != 0) {
        if (sysGetSystemTime() - flipStarted >= 500000) {
            ready_ = false;
            return false;
        }
        usleep(200);
    }
    backBuffer_ ^= 1;
    return true;
}
