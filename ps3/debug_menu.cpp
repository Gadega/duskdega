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
#include "lab.hpp"
#include "replay.hpp"
#include "reference_gx.h"
#include "warp_bridge.hpp"
#include "xmb_icon.hpp"

extern "C" {
extern const char* ps3_stage_name(int id);
unsigned ps3_mtx_selftest(unsigned n, unsigned ticks[2]);
extern unsigned ps3_anm_check[4];
extern volatile int ps3_opt_grass, ps3_opt_trisort, ps3_opt_cutout, ps3_opt_flower, ps3_opt_minimap, ps3_opt_mixer, ps3_opt_latesync, ps3_opt_mixskip, ps3_opt_grass_spu, ps3_opt_mix_spu, ps3_opt_mix_check, ps3_opt_pipeline, ps3_opt_vtx_split, ps3_opt_bloom_merge, ps3_opt_alphakill, ps3_opt_fastload, ps3_opt_jpafast, ps3_opt_ptclspu, ps3_opt_longframe, ps3_opt_mtxspu, ps3_opt_cloudtrim, ps3_opt_cloudlayer, ps3_opt_dofskip, ps3_opt_mtxvec, ps3_opt_tevlin, ps3_opt_fogc, ps3_opt_fptest, ps3_opt_zones, ps3_opt_gxrepeat, ps3_opt_mapcache, ps3_opt_skylast, ps3_opt_gpuprof, ps3_opt_gpudraws, ps3_opt_scanout, ps3_opt_prepass, ps3_opt_zcomp, ps3_opt_cull, ps3_opt_gxbatch, ps3_opt_wholeload, ps3_opt_presentq, ps3_opt_interpcheck, ps3_opt_ind, ps3_opt_atest2, ps3_ind_dump, ps3_flicker_probe, ps3_flicker_done, ps3_opt_bakedmatch, ps3_exit_mode;
extern unsigned char* ps3_flicker_buf;
extern unsigned ps3_flicker_n;
extern "C" volatile int dev_far_clip; // rsxdev_cell.c: the far plane cuts (1) or clamps (0)
extern "C" volatile int ps3_opt_fplog; // rsx_backend.c (lab)
extern "C" volatile int ps3_opt_housi; // d_kankyo_rain.cpp (lab)
extern "C" volatile int ps3_opt_texdump; // rsx_backend.c (lab)
extern volatile int ps3_opt_grassquads; // d_grass.inc: blades as quads
extern "C" volatile int ps3_opt_blacklights; // rsx_backend.c: lights adding nothing leave the programs
extern "C" void gx_rsx_tex_stats(void);
extern "C" volatile int ps3_opt_anmstat; // J3DModel.cpp: skeleton census
extern "C" volatile int ps3_opt_mapprobe; // d_map_path.cpp: minimap rooms checked by value
extern "C" volatile int ps3_opt_bgbox; // d_bg_s.cpp: ground checks skip places outside their box
extern "C" volatile int ps3_opt_copybar; // rsx_backend.c: lab, waits around copy passes
extern "C" volatile int ps3_opt_ccpack; // c_cc_s.cpp: push-overlap pair filters on a packed array
extern "C" volatile int ps3_opt_dlstmark; // d_drawlist.cpp: an RSX profiler stage per list entry kind
extern "C" volatile int ps3_opt_heavyus; // rsx_backend.c: per-picture stage log threshold
extern "C" volatile int ps3_opt_vchash; // rsx_backend.c: list cache checks the bytes of written pages
extern "C" volatile int ps3_opt_spulight; // rsx_backend.c: big lit draws lit on the vertex SPU
extern volatile int ps3_opt_ownseg; // rsxdev_cell.c
bool dev_output_available(uint32_t height);
unsigned ps3_rsx_presents(void);
void dev_request_output(uint32_t height);
uint32_t dev_output_height(void);
}

extern "C" volatile int ps3_opt_twin, ps3_twin_wanted, ps3_twin_ready;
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
constexpr int FrameOrder[] = {Fps30, Fps60, FpsUncapped};
constexpr int FrameOrderCount = 3;
constexpr const char* FrameModeNames[] = {"30 fps", "60 fps", "Uncapped", "10 fps (test)"};
std::atomic<int> frameMode{Fps60}; // the port's standard: 60 fps (twin frames) from the first launch
bool showFps = false;
// Interpolated modes run at plain 30 fps while a scene changes, and for a moment after: a stage change made while
// interpolating left the game running behind a black screen (two warps on hardware, 2026-11-26).
std::atomic<bool> sceneHold{false};
int sceneHoldFrames = 0;

int frameOrderIndex() {
    for (int i = 0; i < FrameOrderCount; ++i) {
        if (FrameOrder[i] == frameMode.load()) {
            return i;
        }
    }
    return 0;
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

void saveScreenshot(std::vector<uint8_t> rgb, uint32_t w, uint32_t h, std::string suffix) {
    static bool crcReady = false;
    if (!crcReady) {
        initCrc();
        crcReady = true;
    }
    const auto name = "Dusklight_" + timestamp() + suffix + ".png";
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
    if (suffix.empty() || suffix.back() == 'B') {
        screenshotBusy = false;
    }
}

// GP thread, right after the RSX drew the frame: copy it out of local memory (slow reads; done once), then encode
// and write on a thread of its own so the game keeps going.
// Lab "shot2": two pictures in a row, the second taken at the next present; each named after what it was (rsx_backend.c
// ps3_present_kind: an in-between picture of twin frames, or a real one).
extern "C" volatile int ps3_present_kind;
std::atomic<int> pairLeft{0};

void onCapture(const uint32_t* pixels, uint32_t w, uint32_t h, uint32_t pitch);
void onCapture(const uint32_t* pixels, uint32_t w, uint32_t h, uint32_t pitch) {
    std::string suffix;
    if (pairLeft.load() > 0) {
        const int left = pairLeft.fetch_sub(1);
        suffix = std::string(ps3_present_kind == 1 ? "_mid" : "_real") + (left == 2 ? "_A" : "_B");
        if (left == 2) {
            ps3_gx_request_screenshot(onCapture);
        }
    }
    if (!suffix.empty()) {
        // A pair: two pictures at a time do not fit in the free memory at full size (std::bad_alloc, 2026-12-17), so
        // each is kept at half the width and height, every second pixel of every second row.
        const uint32_t hw = w / 2, hh = h / 2;
        std::vector<uint8_t> half(static_cast<size_t>(hw) * hh * 3);
        for (uint32_t y = 0; y < hh; ++y) {
            const auto* src = reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(pixels) + static_cast<size_t>(y * 2) * pitch);
            uint8_t* dst = half.data() + static_cast<size_t>(y) * hw * 3;
            for (uint32_t x = 0; x < hw; ++x) {
                const uint32_t p = src[x * 2];
                dst[x * 3 + 0] = p >> 16;
                dst[x * 3 + 1] = p >> 8;
                dst[x * 3 + 2] = p;
            }
        }
        std::thread(saveScreenshot, std::move(half), hw, hh, std::move(suffix)).detach();
        return;
    }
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
    std::thread(saveScreenshot, std::move(rgb), w, h, std::move(suffix)).detach();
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
    RowVsync,
    RowInternal,
    RowOutput,
    RowFps,
    RowReverb,
    RowScreenshot,
    RowRegion,
    RowMap,
    RowRoom,
    RowPoint,
    RowLayer,
    RowWarp,
    RowRestart,
    RowExit,
    RowCount
};

constexpr const char* RowNames[] = {"Resume",      "Frame rate", "V-sync",   "Internal res", "Output res",   "FPS counter",
                                    "Reverb",      "Screenshot", "Region",   "Map",          "Room",         "Spawn point",
                                    "Layer",       "Warp now",   "Restart game", "Exit to XMB"};
static_assert(sizeof(RowNames) / sizeof(RowNames[0]) == RowCount, "a name for each row");

// The menu's sections: a heading above the first row of each.
struct Section {
    int first;
    const char* name;
};
constexpr Section Sections[] = {{RowFrameRate, "Display"}, {RowReverb, "Audio"}, {RowScreenshot, "Capture"},
                                {RowRegion, "Warp"},       {RowRestart, "System"}};
constexpr int SectionCount = sizeof(Sections) / sizeof(Sections[0]);

const char* sectionAt(int r) {
    for (const Section& s : Sections) {
        if (s.first == r) {
            return s.name;
        }
    }
    return nullptr;
}

bool menuOpen = false;
int row = 0;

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
// Lab benchmark mode: no frame limiter and no interpolation, so the frame rate is the frame's real cost.
bool benchMode = false;
bool exitArmed = false;
bool restartArmed = false;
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
    case RowVsync: std::snprintf(out, size, "%s", dev_vsync() ? "On" : "Off (tearing)"); break;
    case RowInternal: std::snprintf(out, size, "%s", RenderNames[renderIndex()]); break;
    case RowOutput: std::snprintf(out, size, "%up%s", outputHeight(), outputWanted ? " ..." : ""); break;
    case RowFps: std::snprintf(out, size, "%s", showFps ? "On" : "Off"); break;
    case RowReverb: std::snprintf(out, size, "%s", ps3::warp::reverb() ? "On" : "Off"); break;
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
    const int PH = 30 + (RowCount + SectionCount) * LineH + 24;
    fill(X - 1, Y - 1, PW + 2, PH + 2, Border);
    fill(X, Y, PW, PH, Panel);
    text(X + 8, Y + 6, "DUSKDEGA PS3 DEBUG", Title);

    clampWarp();
    char value[128];
    int y = Y + 28;
    for (int r = 0; r < RowCount; ++r, y += LineH) {
        if (const char* section = sectionAt(r)) {
            char heading[40];
            std::snprintf(heading, sizeof(heading), "-- %s --", section);
            text(X + 8, y + 1, heading, Title);
            y += LineH;
        }
        if (r == row) {
            fill(X + 4, y - 1, PW - 8, LineH, Cursor);
        }
        const bool armed = (r == RowExit && exitArmed) || (r == RowRestart && restartArmed);
        const char* name = r == RowExit && exitArmed       ? "Exit: press X again"
                           : r == RowRestart && restartArmed ? "Restart: press X again"
                                                             : RowNames[r];
        text(X + 8, y + 1, name, armed ? Warn : Text);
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
    case RowFrameRate: {
        const int was = frameMode.load();
        frameMode = FrameOrder[wrap(frameOrderIndex() + dir, FrameOrderCount)];
        // Uncapped means no wait for the TV's refresh either; leaving it brings v-sync back.
        if ((frameMode.load() == FpsUncapped) != (was == FpsUncapped)) {
            dev_set_vsync(frameMode.load() != FpsUncapped);
        }
        break;
    }
    case RowVsync: dev_set_vsync(!dev_vsync()); break;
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
    case RowReverb: ps3::warp::setReverb(!ps3::warp::reverb()); break;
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
    restartArmed = false;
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
    case RowRestart:
        if (restartArmed) {
            menuLog("restart confirmed: soft reset to the title screen");
            closeMenu("restart");
            ps3::warp::softReset();
        } else {
            restartArmed = true;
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
    if (gpuTestRunning() || benchMode) {
        return Fps30;
    }
    // Held for a scene change: painting frames in between while the scene goes away is not safe. Twin frames do not
    // paint them (the game runs at 30 as it is), so with them nothing has to change.
    if (sceneHold.load(std::memory_order_relaxed) && !ps3_twin_wanted) {
        return Fps30;
    }
    return frameMode.load(std::memory_order_relaxed);
}

// 60 fps with twin frames (ps3/twin.h): the game and its painter run at 30 Hz and the RSX draws every paint twice.
// Not while the internal resolution is not the TV's: then each frame is painted, interpolated, as before.
static bool twinMode() {
    static int steady = 0;
    // The mode asked for, without the hold for scene changes: twin frames may begin during it.
    // Uncapped is twin frames too, with more pictures in between when v-sync is off (rsx_backend.c twin_frame).
    const int mode = frameMode.load(std::memory_order_relaxed);
    const bool sixty = !gpuTestRunning() && !benchMode && (mode == Fps60 || mode == FpsUncapped);
    const bool want = ps3_opt_twin && ps3_twin_ready && sixty;
    steady = !sixty || !ps3_opt_twin ? 0 : want ? std::min(steady + 1, 60) : std::max(steady - 1, 0);
    if (!ps3_twin_wanted && steady >= 30) {
        ps3_twin_wanted = 1;
    } else if (ps3_twin_wanted && steady == 0) {
        ps3_twin_wanted = 0;
    }
    return ps3_twin_wanted != 0;
}

extern "C" int ps3_frame_mode(void) {
    return twinMode() ? static_cast<int>(Fps30) : effectiveMode();
}

// Lab: 0 loads scenes at 30 steps a second, as the GameCube.
extern "C" volatile int ps3_opt_fastload;
volatile int ps3_opt_fastload = 1;

extern "C" void ps3_profile_long_frame(void);
extern "C" volatile int ps3_uncapped;
extern "C" unsigned ps3_frame_interval(void) {
    ps3_profile_long_frame();
    ps3_uncapped = frameMode.load(std::memory_order_relaxed) == FpsUncapped;
    if (gpuTestRunning() || benchMode) {
        return 0;
    }
    // A load goes by steps, one a tick, and most of its ticks sleep: twice as many a second while nothing can be seen.
    // Only where the loop runs one game tick a turn; the interpolated modes count the time instead.
    static unsigned coveredTicks = 0;
    static uint64_t coveredSince = 0;
    const bool covered = ps3::warp::loadingCovered();
    if (covered) {
        if (coveredTicks++ == 0) {
            coveredSince = nowUs();
        }
    } else if (coveredTicks != 0) {
        std::printf("lab: covered load: %u ticks in %u ms\n", coveredTicks, static_cast<unsigned>((nowUs() - coveredSince) / 1000));
        coveredTicks = 0;
    }
    if (covered && ps3_opt_fastload && (ps3_twin_wanted || effectiveMode() == Fps30)) {
        return 1;
    }
    switch (effectiveMode()) {
    case Fps60: return ps3_twin_wanted ? 2 : 1;
    case FpsUncapped: return ps3_twin_wanted ? 2 : 0;
    case Fps10: return 6;
    default: return 2;
    }
}

// The perf heartbeat (reference_gx.c) prints this, so every log block says what the menu had set.
extern "C" const char* ps3_menu_settings(void) {
    static char line[760];
    static char opts[256];
    std::snprintf(opts, sizeof(opts), "%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s", ps3_opt_grass ? "" : "grass off, ", ps3_opt_flower ? "" : "flower off, ",
                  ps3_opt_minimap ? "" : "minimap off, ", ps3_opt_mixer ? "" : "mixer off, ",
                  ps3_opt_latesync ? "late sync, " : "", ps3_opt_mixskip == 2 ? "" : ps3_opt_mixskip == 1 ? "mixskip 1, " : "mixskip off, ",
                  ps3_opt_grass_spu ? "" : "grass on PPU, ", ps3_opt_mix_spu ? "" : "mixer on PPU, ", ps3_opt_pipeline ? "" : "RSX in step, ", ps3_opt_vtx_split ? "" : "large draws on PPU, ",
                  ps3_opt_skylast ? "" : "sky first, ", ps3_opt_scanout ? "" : "picture copied, ", ps3_opt_prepass ? "prepass, " : "", ps3_opt_cull == 2 ? "" : ps3_opt_cull ? "cull level only, " : "no culling, ",
                  gx_rsx_fp_simple() ? "" : "full TEV programs, ", ps3_opt_gxbatch ? "" : "GP woken every list, ",
                  ps3_twin_wanted ? "twin frames, " : "");
    std::snprintf(line, sizeof(line), "stage %s room %d, %s%sframe rate %s%s, v-sync %s, internal %up, output %up, DL cache %s, EFB copies %s, FP optimizer %s, EFB %s, textures %s, zcull %s, tex cache %s, skipped stages: %s, reverb %s, menu %s",
                  ps3::warp::currentStage(), ps3::warp::currentRoom(), opts, benchMode ? "BENCH (no limiter), " : "",
                  FrameModeNames[frameMode.load()], sceneHold.load() ? " (held at 30 for a scene change)" : "",
                  dev_vsync() ? "on" : "off", ps3_gx_render_height(), dev_output_height(), ps3_gx_call_lists() ? "on" : "off",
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
            restartArmed = false;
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
            restartArmed = false;
            dirty = true;
        }
        if (step & PAD_CTRL_DOWN) {
            row = wrap(row + 1, RowCount);
            exitArmed = false;
            restartArmed = false;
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

// ---- Lab commands -----------------------------------------------------------------------------------------------
//   fps 30|60|uncapped|10        frame rate mode
//   bench 0|1                    no limiter, no interpolation (measures the real frame cost)
//   res 448|720|1080             internal resolution
//   out 480|576|720|1080         output resolution
//   opt <name> 0|1               dl, copies, fpopt, tiling, swizzle, zcull, texflush, reverb, counter
//   stages                       lists the painter stages; skip <index> 0|1 skips one
//   gputest                      the automatic GPU test
//   shot                         screenshot
//   warp <stage> <room> <point> <layer> [tag]   stage change; "lab: warp done <tag>" once the scene settled
//   rec <tag> <seconds>          records the pad from the end of the next scene change (send it, then warp)
//   replay <tag>                 plays that recording the same way; replaystop ends either
//   con <command>                the game's console (tp, spawn, camera, time, ...)
//   status                       where the game is
//   exit                         back to the XMB
namespace {
char warpTag[48] = "";
char warpStage[40] = "";
bool warpSawChange = false;
int warpQuiet = 0, warpWaited = 0;
} // namespace

void notify(const char* text) { postMessage(text, Warn); }

void labFrame() {
    if (warpTag[0] == 0) {
        return;
    }
    ++warpWaited;
    if (warpWaited >= 150 && warpWaited % 90 == 0) {
        ps3::warp::sceneDebug();
    }
    if (ps3::warp::sceneChanging()) {
        warpSawChange = true;
        warpQuiet = 0;
    } else if (warpSawChange && ps3::warp::playerLoaded()) {
        ++warpQuiet;
    }
    // Settled: 45 quiet frames after the change. Never started within 10 s: say so instead of hanging the script.
    if (warpQuiet >= 45) {
        std::printf("lab: warp done %s stage %s room %d\n", warpTag, ps3::warp::currentStage(), ps3::warp::currentRoom());
        warpTag[0] = 0;
    } else if (warpWaited > 600 && warpSawChange && ps3::warp::playerLoaded() &&
               !std::strcmp(ps3::warp::currentStage(), warpStage)) {
        // Some arrivals never report the change as over (an event keeps the next stage pending): the stage is
        // loaded and Link is in it, which is what a route waits for.
        std::printf("lab: warp done %s stage %s room %d (scene still marked as changing)\n", warpTag,
                    ps3::warp::currentStage(), ps3::warp::currentRoom());
        warpTag[0] = 0;
    } else if (warpWaited > 1500) {
        std::printf("lab: warp failed %s: the scene change did not finish in 50 s (stage %s)\n", warpTag, ps3::warp::currentStage());
        ps3::replay::stop("the warp failed");
        warpTag[0] = 0;
    } else if (!warpSawChange && warpWaited > 600) {
        std::printf("lab: warp failed %s: no scene change began (stage %s)\n", warpTag, ps3::warp::currentStage());
        ps3::replay::stop("the warp failed");
        warpTag[0] = 0;
    }
}

bool command(const char* line) {
    char cmd[16] = "", a[40] = "", tag[48] = "";
    int n1 = 0, n2 = 0, n3 = -1;
    if (std::sscanf(line, "%15s", cmd) != 1) {
        return false;
    }
    const char* rest = line + std::strlen(cmd);
    while (*rest == ' ') {
        ++rest;
    }
    if (!std::strcmp(cmd, "fps")) {
        frameMode = !std::strcmp(rest, "60") ? Fps60 : !std::strcmp(rest, "uncapped") ? FpsUncapped :
                    !std::strcmp(rest, "10") ? Fps10 : Fps30;
        dev_set_vsync(frameMode.load() != FpsUncapped);
    } else if (!std::strcmp(cmd, "vsync")) {
        dev_set_vsync(std::atoi(rest) != 0);
    } else if (!std::strcmp(cmd, "bench")) {
        benchMode = std::atoi(rest) != 0;
    } else if (!std::strcmp(cmd, "res")) {
        const unsigned h = static_cast<unsigned>(std::atoi(rest));
        if (h != 448 && h != 720 && h != 1080) {
            return false;
        }
        if (h != ps3_gx_render_height()) {
            ps3_gx_set_render_height(h);
        }
    } else if (!std::strcmp(cmd, "out")) {
        const unsigned h = static_cast<unsigned>(std::atoi(rest));
        if (!dev_output_available(h)) {
            std::printf("lab: output %up is not available on this display\n", h);
            return true;
        }
        if (h != outputHeight()) {
            outputWanted = h;
            dev_request_output(h);
        }
    } else if (!std::strcmp(cmd, "opt")) {
        if (std::sscanf(rest, "%39s %d", a, &n1) != 2) {
            return false;
        }
        if (!std::strcmp(a, "dl")) ps3_gx_set_call_lists(n1);
        else if (!std::strcmp(a, "copies")) gx_rsx_set_scaled_copies(n1);
        else if (!std::strcmp(a, "fpopt")) gx_rsx_set_fp_compaction(n1);
        else if (!std::strcmp(a, "tiling")) gx_rsx_set_efb_tiling(n1);
        else if (!std::strcmp(a, "swizzle")) gx_rsx_set_swizzle_all(n1);
        else if (!std::strcmp(a, "zcull")) dev_set_zcull(n1);
        else if (!std::strcmp(a, "bgbox")) ps3_opt_bgbox = n1;
        else if (!std::strcmp(a, "mapprobe")) ps3_opt_mapprobe = n1;
        else if (!std::strcmp(a, "anmstat")) ps3_opt_anmstat = n1;
        else if (!std::strcmp(a, "copybar")) ps3_opt_copybar = n1;
        else if (!std::strcmp(a, "texflush")) dev_set_tex_flush_always(n1);
        else if (!std::strcmp(a, "reverb")) ps3::warp::setReverb(n1 != 0);
        else if (!std::strcmp(a, "counter")) showFps = n1 != 0;
        else if (!std::strcmp(a, "grass")) ps3_opt_grass = n1;
        else if (!std::strcmp(a, "flower")) ps3_opt_flower = n1;
        else if (!std::strcmp(a, "minimap")) ps3_opt_minimap = n1;
        else if (!std::strcmp(a, "mixer")) ps3_opt_mixer = n1;
        else if (!std::strcmp(a, "latesync")) ps3_opt_latesync = n1;
        else if (!std::strcmp(a, "mixskip")) ps3_opt_mixskip = n1;
        else if (!std::strcmp(a, "pipeline")) ps3_opt_pipeline = n1;
        else if (!std::strcmp(a, "twin")) ps3_opt_twin = n1;
        else if (!std::strcmp(a, "presentq")) ps3_opt_presentq = n1;
        else if (!std::strcmp(a, "interpcheck")) ps3_opt_interpcheck = n1;
        else if (!std::strcmp(a, "gxbatch")) ps3_opt_gxbatch = n1;
        else if (!std::strcmp(a, "wholeload")) ps3_opt_wholeload = n1;
        else if (!std::strcmp(a, "fpsimple")) gx_rsx_set_fp_simple(n1);
        else if (!std::strcmp(a, "indfast")) gx_rsx_set_ind_fast(n1);
        else if (!std::strcmp(a, "copytrace")) gx_rsx_copy_trace(n1);
        else if (!std::strcmp(a, "fplog")) ps3_opt_fplog = n1;
        else if (!std::strcmp(a, "housi")) ps3_opt_housi = n1;
        else if (!std::strcmp(a, "texdump")) ps3_opt_texdump = n1;
        else if (!std::strcmp(a, "grassquads")) ps3_opt_grassquads = n1;
        else if (!std::strcmp(a, "vchash")) ps3_opt_vchash = n1;
        else if (!std::strcmp(a, "heavyus")) ps3_opt_heavyus = n1;
        else if (!std::strcmp(a, "dlstmark")) ps3_opt_dlstmark = n1;
        else if (!std::strcmp(a, "ccpack")) ps3_opt_ccpack = n1;
        else if (!std::strcmp(a, "zcull")) dev_set_zcull(n1);
        else if (!std::strcmp(a, "spulight")) ps3_opt_spulight = n1;
        else if (!std::strcmp(a, "blacklights")) ps3_opt_blacklights = n1;
        else if (!std::strcmp(a, "gpudraws")) ps3_opt_gpudraws = n1;
        else if (!std::strcmp(a, "mtxvec")) ps3_opt_mtxvec = n1;
        else if (!std::strcmp(a, "mtxtest")) {
            unsigned ticks[2] = {};
            const unsigned wrong = ps3_mtx_selftest(100000, ticks);
            std::printf("lab: matrix test: %u of 100000 differ; %u ns each, one number at a time %u ns\n", wrong,
                        ticks[0] / 7980, ticks[1] / 7980);
            std::printf("lab: animation check: %u skinned joints, %u differ; %u keys, %u differ\n", ps3_anm_check[0],
                        ps3_anm_check[1], ps3_anm_check[2], ps3_anm_check[3]);
        }
        else if (!std::strcmp(a, "jpafast")) ps3_opt_jpafast = n1;
        else if (!std::strcmp(a, "ptclspu")) ps3_opt_ptclspu = n1;
        else if (!std::strcmp(a, "ownseg")) ps3_opt_ownseg = n1;
        else if (!std::strcmp(a, "cutout")) ps3_opt_cutout = n1;
        else if (!std::strcmp(a, "longframe")) ps3_opt_longframe = n1;
        else if (!std::strcmp(a, "mtxspu")) ps3_opt_mtxspu = n1;
        else if (!std::strcmp(a, "cloudtrim")) ps3_opt_cloudtrim = n1;
        else if (!std::strcmp(a, "cloudlayer")) ps3_opt_cloudlayer = n1;
        else if (!std::strcmp(a, "dofskip")) ps3_opt_dofskip = n1;
        else if (!std::strcmp(a, "farclip")) dev_far_clip = n1;
        else if (!std::strcmp(a, "fastload")) ps3_opt_fastload = n1;
        else if (!std::strcmp(a, "alphakill")) ps3_opt_alphakill = n1;
        else if (!std::strcmp(a, "ind")) ps3_opt_ind = n1;
        else if (!std::strcmp(a, "atest2")) ps3_opt_atest2 = n1;
        else if (!std::strcmp(a, "bakedmatch")) ps3_opt_bakedmatch = n1;
        else if (!std::strcmp(a, "tevlin")) ps3_opt_tevlin = n1;
        else if (!std::strcmp(a, "fogc")) ps3_opt_fogc = n1;
        else if (!std::strcmp(a, "bloommerge")) ps3_opt_bloom_merge = n1;
        else if (!std::strcmp(a, "zones")) ps3_opt_zones = n1;
        else if (!std::strcmp(a, "gxrepeat")) ps3_opt_gxrepeat = n1;
        else if (!std::strcmp(a, "fptest")) ps3_opt_fptest = n1;
        else if (!std::strcmp(a, "mapcache")) ps3_opt_mapcache = n1;
        else if (!std::strcmp(a, "dxt")) gx_rsx_set_tex_dxt(n1);
        else if (!std::strcmp(a, "fphalf")) gx_rsx_set_fp_half(n1);
        else if (!std::strcmp(a, "fogvtx")) gx_rsx_set_fog_vertex(n1);
        else if (!std::strcmp(a, "cull")) ps3_opt_cull = n1;
        else if (!std::strcmp(a, "zcomp")) ps3_opt_zcomp = n1;
        else if (!std::strcmp(a, "prepass")) ps3_opt_prepass = n1;
        else if (!std::strcmp(a, "scanout")) ps3_opt_scanout = n1;
        else if (!std::strcmp(a, "gpuprof")) ps3_opt_gpuprof = n1;
        else if (!std::strcmp(a, "skylast")) ps3_opt_skylast = n1;
        else if (!std::strcmp(a, "vtxsplit")) ps3_opt_vtx_split = n1;
        else if (!std::strcmp(a, "mixspu")) ps3_opt_mix_spu = n1;
        else if (!std::strcmp(a, "mixcheck")) ps3_opt_mix_check = n1;
        else if (!std::strcmp(a, "trisort")) ps3_opt_trisort = n1;
        else if (!std::strcmp(a, "grassspu")) ps3_opt_grass_spu = n1;
        else return false;
    } else if (!std::strcmp(cmd, "stages")) {
        for (int i = 0; i < ps3_paint_stage_count(); ++i) {
            std::printf("lab: stage %d %s%s\n", i, ps3_paint_stage_name(i), ps3_paint_stage_skipped(i) ? " SKIPPED" : "");
        }
    } else if (!std::strcmp(cmd, "skip")) {
        if (std::sscanf(rest, "%d %d", &n1, &n2) != 2 || n1 < 0 || n1 >= ps3_paint_stage_count()) {
            return false;
        }
        ps3_paint_stage_set_skip(n1, n2);
    } else if (!std::strcmp(cmd, "gputest")) {
        if (!testActive) {
            startGpuTest();
        }
    } else if (!std::strcmp(cmd, "shot")) {
        takeScreenshot();
    } else if (!std::strcmp(cmd, "shot2")) {
        bool expected = false;
        if (screenshotBusy.compare_exchange_strong(expected, true)) {
            pairLeft = 2;
            ps3_gx_request_screenshot(onCapture);
        }
    } else if (!std::strcmp(cmd, "warp")) {
        if (std::sscanf(rest, "%39s %d %d %d %47s", a, &n1, &n2, &n3, tag) < 3) {
            return false;
        }
        std::snprintf(warpTag, sizeof(warpTag), "%s", tag[0] ? tag : "-");
        std::snprintf(warpStage, sizeof(warpStage), "%s", a);
        warpSawChange = false;
        warpQuiet = warpWaited = 0;
        std::printf("lab: warp from %s to %s room %d point %d layer %d (player %s, game menu %s)\n",
                    ps3::warp::currentStage(), a, n1, n2, n3, ps3::warp::playerLoaded() ? "loaded" : "not loaded",
                    ps3::warp::gameMenuOpen() ? "open" : "closed");
        ps3::warp::go(a, n2, n1, n3);
    } else if (!std::strcmp(cmd, "texstats")) {
        gx_rsx_tex_stats();
    } else if (!std::strcmp(cmd, "gpudraws")) {
        // The draws of the stage with this text in its name (opt gpuprof 1 first: the names come with it).
        ps3_opt_gpudraws = 127;
        for (int i = 1; i < 96; ++i) {
            const char* name = ps3_stage_name(i);
            if (std::strstr(name, rest) != nullptr) {
                ps3_opt_gpudraws = i;
                std::printf("lab: gpudraws %s\n", name);
                break;
            }
        }
    } else if (!std::strcmp(cmd, "rec")) {
        return std::sscanf(rest, "%47s %d", tag, &n1) == 2 && ps3::replay::arm(tag, n1, true);
    } else if (!std::strcmp(cmd, "replay")) {
        return std::sscanf(rest, "%47s", tag) == 1 && ps3::replay::arm(tag, 0, false);
    } else if (!std::strcmp(cmd, "replaystop")) {
        ps3::replay::stop("stopped");
    } else if (!std::strcmp(cmd, "con")) {
        ps3::warp::console(rest);
    } else if (!std::strcmp(cmd, "wapmat")) {
        ps3::warp::logWapMaterials();
    } else if (!std::strcmp(cmd, "actsw")) {
        ps3::warp::actorSwitchOn(std::atoi(rest));
    } else if (!std::strcmp(cmd, "sw")) {
        int no = -1, room = 0;
        if (std::sscanf(rest, "%d %d", &no, &room) >= 1 && no >= 0) {
            ps3::warp::switchOn(no, room);
        }
    } else if (!std::strcmp(cmd, "actors")) {
        ps3::warp::logActors();
    } else if (!std::strcmp(cmd, "status")) {
        std::printf("lab: status: stage %s room %d, player %s, game menu %s, scene %s; %s\n", ps3::warp::currentStage(),
                    ps3::warp::currentRoom(), ps3::warp::playerLoaded() ? "loaded" : "not loaded",
                    ps3::warp::gameMenuOpen() ? "open" : "closed", ps3::warp::sceneChanging() ? "changing" : "steady",
                    ps3_menu_settings());
    } else if (!std::strncmp(cmd, "water", 5)) {
        int half = 30000, step = 600;
        std::sscanf(rest, "%d %d", &half, &step);
        ps3::warp::logWater(half, step < 50 ? 50 : step);
    } else if (!std::strcmp(cmd, "hang")) {
        // Lab: the main loop stops here for good, as in a game bug, to test the safety thread's way out.
        std::puts("lab: main loop hangs on purpose");
        for (;;) {
            sysUsleep(100000);
        }
    } else if (!std::strcmp(cmd, "exitmode")) {
        ps3_exit_mode = std::atoi(rest);
    } else if (!std::strcmp(cmd, "dlcache")) {
        ps3_gx_set_call_lists(std::sscanf(rest, "%d", &n1) == 1 && n1 != 0);
    } else if (!std::strcmp(cmd, "flick")) {
        ps3_flicker_probe = std::sscanf(rest, "%d", &n1) == 1 ? n1 : 1200;
    } else if (!std::strcmp(cmd, "inddump")) {
        ps3_ind_dump = std::sscanf(rest, "%d", &n1) == 1 ? n1 : 8;
    } else if (!std::strcmp(cmd, "titledump")) {
        ps3::icon::dumpTitleTextures();
    } else if (!std::strcmp(cmd, "iconmake")) {
        std::printf("lab: icon %s\n", ps3::icon::make(true) ? "made" : "not made (title model not loaded)");
    } else if (!std::strcmp(cmd, "titletex")) {
        ps3::warp::logTitleTextures();
    } else if (!std::strcmp(cmd, "restart")) {
        ps3::warp::softReset();
    } else if (!std::strcmp(cmd, "exit")) {
        ps3::app::requestExit();
    } else {
        return false;
    }
    dirty = true;
    return true;
}

void frame() {
    const uint64_t now = nowUs();
    if (ps3_flicker_done) {
        // The flicker recorder's pictures (rsxdev_cell.c): screenshots/flick_<n>.bin.
        static int files;
        ps3_flicker_done = 0;
        const std::string dir = ps3::app::gameDirectory() + "/screenshots";
        const std::string path = dir + "/flick_" + std::to_string(files++) + ".bin";
        cellFsMkdir(dir.c_str(), 0777);
        int fd = -1;
        if (cellFsOpen(path.c_str(), CELL_FS_O_WRONLY | CELL_FS_O_CREAT | CELL_FS_O_TRUNC, &fd, nullptr, 0) == 0) {
            uint64_t done = 0;
            cellFsWrite(fd, ps3_flicker_buf, static_cast<uint64_t>(ps3_flicker_n) * (2 + 64 * 24), &done);
            cellFsClose(fd);
            std::printf("lab: flicker record %s, %u pictures\n", path.c_str(), ps3_flicker_n);
        }
        ps3_flicker_n = 0;
    }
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
    {
        // Pictures shown, not paints: the twin frames show two of each.
        static unsigned shown = 0;
        const unsigned now_shown = ps3_rsx_presents();
        fpsFrames += now_shown - shown;
        shown = now_shown;
    }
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
