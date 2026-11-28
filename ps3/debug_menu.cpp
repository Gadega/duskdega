#include "debug_menu.hpp"

#include <algorithm>
#include <atomic>
#include <cell/cell_fs.h>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <io/pad.h>
#include <lv2/systime.h>
#include <string>
#include <sys/systime.h>
#include <sysutil/sysutil.h>
#include <thread>
#include <vector>

#include "app_files.hpp"
#include "font_terminus16.h"
#include "reference_gx.h"
#include "warp_bridge.hpp"

extern "C" {
bool dev_output_available(uint32_t height);
void dev_request_output(uint32_t height);
uint32_t dev_output_height(void);
}

namespace {

uint64_t nowUs() { return sysGetSystemTime(); }

// Every menu action goes to the log with the time since boot, so a change in the perf lines can be matched to
// what was changed in the menu.
void menuLog(const char* format, ...) {
    static const uint64_t boot = nowUs();
    const uint64_t t = nowUs() - boot;
    char line[200];
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    std::printf("[menu %llu.%01llu s] %s\n", static_cast<unsigned long long>(t / 1000000),
                static_cast<unsigned long long>(t / 100000 % 10), line);
}

// ---- Settings ---------------------------------------------------------------------------------------------------

// Frame rate: the order the menu cycles through. Every mode but 30 runs the game at 30 Hz and interpolates (or, at
// 10, presents every third tick), so game speed stays right.
enum FrameMode { Fps30 = 0, Fps60 = 1, FpsUncapped = 2, Fps10 = 3 };
constexpr int FrameOrder[] = {Fps10, Fps30, Fps60, FpsUncapped};
constexpr const char* FrameModeNames[] = {"30 fps", "60 fps", "Uncapped", "10 fps (test)"};
std::atomic<int> frameMode{Fps30};
bool showFps = false;
// Interpolated modes run at plain 30 fps while a scene changes, and for a moment after: a stage change made while
// interpolating left the game running behind a black screen (two warps on hardware, 2026-11-26).
std::atomic<bool> sceneHold{false};
int sceneHoldFrames = 0;

int frameOrderIndex() {
    for (int i = 0; i < 4; ++i) {
        if (FrameOrder[i] == frameMode.load()) {
            return i;
        }
    }
    return 1;
}

constexpr unsigned RenderHeights[] = {448, 720, 1080};
constexpr const char* RenderNames[] = {"448p (GC)", "720p", "1080p"};
constexpr unsigned OutputHeights[] = {480, 576, 720, 1080};
unsigned outputWanted = 0; // asked but maybe not applied yet

int renderIndex() {
    const auto h = ps3_gx_render_height();
    for (int i = 0; i < 3; ++i) {
        if (RenderHeights[i] == h) {
            return i;
        }
    }
    return 1;
}

unsigned outputHeight() { return outputWanted != 0 ? outputWanted : dev_output_height(); }

// ---- Overlay canvas ---------------------------------------------------------------------------------------------
// 960x540 stretched over the whole screen (2x at 1080p, 4/3 at 720p). Two buffers: the GP thread may still be
// copying the one shown last while the next is drawn.

constexpr int W = 960, H = 540;
alignas(128) uint32_t canvas[2][W * H];
int canvasIndex = 0;
uint32_t serial = 1;

constexpr uint32_t Panel = 0xD8101828, Border = 0xFF6878A0, Title = 0xFFFFD040, Text = 0xFFFFFFFF,
                   Dim = 0xFFA0A8B8, Cursor = 0xFF3050A0, Shadow = 0xC0000000, Good = 0xFF80FF80, Warn = 0xFFFF9060;

uint32_t* cur() { return canvas[canvasIndex]; }

void fill(int x, int y, int w, int h, uint32_t c) {
    for (int j = std::max(0, y); j < std::min(H, y + h); ++j) {
        uint32_t* row = cur() + j * W;
        for (int i = std::max(0, x); i < std::min(W, x + w); ++i) {
            row[i] = c;
        }
    }
}

void text(int x, int y, const char* s, uint32_t c) {
    for (; *s; ++s, x += PS3_FONT_W) {
        const int ch = static_cast<unsigned char>(*s);
        if (ch < PS3_FONT_FIRST || ch > PS3_FONT_LAST || x + PS3_FONT_W > W) {
            continue;
        }
        const uint8_t* glyph = ps3_font[ch - PS3_FONT_FIRST];
        for (int j = 0; j < PS3_FONT_H && y + j < H; ++j) {
            if (y + j < 0) {
                continue;
            }
            uint32_t* row = cur() + (y + j) * W + x;
            for (int i = 0; i < PS3_FONT_W; ++i) {
                if (glyph[j] & (0x80 >> i)) {
                    row[i] = c;
                }
            }
        }
    }
}

// Text with a 1-pixel shadow, readable over the game without a panel.
void label(int x, int y, const char* s, uint32_t c) {
    text(x + 1, y + 1, s, Shadow);
    text(x, y, s, c);
}

// ---- On-screen message ------------------------------------------------------------------------------------------

std::atomic<int> messageVersion{0};
char messageText[96];
std::atomic<uint32_t> messageColor{Text};
uint64_t messageUntil = 0; // system time, us
int messageShown = 0;

void postMessage(const char* s, uint32_t color) {
    std::snprintf(messageText, sizeof(messageText), "%s", s);
    messageColor = color;
    messageVersion.fetch_add(1);
    menuLog("message: %s", s);
}

// ---- Warp selection ---------------------------------------------------------------------------------------------

constexpr int MinLayer = -1, MaxLayer = 14;
int regionIdx = 0, mapIdx = 0, roomIdx = 0, pointIdx = 0, layer = -1;

int wrap(int v, int n) { return n <= 0 ? 0 : ((v % n) + n) % n; }

void clampWarp() {
    using namespace ps3::warp;
    regionIdx = wrap(regionIdx, regionCount());
    mapIdx = wrap(mapIdx, mapCount(regionIdx));
    roomIdx = wrap(roomIdx, roomCount(regionIdx, mapIdx));
    pointIdx = wrap(pointIdx, pointCount(regionIdx, mapIdx, roomIdx));
    layer = std::clamp(layer, MinLayer, MaxLayer);
}

bool warp() {
    using namespace ps3::warp;
    clampWarp();
    if (pointCount(regionIdx, mapIdx, roomIdx) == 0) {
        postMessage("Warp refused: that map has no spawn points", Warn);
        return false;
    }
    if (!playerLoaded()) {
        postMessage("Warp refused: load a save first", Warn);
        return false;
    }
    if (gameMenuOpen()) {
        postMessage("Warp refused: close the game's map / item menu first", Warn);
        return false;
    }
    const int room = roomNo(regionIdx, mapIdx, roomIdx), spawn = point(regionIdx, mapIdx, roomIdx, pointIdx);
    menuLog("warp from %s to %s (%s) room %d point %d layer %d", currentStage(), mapName(regionIdx, mapIdx),
            mapFile(regionIdx, mapIdx), room, spawn, layer);
    go(mapFile(regionIdx, mapIdx), spawn, room, layer);
    return true;
}

// ---- Screenshots ------------------------------------------------------------------------------------------------

std::atomic<bool> screenshotBusy{false};

uint32_t crcTable[256];

void initCrc() {
    for (uint32_t n = 0; n < 256; ++n) {
        uint32_t c = n;
        for (int k = 0; k < 8; ++k) {
            c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        }
        crcTable[n] = c;
    }
}

uint32_t crc(uint32_t c, const uint8_t* p, size_t n) {
    c = ~c;
    while (n--) {
        c = crcTable[(c ^ *p++) & 0xFF] ^ (c >> 8);
    }
    return ~c;
}

// Writes the same bytes to every open file.
struct Outputs {
    std::vector<int> fds;
    void write(const void* p, size_t n) {
        for (int fd : fds) {
            uint64_t done = 0;
            cellFsWrite(fd, p, n, &done);
        }
    }
};

void be32(uint8_t* p, uint32_t v) {
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}

void chunk(Outputs& out, const char* type, const uint8_t* data, uint32_t size) {
    uint8_t head[8];
    be32(head, size);
    std::memcpy(head + 4, type, 4);
    out.write(head, 8);
    uint32_t c = crc(0, head + 4, 4);
    if (size) {
        out.write(data, size);
        c = crc(c, data, size);
    }
    uint8_t tail[4];
    be32(tail, c);
    out.write(tail, 4);
}

// An RGB PNG with stored (uncompressed) deflate blocks: no zlib needed, and quick on the PPE.
void writePng(Outputs& out, const uint8_t* rgb, uint32_t w, uint32_t h) {
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    out.write(sig, 8);
    uint8_t ihdr[13];
    be32(ihdr, w);
    be32(ihdr + 4, h);
    ihdr[8] = 8;  // bit depth
    ihdr[9] = 2;  // RGB
    ihdr[10] = ihdr[11] = ihdr[12] = 0;
    chunk(out, "IHDR", ihdr, 13);

    // The zlib stream: header, stored blocks of the filtered rows (filter 0 per row), Adler-32.
    const size_t rowBytes = static_cast<size_t>(w) * 3 + 1;
    const size_t total = rowBytes * h;
    std::vector<uint8_t> idat;
    idat.reserve(70000);
    uint32_t a = 1, b = 0;
    size_t pos = 0;
    bool first = true;
    auto flush = [&] {
        chunk(out, "IDAT", idat.data(), static_cast<uint32_t>(idat.size()));
        idat.clear();
    };
    while (pos < total || first) {
        if (first) {
            idat.push_back(0x78);
            idat.push_back(0x01);
            first = false;
        }
        const size_t n = std::min<size_t>(65535, total - pos);
        const bool last = pos + n == total;
        idat.push_back(last ? 1 : 0);
        idat.push_back(n & 0xFF);
        idat.push_back(n >> 8);
        idat.push_back(~n & 0xFF);
        idat.push_back((~n >> 8) & 0xFF);
        for (size_t i = 0; i < n; ++i, ++pos) {
            const size_t y = pos / rowBytes, x = pos % rowBytes;
            const uint8_t v = x == 0 ? 0 : rgb[y * w * 3 + (x - 1)];
            idat.push_back(v);
            a = (a + v) % 65521;
            b = (b + a) % 65521;
        }
        if (last) {
            uint8_t adler[4];
            be32(adler, (b << 16) | a);
            idat.insert(idat.end(), adler, adler + 4);
        }
        flush();
        if (last) {
            break;
        }
    }
    chunk(out, "IEND", nullptr, 0);
}

std::string timestamp() {
    u64 sec = 0, nsec = 0;
    sysGetCurrentTime(&sec, &nsec);
    s32 zone = 0, summer = 0;
    sysUtilGetSystemParamInt(SYSUTIL_SYSTEMPARAM_ID_TIMEZONE, &zone);
    sysUtilGetSystemParamInt(SYSUTIL_SYSTEMPARAM_ID_SUMMERTIME, &summer);
    const time_t local = static_cast<time_t>(sec) + (static_cast<time_t>(zone) + (summer ? 60 : 0)) * 60;
    std::tm tm{};
    gmtime_r(&local, &tm);
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d_%02d-%02d-%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}

void saveScreenshot(std::vector<uint8_t> rgb, uint32_t w, uint32_t h) {
    static bool crcReady = false;
    if (!crcReady) {
        initCrc();
        crcReady = true;
    }
    const auto name = "Dusklight_" + timestamp() + ".png";
    Outputs out;
    std::string saved;
    for (const auto& dir : {std::string("/dev_usb000/screenshots"), ps3::app::gameDirectory() + "/screenshots"}) {
        cellFsMkdir(dir.c_str(), 0777);
        const auto path = dir + "/" + name;
        int fd = -1;
        if (cellFsOpen(path.c_str(), CELL_FS_O_WRONLY | CELL_FS_O_CREAT | CELL_FS_O_TRUNC, &fd, nullptr, 0) == 0) {
            cellFsChmod(path.c_str(), 0666);
            out.fds.push_back(fd);
            saved += (saved.empty() ? "" : ", ") + path;
        }
    }
    if (out.fds.empty()) {
        std::puts("Dusklight PS3: screenshot: no folder could be written");
        postMessage("Screenshot failed: nowhere to write it", Warn);
    } else {
        writePng(out, rgb.data(), w, h);
        for (int fd : out.fds) {
            cellFsClose(fd);
        }
        std::printf("Dusklight PS3: screenshot %ux%u saved to %s\n", w, h, saved.c_str());
        char msg[96];
        std::snprintf(msg, sizeof(msg), "Screenshot saved (%s)", out.fds.size() > 1 ? "USB + HDD" : "1 copy");
        postMessage(msg, Good);
    }
    screenshotBusy = false;
}

// GP thread, right after the RSX drew the frame: copy it out of local memory (slow reads; done once), then encode
// and write on a thread of its own so the game keeps going.
void onCapture(const uint32_t* pixels, uint32_t w, uint32_t h, uint32_t pitch) {
    std::vector<uint8_t> rgb(static_cast<size_t>(w) * h * 3);
    std::vector<uint32_t> row(w);
    for (uint32_t y = 0; y < h; ++y) {
        std::memcpy(row.data(), reinterpret_cast<const uint8_t*>(pixels) + static_cast<size_t>(y) * pitch, w * 4);
        uint8_t* dst = rgb.data() + static_cast<size_t>(y) * w * 3;
        for (uint32_t x = 0; x < w; ++x) {
            const uint32_t p = row[x]; // X8R8G8B8
            dst[x * 3 + 0] = p >> 16;
            dst[x * 3 + 1] = p >> 8;
            dst[x * 3 + 2] = p;
        }
    }
    std::thread(saveScreenshot, std::move(rgb), w, h).detach();
}

void takeScreenshot() {
    bool expected = false;
    if (!screenshotBusy.compare_exchange_strong(expected, true)) {
        postMessage("Still saving the last screenshot", Warn);
        return;
    }
    ps3_gx_request_screenshot(onCapture);
}

// ---- Menu -------------------------------------------------------------------------------------------------------

enum Row {
    RowResume,
    RowFrameRate,
    RowInternal,
    RowOutput,
    RowFps,
    RowDlCache,
    RowCopies,
    RowFpRegs,
    RowTiling,
    RowSwizzle,
    RowZcull,
    RowTexFlush,
    RowSkipStage,
    RowGpuTest,
    RowReverb,
    RowScreenshot,
    RowRegion,
    RowMap,
    RowRoom,
    RowPoint,
    RowLayer,
    RowWarp,
    RowExit,
    RowCount
};

constexpr const char* RowNames[] = {"Resume",     "Frame rate", "Internal res", "Output res", "FPS counter",
                                    "DL cache",   "EFB copies", "FP optimizer", "EFB tiling", "Textures",
                                    "ZCull",      "Tex cache",
                                    "Skip stage", "Run GPU test", "Reverb",     "Screenshot",   "Region",     "Map",        "Room",
                                    "Spawn point", "Layer",     "Warp now",     "Exit to XMB"};

bool menuOpen = false;
int row = 0;
int stageIdx = 0; // the painter stage "Skip stage" shows

// ---- Automatic GPU test ------------------------------------------------------------------------------------------
// One press runs every phase in turn: a baseline, textures linear, textures swizzled, then each painter stage skipped
// alone. The frame limiter is off meanwhile (no interpolation), so a stage that costs GPU time shows as a higher
// frame rate when skipped. Each phase settles, then measures; the log gets a line per phase and a ranked summary.
struct TestPhase {
    char name[48];
    int kind;  // 0 baseline, 1 textures linear, 2 textures swizzled, 3 skip a stage
    int stage; // for kind 3
    float fps;
    float frameMs;
};
constexpr int MaxPhases = 64;
constexpr uint64_t SettleUs = 1500000, MeasureUs = 4000000, TextureSettleUs = 3000000;
TestPhase phases[MaxPhases];
int nphases = 0, phaseIdx = -1;
uint64_t phaseStart = 0;
uint32_t phaseFrames = 0;
uint64_t phaseMeasureStart = 0;
bool testActive = false;
uint64_t centerUntil = 0;
char centerText[48] = "";
char progressText[96] = "";

bool gpuTestRunning() { return testActive; }
bool exitArmed = false;
bool swallow = false; // after closing: the game gets no input until every button is up
bool dirty = true;
u16 held1 = 0, held2 = 0;
uint64_t repeatAt = 0;

// FPS counter
uint32_t fpsFrames = 0;
uint64_t fpsSince = 0;
char fpsText[24] = "";

// The current value of a row, as shown and logged.
void rowValue(int r, char* out, size_t size) {
    using namespace ps3::warp;
    out[0] = 0;
    switch (r) {
    case RowFrameRate: std::snprintf(out, size, "%s", FrameModeNames[frameMode.load()]); break;
    case RowInternal: std::snprintf(out, size, "%s", RenderNames[renderIndex()]); break;
    case RowOutput: std::snprintf(out, size, "%up%s", outputHeight(), outputWanted ? " ..." : ""); break;
    case RowFps: std::snprintf(out, size, "%s", showFps ? "On" : "Off"); break;
    case RowDlCache: std::snprintf(out, size, "%s", ps3_gx_call_lists() ? "On" : "Off (A/B)"); break;
    case RowReverb: std::snprintf(out, size, "%s", ps3::warp::reverb() ? "On" : "Off"); break;
    case RowCopies: std::snprintf(out, size, "%s", gx_rsx_scaled_copies() ? "Internal res" : "GameCube res"); break;
    case RowFpRegs: std::snprintf(out, size, "%s", gx_rsx_fp_compaction() ? "On" : "Off (A/B)"); break;
    case RowTiling: std::snprintf(out, size, "%s", gx_rsx_efb_tiling() ? "Tiled" : "Linear (A/B)"); break;
    case RowSwizzle: std::snprintf(out, size, "%s", gx_rsx_swizzle_all() ? "Swizzled" : "Linear (A/B)"); break;
    case RowZcull: std::snprintf(out, size, "%s", dev_zcull() ? "On" : "Off (A/B)"); break;
    case RowTexFlush:
        std::snprintf(out, size, "%s", dev_tex_flush_always() ? "Flush every bind (A/B)" : "Flush on change");
        break;
    case RowGpuTest:
        if (testActive) {
            std::snprintf(out, size, "running %d/%d (X: stop)", phaseIdx + 1, nphases);
        } else {
            std::snprintf(out, size, "press X");
        }
        break;
    case RowSkipStage: {
        const int n = ps3_paint_stage_count();
        if (n == 0) {
            std::snprintf(out, size, "(none seen yet)");
        } else {
            stageIdx = wrap(stageIdx, n);
            std::snprintf(out, size, "%.22s %s", ps3_paint_stage_name(stageIdx),
                          ps3_paint_stage_skipped(stageIdx) ? "SKIPPED" : "on");
        }
        break;
    }
    case RowRegion: std::snprintf(out, size, "%s", regionName(regionIdx)); break;
    case RowMap: std::snprintf(out, size, "%s", mapName(regionIdx, mapIdx)); break;
    case RowRoom:
        std::snprintf(out, size, "%d (%s)", roomNo(regionIdx, mapIdx, roomIdx), mapFile(regionIdx, mapIdx));
        break;
    case RowPoint: std::snprintf(out, size, "%d", point(regionIdx, mapIdx, roomIdx, pointIdx)); break;
    case RowLayer:
        if (layer < 0) {
            std::snprintf(out, size, "default");
        } else {
            std::snprintf(out, size, "%d", layer);
        }
        break;
    default: break;
    }
}

// Compact, in the top-left corner: 8x16 text on the 960x540 canvas is 16x32 pixels at 1080p.
void drawMenu() {
    constexpr int X = 8, Y = 8, PW = 392, LineH = 18;
    const int PH = 30 + (RowCount + 1) * LineH + 24;
    fill(X - 1, Y - 1, PW + 2, PH + 2, Border);
    fill(X, Y, PW, PH, Panel);
    text(X + 8, Y + 6, "DUSKLIGHT PS3 DEBUG", Title);

    clampWarp();
    char value[128];
    int y = Y + 28;
    for (int r = 0; r < RowCount; ++r, y += LineH) {
        if (r == RowRegion) {
            text(X + 8, y + 1, "-- Warp --", Title);
            y += LineH;
        }
        if (r == row) {
            fill(X + 4, y - 1, PW - 8, LineH, Cursor);
        }
        const char* name = r == RowExit && exitArmed ? "Exit: press X again" : RowNames[r];
        text(X + 8, y + 1, name, r == RowExit && exitArmed ? Warn : Text);
        rowValue(r, value, sizeof(value));
        if (value[0]) {
            char shown[140];
            std::snprintf(shown, sizeof(shown), "< %.30s >", value);
            text(X + 128, y + 1, shown, Text);
        }
    }
    text(X + 8, Y + PH - 20, "X ok  O/SELECT close  L3 screenshot", Dim);
}

void redraw() {
    const bool message = messageUntil > nowUs();
    const bool center = centerUntil > nowUs();
    if (!menuOpen && !showFps && !message && !testActive && !center) {
        ps3_gx_set_overlay(nullptr, serial);
        return;
    }
    canvasIndex ^= 1;
    std::memset(cur(), 0, sizeof(canvas[0]));
    if (menuOpen) {
        drawMenu();
    }
    // With the menu open, the counter and messages go to the right of it.
    const int x = menuOpen ? 412 : 8;
    if (showFps) {
        label(x, 8, fpsText, Good);
    }
    if (message) {
        label(x, showFps ? 28 : 8, messageText, messageColor.load());
    }
    if (testActive) {
        label(x, 48, progressText, Title);
    }
    if (center) {
        // Big and centred: each glyph pixel drawn 3x3 on the 960x540 canvas.
        const int len = static_cast<int>(std::strlen(centerText)), scale = 3;
        const int w = len * PS3_FONT_W * scale, h = PS3_FONT_H * scale;
        const int x0 = (W - w) / 2, y0 = (H - h) / 2;
        fill(x0 - 16, y0 - 12, w + 32, h + 24, Panel);
        for (int i = 0; i < len; ++i) {
            const int ch = static_cast<unsigned char>(centerText[i]);
            if (ch < PS3_FONT_FIRST || ch > PS3_FONT_LAST) {
                continue;
            }
            const uint8_t* glyph = ps3_font[ch - PS3_FONT_FIRST];
            for (int j = 0; j < PS3_FONT_H; ++j) {
                for (int b = 0; b < PS3_FONT_W; ++b) {
                    if (glyph[j] & (0x80 >> b)) {
                        fill(x0 + (i * PS3_FONT_W + b) * scale, y0 + j * scale, scale, scale, Good);
                    }
                }
            }
        }
    }
    ps3_gx_set_overlay(cur(), ++serial);
}

void logChange(int r) {
    char value[128];
    rowValue(r, value, sizeof(value));
    menuLog("%s -> %s", RowNames[r], value);
}

void change(int dir) {
    switch (row) {
    case RowFrameRate:
        frameMode = FrameOrder[wrap(frameOrderIndex() + dir, 4)];
        break;
    case RowInternal: {
        const int i = std::clamp(renderIndex() + dir, 0, 2);
        if (RenderHeights[i] == ps3_gx_render_height()) {
            return;
        }
        ps3_gx_set_render_height(RenderHeights[i]);
        break;
    }
    case RowOutput: {
        // Only the modes the TV says it takes.
        int i = 0;
        while (i < 4 && OutputHeights[i] != outputHeight()) {
            ++i;
        }
        for (int step = 0; step < 4; ++step) {
            i = std::clamp(i + dir, 0, 3);
            if (dev_output_available(OutputHeights[i])) {
                break;
            }
            if (i == 0 || i == 3) {
                return;
            }
        }
        if (!dev_output_available(OutputHeights[i]) || OutputHeights[i] == outputHeight()) {
            return;
        }
        outputWanted = OutputHeights[i];
        dev_request_output(outputWanted);
        break;
    }
    case RowFps: showFps = !showFps; break;
    case RowDlCache: ps3_gx_set_call_lists(!ps3_gx_call_lists()); break;
    case RowReverb: ps3::warp::setReverb(!ps3::warp::reverb()); break;
    case RowCopies: gx_rsx_set_scaled_copies(!gx_rsx_scaled_copies()); break;
    case RowFpRegs: gx_rsx_set_fp_compaction(!gx_rsx_fp_compaction()); break;
    case RowTiling: gx_rsx_set_efb_tiling(!gx_rsx_efb_tiling()); break;
    case RowSwizzle: gx_rsx_set_swizzle_all(!gx_rsx_swizzle_all()); break;
    case RowZcull: dev_set_zcull(!dev_zcull()); break;
    case RowTexFlush: dev_set_tex_flush_always(!dev_tex_flush_always()); break;
    case RowSkipStage:
        // Left/right picks the stage; X (activate) switches it.
        stageIdx += dir;
        dirty = true;
        return;
    case RowRegion: regionIdx += dir; mapIdx = roomIdx = pointIdx = 0; break;
    case RowMap: mapIdx += dir; roomIdx = pointIdx = 0; break;
    case RowRoom: roomIdx += dir; pointIdx = 0; break;
    case RowPoint: pointIdx += dir; break;
    case RowLayer: layer = std::clamp(layer + dir, MinLayer, MaxLayer); break;
    default: return;
    }
    clampWarp();
    logChange(row);
    dirty = true;
}

void closeMenu(const char* how) {
    menuOpen = false;
    exitArmed = false;
    swallow = true;
    dirty = true;
    menuLog("closed (%s)", how);
}

void applyPhase(const TestPhase& ph, bool on) {
    switch (ph.kind) {
    case 1: gx_rsx_set_swizzle_all(on ? 0 : 1); break;
    case 2: gx_rsx_set_swizzle_all(1); break;
    case 4: gx_rsx_set_fp_compaction(on ? 0 : 1); break;
    case 5: gx_rsx_set_fp_compaction(1); break;
    case 6: dev_set_zcull(on ? 0 : 1); break;
    case 7: dev_set_tex_flush_always(on ? 1 : 0); break;
    case 3: ps3_paint_stage_set_skip(ph.stage, on ? 1 : 0); break;
    default: break;
    }
}

void beginPhase(uint64_t now) {
    const TestPhase& ph = phases[phaseIdx];
    applyPhase(ph, true);
    phaseStart = now;
    phaseMeasureStart = now + (ph.kind == 1 || ph.kind == 2 || ph.kind == 4 || ph.kind == 5 ? TextureSettleUs : SettleUs);
    phaseFrames = 0;
    std::snprintf(progressText, sizeof(progressText), "GPU test %d/%d: %.40s", phaseIdx + 1, nphases, ph.name);
    menuLog("gputest phase %d/%d: %s", phaseIdx + 1, nphases, ph.name);
    dirty = true;
}

void startGpuTest() {
    nphases = 0;
    auto add = [](const char* name, int kind, int stage) {
        if (nphases < MaxPhases) {
            TestPhase& ph = phases[nphases++];
            std::snprintf(ph.name, sizeof(ph.name), "%s", name);
            ph.kind = kind;
            ph.stage = stage;
            ph.fps = ph.frameMs = 0;
        }
    };
    add("baseline", 0, 0);
    add("textures linear", 1, 0);
    add("textures swizzled", 2, 0);
    add("FP optimizer off", 4, 0);
    add("FP optimizer on", 5, 0);
    add("ZCull off", 6, 0);
    add("tex cache flush every bind", 7, 0);
    const int n = ps3_paint_stage_count();
    for (int i = 0; i < n; ++i) {
        ps3_paint_stage_set_skip(i, 0);
        char name[48];
        std::snprintf(name, sizeof(name), "skip %.40s", ps3_paint_stage_name(i));
        add(name, 3, i);
    }
    testActive = true;
    phaseIdx = 0;
    menuLog("gputest start: %d phases, %s", nphases, ps3_menu_settings());
    beginPhase(nowUs());
}

void stopGpuTest(bool finished) {
    if (phaseIdx >= 0 && phaseIdx < nphases) {
        applyPhase(phases[phaseIdx], false);
    }
    testActive = false;
    if (finished) {
        const float base = phases[0].fps > 0 ? phases[0].fps : 1;
        int order[MaxPhases];
        for (int i = 0; i < nphases; ++i) {
            order[i] = i;
        }
        std::sort(order, order + nphases, [](int a, int b) { return phases[a].fps > phases[b].fps; });
        std::printf("[gputest] summary (no frame limiter; baseline %.1f fps = %.1f ms/frame), fastest first:\n", base,
                    phases[0].frameMs);
        for (int k = 0; k < nphases; ++k) {
            const TestPhase& ph = phases[order[k]];
            std::printf("[gputest] %5.1f fps %6.1f ms/frame %+6.1f ms vs baseline  %s\n", ph.fps, ph.frameMs,
                        ph.frameMs - phases[0].frameMs, ph.name);
        }
        std::snprintf(centerText, sizeof(centerText), "SKIP STAGE TEST DONE");
        centerUntil = nowUs() + 10000000;
        menuLog("gputest done");
    } else {
        menuLog("gputest stopped at phase %d/%d", phaseIdx + 1, nphases);
        postMessage("GPU test stopped", Warn);
    }
    phaseIdx = -1;
    dirty = true;
}

// Once per frame while the test runs.
void stepGpuTest(uint64_t now) {
    if (now >= phaseMeasureStart) {
        ++phaseFrames;
    }
    if (now < phaseMeasureStart + MeasureUs) {
        return;
    }
    TestPhase& ph = phases[phaseIdx];
    const double seconds = static_cast<double>(now - phaseMeasureStart) / 1e6;
    ph.fps = static_cast<float>(phaseFrames / seconds);
    ph.frameMs = phaseFrames ? static_cast<float>(seconds * 1000.0 / phaseFrames) : 0;
    std::printf("[gputest] %d/%d %-44s %5.1f fps %6.1f ms/frame\n", phaseIdx + 1, nphases, ph.name, ph.fps, ph.frameMs);
    applyPhase(ph, false);
    if (++phaseIdx >= nphases) {
        stopGpuTest(true);
        return;
    }
    beginPhase(now);
}

void activate() {
    switch (row) {
    case RowResume: closeMenu("Resume"); break;
    case RowScreenshot:
        closeMenu("Screenshot");
        menuLog("screenshot (menu)");
        takeScreenshot();
        break;
    case RowWarp:
        if (warp()) {
            closeMenu("Warp");
        }
        break;
    case RowGpuTest:
        if (testActive) {
            stopGpuTest(false);
        } else {
            startGpuTest();
        }
        closeMenu("GPU test");
        break;
    case RowSkipStage:
        if (ps3_paint_stage_count() > 0) {
            stageIdx = wrap(stageIdx, ps3_paint_stage_count());
            ps3_paint_stage_set_skip(stageIdx, !ps3_paint_stage_skipped(stageIdx));
            logChange(RowSkipStage);
        }
        break;
    case RowExit:
        if (exitArmed) {
            menuLog("exit to XMB confirmed");
            ps3::app::requestExit();
        } else {
            exitArmed = true;
        }
        break;
    default: change(1); return;
    }
    dirty = true;
}

} // namespace

int effectiveMode() {
    // The GPU test measures plain frames: no interpolation, whatever mode is set.
    if (gpuTestRunning() || sceneHold.load(std::memory_order_relaxed)) {
        return Fps30;
    }
    return frameMode.load(std::memory_order_relaxed);
}

extern "C" int ps3_frame_mode(void) {
    return effectiveMode();
}

extern "C" unsigned ps3_frame_interval(void) {
    if (gpuTestRunning()) {
        return 0;
    }
    switch (effectiveMode()) {
    case Fps60: return 1;
    case FpsUncapped: return 0;
    case Fps10: return 6;
    default: return 2;
    }
}

// The perf heartbeat (reference_gx.c) prints this, so every log block says what the menu had set.
extern "C" const char* ps3_menu_settings(void) {
    static char line[640];
    std::snprintf(line, sizeof(line), "frame rate %s%s, internal %up, output %up, DL cache %s, EFB copies %s, FP optimizer %s, EFB %s, textures %s, zcull %s, tex cache %s, skipped stages: %s, reverb %s, menu %s",
                  FrameModeNames[frameMode.load()], sceneHold.load() ? " (held at 30 for a scene change)" : "",
                  ps3_gx_render_height(), dev_output_height(), ps3_gx_call_lists() ? "on" : "off",
                  gx_rsx_scaled_copies() ? "scaled" : "native", gx_rsx_fp_compaction() ? "on" : "off",
                  gx_rsx_efb_tiling() ? "tiled" : "linear", gx_rsx_swizzle_all() ? "swizzled" : "linear",
                  dev_zcull() ? "on" : "off", dev_tex_flush_always() ? "flush every bind" : "flush on change",
                  ps3_paint_stages_skipped(),
                  ps3::warp::reverb() ? "on" : "off",
                  menuOpen ? "open" : "closed");
    return line;
}

namespace ps3::menu {

void onPad(u16 d1, u16 d2, PADStatus& status) {
    const u16 pressed1 = d1 & ~held1, pressed2 = d2 & ~held2;
    held1 = d1;
    held2 = d2;

    if (pressed1 & PAD_CTRL_L3) {
        menuLog("screenshot (L3)");
        takeScreenshot();
    }
    if (pressed1 & PAD_CTRL_SELECT) {
        if (menuOpen) {
            closeMenu("SELECT");
        } else {
            menuOpen = true;
            exitArmed = false;
            dirty = true;
            menuLog("opened in %s; %s", ps3::warp::currentStage(), ps3_menu_settings());
        }
    } else if (menuOpen) {
        // Up/down/left/right repeat while held: first after 350 ms, then every 90 ms.
        const uint64_t now = nowUs();
        const u16 dirs = PAD_CTRL_UP | PAD_CTRL_DOWN | PAD_CTRL_LEFT | PAD_CTRL_RIGHT;
        u16 step = pressed1 & dirs;
        if (step) {
            repeatAt = now + 350000;
        } else if ((d1 & dirs) && now >= repeatAt) {
            step = d1 & dirs;
            repeatAt = now + 90000;
        }
        if (step & PAD_CTRL_UP) {
            row = wrap(row - 1, RowCount);
            exitArmed = false;
            dirty = true;
        }
        if (step & PAD_CTRL_DOWN) {
            row = wrap(row + 1, RowCount);
            exitArmed = false;
            dirty = true;
        }
        if (step & PAD_CTRL_LEFT) {
            change(-1);
        }
        if (step & PAD_CTRL_RIGHT) {
            change(1);
        }
        if (pressed2 & PAD_CTRL_CROSS) {
            activate();
        }
        if (pressed2 & PAD_CTRL_CIRCLE) {
            closeMenu("O");
        }
    }

    if (swallow && d1 == 0 && d2 == 0) {
        swallow = false;
    }
    if (wantsPad()) {
        const auto err = status.err;
        status = {};
        status.err = err;
    }
}

bool wantsPad() {
    return menuOpen || swallow;
}

void frame() {
    const uint64_t now = nowUs();
    if (testActive) {
        stepGpuTest(now);
    }
    if (centerUntil != 0 && now > centerUntil) {
        centerUntil = 0;
        dirty = true;
    }
    // The scene-change hold for interpolated modes: on while the change runs, then 2 s more.
    if (ps3::warp::sceneChanging()) {
        sceneHoldFrames = 120;
    } else if (sceneHoldFrames > 0) {
        --sceneHoldFrames;
    }
    const bool hold = sceneHoldFrames > 0 && frameMode.load() != Fps30;
    if (hold != sceneHold.load()) {
        sceneHold = hold;
        menuLog(hold ? "scene change: frame rate held at 30 fps" : "scene change done: frame rate back to %s",
                FrameModeNames[frameMode.load()]);
    }
    ++fpsFrames;
    if (fpsSince == 0) {
        fpsSince = now;
    } else if (now - fpsSince >= 500000) {
        const unsigned tenths = static_cast<unsigned>(fpsFrames * 10000000ull / (now - fpsSince));
        std::snprintf(fpsText, sizeof(fpsText), "%u.%u FPS", tenths / 10, tenths % 10);
        fpsFrames = 0;
        fpsSince = now;
        if (showFps) {
            dirty = true;
        }
    }
    if (outputWanted != 0 && dev_output_height() == outputWanted) {
        menuLog("output resolution now %up", outputWanted);
        outputWanted = 0;
        dirty = true;
    }
    const int version = messageVersion.load();
    if (version != messageShown) {
        messageShown = version;
        messageUntil = now + 3000000;
        dirty = true;
    }
    if (messageUntil != 0 && now > messageUntil) {
        messageUntil = 0;
        dirty = true;
    }
    if (dirty) {
        dirty = false;
        redraw();
    }
}

} // namespace ps3::menu
