// Native GX command encodings for the PS3 FIFO backend. Aurora's desktop versions of these
// functions emit Aurora-only opcodes, which the RSX GX interpreter cannot decode, so these
// write the same BP registers as the Dolphin SDK instead.

#include "lib/dolphin/gx/__gx.h"
#include "reference_gx.h"

#include <dolphin/gx.h>
#include <dolphin/gx/GXAurora.h>

namespace {
u32 texCopySource = 0x49000000;
u32 texCopySize = 0x4a000000;
u32 texCopyStride = 0x4d000000;
bool texCopyDepth = false;
u16 texCopyWidth = 0;
u16 texCopyHeight = 0;
GXTexFmt texCopyFormat = GX_TF_RGBA8;
GXBool texCopyMipmap = GX_FALSE;

void tileShift(GXTexFmt fmt, u32& shiftX, u32& shiftY) {
    switch (fmt) {
    case GX_TF_I4:
    case 0x8:
    case GX_TF_CMPR:
    case GX_CTF_R4:
    case GX_CTF_Z4:
        shiftX = 3;
        shiftY = 3;
        break;
    case GX_TF_I8:
    case GX_TF_IA4:
    case 0x9:
    case GX_TF_Z8:
    case GX_CTF_RA4:
    case GX_TF_A8:
    case GX_CTF_R8:
    case GX_CTF_G8:
    case GX_CTF_B8:
    case GX_CTF_Z8M:
    case GX_CTF_Z8L:
        shiftX = 3;
        shiftY = 2;
        break;
    default:
        shiftX = 2;
        shiftY = 2;
        break;
    }
}
}  // namespace

extern "C" {
void GXSetTexCopySrc(u16 left, u16 top, u16 wd, u16 ht) {
    texCopySource = 0x49000000 | (left & 0x3ffu) | ((top & 0x3ffu) << 10);
    texCopySize = 0x4a000000 | ((wd - 1u) & 0x3ffu) | (((ht - 1u) & 0x3ffu) << 10);
}

void GXSetTexCopyDst(u16 wd, u16 ht, GXTexFmt fmt, GXBool mipmap) {
    texCopyWidth = wd;
    texCopyHeight = ht;
    texCopyFormat = fmt;
    texCopyMipmap = mipmap;
    u32 peFmt = fmt & 0xf;
    if (fmt == GX_TF_Z16) {
        peFmt = 0xb;
    }
    u32 cpTex = __gx->cpTex;
    switch (fmt) {
    case GX_TF_I4:
    case GX_TF_I8:
    case GX_TF_IA4:
    case GX_TF_IA8:
    case GX_CTF_YUVA8:
        cpTex = (cpTex & ~(3u << 15)) | (3u << 15);
        break;
    default:
        cpTex = (cpTex & ~(3u << 15)) | (2u << 15);
        break;
    }
    texCopyDepth = (fmt & _GX_TF_ZTF) == _GX_TF_ZTF;
    cpTex = (cpTex & ~(1u << 3)) | (((peFmt >> 3) & 1u) << 3);
    u32 shiftX;
    u32 shiftY;
    tileShift(fmt, shiftX, shiftY);
    const u32 rowTiles = (wd + (1u << shiftX) - 1) >> shiftX;
    const u32 cmpTiles = (fmt == GX_TF_RGBA8 || fmt == GX_TF_Z24X8) ? 2 : 1;
    texCopyStride = 0x4d000000 | ((rowTiles * cmpTiles) & 0x3ffu);
    cpTex = (cpTex & ~(1u << 9)) | ((mipmap ? 1u : 0u) << 9);
    cpTex = (cpTex & ~(7u << 4)) | ((peFmt & 7u) << 4);
    __gx->cpTex = cpTex;
    (void)ht;
}

void GXCopyTex(void* dest, GXBool clear) {
    const u32 bytes = GXGetTexBufferSize(texCopyWidth, texCopyHeight, texCopyFormat, texCopyMipmap, 0);
    dest = ps3_gx_resolve_copy_target(dest, bytes);
    const auto address = ps3_gx_data_address(dest, 1);
    if (address == 0) {
        return;
    }
    if (clear) {
        GX_WRITE_RAS_REG((__gx->zmode & ~0xfu) | 0xf);
        GX_WRITE_RAS_REG(__gx->cmode0 & ~3u);
    }
    u32 peCtrl = __gx->peCtrl;
    bool changePeCtrl = false;
    if (texCopyDepth && (peCtrl & 7u) != 3) {
        changePeCtrl = true;
        peCtrl = (peCtrl & ~7u) | 3u;
    }
    if ((clear || (peCtrl & 7u) == 3) && ((peCtrl >> 6) & 1u)) {
        changePeCtrl = true;
        peCtrl &= ~(1u << 6);
    }
    if (changePeCtrl) {
        GX_WRITE_RAS_REG(peCtrl);
    }
    GX_WRITE_RAS_REG(texCopySource);
    GX_WRITE_RAS_REG(texCopySize);
    GX_WRITE_RAS_REG(texCopyStride);
    GX_WRITE_RAS_REG(0x4b000000 | ((address >> 5) & 0xffffffu));
    u32 cpTex = __gx->cpTex;
    cpTex = (cpTex & ~(1u << 11)) | ((clear ? 1u : 0u) << 11);
    cpTex &= ~(1u << 14);
    cpTex = (cpTex & 0x00ffffffu) | 0x52000000u;
    __gx->cpTex = cpTex;
    GX_WRITE_RAS_REG(cpTex);
    if (clear) {
        GX_WRITE_RAS_REG(__gx->zmode);
        GX_WRITE_RAS_REG(__gx->cmode0);
    }
    if (changePeCtrl) {
        GX_WRITE_RAS_REG(__gx->peCtrl);
    }
}

void GXDestroyCopyTex(void*) {}
void GXInitTexCacheRegion(GXTexRegion*, GXBool, u32, GXTexCacheSize, u32, GXTexCacheSize) {}

// Z peeks drive lens-flare occlusion; report the far plane so the sun stays visible.
void GXPeekZ(u16, u16, u32* z) {
    if (z) {
        *z = 0xffffff;
    }
}

void AuroraGetRenderSize(u32* width, u32* height) {
    if (width) {
        *width = 640;
    }
    if (height) {
        *height = 480;
    }
}

void GXSetViewportRender(f32 left, f32 top, f32 wd, f32 ht, f32 nearz, f32 farz) {
    GXSetViewport(left, top, wd, ht, nearz, farz);
}

void GXSetScissorRender(u32 left, u32 top, u32 wd, u32 ht) {
    GXSetScissor(left, top, wd, ht);
}

void GXCreateFrameBuffer(u32, u32) {}
void GXRestoreFrameBuffer() {}
void GXPushDebugGroup(const char*) {}
void GXPopDebugGroup() {}
void GXInsertDebugMarker(const char*) {}
}

// ---------------------------------------------------------------------------
// GX state queries, answered from the shadow registers the PS3 GX front end maintains.
// ---------------------------------------------------------------------------
#include "lib/gx/texture_object.hpp"

extern "C" {
void GXGetViewportv(f32* vp) {
    vp[0] = __gx->vpLeft;
    vp[1] = __gx->vpTop;
    vp[2] = __gx->vpWd;
    vp[3] = __gx->vpHt;
    vp[4] = __gx->vpNearz;
    vp[5] = __gx->vpFarz;
}

void GXGetProjectionv(f32* p) {
    p[0] = __gx->projType == GX_PERSPECTIVE ? 0.0f : 1.0f;
    for (int i = 0; i < 6; ++i) {
        p[i + 1] = __gx->projMtx[i];
    }
}

void GXGetScissor(u32* left, u32* top, u32* wd, u32* ht) {
    const u32 tp = __gx->suScis0 & 0x7ffu;
    const u32 lf = (__gx->suScis0 >> 12) & 0x7ffu;
    const u32 bm = __gx->suScis1 & 0x7ffu;
    const u32 rt = (__gx->suScis1 >> 12) & 0x7ffu;
    *left = lf - 342;
    *top = tp - 342;
    *wd = rt - lf + 1;
    *ht = bm - tp + 1;
}

u16 GXGetTexObjWidth(const GXTexObj* obj) {
    return static_cast<u16>(reinterpret_cast<const GXTexObj_*>(obj)->width());
}
u16 GXGetTexObjHeight(const GXTexObj* obj) {
    return static_cast<u16>(reinterpret_cast<const GXTexObj_*>(obj)->height());
}
GXTexWrapMode GXGetTexObjWrapS(const GXTexObj* obj) {
    return reinterpret_cast<const GXTexObj_*>(obj)->wrap_s();
}
GXTexWrapMode GXGetTexObjWrapT(const GXTexObj* obj) {
    return reinterpret_cast<const GXTexObj_*>(obj)->wrap_t();
}

// Debug-only primitives.
void GXDrawSphere(u8, u8) {}
void GXDrawCylinder(u8) {}
}
