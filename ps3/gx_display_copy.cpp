#include "lib/dolphin/gx/__gx.h"
#include "reference_gx.h"

#include <algorithm>
#include <stdexcept>

extern "C" {
#include "lib/dolphin/gx/render_modes.inc"
}

namespace {
u32 copySource;
u32 copySize;
u32 copyStride;
u32 copyControl;

u32 copyYIncrement(f32 scale) {
    return static_cast<u32>(std::clamp(256.0f / scale, 1.0f, 511.0f));
}
}

void GXSetDispCopySrc(u16 left, u16 top, u16 width, u16 height) {
    copySource = left | (static_cast<u32>(top) << 10);
    copySize = (width - 1u) | ((height - 1u) << 10);
}

void GXSetDispCopyDst(u16 width, u16) {
    copyStride = width * 2u / 32;
}

u32 GXSetDispCopyYScale(f32 scale) {
    if (scale < 1.0f) {
        throw std::logic_error("GX display copy scale must be at least one");
    }
    const auto increment = copyYIncrement(scale);
    copyControl = (copyControl & ~(1u << 10)) | ((increment != 256 ? 1u : 0u) << 10);
    GX_WRITE_RAS_REG(0x4e000000 | increment);
    const auto sourceHeight = ((copySize >> 10) & 1023u) + 1;
    return sourceHeight * 256u / increment;
}

u16 GXGetNumXfbLines(u16 efbHeight, f32 yScale) {
    if (efbHeight == 0 || !(yScale > 0.0f)) {
        return 0;
    }
    return static_cast<u16>(1 + (efbHeight - 1u) * 256u / copyYIncrement(yScale));
}

f32 GXGetYScaleFactor(u16 efbHeight, u16 xfbHeight) {
    if (efbHeight <= 1 || xfbHeight <= 1) {
        return 1.0f;
    }
    return static_cast<f32>(xfbHeight - 1) / (efbHeight - 1);
}

void GXSetDispCopyGamma(GXGamma gamma) {
    copyControl = (copyControl & ~(3u << 7)) | (static_cast<u32>(gamma) << 7);
}

void GXSetCopyFilter(GXBool aa, u8 samples[12][2], GXBool vf, u8 coefficients[7]) {
    for (unsigned group = 0; group < 4; ++group) {
        u32 word = (group + 1) << 24;
        for (unsigned i = 0; i < 3; ++i) {
            const auto sample = group * 3 + i;
            const auto x = aa ? samples[sample][0] & 15u : 6u;
            const auto y = aa ? samples[sample][1] & 15u : 6u;
            word |= (x | (y << 4)) << (i * 8);
        }
        GX_WRITE_RAS_REG(word);
    }
    constexpr u8 NoFilter[]{0, 0, 21, 22, 21, 0, 0};
    const auto* filter = vf ? coefficients : NoFilter;
    u32 low = 0x53000000;
    u32 high = 0x54000000;
    for (unsigned i = 0; i < 4; ++i) {
        low |= (filter[i] & 63u) << (i * 6);
    }
    for (unsigned i = 0; i < 3; ++i) {
        high |= (filter[i + 4] & 63u) << (i * 6);
    }
    GX_WRITE_RAS_REG(low);
    GX_WRITE_RAS_REG(high);
}

void GXSetCopyClear(GXColor color, u32 depth) {
    GX_WRITE_RAS_REG(0x4f000000 | (static_cast<u32>(color.a) << 8) | color.r);
    GX_WRITE_RAS_REG(0x50000000 | (static_cast<u32>(color.g) << 8) | color.b);
    GX_WRITE_RAS_REG(0x51000000 | (depth & 0xffffff));
}

void GXCopyDisp(void* destination, GXBool clear) {
    const auto address = ps3_gx_data_address(destination, 1);
    if (address == 0 || address % 32 != 0) {
        throw std::logic_error("GX display copy requires a 32-byte-aligned mapped framebuffer");
    }
    if (clear) {
        GX_WRITE_RAS_REG(__gx->zmode | 0xf);
        GX_WRITE_RAS_REG(__gx->cmode0 & ~3u);
    }
    GX_WRITE_RAS_REG(0x49000000 | copySource);
    GX_WRITE_RAS_REG(0x4a000000 | copySize);
    GX_WRITE_RAS_REG(0x4d000000 | copyStride);
    GX_WRITE_RAS_REG(0x4b000000 | (address >> 5));
    GX_WRITE_RAS_REG(0x52004000 | copyControl | (clear ? 1u << 11 : 0));
    if (clear) {
        GX_WRITE_RAS_REG(__gx->zmode);
        GX_WRITE_RAS_REG(__gx->cmode0);
    }
}
