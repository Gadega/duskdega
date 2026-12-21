// The XMB icon (ICON0.PNG) made from the user's own disc: the title screen's logo textures, the first time the title
// screen's model is loaded. The package ships the SDK's icon; no game asset is in it.
#include "xmb_icon.hpp"

#include <cell/cell_fs.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "app_files.hpp"
#include "png_write.hpp"
#include "d/d_com_inf_game.h"
#include "JSystem/J3DGraphAnimator/J3DModelData.h"
#include "JSystem/JUtility/JUTTexture.h"

extern "C" void tex_decode(u32* dst, u32 pitch, const u8* src, u32 fmt, u32 width, u32 height, const u8* tlut,
                           u32 tlut_fmt, u32 tlut_entries);

namespace ps3::icon {
namespace {

constexpr uint32_t IconW = 320, IconH = 176;

struct Picture {
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> rgba;
};

J3DModelData* titleModel() {
    if (dComIfG_getObjectResInfo("Title") == nullptr) {
        return nullptr;
    }
    auto* data = static_cast<J3DModelData*>(dComIfG_getObjectRes("Title", 10));
    return data != nullptr && data->getTexture() != nullptr && data->getTextureName() != nullptr ? data : nullptr;
}

// A direct-colour texture of the model by name, as RGBA bytes.
bool decode(J3DModelData* data, const char* name, Picture& out) {
    J3DTexture* tex = data->getTexture();
    JUTNameTab* names = data->getTextureName();
    for (u16 i = 0; i < tex->getNum(); ++i) {
        if (std::strcmp(names->getName(i), name) != 0) {
            continue;
        }
        const ResTIMG* img = tex->getResTIMG(i);
        const u32 fmt = img->format, w = img->width, h = img->height;
        if (fmt == 8 || fmt == 9 || fmt == 10 || w == 0 || h == 0 || w > 1024 || h > 1024) {
            return false; // palette formats are not needed here
        }
        std::vector<u32> px(static_cast<size_t>(w) * h);
        tex_decode(px.data(), w * 4, reinterpret_cast<const u8*>(img) + static_cast<s32>(img->imageOffset), fmt, w,
                   h, nullptr, 0, 0);
        out.w = w;
        out.h = h;
        out.rgba.resize(px.size() * 4);
        for (size_t k = 0; k < px.size(); ++k) {
            const u32 v = px[k]; // 0xAARRGGBB
            out.rgba[k * 4 + 0] = static_cast<uint8_t>(v >> 16);
            out.rgba[k * 4 + 1] = static_cast<uint8_t>(v >> 8);
            out.rgba[k * 4 + 2] = static_cast<uint8_t>(v);
            out.rgba[k * 4 + 3] = static_cast<uint8_t>(v >> 24);
        }
        return true;
    }
    return false;
}

bool writeFile(const std::string& path, const std::vector<uint8_t>& bytes) {
    int fd = -1;
    if (cellFsOpen(path.c_str(), CELL_FS_O_WRONLY | CELL_FS_O_CREAT | CELL_FS_O_TRUNC, &fd, nullptr, 0) != 0) {
        return false;
    }
    uint64_t done = 0;
    cellFsWrite(fd, bytes.data(), bytes.size(), &done);
    cellFsClose(fd);
    cellFsChmod(path.c_str(), 0666);
    return done == bytes.size();
}

uint64_t fileSize(const std::string& path) {
    CellFsStat st{};
    return cellFsStat(path.c_str(), &st) == 0 ? st.st_size : 0;
}

// The picture cut down to what is not transparent.
void trim(Picture& p) {
    uint32_t x0 = p.w, y0 = p.h, x1 = 0, y1 = 0;
    for (uint32_t y = 0; y < p.h; ++y) {
        for (uint32_t x = 0; x < p.w; ++x) {
            if (p.rgba[(static_cast<size_t>(y) * p.w + x) * 4 + 3] > 8) {
                x0 = x < x0 ? x : x0;
                y0 = y < y0 ? y : y0;
                x1 = x + 1 > x1 ? x + 1 : x1;
                y1 = y + 1 > y1 ? y + 1 : y1;
            }
        }
    }
    if (x1 <= x0 || y1 <= y0) {
        return;
    }
    Picture out;
    out.w = x1 - x0;
    out.h = y1 - y0;
    out.rgba.resize(static_cast<size_t>(out.w) * out.h * 4);
    for (uint32_t y = 0; y < out.h; ++y) {
        std::memcpy(&out.rgba[static_cast<size_t>(y) * out.w * 4], &p.rgba[(static_cast<size_t>(y0 + y) * p.w + x0) * 4],
                    static_cast<size_t>(out.w) * 4);
    }
    p = std::move(out);
}

// The logo: "Zelda" over "Twilight Princess", scaled to fit the icon, a box filter on premultiplied alpha.
bool compose(J3DModelData* data, std::vector<uint8_t>& icon) {
    Picture top, bottom;
    if (!decode(data, "Zelda2_R", top) || !decode(data, "TwilightPrincess", bottom)) {
        return false;
    }
    trim(top);
    trim(bottom);
    // As on the title screen: the subtitle under the name, to its right.
    const uint32_t gap = top.h / 16;
    const uint32_t sw = top.w > bottom.w ? top.w : bottom.w, sh = top.h + gap + bottom.h;
    // The whole logo at full size, premultiplied.
    std::vector<float> src(static_cast<size_t>(sw) * sh * 4, 0.0f);
    auto put = [&](const Picture& p, uint32_t x0, uint32_t y0) {
        for (uint32_t y = 0; y < p.h; ++y) {
            for (uint32_t x = 0; x < p.w; ++x) {
                const uint8_t* s = &p.rgba[(static_cast<size_t>(y) * p.w + x) * 4];
                float* d = &src[(static_cast<size_t>(y0 + y) * sw + x0 + x) * 4];
                const float a = s[3] / 255.0f;
                for (int c = 0; c < 3; ++c) {
                    d[c] = d[c] * (1.0f - a) + s[c] / 255.0f * a;
                }
                d[3] = d[3] * (1.0f - a) + a;
            }
        }
    };
    put(top, (sw - top.w) / 2, 0);
    put(bottom, sw - bottom.w, top.h + gap);
    const float scale = static_cast<float>(IconW) / sw < static_cast<float>(IconH) / sh
                            ? static_cast<float>(IconW) / sw
                            : static_cast<float>(IconH) / sh;
    const uint32_t dw = static_cast<uint32_t>(sw * scale), dh = static_cast<uint32_t>(sh * scale);
    const uint32_t ox = (IconW - dw) / 2, oy = (IconH - dh) / 2;
    icon.assign(static_cast<size_t>(IconW) * IconH * 4, 0);
    for (uint32_t y = 0; y < dh; ++y) {
        const uint32_t y0 = static_cast<uint32_t>(y / scale), y1 = static_cast<uint32_t>((y + 1) / scale);
        for (uint32_t x = 0; x < dw; ++x) {
            const uint32_t x0 = static_cast<uint32_t>(x / scale), x1 = static_cast<uint32_t>((x + 1) / scale);
            float sum[4] = {0, 0, 0, 0};
            uint32_t n = 0;
            for (uint32_t yy = y0; yy < (y1 > y0 ? y1 : y0 + 1) && yy < sh; ++yy) {
                for (uint32_t xx = x0; xx < (x1 > x0 ? x1 : x0 + 1) && xx < sw; ++xx) {
                    const float* s = &src[(static_cast<size_t>(yy) * sw + xx) * 4];
                    for (int c = 0; c < 4; ++c) {
                        sum[c] += s[c];
                    }
                    ++n;
                }
            }
            uint8_t* d = &icon[(static_cast<size_t>(oy + y) * IconW + ox + x) * 4];
            const float a = n != 0 ? sum[3] / n : 0.0f;
            for (int c = 0; c < 3; ++c) {
                const float v = a > 0.0f ? sum[c] / n / a : 0.0f; // back from premultiplied
                d[c] = static_cast<uint8_t>(v * 255.0f + 0.5f > 255.0f ? 255.0f : v * 255.0f + 0.5f);
            }
            d[3] = static_cast<uint8_t>(a * 255.0f + 0.5f);
        }
    }
    return true;
}

// Our icons carry this text right after the PNG header. The package's own icon, or one of the first (uncompressed)
// ones the XMB did not show, does not.
constexpr char Tag[] = "Duskdega icon 2, from the title screen of the disc";

bool ours(const std::string& path) {
    int fd = -1;
    if (cellFsOpen(path.c_str(), CELL_FS_O_RDONLY, &fd, nullptr, 0) != 0) {
        return false;
    }
    char head[160] = {};
    uint64_t got = 0;
    cellFsRead(fd, head, sizeof(head) - 1, &got);
    cellFsClose(fd);
    for (uint64_t i = 0; i + sizeof(Tag) - 1 <= got; ++i) {
        if (std::memcmp(head + i, Tag, sizeof(Tag) - 1) == 0) {
            return true;
        }
    }
    return false;
}

bool done;

} // namespace

bool make(bool force) {
    static bool checked;
    const std::string path = ps3::app::gameDirectory() + "/ICON0.PNG";
    if (!force && !checked) {
        checked = true;
        if (ours(path)) {
            done = true;
            return true;
        }
    }
    J3DModelData* data = titleModel();
    if (data == nullptr) {
        return false;
    }
    done = true;
    std::vector<uint8_t> icon;
    if (!compose(data, icon)) {
        std::puts("Dusklight PS3: XMB icon: the title logo textures were not found");
        return false;
    }
    // The package's own icon is kept once, next to it.
    const std::string original = ps3::app::gameDirectory() + "/ICON0_SDK.PNG";
    if (fileSize(original) == 0 && fileSize(path) != 0) {
        cellFsRename(path.c_str(), original.c_str());
    }
    const bool ok = writeFile(path, png::encode(icon.data(), IconW, IconH, Tag));
    std::printf("Dusklight PS3: XMB icon %s from the title screen's logo (%s)\n", ok ? "written" : "NOT written",
                path.c_str());
    return ok;
}

void frame() {
    if (!done) {
        make(false);
    }
}

void dumpTitleTextures() {
    J3DModelData* data = titleModel();
    if (data == nullptr) {
        std::puts("lab: title model not loaded");
        return;
    }
    const std::string dir = ps3::app::gameDirectory() + "/screenshots";
    cellFsMkdir(dir.c_str(), 0777);
    for (const char* name : {"Zelda2_R", "TwilightPrincess", "MaskWolf", "Zelda_blur2"}) {
        Picture p;
        if (decode(data, name, p)) {
            const bool ok = writeFile(dir + "/title_" + name + ".png", png::encode(p.rgba.data(), p.w, p.h));
            std::printf("lab: title texture %s %ux%u %s\n", name, p.w, p.h, ok ? "saved" : "not saved");
        }
    }
    std::vector<uint8_t> icon;
    if (compose(data, icon)) {
        writeFile(dir + "/title_icon.png", png::encode(icon.data(), IconW, IconH, Tag));
        std::puts("lab: title icon saved");
    }
}

} // namespace ps3::icon
