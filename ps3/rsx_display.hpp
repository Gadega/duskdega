#pragma once

#include <cstdint>
#include <rsx/rsx.h>

// The render thread owns this object. Display allocations live until process exit.
class RsxDisplay {
public:
    bool initialize();
    gcmContextData* beginFrame(std::uint32_t argb);
    bool present();

private:
    gcmContextData* context_ = nullptr;
    std::uint32_t colorOffsets_[2]{};
    std::uint32_t depthOffset_ = 0;
    unsigned backBuffer_ = 0;
    std::int64_t nextFlipSubmitTime_ = 0;
    bool ready_ = false;
    bool frameOpen_ = false;
};
