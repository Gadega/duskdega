// Dusklight PS3: fork of melee-ps3 ps3/gx/backend.c with a scaled EFB (internal resolution) and
// without Melee's own widescreen projection hack (Dusklight lays out its 16:9 picture itself).
// The GP backend on the RSX. Register meanings as Dolphin's BPMemory/XFMemory; state mapping after DolphinPS3's
// VertexManager. Runs on the GP thread only.
#include "backend.h"

#include <malloc.h>
#include <string.h>
#include <math.h>

#include <dolphin/os.h>

#include "os/diag.h"
#include "spujob.h"
#include "twin.h"
#include <unistd.h>
#include "os/mem.h"
#include "os/prof.h"
#include "os/udplog.h"
#include "os/sync.h"
#include "fpgen.h"
#include "rsxdev.h"
#include "tevgen.h"
#include <stddef.h>
#include "texdec.h"
#include "vpgen.h"
#include "vtx.h"
#include "vxjob.h"
#include "vx_shared.h"
#include "xfgen.h"

// The EFB is rendered at a multiple of its GameCube size: GX coordinates stay native and are scaled
// at the raster (viewport, scissor, clears, copies), so the game sees a 640x528 EFB throughout.
static float efb_sx = 1.0f, efb_sy = 1.0f;
static u32 efb_w = EFB_WIDTH, efb_h = EFB_HEIGHT, efb_pitch = EFB_WIDTH * 4, xfb_max_h = 576;
#define EFB_PITCH efb_pitch
// Set with the internal resolution code below (gx_rsx_set_scaled_copies).
static volatile int scaled_copies;

// The EFB colour and depth buffers in tiled regions (0 and 1): the debug menu's A/B. Tiled, the pitch is the
// region's (a fixed set of sizes) rather than the row rounded to 64 bytes.
// Hardware, 2026-12-16: no gain where the CPU is the limit (Hyrule Field at 720p), up to 30% where the RSX is
// (Castle Town at 720p, everything at 1080p). The tiled buffers are made once, at the largest internal resolution:
// freeing and re-tiling them at a resolution change froze the GP thread in the RSX memory allocator.
static volatile int efb_tiling = 1;
// The largest EFB: 1080p widescreen (ps3/reference_gx.c efb_scale_for).
#define MAX_EFB_SX (1920.0f / 608.0f)
#define MAX_EFB_SY (1080.0f / 448.0f)
static void* tile_color_mem;
static void* tile_depth_mem;
static u32 tile_color_off, tile_depth_off, tile_color_size, tile_depth_size, tile_pitch;
// The EFB's colour buffer rotates: at a display copy that fills the TV exactly the finished one is shown as it is and
// the next frame draws into another. The two copies this replaces (EFB to XFB, XFB to display) took 5.7 ms a frame
// at 1080p (hardware, 2026-12-16). 0 is tile_color_mem; the others are made at the first such copy.
volatile int ps3_opt_scanout = 1;
enum { SCAN_FREE, SCAN_COPIED, SCAN_SHOWN };
static struct { void* mem; u32 off, flip; u8 state; } scan[DEV_SCAN_BUFS];
static u32 scan_cur;
static int scan_ready; // 1 made, -1 not possible
static u32 scan_shown;
// Twin frames (twin.h): the state of the recording. The functions are above the backend's table.
#define TWIN_STREAMS 3
volatile int ps3_opt_twin = 1; // 0: the 60 fps mode paints every frame, interpolated (lab A/B)
volatile int ps3_twin_wanted;  // the main thread: the game runs at 30 Hz and wants both frames
volatile int ps3_twin_ready;   // the GP thread: the last frame was shown straight from the EFB at the TV's size
static struct {
    float view[3][4], last_view[3][4], half[3][4]; // the camera of this frame and the last; half way between (culling)
    bool view_ok, last_view_ok, half_ok;
    u32 w, h; // the picture
    u32 shown, next, clear; // the finished picture's buffer, the next one's, the clear colour
    int mem; // 1 there, -1 none
    u32* stream[TWIN_STREAMS];
    u32 stream_io[TWIN_STREAMS], fence[TWIN_STREAMS];
    // One of each a stream: while the SPU works on a frame, the next one is recorded.
    u32* out[TWIN_STREAMS];
    u32 out_io[TWIN_STREAMS];
    TwinRec* recs[TWIN_STREAMS];
    TwinHist hist[TWIN_STREAMS];
    u32 seq[TWIN_STREAMS]; // the SPU's job of each
    // Uncapped: a second picture in between, with its own output (made at the first use; 3 MB).
    u32* out2[TWIN_STREAMS];
    u32 out2_io[TWIN_STREAMS];
    int mem2; // 1 there, -1 none
    u32 cur, nrecs, lists;
    bool overflow, old_ok, recording;
    bool flat; // the last frame had no camera
    u32 same[8][2], nsame; // parts of the stream that both frames have the same
} twin;
static u32 twin_list; // the display list being drawn
static void twin_mark(const GpState* s, const void* vp, const void* fp, int prim);
static void twin_stop(void);
static u32 twin_skipped[2]; // copies nobody read, passes the second frame leaves out
static void twin_frame(u32 xfb);
static void after_present(void);
static bool efb_tiled;
#define TILE_EFB_COLOR 0
#define TILE_EFB_DEPTH 1
#define TILE_ALIGN 0x10000u
static bool alloc_efb(void);

void gx_rsx_set_efb_scale(float sx, float sy)
{
    u32 tiled;

    efb_sx = sx < 1.0f ? 1.0f : sx;
    efb_sy = sy < 1.0f ? 1.0f : sy;
    efb_w = (u32) (EFB_WIDTH * efb_sx + 0.999f);
    efb_h = (u32) (EFB_HEIGHT * efb_sy + 0.999f);
    efb_pitch = (efb_w * 4 + 63) & ~63u;
    // Tiled: the pitch of the largest EFB at every resolution, so the buffers never change.
    tiled = efb_tiling ? dev_tiled_pitch((((u32) (EFB_WIDTH * MAX_EFB_SX + 0.999f)) * 4 + 63) & ~63u) : 0;
    if (tiled != 0 && tiled >= efb_pitch) {
        efb_pitch = tiled;
    }
    xfb_max_h = (u32) (576 * efb_sy + 0.999f);
}

static u32 scale_x(u32 v) { return (u32) ((float) v * efb_sx + 0.5f); }
static u32 scale_y(u32 v) { return (u32) ((float) v * efb_sy + 0.5f); }
extern volatile int ps3_finish_line;
#define dev_finish() (ps3_finish_line = __LINE__, (dev_finish)())
#define FP_CACHE 2048
#define VP_CACHE 1024
#define LAYOUTS 64
#define TEX_CACHE 512
#define TEX_BUCKETS 1024
#define TEX_VERSIONS 4
#define XFBS 4
#define XFB_MAX_HEIGHT 576
#define MAX_TEX_SIZE 1024
// Texture data hashed in full up to this size, sampled above it.
#define TEX_HASH_FULL 4096

enum {
    U_LOGIC_OP = 1 << 0,
    U_ALPHA_TWO = 1 << 1,
    U_TEV_COMPARE = 1 << 2,
    U_INDIRECT = 1 << 3,
    U_DST_ALPHA = 1 << 5,
    U_DEPTH_COPY = 1 << 6,
    U_COPY_FORMAT = 1 << 7,
    U_TEX_FORMAT = 1 << 8,
    U_BUMP_RAS = 1 << 9,
    U_TEX7_MTXIDX = 1 << 10,
};

typedef struct FpEntry {
    bool used;
    u32 hash;
    TevConfig cfg;
    void* mem;
    u32 offset;
    u16 regs, texcoords, texcoords4, words;
    bool depth, half;
} FpEntry;

typedef struct VpEntry {
    bool used;
    s16 slot; // first RSX program slot, -1 when not loaded
    u32 hash;
    XfKey key;
    u32 (*ucode)[4];
    u16 n, regs;
    u32 inputs, outputs;
} VpEntry;

typedef struct TexEntry {
    bool used, efb;
    s16 next; // chain of the entries at one address hash (tex_bucket)
    u32 addr, fmt, width, height, levels, tlut_fmt;
    u32 bytes; // GX texture data read, all levels
    u32 hash, tlut_hash;
    // The ps3_mem_stamp the data was hashed at: hashed again only after a write to it.
    u32 stamp;
    void* mem;
    u32 offset, pitch;
    // The RSX texture's size when it differs from the GX one (0: the same): EFB copies are kept at the internal
    // resolution, so a frame drawn back from a copy (bloom's saved quarter, depth of field) stays sharp.
    u32 tex_w, tex_h;
    u32 frame;
    // EFB copies: copies made into it; read as colour indices (the maps), the palette applied version (ci_out, its
    // index + 1) and the copy, format and TLUT it was made from.
    u32 copy_seq, ci_seq, ci_fmt, ci_tlut_hash;
    s16 ci_out;
    // The last copy into it, when it is in the stream being recorded: its words, and whether a draw read it since.
    u32 copy_cur, copy_from, copy_to;
    bool copy_read;
    u8 kind; // DEV_TEX_*
} TexEntry;

typedef struct Xfb {
    u32 addr;
    void* mem;
    u32 offset;
    u16 width, height;
    s8 scan; // 1 + the scanout buffer that is this picture; 0: mem holds a copy
    bool twin; // shown already, when it was copied (twin_frame)
} Xfb;

typedef struct CopyVertex {
    float pos[4];
    float tc[2];
} CopyVertex;

static GxRsxStats stats;
static bool initialized;
// The first draws and copies go to the log, to find a hang on hardware.
static u32 trace_left = 120;
// Lab (`copytrace N`): log the next N EFB copies.
void gx_rsx_copy_trace(int n) { trace_left = n > 0 ? (u32) n : 0; }

static void* efb_color;
static void* efb_depth;
static DevTarget efb_target;
// What the draws go to: the EFB, or the scratch picture of the glow (gx_rsx_mark).
static DevTarget scratch_target;
static const DevTarget* draw_target = &efb_target;
static void* scratch_mem;
static u32 scratch_off;
volatile int ps3_scratch_ready;
// The RSX state matches the last GX draw; a copy pass clears these.
static bool efb_bound, textures_bound;
static const TexEntry* bound[8];

// The constants as the RSX has them (float bits), and the rows changed since the last upload.
static float vc[C_COUNT][4];
static u32 vc_changed[(C_COUNT + 31) / 32];
static bool vc_valid;

static FpEntry fp_cache[FP_CACHE];
static FpProg fp_scratch;
static u32 fp_words[FP_MAXI * 8];
static const FpEntry* fp_current;

// The fragment program of each TEV key (tev_key): the register words a TEV config is made from, less the values,
// then the words of the values in the program's code, if any (tev_key_code).
#define TEV_KEY_WORDS (54 + 21 + 38)
#define TEV_KEY_BITS 10
#define TEV_KEYS (1 << TEV_KEY_BITS)

typedef struct TevKeyEntry {
    bool used;
    u8 n, lin_n, lin_reads;
    u32 mask;
    // The terms of the rows of tev_lin, in lin_pool, and the TEV values they read.
    u16 lin_at;
    // The value rows in the code (build_tev): this entry only says so, the key with their words names the program.
    u16 code;
    u32 hash;
    const FpEntry* f;
    u32 key[TEV_KEY_WORDS];
} TevKeyEntry;

static TevKeyEntry tev_keys[TEV_KEYS];
// Each set of terms once: lin_sets says where it starts.
#define LIN_POOL 8192
#define LIN_SETS 1024
static TevTerm lin_pool[LIN_POOL];
static struct {
    u16 at, n;
} lin_sets[LIN_SETS];
static u32 lin_count, lin_used;
// Lab: materials as one texel times M plus P (tev_lin), and the fog factor on the RSX's fog interpolant: an instruction
// less, but no time measured (an instruction pairs with it either way), so it stays off.
volatile int ps3_opt_tevlin = 1, ps3_opt_fogc;
// Lab: indirect texturing and the two-compare alpha test made in the TEV program.
volatile int ps3_opt_ind = 1, ps3_opt_atest2 = 1;
volatile int ps3_opt_bakedmatch = 1; // 1: draws in the camera's space (particles) are matched too; 0: they move with the camera only
// The rows C_TEV to the end.
#define XF_TEV_ROWS (C_COUNT - C_TEV)
#define LIN_ROW (C_LIN - C_TEV)

static VpEntry vp_cache[VP_CACHE];
static VpProg vp_scratch;
static const VpEntry* vp_current;
static VpEntry copy_vp;
// The program starting at each slot. Programs are placed one after the other, so one never overlaps another.
static VpEntry* vp_slots[DEV_VP_SLOTS];
static u32 vp_slot_next;
// The XMB overlay; the presents after it ends still reload the programs, as its last flips may come late.
#define OVERLAY_TAIL 30
static volatile bool overlay_on;
static u32 overlay_presents;
static void (*screen_fn)(GxRsxScreen* out);

static VtxLayout layouts[LAYOUTS];
static int nlayouts, layout_next;
// Each layout's attributes for dev_attribs: format words, and offsets in the vertex.
static struct {
    u32 format[16], offset[16];
} layout_attribs[LAYOUTS];

static TexEntry tex_cache[TEX_CACHE];
// The cache entries by address: the first entry of each chain, -1 when none.
static s16 tex_bucket[TEX_BUCKETS];
// Per GX map: the registers of the last lookup and its entry, kept while no TLUT load or memory write comes.
static struct {
    u32 regs[5], tlut_loads;
    DevTexture d;
    TexEntry* e;
} tex_memo[8];
static u32 tlut_loads;
static u32* tex_temp;
static u32* tex_swz;
static u8 tmem_tlut[0x80000];
static u32 frame;

// ---- RSX profiler: a timestamp wherever the painter's stage (BP 0x7E, ps3/game_profile.cpp) changes. ----
extern volatile int ps3_opt_skylast;
volatile int ps3_opt_gpuprof = 0;
#define GP_STAGES 102 // 0..95 the painter's, 100 EFB to XFB, 101 present
#define GP_MARKS 60 // times GP_FRAMES: at most 240 slots
#define GP_FRAMES 4
static struct { u8 stage[GP_MARKS]; u32 n; } gp_marks[GP_FRAMES];
static u32 gp_frame, gp_stage = ~0u;
uint64_t ps3_stage_ns[GP_STAGES], ps3_stage_pixels[GP_STAGES];
u32 ps3_stage_frames;
// `opt gpudraws <stage>`: every draw setup of that stage timed on its own, listed every 120 frames.
volatile int ps3_opt_gpudraws = -1;
// There are marks for GP_DRAWS of them beside the stages': a window that moves on with every list.
#define GP_DRAWS 28
static u32 gp_draw_no, gp_draw_from, gp_draw_all;
static void fp_log(u32 at);
volatile int ps3_opt_fptest;
static struct { u16 instrs, tex; u32 blend, z, verts, no, mode, ras, count, atest, tev[6], vpn, chan, lightsoff; u16 tw[4], th[4]; } gp_draw[GP_FRAMES][GP_MARKS];
static void stage_to(u32 stage)
{
    u32 f = gp_frame % GP_FRAMES;

    if (!ps3_opt_gpuprof || stage == gp_stage || gp_marks[f].n >= GP_MARKS) {
        return;
    }
    if (gp_marks[f].n == 0) {
        dev_pixel_count_start();
    }
    gp_stage = stage;
    gp_marks[f].stage[gp_marks[f].n] = (u8) stage;
    dev_stamp(f * GP_MARKS + gp_marks[f].n++);
}
// The solid draws' triangles nearest first, by the culling SPU: the RSX skips the pixels they hide. 3: on and off every
// 16 frames (lab).
volatile int ps3_opt_trisort = 1;
static int tri_ab;
// Big cut-out draws (grass) in two passes, depth then colour (cutout_of). 3: on and off every 16 frames (lab).
volatile int ps3_opt_cutout = 0;
static u32 ps3_cutouts;
static void stage_flip(void)
{
    stage_to(98);
}
// lab: each picture that takes the RSX over 14 ms, stage by stage (us), the stages under 0.3 ms left out. The stamps of the
// in-between picture are 256 further (spu/twin.c). The flips' marks say nothing about a picture's end: with twin frames
// the RSX makes the first one before the own picture. The last stage's start (the copy for the screen) stands for it.
const char* ps3_stage_name(int id); // game_profile.cpp
u32 ps3_picture_count[3]; // pictures timed, over 14 ms, over 16.6 ms
volatile int ps3_opt_heavyus = 14000; // lab: pictures over this many us go to the log stage by stage
static void stage_both(u32 f)
{
    const u32 at = f * GP_MARKS;
    u32 from = 0, to = gp_marks[f].n, i, j, k;

    while (from < to && gp_marks[f].stage[from] >= 98 && gp_marks[f].stage[from] < 100) {
        from++;
    }
    for (i = from; i < to; i++) {
        if (gp_marks[f].stage[i] == 98) {
            to = i;
        }
    }
    if (from + 2 >= to) {
        return;
    }
    for (i = 0; i < 2; i++) {
        const u32 first = i == 0 ? at + 256 : at;
        const uint64_t t0 = dev_stamp_read(first + from), t1 = dev_stamp_read(first + to - 1);
        char line[700];
        int len;

        if (t1 < t0 || t1 - t0 > 100000000ull) {
            continue;
        }
        ps3_picture_count[0]++;
        ps3_picture_count[1] += t1 - t0 > 14000000ull;
        ps3_picture_count[2] += t1 - t0 > 16600000ull;
        if (t1 - t0 < (uint64_t) ps3_opt_heavyus * 1000ull) {
            continue;
        }
        len = snprintf(line, sizeof(line), "lab: heavy picture %u%s: %u us:", gp_frame, i == 0 ? " (twin)" : "", (u32) ((t1 - t0) / 1000));
        for (k = from; k + 1 < to && len < (int) sizeof(line) - 60; k++) {
            u32 us = 0;

            for (j = from; j < k && gp_marks[f].stage[j] != gp_marks[f].stage[k]; j++) {
            }
            if (j < k) {
                continue; // counted at its first mark
            }
            for (j = k; j + 1 < to; j++) {
                if (gp_marks[f].stage[j] == gp_marks[f].stage[k]) {
                    us += (u32) ((dev_stamp_read(first + j + 1) - dev_stamp_read(first + j)) / 1000);
                }
            }
            if (us >= 300) {
                len += snprintf(line + len, sizeof(line) - len, " %s %u;", ps3_stage_name((int) gp_marks[f].stage[k]), us);
            }
        }
        ps3_log("%s\n", line);
    }
}
// After a present: the oldest frame's stamps are in (the fences keep the RSX at most a frame behind).
static void stage_frame(void)
{
    u32 f, i;

    if (!ps3_opt_gpuprof) {
        gp_marks[0].n = gp_marks[1].n = gp_marks[2].n = gp_marks[3].n = 0;
        return;
    }
    stage_to(99);
    dev_before_flip = stage_flip;
    gp_draw_all = gp_draw_no;
    gp_draw_no = 0;
    f = ++gp_frame % GP_FRAMES;
    stage_both(f);
    {
        // lab: `opt trisort 3`: the ground's stage with the triangles sorted and not, in turn within one run.
        extern volatile int ps3_opt_trisort;
        static int leaves = -1, leaves_for;

        if (leaves_for != (ps3_opt_cutout > 2)) {
            leaves_for = ps3_opt_cutout > 2;
            leaves = -1;
        }
        static u32 ab_us[2], ab_n[2];
        // `opt cutout 3`: each picture against the one before it, by how long the grass takes without.
        static u8 ab_of[GP_FRAMES];
        static u32 pair_us[6][2], pair_n[6], pair_last[2];
        const bool ab = ps3_opt_trisort > 2 || ps3_opt_cutout > 2;

        if (ab && (gp_frame % 16 >= 8 || ps3_opt_cutout > 2)) {
            const int on = ps3_opt_cutout > 2 ? ab_of[f] : tri_ab;
            u32 us = 0;

            for (i = 0; i + 1 < gp_marks[f].n; i++) {
                if (gp_marks[f].stage[i] == leaves) {
                    uint64_t a = dev_stamp_read(f * GP_MARKS + i + 256), b = dev_stamp_read(f * GP_MARKS + i + 257);

                    if (b > a && b - a < 50000000ull) {
                        us += (u32) ((b - a) / 1000);
                    }
                }
            }
            ab_us[on] += us;
            ab_n[on]++;
            pair_last[on] = us;
            if (ps3_opt_cutout > 2 && on) {
                const u32 k = pair_last[0] / 1000 > 5 ? 5 : pair_last[0] / 1000;

                pair_us[k][0] += pair_last[0];
                pair_us[k][1] += us;
                pair_n[k]++;
            }
        }
        tri_ab = ps3_opt_cutout > 2 ? (int) (gp_frame & 1) : (int) (gp_frame / 16 & 1);
        ab_of[f] = (u8) tri_ab;
        if (ab && gp_frame % 256 == 0 && ab_n[0] && ab_n[1]) {
            ps3_log("lab: %s so far: %u us off, %u us on (%u and %u pictures); %u cut-outs\n", ps3_opt_cutout > 2 ? "grass" : "ground",
                    ab_us[0] / ab_n[0], ab_us[1] / ab_n[1], ab_n[0], ab_n[1], ps3_cutouts);
            for (i = 0; ps3_opt_cutout > 2 && i < 6; i++) {
                if (pair_n[i] != 0) {
                    ps3_log("lab: grass of %u ms: %u us off, %u us on, %u pairs\n", (u32) i, pair_us[i][0] / pair_n[i], pair_us[i][1] / pair_n[i], pair_n[i]);
                }
            }
        }
    }
    for (i = 0; i + 1 < gp_marks[f].n; i++) {
        uint64_t a = dev_stamp_read(f * GP_MARKS + i), b = dev_stamp_read(f * GP_MARKS + i + 1);

        if (gp_marks[f].stage[i] >= 128) {
            if (gp_frame % (ps3_opt_gpuprof > 1 ? 10 : 120) < 1 && b > a) {
                if (b - a > 20000) {
                    fp_log(gp_draw[f][i].verts);
                }
                ps3_log("gpudraw %u: %u us, program %u, %u instructions, blend %05x, z %02x, textures %x: %ux%u %ux%u %ux%u %ux%u mode %06x cull %u: %u K pixels, %u vertices, alpha test %06x\n",
                        gp_draw[f][i].no, (u32) ((b - a) / 1000), gp_draw[f][i].verts,
                        gp_draw[f][i].instrs, gp_draw[f][i].blend, gp_draw[f][i].z, gp_draw[f][i].tex, gp_draw[f][i].tw[0],
                        gp_draw[f][i].th[0], gp_draw[f][i].tw[1], gp_draw[f][i].th[1], gp_draw[f][i].tw[2], gp_draw[f][i].th[2],
                        gp_draw[f][i].tw[3], gp_draw[f][i].th[3], gp_draw[f][i].mode, gp_draw[f][i].ras,
                        (dev_stamp_pixels(f * GP_MARKS + i + 1)) / 1000, gp_draw[f][i].count, gp_draw[f][i].atest);
                ps3_log("gpudraw %u tev: c0 %06x a0 %06x c1 %06x a1 %06x gen %06x ksel0 %06x; vertex program %u instructions, "
                        "colour 0 control %08x, lights of colour 0 %02x, RGB black %02x\n", gp_draw[f][i].no, gp_draw[f][i].tev[0],
                        gp_draw[f][i].tev[1], gp_draw[f][i].tev[2], gp_draw[f][i].tev[3], gp_draw[f][i].tev[4], gp_draw[f][i].tev[5],
                        gp_draw[f][i].vpn, gp_draw[f][i].chan, gp_draw[f][i].lightsoff & 0xFF, gp_draw[f][i].lightsoff >> 8);
            }
        } else if (b > a && b - a < 200000000ull && gp_marks[f].stage[i] < GP_STAGES) {
            ps3_stage_ns[gp_marks[f].stage[i]] += b - a;
            ps3_stage_pixels[gp_marks[f].stage[i]] += dev_stamp_pixels(f * GP_MARKS + i + 1) - dev_stamp_pixels(f * GP_MARKS + i);
        }
    }
    if (gp_frame % (ps3_opt_gpuprof > 1 ? 10 : 120) < 1) {
        gp_draw_from = gp_draw_from + GP_DRAWS < gp_draw_all ? gp_draw_from + GP_DRAWS : 0;
    }
    ps3_stage_frames += gp_marks[f].n != 0;
    gp_marks[f].n = 0;
    gp_stage = ~0u;
}
u32 ps3_phase_count[5];
// Draw-dones (two a frame) used to wait until the RSX was idle, so the CPU and the RSX took turns. Now the RSX may
// run FENCE_LAG draw-dones behind: what was used in a "frame" after done_frame may still be read by it.
// 0: the old full wait (debug menu / lab A/B).
// Twin frames: the RSX is given two pictures at once and stays busy only when it may run four behind (two frames).
#define FENCE_LAG 2
#define FENCE_LAG_TWIN 4
volatile int ps3_opt_pipeline = 1;
static u32 frame_fence[FENCE_LAG_TWIN + 1];
static u32 done_frame;
static inline bool rsx_may_use(u32 used_in) { return (s32) (used_in - done_frame) > 0; }
// The RSX is idle: nothing before the current frame count is in use.
static void rsx_idle(void)
{
    dev_finish();
    done_frame = frame - 1;
}

static Xfb xfbs[XFBS];
static int xfb_next;

// Consecutive GX draws with no register write between them and the same VAT: one indexed RSX draw. The vertices
// and then the indices go into one ring reservation; the indices wait in batch_idx.
#define BATCH_INDICES 0x8000
#define BATCH_VERTICES 0xFFFF

static struct {
    bool open;
    u32 family; // DEV_PRIM_TRIANGLES, DEV_PRIM_LINES or DEV_PRIM_POINTS
    u32 writes;
    int vat;
    const VtxLayout* l;
    u8* base;
    u32 io, avail, verts, nidx;
    const FpEntry* cut; // the first pass's program, if it goes in two (cutout_of)
    bool cut_alpha;
} batch;
static u16 batch_idx[BATCH_INDICES];

// What the last draw derived from the registers, valid while the GpState generations it read stay.
static struct {
    bool layout_ok, tev_ok, vp_ok, state_ok, tex_ok, consts_ok;
    u32 layout_cp;
    int layout_vat;
    VtxLayout* layout;
    u32 tev_gen, tev_tco;
    // With indirect texturing the program holds the texture sizes (TevConfig.tex_size): their registers.
    bool tev_ind;
    u32 tev_sizes[8];
    const FpEntry* f;
    float tev[XF_TEV_ROWS][4];
    u32 tev_mask;
    // The rows of tev_lin: their terms, and the registers they were made from.
    u16 lin_at;
    u8 lin_n, lin_reads;
    bool lin_ok;
    u32 lin_raw[8][2];
    // The register words the TEV value rows were converted from (tev_values): K0-K3, PREV and REG0-REG2, fog.
    u32 tev_raw[8][2], fog_raw[5];
    u16 tev_raw_ok;
    // The fog factor from the vertex program (fog_line): the registers its row was made from, and the row.
    u32 fog_bp, fog_xf, fog_src[9];
    bool fog_ok, fog_linear;
    float fog_row[4];
    u32 vp_xf;
    u16 vp_attrs;
    u32 vp_tev;
    bool vp_pos3, vp_nospec, vp_olddepth, vp_lit;
    u32 vp_black;
    VpEntry* v;
    // The RSX raster state as apply_state left it, its result, and the register words it read (state_same).
    u32 state_bp, state_xf;
    bool state_pass, state_olddepth;
    u32 state_src[17];
    // The textures as bind_textures left them: the units the program samples and their register words.
    u32 tex_bp, tex_stamp, tex_tluts, tex_ab, tex_used;
    u32 tex_regs[8][5];
} memo;

// The A/B bits for one draw setup, read once, so the memos and the work they guard see the same modes.
static unsigned draw_ab;

static void unsupported(u32 bit, const char* what)
{
    if (!(stats.unsupported & bit)) {
        stats.unsupported |= bit;
        OSReport("GX RSX: %s is not drawn as on the GameCube\n", what);
    }
}

static u32 hash_bytes(const void* data, u32 size, u32 h)
{
    const u8* p = data;

    while (size-- != 0) {
        h = (h ^ *p++) * 16777619u;
    }
    return h;
}

// As hash_bytes a word at a time, a quarter of the multiplies: data 4-byte aligned, size a multiple of 4.
static u32 hash_words(const void* data, u32 size, u32 h)
{
    const u32* p = data;

    for (size /= 4; size != 0; size--) {
        h = (h ^ *p++) * 16777619u;
    }
    return h;
}

static float u2f(u32 v)
{
    float f;

    memcpy(&f, &v, 4);
    return f;
}

// Programs

static void* local_copy(const void* src, u32 bytes, u32* offset)
{
    void* mem = dev_local_alloc(64, bytes, offset);

    if (mem != NULL) {
        dev_write_local(mem, src, bytes);
    }
    return mem;
}

static void clear_fp_cache(void)
{
    int i;

    dev_finish();
    for (i = 0; i < FP_CACHE; i++) {
        if (fp_cache[i].used) {
            dev_local_free(fp_cache[i].mem);
            fp_cache[i].used = false;
        }
    }
    memset(tev_keys, 0, sizeof(tev_keys));
    fp_current = NULL;
    memo.tev_ok = false;
    memo.f = NULL;
}

static FpEntry* fp_build(FpEntry* e, int slots)
{
    int words = slots < 0 ? -1 : fp_ucode(&fp_scratch, fp_words, sizeof(fp_words) / 4);

    if (words <= 0) {
        OSReport("GX RSX: fragment program generation failed (error %d)\n", fp_scratch.err);
        return NULL;
    }
    e->mem = local_copy(fp_words, (u32) words * 4, &e->offset);
    if (e->mem == NULL) {
        return NULL;
    }
    e->regs = (u16) fp_num_regs(&fp_scratch);
    e->words = (u16) words;
    e->texcoords = fp_scratch.texcoords;
    e->texcoords4 = fp_scratch.texcoords4;
    e->depth = fp_scratch.depth;
    e->half = fp_scratch.half_out;
    e->used = true;
    stats.fragment_programs++;
    return e;
}

// The program's settings, once each, for a listing on the PC (lab: gpudraws).
static void fp_log(u32 at)
{
    static u8 told[FP_CACHE / 8];
    static char hex[2 * sizeof(TevConfig) + 1];
    const TevConfig* cfg = &fp_cache[at].cfg;
    u32 k, size = (u32) offsetof(TevConfig, st) + cfg->nstages * sizeof(TevStage);

    if (at >= FP_CACHE || !fp_cache[at].used || (told[at / 8] >> (at % 8) & 1)) {
        return;
    }
    told[at / 8] |= 1 << (at % 8);
    for (k = 0; k < size; k++) {
        snprintf(hex + 2 * k, 3, "%02x", ((const u8*) cfg)[k]);
    }
    ps3_log("fpcfg %u %s\n", at, hex);
    if (cfg->nind > 0) {
        // The indirect part (after the stages), on its own line: log lines end at 1350 characters.
        const u8* b = (const u8*) cfg + offsetof(TevConfig, atest);

        size = (u32) (sizeof(TevConfig) - offsetof(TevConfig, atest));
        for (k = 0; k < size && k < 400; k++) {
            snprintf(hex + 2 * k, 3, "%02x", b[k]);
        }
        ps3_log("fpind %u %s\n", at, hex);
    }
}

static const FpEntry* fp_get(const TevConfig* cfg)
{
    u32 h = hash_bytes(cfg, sizeof(*cfg), 2166136261u), i;

    for (i = 0; i < FP_CACHE; i++) {
        FpEntry* e = &fp_cache[(h + i) % FP_CACHE];

        if (!e->used) {
            if (i > FP_CACHE / 2) {
                break;
            }
            e->hash = h;
            e->cfg = *cfg;
            return fp_build(e, tev_gen(cfg, &fp_scratch));
        }
        if (e->hash == h && memcmp(&e->cfg, cfg, sizeof(*cfg)) == 0) {
            return e;
        }
    }
    clear_fp_cache();
    return fp_get(cfg);
}

static void vp_recent_add(VpEntry* recent[4], VpEntry* e)
{
    recent[3] = recent[2];
    recent[2] = recent[1];
    recent[1] = recent[0];
    recent[0] = e;
}

// xf_make_key clears the whole key, padding too, so keys compare and hash as words.
_Static_assert(sizeof(XfKey) % 4 == 0 && _Alignof(XfKey) >= 4, "XfKey compares as words");

static bool xf_key_equal(const XfKey* a, const XfKey* b)
{
    const u32* p = (const u32*) a;
    const u32* q = (const u32*) b;
    u32 i;

    for (i = 0; i < sizeof(XfKey) / 4; i++) {
        if (p[i] != q[i]) {
            return false;
        }
    }
    return true;
}

static VpEntry* vp_get(const XfKey* key)
{
    // The last programs found, newest first: entries are never freed.
    static VpEntry* recent[4];
    u32 h, i;

    for (i = 0; i < 4 && recent[i] != NULL; i++) {
        if (xf_key_equal(&recent[i]->key, key)) {
            VpEntry* e = recent[i];

            for (; i > 0; i--) {
                recent[i] = recent[i - 1];
            }
            recent[0] = e;
            return e;
        }
    }
    h = hash_words(key, sizeof(*key), 2166136261u);
    for (i = 0; i < VP_CACHE; i++) {
        VpEntry* e = &vp_cache[(h + i) % VP_CACHE];

        if (!e->used) {
            if (xf_gen(key, &vp_scratch) < 0) {
                OSReport("GX RSX: vertex program generation failed (error %d)\n", vp_scratch.err);
                return NULL;
            }
            e->ucode = malloc(16u * vp_scratch.n);
            if (e->ucode == NULL) {
                return NULL;
            }
            memcpy(e->ucode, vp_scratch.w, 16u * vp_scratch.n);
            e->n = (u16) vp_scratch.n;
            e->slot = -1;
            e->regs = (u16) (vp_scratch.max_temp + 1);
            e->inputs = vp_scratch.input_mask;
            e->outputs = vp_scratch.output_mask;
            e->hash = h;
            e->key = *key;
            e->used = true;
            stats.vertex_programs++;
            vp_recent_add(recent, e);
            return e;
        }
        if (e->hash == h && xf_key_equal(&e->key, key)) {
            vp_recent_add(recent, e);
            return e;
        }
    }
    OSReport("GX RSX: vertex program cache full\n");
    return NULL;
}

static void use_vp(VpEntry* v)
{
    u32 at = vp_slot_next, i;

    if (v == vp_current) {
        return;
    }
    vp_current = v;
    if (v->slot >= 0 && !(ps3_diag.gx_ab & 2)) {
        dev_vertex_program(NULL, v->n, (u32) v->slot, v->inputs, v->outputs, v->regs);
        return;
    }
    if (at + v->n > DEV_VP_SLOTS) {
        at = 0;
    }
    for (i = at; i < at + v->n && i < DEV_VP_SLOTS; i++) {
        if (vp_slots[i] != NULL) {
            vp_slots[i]->slot = -1;
            vp_slots[i] = NULL;
        }
    }
    // A longer program runs over the present pass's slots, which loads its own each time: it stays unloaded.
    if (v->n <= DEV_VP_SLOTS) {
        v->slot = (s16) at;
        vp_slots[at] = v;
    }
    vp_slot_next = at + v->n;
    if (ps3_diag.gx_ab & 128) {
        dev_barrier();
    }
    dev_vertex_program((const u32(*)[4]) v->ucode, v->n, at, v->inputs, v->outputs, v->regs);
    stats.vp_loads++;
}

// No program stays loaded: each one goes up again at its next use.
static void vp_forget(void)
{
    u32 i;

    for (i = 0; i < DEV_VP_SLOTS; i++) {
        if (vp_slots[i] != NULL) {
            vp_slots[i]->slot = -1;
            vp_slots[i] = NULL;
        }
    }
    vp_slot_next = 0;
}

volatile int ps3_opt_fplog; // lab: logs each program's settings at its first use (fpcfg lines)
volatile int ps3_opt_texdump; // lab: logs square textures of this size at upload (TEXDUMP lines)
static void use_fp(const FpEntry* f)
{
    if (f != fp_current) {
        if (ps3_opt_fplog) {
            fp_log((u32) (f - fp_cache));
        }
        // A/B: the RSX finishes its draws before a fragment program change.
        if (ps3_diag.gx_ab & 16384) {
            dev_barrier();
        }
        // (lab: another program on the long ones, wrong pictures, to see whether their length is what costs)
        const FpEntry* const run = ps3_opt_fptest > 0 && ps3_opt_fptest < FP_CACHE && fp_cache[ps3_opt_fptest].used &&
                                           f->words >= 8 * 4 ? &fp_cache[ps3_opt_fptest] : f;

        dev_fragment_program(run->offset, run->regs, run->texcoords, run->texcoords4, run->depth, run->half);
        fp_current = f;
    }
}

// The depth-only pass's program: one constant. With the material's own the RSX shaded every pixel for nothing.
static const FpEntry* depth_program(void)
{
    static FpEntry e;
    static int made; // 1 yes, -1 failed

    if (made == 0) {
        FpSrc z = fp_t(0, NULL);

        fp_init(&fp_scratch);
        fp_op(&fp_scratch, FOP_MOV, FP_OUT, 0xF, false, fp_c(fp_const(&fp_scratch, 0.0f, 0.0f, 0.0f, 1.0f), NULL), z, z);
        made = fp_build(&e, fp_end(&fp_scratch)) != NULL ? 1 : -1;
    }
    return made > 0 ? &e : NULL;
}

// The first pass of a cut-out draw (cutout_of): its texture and nothing else, for the alpha test. NULL when the alpha
// the draw is tested by is not just a texture's.
static const FpEntry* cutout_program(const FpEntry* f)
{
    static FpEntry e[8][8];
    static s8 made[8][8]; // 1 yes, -1 failed
    const TevStage* st = &f->cfg.st[f->cfg.nstages - 1];
    const int u = st->tex, c = st->texcoord;

    if (u < 0 || u > 7 || c > 7 || st->proj || st->tex_swap[3] != 3 || st->alp.a != 7 || st->alp.b != 7 || st->alp.c != 7 ||
        st->alp.d != 4 || st->alp.bias != 0 || st->alp.scale != 0) {
        return NULL;
    }
    if (made[u][c] == 0) {
        FpSrc z = fp_t(0, NULL);

        fp_init(&fp_scratch);
        fp_tex(&fp_scratch, 1, c, u);
        fp_op(&fp_scratch, FOP_MOV, FP_OUT, 0xF, false, fp_t(1, NULL), z, z);
        made[u][c] = fp_build(&e[u][c], fp_end(&fp_scratch)) != NULL ? 1 : -1;
    }
    return made[u][c] > 0 ? &e[u][c] : NULL;
}

// TEV

// KSEL swap table n as (r, g, b, a) sources.
static void swap_table(const GpState* s, int n, u8 out[4])
{
    u32 a = s->bp[0xF6 + 2 * n], b = s->bp[0xF7 + 2 * n];

    out[0] = (u8) (a & 3);
    out[1] = (u8) ((a >> 2) & 3);
    out[2] = (u8) (b & 3);
    out[3] = (u8) ((b >> 2) & 3);
}

static float s11(u32 v)
{
    s32 x = (s32) (v << 21) >> 21;
    return (float) x / 255.0f;
}

// Which of PREV and REG0-2 hold a colour within 0..1 (bit r) and an alpha within 0..1 (bit 4 + r): most do, and need no
// clamp in the program. The registers are s10: bits 8 to 10 are the sign and what is above 255.
static u32 regs_unit(const GpState* s)
{
    u32 r, bits = 0;

    for (r = 0; r < 4; r++) {
        const u32* half = s->tev_color[r];

        bits |= (u32) (((half[0] | half[1] | half[1] >> 12) & 0x700) == 0) << r | (u32) ((half[0] & 0x700000) == 0) << (4 + r);
    }
    return bits;
}

// A TEV colour or konst register as (r, g, b, a).
static void tev_reg(const u32 half[2], bool konst, float out[4])
{
    if (konst) {
        out[0] = (float) (half[0] & 0xFF) / 255.0f;
        out[3] = (float) ((half[0] >> 12) & 0xFF) / 255.0f;
        out[2] = (float) (half[1] & 0xFF) / 255.0f;
        out[1] = (float) ((half[1] >> 12) & 0xFF) / 255.0f;
    } else {
        out[0] = s11(half[0]);
        out[3] = s11(half[0] >> 12);
        out[2] = s11(half[1]);
        out[1] = s11(half[1] >> 12);
    }
}

static void fog_values(const GpState* s, float param[4], float color[4], bool* ortho)
{
    u32 f0 = s->bp[0xEE], f3 = s->bp[0xF1], fc = s->bp[0xF2];
    float a = u2f((f0 >> 19 & 1) << 31 | ((f0 >> 11) & 0xFF) << 23 | (f0 & 0x7FF) << 12);
    float c = u2f((f3 >> 19 & 1) << 31 | ((f3 >> 11) & 0xFF) << 23 | (f3 & 0x7FF) << 12);

    *ortho = (f3 >> 20) & 1;
    if (*ortho) {
        param[0] = a / 16777216.0f;
        param[1] = 0.0f;
        param[2] = 0.0f;
    } else {
        param[0] = a * 16777216.0f;
        param[1] = (float) (s->bp[0xEF] & 0xFFFFFF);
        param[2] = 1.0f / (float) (1u << (s->bp[0xF0] & 0x1F));
    }
    param[3] = c;
    color[0] = (float) ((fc >> 16) & 0xFF) / 255.0f;
    color[1] = (float) ((fc >> 8) & 0xFF) / 255.0f;
    color[2] = (float) (fc & 0xFF) / 255.0f;
    color[3] = 0.0f;
}

static int fog_vertex = 1;
static u32 fog_lines, fog_curves; // setups with a fog that is a line, and that is not

// The GameCube's fog factor is made per pixel: A / (B - depth) - C. The depth is itself far + range * z / w, so over
// the eye's z the quotient is a line, but for a bend of some percent that the SDK's rounding of B gives it. The vertex
// program makes the factor (x * z / (z * zz + 1) + y, the row being (x, y, zz, 0)) and the RSX interpolates it, instead
// of three instructions and a full register in every pixel. At the vertices it is the original's; between them it is
// off by a small part of the bend. False when the bend is larger than that allows.
static bool fog_line(const GpState* s, float row[4])
{
    const double full = 16777216.0 / 16777215.0;
    const u32* x = s->xf_regs;
    float param[4], color[4];
    double a, b, c, m, k1, k2, p4 = u2f(x[0x24]), p5 = u2f(x[0x25]);
    double range = full * u2f(x[0x1C]), top = full * u2f(x[0x1F]), e0, e1, em, v;
    bool ortho;

    fog_values(s, param, color, &ortho);
    a = param[0];
    b = param[1];
    m = param[2];
    c = param[3];
    row[2] = row[3] = 0.0f;
    if (x[0x26] & 1) {
        // w is 1: the depth is a line over z, and so is the factor of the orthographic fog.
        if (!ortho) {
            return false;
        }
        row[0] = (float) (a * range * p4);
        row[1] = (float) (a * (top + range * p5) - c);
        return true;
    }
    if (ortho) {
        return false;
    }
    if (a == 0.0) {
        row[0] = 0.0f;
        row[1] = (float) -c;
        return true;
    }
    // w = -z: B - m * (top + range * (p4 * z + p5) / -z) = k1 + k2 / z
    k1 = b - m * top + m * range * p4;
    k2 = m * range * p5;
    // Where the factor is 0 and 1, and its value halfway.
    e0 = c * k2 / (a - c * k1);
    e1 = (1.0 + c) * k2 / (a - (1.0 + c) * k1);
    if (!(e0 != e1) || !(e1 < 0.0) || !(e0 - e1 < 1e9 && e0 - e1 > -1e9)) {
        return false;
    }
    em = 0.5 * (e0 + e1);
    v = a * em / (k1 * em + k2) - c;
    if (!(v > 0.45 && v < 0.55)) {
        return false;
    }
    row[0] = (float) (a / k2);
    row[1] = (float) -c;
    row[2] = (float) (k1 / k2);
    return true;
}

// Brings memo.fog_linear and memo.fog_row up to date. True when the kind of fog program changed.
static bool fog_current(const GpState* s)
{
    u32 src[9], type = (s->bp[0xF1] >> 21) & 7;
    const u32* x = s->xf_regs;
    float row[4] = { 0, 0, 0, 0 };
    bool line = false, change;

    // The projection's registers do not count in xf_gen: their dirty bits stay until the constants go up.
    if (memo.fog_ok && memo.fog_bp == s->tev_gen && memo.fog_xf == s->xf_gen && !(s->xf_reg_dirty[1] & 0x7F)) {
        return false;
    }
    memo.fog_bp = s->tev_gen;
    memo.fog_xf = s->xf_gen;
    if (type == 0) {
        memo.fog_ok = true;
        return false;
    }
    src[0] = s->bp[0xEE];
    src[1] = s->bp[0xEF];
    src[2] = s->bp[0xF0];
    src[3] = s->bp[0xF1];
    src[4] = x[0x1C];
    src[5] = x[0x1F];
    src[6] = x[0x24];
    src[7] = x[0x25];
    src[8] = x[0x26];
    if (memo.fog_ok && memcmp(src, memo.fog_src, sizeof(src)) == 0) {
        return false;
    }
    memcpy(memo.fog_src, src, sizeof(src));
    if (fog_vertex != 0) {
        line = fog_line(s, row);
        fog_lines += line;
        fog_curves += !line;
        if (!line && (fog_curves & (fog_curves - 1)) == 0) {
            OSReport("backend: fog %u is not a line: %08x %08x %08x %08x, depth %08x %08x, projection %08x %08x %u (%u are)\n",
                     fog_curves, src[0], src[1], src[2], src[3], src[4], src[5], src[6], src[7], src[8], fog_lines);
        }
    }
    if (memcmp(memo.fog_row, row, sizeof(row)) != 0) {
        memcpy(memo.fog_row, row, sizeof(row));
        memo.consts_ok = false;
    }
    change = !memo.fog_ok || memo.fog_linear != line;
    memo.fog_ok = true;
    memo.fog_linear = line;
    return change;
}

// The TEV config for the current BP registers, with the per-draw values on free texcoord interpolants. Returns the
// value rows with no free interpolant, which went into the config (the rows of mask).
static u32 tex_reg(const GpState* s, int unit, int k);
static bool alpha_two(const GpState* s);

// Bit n: texcoord n comes from a 3x4 (projecting) texgen.
static u32 tc_proj_bits(const GpState* s, u32 numtexgens)
{
    u32 bits = 0, i;

    for (i = 0; i < numtexgens && i < 8; i++) {
        bits |= ((s->xf_regs[0x40 + i] >> 1) & 1) << i;
    }
    return bits;
}

static u16 build_tev(const GpState* s, int numtexgens, u32 tco, TevConfig* cfg, float vals[XF_TEV_CONSTS][4],
                     u32* mask, TevLin* lin)
{
    static TevConfig plain;
    u8 tables[4][4];
    float kval[4][4], reg[4][4], fog_param[4], fog_color[4];
    u32 regs_read, konst_read;
    int i, slot = numtexgens;
    bool ortho;
    u16 code = 0;

    memset(cfg, 0, sizeof(*cfg));
    *mask = 0;
    cfg->nstages = (u8) (((s->bp[0x00] >> 10) & 0xF) + 1);
    for (i = 0; i < 4; i++) {
        swap_table(s, i, tables[i]);
    }
    cfg->atest = alpha_two(s) ? (s->bp[0xF3] & 0xFFFFFF) | 1u << 24 : 0;
    cfg->nind = ps3_opt_ind ? (u8) ((s->bp[0x00] >> 16) & 7) : 0;
    cfg->tc_proj = (u8) tc_proj_bits(s, (u32) numtexgens);
    if (cfg->nind > 4) {
        unsupported(U_INDIRECT, "more than four indirect stages");
        cfg->nind = 4;
    }
    for (i = 0; i < cfg->nind; i++) {
        const u32 ref = s->bp[0x27] >> (6 * i), ss = s->bp[0x25 + i / 2] >> (8 * (i & 1));

        cfg->ind_tex[i] = (u8) (ref & 7);
        cfg->ind_tc[i] = (u8) ((ref >> 3) & 7);
        cfg->ind_scale[i][0] = 1.0f / (float) (1u << (ss & 0xF));
        cfg->ind_scale[i][1] = 1.0f / (float) (1u << ((ss >> 4) & 0xF));
    }
    for (i = 0; i < 3; i++) {
        // Three columns, each with row 0 and row 1 of the matrix and two bits of its scale (one in the third).
        const u32 c0 = s->bp[0x06 + 3 * i], c1 = s->bp[0x07 + 3 * i], c2 = s->bp[0x08 + 3 * i];
        const int adj = (int) (((c0 >> 22) & 3) | ((c1 >> 22) & 3) << 2 | ((c2 >> 22) & 1) << 4);
        const float sc = ldexpf(1.0f, adj - 17);
        const u32 col[3] = { c0, c1, c2 };
        int c;

        for (c = 0; c < 3; c++) {
            const s32 x = (s32) (col[c] << 21) >> 21, y = (s32) ((col[c] >> 11) << 21) >> 21;

            cfg->ind_mtx[i][0][c] = (float) x / 1024.0f * sc;
            cfg->ind_mtx[i][1][c] = (float) y / 1024.0f * sc;
        }
        cfg->ind_mtx[i][0][3] = sc / 256.0f;
    }
    for (i = 0; i < 8; i++) {
        const u32 img = tex_reg(s, i, 2);

        cfg->tex_size[i][0] = (float) ((img & 0x3FF) + 1);
        cfg->tex_size[i][1] = (float) (((img >> 10) & 0x3FF) + 1);
    }
    for (i = 0; i < cfg->nstages; i++) {
        TevStage* st = &cfg->st[i];
        u32 cc = s->bp[0xC0 + 2 * i], ac = s->bp[0xC1 + 2 * i];
        u32 tref = s->bp[0x28 + i / 2] >> ((i & 1) ? 12 : 0);
        u32 ksel = s->bp[0xF6 + i / 2], chan;

        st->col.d = cc & 0xF;
        st->col.c = (cc >> 4) & 0xF;
        st->col.b = (cc >> 8) & 0xF;
        st->col.a = (cc >> 12) & 0xF;
        st->col.bias = (cc >> 16) & 3;
        st->col.op = (cc >> 18) & 1;
        st->col.clamp = (cc >> 19) & 1;
        st->col.scale = (cc >> 20) & 3;
        st->col.dest = (cc >> 22) & 3;
        st->alp.d = (ac >> 4) & 7;
        st->alp.c = (ac >> 7) & 7;
        st->alp.b = (ac >> 10) & 7;
        st->alp.a = (ac >> 13) & 7;
        st->alp.bias = (ac >> 16) & 3;
        st->alp.op = (ac >> 18) & 1;
        st->alp.clamp = (ac >> 19) & 1;
        st->alp.scale = (ac >> 20) & 3;
        st->alp.dest = (ac >> 22) & 3;
        if (st->col.bias == 3 || st->alp.bias == 3) {
            unsupported(U_TEV_COMPARE, "a TEV compare stage");
            if (st->col.bias == 3) {
                st->col.bias = 0;
            }
            if (st->alp.bias == 3) {
                st->alp.bias = 0;
            }
        }
        st->tex = (tref >> 6) & 1 ? (s8) (tref & 7) : -1;
        if (ps3_opt_ind && (s->bp[0x10 + i] & 0x1FFFFF)) {
            const u32 ic = s->bp[0x10 + i];

            st->ind_on = 1;
            st->ind_stage = (u8) (ic & 3);
            st->ind_fmt = (u8) ((ic >> 2) & 3);
            st->ind_bias = (u8) ((ic >> 4) & 7);
            st->ind_mtx = (u8) ((ic >> 9) & 0xF);
            st->ind_wrap_s = (u8) ((ic >> 13) & 7);
            st->ind_wrap_t = (u8) ((ic >> 16) & 7);
            st->ind_add_prev = (u8) ((ic >> 20) & 1);
            if (st->ind_mtx == 4 || st->ind_mtx == 8 || st->ind_mtx > 11 || st->ind_wrap_s == 7 || st->ind_wrap_t == 7) {
                unsupported(U_INDIRECT, "an indirect matrix or wrap the RSX does not do");
            }
        }
        st->texcoord = (u8) ((tref >> 3) & 7);
        st->proj = st->tex >= 0 && ((s->xf_regs[0x40 + st->texcoord] >> 1) & 1);
        chan = (tref >> 7) & 7;
        st->ras = chan == 0 ? RAS_COL0 : chan == 1 ? RAS_COL1 : RAS_ZERO;
        if (chan == 5 || chan == 6) {
            unsupported(U_BUMP_RAS, "the bump alpha colour channel");
        }
        memcpy(st->ras_swap, tables[ac & 3], 4);
        memcpy(st->tex_swap, tables[(ac >> 2) & 3], 4);
        st->kcsel = (u8) ((ksel >> ((i & 1) ? 14 : 4)) & 0x1F);
        st->kasel = (u8) ((ksel >> ((i & 1) ? 19 : 9)) & 0x1F);
    }
    // The picture gets what the last stage makes, whatever register it names (the grass names REG2 for its alpha), and
    // nothing reads that register after it.
    cfg->st[cfg->nstages - 1].col.dest = 0;
    cfg->st[cfg->nstages - 1].alp.dest = 0;
    for (i = 0; i < 4; i++) {
        tev_reg(s->tev_konst[i], true, kval[i]);
        tev_reg(s->tev_color[i], false, reg[i]);
        cfg->kin[i] = -1;
        cfg->rin[i] = -1;
    }
    cfg->fog_pin = -1;
    cfg->fog_cin = -1;
    regs_read = tev_regs_read(cfg);
    konst_read = tev_konst_read(cfg);
    cfg->rin_unit = (u8) (regs_unit(s) & (regs_read | regs_read << 4));
    cfg->fog = (u8) ((s->bp[0xF1] >> 21) & 7);
    if (cfg->fog == 1 || cfg->fog == 3) {
        cfg->fog = FOG_NONE;
    }
    lin->out = 0;
    if (ps3_opt_tevlin && tco == 0 && ((s->bp[0xF5] >> 2) & 3) != ZT_ADD && ((s->bp[0xF5] >> 2) & 3) != ZT_REPLACE) {
        plain = *cfg;
        if (tev_lin(cfg, lin)) {
            int need = (cfg->lin_m >= 0) + (cfg->lin_p >= 0) + (cfg->lin_post >= 0) +
                       (cfg->fog == FOG_NONE ? 0 : memo.fog_linear ? 1 : 2), was, now;
            TevConfig t = *cfg;

            // Shorter? Both with all their values on interpolants.
            t.lin_m = t.lin_m >= 0 ? 4 : -1;
            t.lin_p = t.lin_p >= 0 ? 5 : -1;
            t.lin_post = t.lin_post >= 0 ? 6 : -1;
            t.fog = FOG_NONE;
            now = tev_gen(&t, &fp_scratch) < 0 ? FP_MAXI : fp_scratch.n;
            t = plain;
            for (i = 0; i < 4; i++) {
                t.kin[i] = (s8) (4 + i);
                t.rin[i] = (s8) (8 + i);
            }
            t.fog = FOG_NONE;
            was = tev_gen(&t, &fp_scratch) < 0 ? FP_MAXI : fp_scratch.n;
            if (slot + need > 8 || now >= was) {
                *cfg = plain;
                lin->out = 0;
            }
        } else {
            lin->out = 0;
        }
    }
    if (lin->out != 0) {
        *mask |= lin->out;
        if (cfg->lin_m >= 0) {
            cfg->lin_m = (s8) (FIN_TC0 + slot++);
        }
        if (cfg->lin_p >= 0) {
            cfg->lin_p = (s8) (FIN_TC0 + slot++);
        }
        if (cfg->lin_post >= 0) {
            cfg->lin_post = (s8) (FIN_TC0 + slot++);
            memcpy(vals[lin->post], lin->post < 4 ? kval[lin->post] : reg[lin->post - 4], 16);
            *mask |= 1u << lin->post;
        }
        konst_read = regs_read = 0;
    }
    for (i = 0; i < 4; i++) {
        if (!((konst_read >> i) & 1)) {
            continue;
        }
        if (slot < 8) {
            cfg->kin[i] = (s8) (FIN_TC0 + slot++);
            memcpy(vals[i], kval[i], 16);
            *mask |= 1u << i;
        } else {
            memcpy(cfg->kval[i], kval[i], 16);
            code |= (u16) (1u << i);
        }
    }
    for (i = 0; i < 4; i++) {
        if (!((regs_read >> i) & 1)) {
            continue;
        }
        if (slot < 8) {
            cfg->rin[i] = (s8) (FIN_TC0 + slot++);
            memcpy(vals[4 + i], reg[i], 16);
            *mask |= 1u << (4 + i);
        } else {
            memcpy(cfg->reg[i], reg[i], 16);
            code |= (u16) (1u << (4 + i));
        }
    }
    if (cfg->fog != FOG_NONE) {
        fog_values(s, fog_param, fog_color, &ortho);
        cfg->fog_ortho = ortho;
        if (memo.fog_linear && slot < 8) {
            // One kind of program for both projections.
            cfg->fog_ortho = 0;
            cfg->fog_vtx = ps3_opt_fogc ? 2 : 1;
            *mask |= XF_FOG_VTX | (ps3_opt_fogc ? XF_FOG_OUT : 0);
        } else if (slot < 8) {
            cfg->fog_pin = (s8) (FIN_TC0 + slot++);
            memcpy(vals[8], fog_param, 16);
            *mask |= 1u << 8;
        } else {
            memcpy(cfg->fog_param, fog_param, 16);
            code |= 1u << 8;
        }
        if (slot < 8) {
            cfg->fog_cin = (s8) (FIN_TC0 + slot++);
            memcpy(vals[9], fog_color, 16);
            *mask |= 1u << 9;
        } else {
            memcpy(cfg->fog_color, fog_color, 16);
            code |= 1u << 9;
        }
    }
    if (((s->bp[0xF5] >> 2) & 3) == ZT_ADD || ((s->bp[0xF5] >> 2) & 3) == ZT_REPLACE) {
        cfg->ztex_op = (u8) ((s->bp[0xF5] >> 2) & 3);
        cfg->ztex_type = (u8) (s->bp[0xF5] & 3);
        cfg->ztex_bias = (float) (s->bp[0xF4] & 0xFFFFFF);
        cfg->early_depth = (u8) ((s->bp[0x43] >> 6) & 1);
    }
    if (tco != 0) {
        cfg->tco_kind = (u8) (tco >> 16);
        cfg->tco_mask = (u8) tco;
        cfg->tco = 1.0f / (float) ((tco >> 8) & 0xFF);
    }
    return code;
}

// The words of the registers build_tev makes a config from, less the TEV values: n words into key, returned. Equal
// keys give equal configs while the values are on interpolants (tev_key_code otherwise).
static u32 tev_key(const GpState* s, u32 numtexgens, u32 tco, u32 key[TEV_KEY_WORDS])
{
    u32 gen = s->bp[0x00], nstages = ((gen >> 10) & 0xF) + 1, n = 6, swaps = 0, proj = 0, ind = 0, i;
    u32 zop = (s->bp[0xF5] >> 2) & 3;

    for (i = 0; i < 8; i++) {
        swaps |= (s->bp[0xF6 + i] & 0xF) << (4 * i);
    }
    for (i = 0; i < nstages; i++) {
        u32 tref = s->bp[0x28 + i / 2] >> ((i & 1) ? 12 : 0);

        key[n++] = s->bp[0xC0 + 2 * i];
        key[n++] = s->bp[0xC1 + 2 * i];
        ind |= s->bp[0x10 + i];
        if ((tref >> 6) & 1) {
            proj |= ((s->xf_regs[0x40 + ((tref >> 3) & 7)] >> 1) & 1) << i;
        }
    }
    // The order and konst selections of each stage pair: one half only for an odd last stage.
    for (i = 0; i < (nstages + 1) / 2; i++) {
        bool both = 2 * i + 1 < nstages;

        key[n++] = s->bp[0x28 + i] & (both ? 0x3FF3FFu : 0x3FFu);
        key[n++] = s->bp[0xF6 + i] & (both ? 0xFFFFF0u : 0x3FF0u);
    }
    if (ind != 0 || (gen >> 16 & 7) != 0) {
        // Indirect texturing: the commands, matrices, scales and references, and the texture sizes.
        for (i = 0; i < nstages; i++) {
            key[n++] = s->bp[0x10 + i];
        }
        for (i = 0; i < 9; i++) {
            key[n++] = s->bp[0x06 + i];
        }
        key[n++] = s->bp[0x25];
        key[n++] = s->bp[0x26];
        key[n++] = s->bp[0x27];
        for (i = 0; i < 8; i++) {
            key[n++] = tex_reg(s, (int) i, 2) & 0xFFFFF;
        }
        key[n++] = tc_proj_bits(s, numtexgens);
    }
    if (alpha_two(s)) {
        key[n++] = s->bp[0xF3] | 1u << 24;
    }
    key[0] = (gen >> 10 & 0xF) | (gen >> 16 & 7) << 4 | numtexgens << 7 | (s->bp[0xF1] >> 20 & 0xF) << 11 |
             (u32) (ind != 0) << 15 | proj << 16;
    key[1] = swaps;
    // The z texture, as build_tev reads it: nothing while it is off.
    key[2] = zop == ZT_ADD || zop == ZT_REPLACE ? s->bp[0xF5] & 0xF : 0;
    key[3] = key[2] != 0 ? s->bp[0xF4] & 0xFFFFFF : 0;
    key[4] = tco | regs_unit(s) << 24;
    key[5] = (u32) (ps3_opt_ind != 0) << 8 | (key[2] != 0 ? s->bp[0x43] & 0x40 : 0) | (ps3_opt_tevlin ? 2 : 0) | (ps3_opt_fogc ? 4 : 0) | (memo.fog_linear && ((s->bp[0xF1] >> 21) & 7) != 0 ? 1 : 0);
    return n;
}

// After the n words of tev_key, the register words of the value rows in code (build_tev's result): the new count.
static u32 tev_key_code(const GpState* s, u16 code, u32 key[TEV_KEY_WORDS], u32 n)
{
    u32 i;

    for (i = 0; i < 8; i++) {
        if ((code >> i) & 1) {
            const u32* half = i < 4 ? s->tev_konst[i] : s->tev_color[i - 4];

            key[n++] = half[0];
            key[n++] = half[1];
        }
    }
    if (code & 0x300) {
        for (i = 0; i < 5; i++) {
            key[n++] = s->bp[0xEE + i];
        }
    }
    return n;
}

static u32 tev_key_hash(const u32* key, u32 n)
{
    u32 h = 0, i;

    for (i = 0; i < n; i++) {
        h = ((h << 7) | (h >> 25)) ^ key[i];
    }
    return h * 2654435761u;
}

// The entry of key, or a free one to fill; a full table starts again.
static TevKeyEntry* tev_lookup(const u32* key, u32 n, u32 h)
{
    u32 i, k;

    for (i = 0; i < TEV_KEYS / 2; i++) {
        TevKeyEntry* e = &tev_keys[((h >> (32 - TEV_KEY_BITS)) + i) & (TEV_KEYS - 1)];

        if (!e->used) {
            return e;
        }
        if (e->hash != h || e->n != n) {
            continue;
        }
        for (k = 0; k < n && e->key[k] == key[k]; k++) {
        }
        if (k == n) {
            return e;
        }
    }
    OSReport("GX RSX: TEV key table full, cleared\n");
    memset(tev_keys, 0, sizeof(tev_keys));
    return &tev_keys[h >> (32 - TEV_KEY_BITS)];
}

// Where lin's terms are in lin_pool.
static u32 lin_store(const TevLin* lin)
{
    u32 i;

    for (i = 0; i < lin_count; i++) {
        if (lin_sets[i].n == lin->n && memcmp(&lin_pool[lin_sets[i].at], lin->t, lin->n * sizeof(TevTerm)) == 0) {
            return lin_sets[i].at;
        }
    }
    if (lin_count == LIN_SETS || lin_used + lin->n > LIN_POOL) {
        OSReport("GX RSX: TEV term pool full, cleared\n");
        memset(tev_keys, 0, sizeof(tev_keys));
        lin_count = lin_used = 0;
        memo.lin_ok = false;
    }
    lin_sets[lin_count].at = (u16) lin_used;
    lin_sets[lin_count++].n = (u16) lin->n;
    memcpy(&lin_pool[lin_used], lin->t, lin->n * sizeof(TevTerm));
    lin_used += lin->n;
    return lin_used - lin->n;
}

// The rows of tev_lin from the TEV registers, when one they read changed.
static void lin_values(const GpState* s)
{
    float v[8][4], rows[4][4];
    bool same = memo.lin_ok;
    u32 i;

    for (i = 0; i < 8; i++) {
        if ((memo.lin_reads >> i) & 1) {
            const u32* half = i < 4 ? s->tev_konst[i] : s->tev_color[i - 4];

            if (!same || memo.lin_raw[i][0] != half[0] || memo.lin_raw[i][1] != half[1]) {
                same = false;
                memo.lin_raw[i][0] = half[0];
                memo.lin_raw[i][1] = half[1];
            }
        }
    }
    if (same) {
        return;
    }
    memo.lin_ok = true;
    for (i = 0; i < 8; i++) {
        if ((memo.lin_reads >> i) & 1) {
            tev_reg(memo.lin_raw[i], i < 4, v[i]);
        }
    }
    tev_lin_rows(&lin_pool[memo.lin_at], memo.lin_n, (const float(*)[4]) v, rows);
    if (memcmp(rows, memo.tev[LIN_ROW], sizeof(rows)) != 0) {
        memcpy(memo.tev[LIN_ROW], rows, sizeof(rows));
        memo.consts_ok = false;
    }
}

// The TEV value rows of mask from their registers, converted again only when a register word changed; the other
// rows are 0. A changed row sends the constants again.
static void tev_values(const GpState* s, u32 mask)
{
    u32 i;

    if (mask != memo.tev_mask) {
        memset(memo.tev, 0, sizeof(memo.tev));
        memo.tev_mask = mask;
        memo.tev_raw_ok = 0;
        memo.lin_ok = false;
        memo.consts_ok = false;
    }
    if (mask & XF_LIN) {
        lin_values(s);
    }
    for (i = 0; i < 8; i++) {
        const u32* half = i < 4 ? s->tev_konst[i] : s->tev_color[i - 4];
        u32* raw = memo.tev_raw[i];

        if (!((mask >> i) & 1) || (((memo.tev_raw_ok >> i) & 1) && raw[0] == half[0] && raw[1] == half[1])) {
            continue;
        }
        raw[0] = half[0];
        raw[1] = half[1];
        tev_reg(half, i < 4, memo.tev[i]);
        memo.tev_raw_ok |= (u16) (1u << i);
        memo.consts_ok = false;
    }
    if (mask & 0x300) {
        u32* raw = memo.fog_raw;

        if (!(memo.tev_raw_ok & 0x100) || memcmp(raw, &s->bp[0xEE], sizeof(memo.fog_raw)) != 0) {
            float param[4], color[4];
            bool ortho;

            memcpy(raw, &s->bp[0xEE], sizeof(memo.fog_raw));
            fog_values(s, param, color, &ortho);
            if (mask & 0x100) {
                memcpy(memo.tev[8], param, 16);
            }
            if (mask & 0x200) {
                memcpy(memo.tev[9], color, 16);
            }
            memo.tev_raw_ok |= 0x100;
            memo.consts_ok = false;
        }
    }
}

#ifdef GX_TEV_CHECK
// Host check: each draw setup builds the config as before and compares the program, mask and values.
static void tev_check(const GpState* s, u32 numtexgens, u32 tco)
{
    static TevConfig cfg;
    static float vals[XF_TEV_CONSTS][4];
    static u32 checks, errors;
    static TevLin lin;
    u32 mask;

    memset(vals, 0, sizeof(vals));
    build_tev(s, (int) numtexgens, tco, &cfg, vals, &mask, &lin);
    checks++;
    if (fp_get(&cfg) != memo.f || mask != memo.tev_mask || memcmp(vals, memo.tev, sizeof(vals)) != 0) { // the rows of tev_lin apart
        if (errors++ < 20) {
            ps3_log("tev check: setup %u differs: mask %#x against %#x, program %s\n", checks, mask, memo.tev_mask,
                    fp_get(&cfg) == memo.f ? "same" : "differs");
        }
    }
    if (checks % 100000 == 0) {
        ps3_log("tev check: %u setups, %u differ, %u fragment programs\n", checks, errors, stats.fragment_programs);
    }
}
#endif

// The fragment program and TEV values of the current registers. The program is found by a word compare of tev_key,
// with the words of the values in code if the config has some; build_tev and the config hash run for a new key only.
// Lab "inddump n": the next n new TEV programs with indirect stages, as GX set them.
volatile int ps3_ind_dump;

static void ind_dump(const GpState* s, const TevConfig* cfg)
{
    int i;

    ps3_ind_dump--;
    ps3_log("ind: %d stages, %d indirect, dualtex %u, alpha test %06x\n", cfg->nstages, cfg->nind,
            s->xf_regs[0x18] & 1, s->bp[0xF3] & 0xFFFFFF);
    for (i = 0; i < cfg->nind; i++) {
        ps3_log("ind:  ind %d: tex %d (%gx%g, image %08x) texcoord %d (gen %08x post %08x), scale %g %g\n", i,
                cfg->ind_tex[i], cfg->tex_size[cfg->ind_tex[i]][0], cfg->tex_size[cfg->ind_tex[i]][1],
                tex_reg(s, cfg->ind_tex[i], 3), cfg->ind_tc[i], s->xf_regs[0x40 + cfg->ind_tc[i]],
                s->xf_regs[0x50 + cfg->ind_tc[i]], cfg->ind_scale[i][0], cfg->ind_scale[i][1]);
    }
    for (i = 0; i < 3; i++) {
        ps3_log("ind:  mtx %d: [%g %g %g] [%g %g %g] dyn %g\n", i, cfg->ind_mtx[i][0][0], cfg->ind_mtx[i][0][1],
                cfg->ind_mtx[i][0][2], cfg->ind_mtx[i][1][0], cfg->ind_mtx[i][1][1], cfg->ind_mtx[i][1][2],
                cfg->ind_mtx[i][0][3]);
    }
    for (i = 0; i < cfg->nstages; i++) {
        const TevStage* st = &cfg->st[i];

        ps3_log("ind:  stage %d: tex %d (%gx%g, image %08x, mode %08x) texcoord %d (gen %08x post %08x) proj %d; "
                "ind %d: stage %d fmt %d bias %d mtx %d wrap %d %d addprev %d; cmd %08x; col %x%x%x%x alp %x%x%x%x\n",
                i, st->tex, st->tex >= 0 ? cfg->tex_size[st->tex][0] : 0.0f, st->tex >= 0 ? cfg->tex_size[st->tex][1] : 0.0f,
                st->tex >= 0 ? tex_reg(s, st->tex, 3) : 0, st->tex >= 0 ? tex_reg(s, st->tex, 0) : 0, st->texcoord,
                s->xf_regs[0x40 + st->texcoord], s->xf_regs[0x50 + st->texcoord], st->proj, st->ind_on, st->ind_stage,
                st->ind_fmt, st->ind_bias, st->ind_mtx, st->ind_wrap_s, st->ind_wrap_t, st->ind_add_prev,
                s->bp[0x10 + i], st->col.a, st->col.b, st->col.c, st->col.d, st->alp.a, st->alp.b, st->alp.c, st->alp.d);
    }
}

static void tev_setup(const GpState* s, u32 numtexgens, u32 tco)
{
    static TevConfig cfg;
    static float vals[XF_TEV_CONSTS][4];
    u32 key[TEV_KEY_WORDS], n = tev_key(s, numtexgens, tco, key), h = tev_key_hash(key, n);
    TevKeyEntry* e = tev_lookup(key, n, h);
    const FpEntry* f;
    bool with_code = false;
    static TevLin lin;
    u32 mask;

    ps3_prof.tev_setups++;
    if ((s->bp[0x00] >> 16) & 7) {
        ps3_prof.indirect_tevs++;
    }
    if (e->used && e->code != 0) {
        n = tev_key_code(s, e->code, key, n);
        h = tev_key_hash(key, n);
        e = tev_lookup(key, n, h);
        with_code = true;
    }
    if (e->used) {
        f = e->f;
        mask = e->mask;
        if (ps3_ind_dump > 0 && ((s->bp[0x00] >> 16) & 7) != 0) {
            // Lab: the cached program's description again, to dump it.
            static TevConfig dump_cfg;
            static float dump_vals[XF_TEV_CONSTS][4];
            static TevLin dump_lin;
            u32 dump_mask;

            build_tev(s, (int) numtexgens, tco, &dump_cfg, dump_vals, &dump_mask, &dump_lin);
            if (dump_cfg.nind > 0) {
                ind_dump(s, &dump_cfg);
            }
        }
    } else {
        u16 code;

        ps3_prof.tev_builds++;
        code = build_tev(s, (int) numtexgens, tco, &cfg, vals, &mask, &lin);
        if (ps3_ind_dump > 0 && cfg.nind > 0) {
            ind_dump(s, &cfg);
        }
        f = fp_get(&cfg);
        if (f == NULL) {
            memo.tev_ok = false;
            memo.f = NULL;
            return;
        }
        // fp_get may have cleared the key table: e is then a free entry like any other.
        if (code != 0 && !with_code) {
            e->used = true;
            e->code = code;
            e->n = (u8) n;
            e->hash = h;
            memcpy(e->key, key, n * 4);
            n = tev_key_code(s, code, key, n);
            h = tev_key_hash(key, n);
            e = tev_lookup(key, n, h);
        }
        e->used = true;
        e->code = 0;
        e->n = (u8) n;
        e->mask = mask;
        e->hash = h;
        e->f = f;
        e->lin_n = e->lin_reads = 0;
        e->lin_at = 0;
        if (mask & XF_LIN) {
            const u32 at = lin_store(&lin);

            // lin_store may have cleared the table.
            e->used = true;
            e->n = (u8) n;
            e->mask = mask;
            e->hash = h;
            e->f = f;
            e->lin_at = (u16) at;
            e->lin_n = (u8) lin.n;
            e->lin_reads = (u8) lin.reads;
        }
        memcpy(e->key, key, n * 4);
    }
    // The textures follow the program's config (bind_textures).
    if (f != memo.f) {
        memo.f = f;
        memo.tex_ok = false;
    }
    if ((mask & XF_LIN) && (memo.lin_at != e->lin_at || memo.lin_n != e->lin_n || memo.lin_reads != e->lin_reads)) {
        memo.lin_at = e->lin_at;
        memo.lin_n = e->lin_n;
        memo.lin_reads = e->lin_reads;
        memo.lin_ok = false;
    }
    tev_values(s, mask);
    memo.tev_gen = s->tev_gen;
    memo.tev_tco = tco;
    memo.tev_ok = true;
    memo.tev_ind = ((s->bp[0x00] >> 16) & 7) != 0;
    for (int i = 0; memo.tev_ind && i < 8; i++) {
        memo.tev_sizes[i] = tex_reg(s, i, 2) & 0xFFFFF;
    }
}

static bool tev_sizes_same(const GpState* s)
{
    int i;

    for (i = 0; i < 8; i++) {
        if (memo.tev_sizes[i] != (tex_reg(s, i, 2) & 0xFFFFF)) {
            return false;
        }
    }
    return true;
}

// Raster state

static u16 blend_factor(u32 f, bool is_dst, bool efb_alpha)
{
    switch (f) {
    case 0:
        return DEV_ZERO;
    case 1:
        return DEV_ONE;
    case 2:
        return is_dst ? DEV_SRC_COLOR : DEV_DST_COLOR;
    case 3:
        return is_dst ? DEV_ONE_MINUS_SRC_COLOR : DEV_ONE_MINUS_DST_COLOR;
    case 4:
        return DEV_SRC_ALPHA;
    case 5:
        return DEV_ONE_MINUS_SRC_ALPHA;
    case 6:
        return efb_alpha ? DEV_DST_ALPHA : DEV_ONE;
    default:
        return efb_alpha ? DEV_ONE_MINUS_DST_ALPHA : DEV_ZERO;
    }
}

// Marks GX compare c of 8-bit alpha against ref as a constant (*k) of value *v when every alpha gives one result.
static void alpha_const(u32 c, u32 ref, bool* k, bool* v)
{
    if ((c == 6 && ref == 0) || (c == 3 && ref == 255)) {
        *k = *v = true;
    } else if ((c == 1 && ref == 0) || (c == 4 && ref == 255)) {
        *k = true;
        *v = false;
    }
}

static u32 ind_draws, at2_draws;

// The GX alpha test is two real compares, which the RSX's test cannot make: the TEV program makes it (TevConfig.atest).
static bool alpha_two(const GpState* s)
{
    u32 at = s->bp[0xF3], ref0 = at & 0xFF, ref1 = (at >> 8) & 0xFF;
    u32 c0 = (at >> 16) & 7, c1 = (at >> 19) & 7;
    bool k0 = c0 == 0 || c0 == 7, k1 = c1 == 0 || c1 == 7, v0 = c0 == 7, v1 = c1 == 7;

    if ((draw_ab & 524288) || !ps3_opt_atest2) {
        return false;
    }
    alpha_const(c0, ref0, &k0, &v0);
    alpha_const(c1, ref1, &k1, &v1);
    return !k0 && !k1 && !(c0 == c1 && ref0 == ref1);
}

// Lab: leave out the clear pixels of a blended draw.
volatile int ps3_opt_alphakill = 1;

// Every pixel passes. Where the draw mixes by its alpha and leaves neither depth nor alpha, one with alpha 0 changes
// nothing: the test drops it ahead of the blending, which reads and writes the colour buffer.
static void no_alpha_test(const GpState* s)
{
    u32 cm = s->bp[0x41], dst = (cm >> 5) & 7;
    bool clear = ps3_opt_alphakill && (cm & 0x819) == 0x009 && ((cm >> 8) & 7) == 4 && (dst == 5 || dst == 1) &&
                 (s->bp[0x40] & 0x11) != 0x11;

    dev_alpha_test(clear, DEV_FUNC_NEVER + 4, 0);
}

// The single-compare forms of the GX alpha test. False when no pixel can pass.
static bool apply_alpha_test(const GpState* s)
{
    u32 at = s->bp[0xF3], ref0 = at & 0xFF, ref1 = (at >> 8) & 0xFF;
    u32 c0 = (at >> 16) & 7, c1 = (at >> 19) & 7, logic = (at >> 22) & 3;
    bool k0 = c0 == 0 || c0 == 7, k1 = c1 == 0 || c1 == 7;
    bool v0 = c0 == 7, v1 = c1 == 7;
    bool old = (draw_ab & 524288) != 0;

    // Not in the old A/B mode: always-true or always-false compares, and two equal halves, reduce too. Melee's
    // translucent materials use alpha > 0 AND alpha > 0 with depth writes: with no test, clear pixels wrote depth.
    if (!old) {
        alpha_const(c0, ref0, &k0, &v0);
        alpha_const(c1, ref1, &k1, &v1);
        if (!k0 && c0 == c1 && ref0 == ref1) {
            if (logic >= 2) {
                dev_alpha_test(false, 0, 0);
                return logic == 3;
            }
            // x AND true, x OR false: x.
            k1 = true;
            v1 = logic == 0;
        }
    }
    if (k0 && k1) {
        bool pass = logic == 0 ? v0 && v1 : logic == 1 ? v0 || v1 : logic == 2 ? v0 != v1 : v0 == v1;

        no_alpha_test(s);
        return pass;
    }
    if (logic == 0 && (k0 || k1)) {
        if ((k0 && !v0) || (k1 && !v1)) {
            return false;
        }
        dev_alpha_test(true, DEV_FUNC_NEVER + (k0 ? c1 : c0), (u8) (k0 ? ref1 : ref0));
        return true;
    }
    if (logic == 1 && (k0 || k1)) {
        if ((k0 && v0) || (k1 && v1)) {
            no_alpha_test(s);
            return true;
        }
        dev_alpha_test(true, DEV_FUNC_NEVER + (k0 ? c1 : c0), (u8) (k0 ? ref1 : ref0));
        return true;
    }
    if (!old && (k0 || k1)) {
        // x XOR false and x XNOR true are x; the other two invert x (7 - c in GX's order).
        bool keep = (logic == 2) != (k0 ? v0 : v1);
        u32 c = k0 ? c1 : c0;

        dev_alpha_test(true, DEV_FUNC_NEVER + (keep ? c : 7 - c), (u8) (k0 ? ref1 : ref0));
        return true;
    }
    if (alpha_two(s)) {
        // The program zeroed the alpha of the pixels that fail.
        at2_draws++;
        dev_alpha_test(true, DEV_FUNC_NEVER + 4, 0);
        return true;
    }
    unsupported(U_ALPHA_TWO, "a two-compare alpha test");
    dev_alpha_test(false, 0, 0);
    return true;
}

static bool efb_has_alpha(const GpState* s)
{
    return (s->bp[0x43] & 7) == 1;
}

static void scissor_offset(const GpState* s, int* ox, int* oy)
{
    *ox = (int) (s->bp[0x59] & 0x3FF) * 2;
    *oy = (int) ((s->bp[0x59] >> 10) & 0x3FF) * 2;
}

// The level's depth-only pass (phase 3) leaves out what could draw other pixels there than its colour pass: draws
// the alpha test can cut holes in, that blend, or that do not test LEQUAL and write depth.
static bool prepass_skips(const GpState* s)
{
    u32 at = s->bp[0xF3], c0 = (at >> 16) & 7, c1 = (at >> 19) & 7, op = (at >> 22) & 3;
    bool holes = !((op == 0 && c0 == 7 && c1 == 7) || (op == 1 && (c0 == 7 || c1 == 7)));

    return holes || (s->bp[0x41] & 1) || (s->bp[0x41] & (1u << 11)) || (s->bp[0x40] & 0x1F) != 0x17;
}

// ---- The clouds' layer ----
// The sky's clouds are some 50 blended layers of a 64x32 picture each, drawn far larger than it: with open sky on the
// whole screen 18 ms a picture at 1080p, nearly all of it blending (hardware, 2026-12-17). Painted into a picture of
// half the width and height, which a 64x32 picture that large loses nothing by, and laid over the sky once, at
// every pixel and only where the level does not cover it, they cost a quarter. While they are cheap (little of the
// sky in view) they are drawn as ever. The game marks them (GXPs3PaintPhase): 4 or 0x102. The sky model's own clouds
// before them (vrbox_kumo.bmd, up to seven deep when the camera looks into them: 10 ms) go the same way: in the sky
// after the level, what mixes by its alpha, from the first draw with a depth test on.
volatile int ps3_opt_cloudlayer = 1; // lab: 0 never, 1 when they are heavy, 2 always
volatile int ps3_cloud_layer;        // what the game's next clouds take
u32 ps3_cloud_stat[4];               // frames with the layer, direct; us of the last in each way
#define CLOUD_SLOT 240               // after the profiler's time stamps
#define CLOUD_FRAMES 4
#define FRONT_SLOT (CLOUD_SLOT + 2 * CLOUD_FRAMES)
// The low clouds in front of everything (drawCloudShadow: some 30 squares of a 32x32 picture over the whole view, no depth
// test; 2.6 ms a picture in the City in the Sky, up to 5) go the same way, phases 6 and 0x106.
volatile int ps3_front_layer;
u32 ps3_front_stat[4]; // frames with the layer, direct; us of the last in each way (the layer's draws alone)
static struct {
    int mode; // 0 other draws, 1 clouds as ever, 2 the layer, 3 and 4 the same for the low clouds
    bool bound;
    u32 frame, hold, streak;
    u32 entry;       // the sky's pixels in view when the layer began, 0 not seen yet
    u32 front_hold;
    u8 kind[CLOUD_FRAMES], front[CLOUD_FRAMES];
    u32 x0, y0, x1, y1; // the scissor, EFB pixels
} cloud;

static void cloud_over(void);

// Before a draw or a copy: whether it goes on with the clouds.
static void cloud_step(const GpState* s, bool draws)
{
    const u32 phase = draws ? s->bp[0x7F] & 0x1FF : 0;
    // Source alpha over what is there, colour only.
    const bool over = phase == 2 && (s->bp[0x41] & 0xFE9) == 0x4A9 && !((s->bp[0x41] >> 4 & 1) && efb_has_alpha(s));
    const bool clouds = phase == 4 || phase == 0x102 || (over && ((s->bp[0x40] & 1) || cloud.mode != 0));
    const bool front = phase == 6 || phase == 0x106;
    const int mode = front ? (ps3_front_layer ? 4 : 3) : !clouds ? 0 : ps3_cloud_layer ? 2 : 1;
    const u32 f = cloud.frame % CLOUD_FRAMES;

    if (mode == cloud.mode) {
        return;
    }
    if (cloud.mode == 2 || cloud.mode == 4) {
        cloud_over();
    } else if (cloud.mode == 3) {
        dev_stamp(FRONT_SLOT + 2 * f + 1);
    } else if (cloud.mode == 1) {
        dev_stamp(CLOUD_SLOT + 2 * f + 1);
    }
    cloud.mode = mode;
    cloud.bound = false;
    if (mode >= 3) {
        cloud.front[f] = (u8) mode;
        if (mode == 3) {
            dev_stamp(FRONT_SLOT + 2 * f);
        }
    } else if (mode != 0) {
        cloud.kind[f] = (u8) mode;
        if (mode == 1) {
            dev_stamp(CLOUD_SLOT + 2 * f);
        }
    }
    efb_bound = false;
    memo.state_ok = false;
}

// After a frame's last draw: how the clouds of some frames ago went, and what the next ones take.
static void cloud_frame(void)
{
    const u32 f = ++cloud.frame % CLOUD_FRAMES;
    const u32 kind = cloud.kind[f];

    cloud.kind[f] = 0;
    if (cloud.hold != 0) {
        cloud.hold--;
    }
    if (kind != 0) {
        const uint64_t a = dev_stamp_read(CLOUD_SLOT + 2 * f), b = dev_stamp_read(CLOUD_SLOT + 2 * f + 1);
        bool change, heavy = false;

        if (kind == 1) {
            const u32 us = b > a && b - a < 100000000ull ? (u32) ((b - a) / 1000) : 0;

            ps3_cloud_stat[1]++;
            ps3_cloud_stat[3] = us;
            // The layer itself costs some 3 ms.
            change = us > 3300;
            heavy = us > 6000;
        } else {
            // The pixels the layer was laid over: how much of the sky is in view.
            const u32 pixels = dev_stamp_pixels(CLOUD_SLOT + 2 * f + 1) - dev_stamp_pixels(CLOUD_SLOT + 2 * f);

            ps3_cloud_stat[0]++;
            ps3_cloud_stat[2] = pixels;
            // Well under what it began with, or it would come and go with every turn of the camera.
            cloud.entry = cloud.entry == 0 ? pixels : cloud.entry;
            change = pixels < efb_w * efb_h / 8 && pixels < cloud.entry / 2;
        }
        cloud.streak = change && (kind == 2) == (ps3_cloud_layer != 0) ? cloud.streak + 1 : 0;
        if (heavy || (cloud.streak >= 4 && cloud.hold == 0)) {
            ps3_cloud_layer = kind == 1;
            cloud.entry = 0;
            cloud.streak = 0;
            cloud.hold = 45;
        }
    }
    if (cloud.front_hold != 0) {
        cloud.front_hold--;
    }
    if (cloud.front[f] != 0) {
        const uint64_t a = dev_stamp_read(FRONT_SLOT + 2 * f), b = dev_stamp_read(FRONT_SLOT + 2 * f + 1);
        const u32 us = b > a && b - a < 100000000ull ? (u32) ((b - a) / 1000) : 0;
        const bool layer = cloud.front[f] == 4;

        ps3_front_stat[layer ? 0 : 1]++;
        ps3_front_stat[layer ? 2 : 3] = us;
        // The layer costs 1.2 ms by itself, its draws a quarter of the direct ones.
        if (cloud.front_hold == 0 && layer == (ps3_front_layer != 0) && (layer ? us < 300 : us > 2000)) {
            ps3_front_layer = !layer;
            cloud.front_hold = 30;
        }
        cloud.front[f] = 0;
    }
    if (ps3_opt_cloudlayer != 1) {
        ps3_cloud_layer = ps3_front_layer = ps3_opt_cloudlayer > 1;
    }
    if (!ps3_scratch_ready) {
        ps3_cloud_layer = ps3_front_layer = 0;
    }
}

static bool apply_state(const GpState* s)
{
    const u32* x = s->xf_regs;
    const bool layer = cloud.mode == 2 || cloud.mode == 4;
    u32 zmode = s->bp[0x40], cm0 = s->bp[0x41], cull = (s->bp[0x00] >> 14) & 3;
    float scale[4], offset[4];
    int ox, oy, x0, y0, x1, y1;
    bool efb_alpha = efb_has_alpha(s);

    if ((s->bp[0x7F] & 0xFF) == 3 && prepass_skips(s)) {
        return false;
    }
    if (layer && !cloud.bound) {
        const DevTarget t = { scratch_off, EFB_PITCH, 0, 0, (u16) ((efb_w + 1) / 2), (u16) ((efb_h + 1) / 2) };

        dev_barrier();
        dev_target(&t);
        dev_scissor(0, 0, t.width, t.height);
        dev_color_mask(true, true);
        dev_clear(true, true, false, 0, 0);
        if (cloud.mode == 4) {
            dev_stamp(FRONT_SLOT + 2 * (cloud.frame % CLOUD_FRAMES));
        }
        cloud.bound = true;
        efb_bound = false;
    } else if (!layer && !efb_bound) {
        dev_target(draw_target);
        efb_bound = true;
    }
    scissor_offset(s, &ox, &oy);
    // The XF viewport less the scissor offset. The program gives -z (z + w in the old A/B mode, xfgen.h), so
    // depth is GX's far + range * z / w either way.
    scale[0] = u2f(x[0x1A]);
    scale[1] = u2f(x[0x1B]);
    scale[2] = (memo.vp_olddepth ? 1.0f : -1.0f) * u2f(x[0x1C]) / 16777215.0f;
    scale[3] = 0.0f;
    // GX samples pixels at 7/12 of a pixel, the RSX at 1/2: as Dolphin, the image moves 1/12 pixel up and left.
    offset[0] = u2f(x[0x1D]) - (float) ox - 1.0f / 12.0f;
    offset[1] = u2f(x[0x1E]) - (float) oy - 1.0f / 12.0f;
    offset[2] = (u2f(x[0x1F]) - (memo.vp_olddepth ? u2f(x[0x1C]) : 0.0f)) / 16777215.0f;
    offset[3] = 0.0f;
    scale[0] *= efb_sx;
    scale[1] *= efb_sy;
    offset[0] *= efb_sx;
    offset[1] *= efb_sy;
    if (layer) {
        scale[0] *= 0.5f;
        scale[1] *= 0.5f;
        offset[0] *= 0.5f;
        offset[1] *= 0.5f;
    }
    dev_viewport(scale, offset);
    x0 = (int) ((s->bp[0x20] >> 12) & 0x7FF) - ox;
    y0 = (int) (s->bp[0x20] & 0x7FF) - oy;
    x1 = (int) ((s->bp[0x21] >> 12) & 0x7FF) - ox + 1;
    y1 = (int) (s->bp[0x21] & 0x7FF) - oy + 1;
    x0 = x0 < 0 ? 0 : x0;
    y0 = y0 < 0 ? 0 : y0;
    x1 = x1 > EFB_WIDTH ? EFB_WIDTH : x1;
    y1 = y1 > EFB_HEIGHT ? EFB_HEIGHT : y1;
    if (x1 <= x0 || y1 <= y0) {
        return false;
    }
    if (layer) {
        // Half the picture, no depth: what the level covers is left out when the layer is laid over.
        cloud.x0 = scale_x((u32) x0);
        cloud.y0 = scale_y((u32) y0);
        cloud.x1 = scale_x((u32) x1);
        cloud.y1 = scale_y((u32) y1);
        {
            // A pixel more at every side: the filter reads it at the picture's edges.
            const u32 lx0 = cloud.x0 / 2 - (cloud.x0 >= 2), ly0 = cloud.y0 / 2 - (cloud.y0 >= 2);
            u32 lx1 = (cloud.x1 + 1) / 2 + 1, ly1 = (cloud.y1 + 1) / 2 + 1;

            lx1 = lx1 > (efb_w + 1) / 2 ? (efb_w + 1) / 2 : lx1;
            ly1 = ly1 > (efb_h + 1) / 2 ? (efb_h + 1) / 2 : ly1;
            dev_scissor(lx0, ly0, lx1 - lx0, ly1 - ly0);
        }
        dev_only_uncovered(false);
        dev_depth(false, DEV_FUNC_NEVER + 7, false);
        dev_blend_layer();
        dev_color_mask(true, true);
        dev_cull(cull == 2 || cull == 3, cull == 1 || cull == 3);
        return apply_alpha_test(s);
    }
    dev_scissor(scale_x((u32) x0), scale_y((u32) y0), scale_x((u32) x1) - scale_x((u32) x0),
                scale_y((u32) y1) - scale_y((u32) y0));
    dev_only_uncovered((s->bp[0x7F] & 0xFF) == 2 || (s->bp[0x7F] & 0xFF) == 4);
    if (((s->bp[0x7F] & 0xFF) == 2 || (s->bp[0x7F] & 0xFF) == 4) && ps3_opt_skylast > 1) {
        // The sky after the level: the depth test too, which ZCull can decide for whole blocks. It rejects nothing
        // the bounds test keeps: there the buffer holds 1.0.
        dev_depth(true, DEV_FUNC_NEVER + 3, false);
    } else if (zmode & 1) {
        dev_depth(true, DEV_FUNC_NEVER + ((zmode >> 1) & 7), (zmode >> 4) & 1);
    } else {
        // As Dolphin: no depth writes without the depth test.
        dev_depth(false, DEV_FUNC_NEVER + 7, false);
    }
    if (cm0 & (1u << 11)) {
        dev_blend(true, DEV_ONE, DEV_ONE, DEV_EQ_REVERSE_SUBTRACT);
    } else if (cm0 & 1) {
        dev_blend(true, blend_factor((cm0 >> 8) & 7, false, efb_alpha), blend_factor((cm0 >> 5) & 7, true, efb_alpha),
                  DEV_EQ_ADD);
    } else {
        dev_blend(false, DEV_ONE, DEV_ZERO, DEV_EQ_ADD);
    }
    if ((cm0 & 2) && !(cm0 & 1) && ((cm0 >> 12) & 0xF) != 3) {
        unsupported(U_LOGIC_OP, "a logic op");
    }
    if ((s->bp[0x42] >> 8) & 1) {
        unsupported(U_DST_ALPHA, "the constant destination alpha");
    }
    if ((s->bp[0x7F] & 0xFF) == 3) {
        dev_color_mask(false, false);
    } else {
        dev_color_mask((cm0 >> 3) & 1, ((cm0 >> 4) & 1) && efb_alpha);
    }
    // Hardware cull values: 1 culls back faces, 2 front faces. GX front faces are clockwise on the screen.
    dev_cull(cull == 2 || cull == 3, cull == 1 || cull == 3);
    dev_line_width((float) (s->bp[0x22] & 0xFF) / 6.0f * efb_sy);
    dev_point_size((float) ((s->bp[0x22] >> 8) & 0xFF) / 6.0f * efb_sy);
    return apply_alpha_test(s);
}

// What apply_state reads besides the viewport depth mode: these BP registers, the XF viewport (0x1A-0x1F), the cull
// bits of genmode and the alpha test A/B bit. memo.state_src holds them in this order.
static const u8 state_bps[9] = { 0x20, 0x21, 0x22, 0x40, 0x41, 0x42, 0x43, 0x59, 0xF3 };

static bool state_same(const GpState* s)
{
    const u32* m = memo.state_src;
    int i;

    for (i = 0; i < 9; i++) {
        if (m[i] != s->bp[state_bps[i]]) {
            return false;
        }
    }
    for (i = 0; i < 6; i++) {
        if (m[9 + i] != s->xf_regs[0x1A + i]) {
            return false;
        }
    }
    return m[15] == ((s->bp[0x00] & 0xC000) | (s->bp[0x7F] & 0xFF)) &&
           m[16] == ((draw_ab & 524288) | (u32) (ps3_opt_alphakill != 0));
}

static void state_save(const GpState* s)
{
    u32* m = memo.state_src;
    int i;

    for (i = 0; i < 9; i++) {
        m[i] = s->bp[state_bps[i]];
    }
    for (i = 0; i < 6; i++) {
        m[9 + i] = s->xf_regs[0x1A + i];
    }
    m[15] = (s->bp[0x00] & 0xC000) | (s->bp[0x7F] & 0xFF);
    m[16] = (draw_ab & 524288) | (u32) (ps3_opt_alphakill != 0);
}

#ifdef GX_STATE_CHECK
// Check build (host): a draw that keeps the raster state runs apply_state again, which must change nothing.
static void state_check(const GpState* s)
{
    static u8 before[256], after[256];
    static u32 checks, errors;
    u32 n = dev_debug_raster(before, sizeof(before));
    bool pass = apply_state(s);

    checks++;
    if (dev_debug_raster(after, sizeof(after)) != n || memcmp(before, after, n) != 0 || pass != memo.state_pass) {
        if (errors++ < 20) {
            ps3_log("state check: kept state %u differs (pass %d against %d)\n", checks, pass, memo.state_pass);
        }
    }
    if (checks % 100000 == 0) {
        ps3_log("state check: %u kept states, %u differ\n", checks, errors);
    }
}
#endif

// Constants

// Words, not floats: a float load of a value just stored as an integer waits for the store (load-hit-store).
// Returns 1 when the row changed; the caller gathers the bits, as vc_changed's would wait for the store too.
static inline u64 set_row(int r, u32 x, u32 y, u32 z, u32 w)
{
    u32* d = (u32*) vc[r];

    if (d[0] != x || d[1] != y || d[2] != z || d[3] != w) {
        d[0] = x;
        d[1] = y;
        d[2] = z;
        d[3] = w;
        return 1;
    }
    return 0;
}

// The DQ and TEV rows' bits in update_constants: rows 192 to 255, one u64.
#define C_HI 192
_Static_assert(C_DQ >= C_HI && C_COUNT <= C_HI + 64 && C_HI % 32 == 0, "the DQ and TEV rows fit one u64");

// Each run of changed rows in one upload, in row order; hi adds bits for rows C_HI and up. Runs go on across words.
static void upload_changed(u64 hi)
{
    int run = -1;
    u32 w;
    bool barrier = (ps3_diag.gx_ab & 64) != 0;

    for (w = 0; w < (C_COUNT + 31) / 32; w++) {
        u32 x = vc_changed[w], pos = 0, m;

        if (w >= C_HI / 32) {
            x |= (u32) (hi >> (32 * (w - C_HI / 32)));
        }
        while (pos < 32) {
            if (run < 0) {
                m = x >> pos;
                if (m == 0) {
                    break;
                }
                pos += (u32) __builtin_ctz(m);
                run = (int) (w * 32 + pos);
            }
            m = ~x >> pos;
            if (m == 0) {
                break;
            }
            pos += (u32) __builtin_ctz(m);
            if (barrier) {
                dev_barrier();
                barrier = false;
            }
            dev_vp_constants((u32) run, w * 32 + pos - (u32) run, vc[run]);
            run = -1;
        }
    }
    if (run >= 0) {
        if (barrier) {
            dev_barrier();
        }
        dev_vp_constants((u32) run, (u32) (C_COUNT - run), vc[run]);
    }
    memset(vc_changed, 0, sizeof(vc_changed));
}

static void update_constants(GpState* s, const VtxLayout* l, float tev[XF_TEV_ROWS][4], u32 tev_mask)
{
    const u32* q = (const u32*) l->dq;
    u32 mem = 0, i;
    u64 hi;
    bool xf_dirty;

    if (ps3_diag.gx_ab & 4) {
        vc_valid = false;
    }
    for (i = 0; i < XF_MEM_SIZE / 128; i++) {
        mem |= s->xf_mem_dirty[i];
    }
    xf_dirty = !vc_valid || mem != 0 || (s->xf_reg_dirty[0] & XF_CONST_REGS_0) ||
               (s->xf_reg_dirty[1] & XF_CONST_REGS_1);
    // The same layout and TEV values as the last upload: the DQ and TEV rows are on the RSX.
    if (!xf_dirty && memo.consts_ok) {
        return;
    }
    if (!vc_valid) {
        // The shadow starts unlike every value, so all of it goes up once.
        memset(vc, 0xFF, sizeof(vc));
        xf_constants(s, NULL, NULL, vc, vc_changed);
        vc_valid = true;
    } else if (xf_dirty) {
        ps3_prof.xf_reloads++;
        xf_constants(s, s->xf_mem_dirty, s->xf_reg_dirty, vc, vc_changed);
    }
    memset(s->xf_mem_dirty, 0, sizeof(s->xf_mem_dirty));
    memset(s->xf_reg_dirty, 0, sizeof(s->xf_reg_dirty));
    hi = set_row(C_DQ, q[0], q[1], q[2], q[3]) << (C_DQ - C_HI);
    hi |= set_row(C_DQ + 1, q[4], q[5], q[6], q[7]) << (C_DQ + 1 - C_HI);
    hi |= set_row(C_DQ + 2, q[8], q[9], 0, 0) << (C_DQ + 2 - C_HI);
    for (i = 0; i < XF_TEV_CONSTS; i++) {
        if ((tev_mask >> i) & 1) {
            const u32* t = (const u32*) tev[i];

            hi |= set_row(C_TEV + (int) i, t[0], t[1], t[2], t[3]) << (C_TEV + i - C_HI);
        }
    }
    for (i = LIN_ROW; i < XF_TEV_ROWS; i++) {
        if (tev_mask & (i < LIN_ROW + 2 ? XF_LIN_M : XF_LIN_P)) {
            const u32* t = (const u32*) tev[i];

            hi |= set_row(C_TEV + (int) i, t[0], t[1], t[2], t[3]) << (C_TEV + i - C_HI);
        }
    }
    if (tev_mask & XF_FOG_VTX) {
        const u32* t = (const u32*) memo.fog_row;

        hi |= set_row(C_TEV + 8, t[0], t[1], t[2], t[3]) << (C_TEV + 8 - C_HI);
    }
    upload_changed(hi);
    memo.consts_ok = true;
}

// Vertex layouts

static VtxLayout* get_layout(const GpState* s, int vat)
{
    int i, k;

    for (i = 0; i < nlayouts; i++) {
        VtxLayout* l = &layouts[i];

        if (l->vcd_lo == s->vcd_lo && l->vcd_hi == s->vcd_hi && l->vat_a == s->vat_a[vat] &&
            l->vat_b == s->vat_b[vat] && l->vat_c == s->vat_c[vat]) {
            return l;
        }
    }
    if (nlayouts < LAYOUTS) {
        i = nlayouts++;
    } else {
        i = layout_next;
        layout_next = (layout_next + 1) % LAYOUTS;
    }
    vtx_layout(s, vat, &layouts[i]);
    for (k = 0; k < 16; k++) {
        const VtxLayout* l = &layouts[i];
        bool on = (l->attrs >> k) & 1;

        layout_attribs[i].format[k] = on ? dev_attrib_format(l->out_size, l->attr[k].count, l->attr[k].type)
                                         : dev_attrib_format(0, 0, VTX_F32);
        layout_attribs[i].offset[k] = on ? l->attr[k].offset : 0;
    }
    if ((s->vcd_lo >> 8) & 1) {
        unsupported(U_TEX7_MTXIDX, "a texcoord 7 matrix index in the vertex");
    }
    return &layouts[i];
}

// Textures

// GX texture data is 32-byte aligned and sized, so it hashes by words.
static u32 tex_hash(const u8* p, u32 size)
{
    u32 h = 2166136261u, i, step;

    if (size <= TEX_HASH_FULL) {
        return hash_words(p, size, h);
    }
    h = hash_words(p, 256, h);
    h = hash_words(p + size - 256, 256, h);
    step = ((size - 512) / 64) & ~3u;
    for (i = 0; i < 64; i++) {
        h = hash_words(p + 256 + i * step, 8, h);
    }
    return h;
}

// Bumped each time cached textures are freed, so a texture loop that freed some starts again.
static u32 tex_frees;

static u32 tex_bucket_of(u32 addr)
{
    return ((addr >> 5) * 2654435761u) >> 22;
}

static void tex_link(TexEntry* e)
{
    u32 b = tex_bucket_of(e->addr);

    e->next = tex_bucket[b];
    tex_bucket[b] = (s16) (e - tex_cache);
}

static void tex_free(TexEntry* e)
{
    s16 idx = (s16) (e - tex_cache);
    s16* p = &tex_bucket[tex_bucket_of(e->addr)];

    // An entry missing from its chain would walk off the end (-1) and never return.
    while (*p != idx && *p >= 0) {
        p = &tex_cache[*p].next;
    }
    if (*p == idx) {
        *p = e->next;
    } else {
        ps3_log("backend: texture entry %d (addr %08x, efb %d) was not in its chain\n", idx, e->addr, e->efb);
    }
    dev_local_free(e->mem);
    e->used = false;
}

// The bindings and lookups that may name a freed entry go; the textures they bound count as used in this frame.
static void tex_forget(void)
{
    int i;

    for (i = 0; i < 8; i++) {
        if (bound[i] != NULL) {
            ((TexEntry*) bound[i])->frame = frame;
        }
    }
    memset(bound, 0, sizeof(bound));
    memset(tex_memo, 0, sizeof(tex_memo));
    textures_bound = false;
    memo.tex_ok = false;
    tex_frees++;
}

// The RSX may still sample e: bound now, or bound in this frame (finish() waits for the RSX, then counts on).
static bool tex_in_use(const TexEntry* e)
{
    int i;

    if (rsx_may_use(e->frame)) {
        return true;
    }
    for (i = 0; i < 8; i++) {
        if (bound[i] == e) {
            return true;
        }
    }
    return false;
}

// A unit's binding changes: its old texture counts as used in this frame.
static void tex_bind(int unit, const TexEntry* e)
{
    if (bound[unit] != NULL && bound[unit] != e) {
        ((TexEntry*) bound[unit])->frame = frame;
    }
    bound[unit] = e;
}

// Frees e, waiting for the RSX only when it may still sample e.
static void tex_evict(TexEntry* e)
{
    if (tex_in_use(e)) {
        rsx_idle();
        ps3_prof.tex_waits++;
    }
    tex_free(e);
    tex_forget();
    ps3_prof.tex_evictions++;
}

static void free_textures(bool keep_efb)
{
    int i;

    dev_finish();
    for (i = 0; i < TEX_CACHE; i++) {
        if (tex_cache[i].used && !(keep_efb && tex_cache[i].efb)) {
            tex_free(&tex_cache[i]);
        }
    }
    tex_forget();
}

static void* tex_alloc(u32 size, u32* offset)
{
    void* mem = dev_local_alloc(128, size, offset);

    if (mem == NULL) {
        free_textures(true);
        mem = dev_local_alloc(128, size, offset);
    }
    return mem;
}

// A free entry, not linked; the least recently bound one goes when none is free.
// Lab (texstats): the textures drawn in the last two frames by GX format, palette format and RSX kind: how many,
// and their level-0 RSX bytes.
void gx_rsx_tex_stats(void)
{
    static const u32 per_texel_x2[] = { 8, 1, 2, 4, 4, 4 }; // DEV_TEX_*: bytes a texel, times 2
    u32 key[32], n[32], kb[32], kinds = 0, i, k;

    for (i = 0; i < TEX_CACHE; i++) {
        const TexEntry* e = &tex_cache[i];
        u32 id;

        if (!e->used || e->efb || frame - e->frame > 2) {
            continue;
        }
        id = (e->fmt << 16) | ((e->fmt >= 8 && e->fmt <= 10 ? e->tlut_fmt + 1 : 0) << 8) | e->kind;
        for (k = 0; k < kinds && key[k] != id; k++) {
        }
        if (k == kinds) {
            if (kinds == 32) {
                continue;
            }
            key[kinds] = id;
            n[kinds] = kb[kinds] = 0;
            kinds++;
        }
        n[k]++;
        kb[k] += (e->width * e->height * per_texel_x2[e->kind < 6 ? e->kind : 0] / 2 + 1023) / 1024;
        if (e->kind == DEV_TEX_ARGB8 && e->fmt == TF_CMPR) {
            ps3_log("lab: textures: CMPR as ARGB8: %ux%u, %u levels, at %08x\n", e->width, e->height, e->levels, e->addr);
        }
    }
    for (k = 0; k < kinds; k++) {
        ps3_log("lab: textures: GX format %u, palette %d, RSX kind %u: %u textures, %u KB\n", key[k] >> 16,
                (int) ((key[k] >> 8) & 0xFF) - 1, key[k] & 0xFF, n[k], kb[k]);
    }
}

static TexEntry* tex_slot(void)
{
    TexEntry* pick = NULL;
    int i;

    for (i = 0; i < TEX_CACHE; i++) {
        TexEntry* e = &tex_cache[i];

        if (!e->used) {
            return e;
        }
        // An EFB copy cannot be decoded again from memory: it goes last.
        if (pick == NULL || (pick->efb && !e->efb) || (pick->efb == e->efb && e->frame < pick->frame)) {
            pick = e;
        }
    }
    tex_evict(pick);
    return pick;
}

// False when the texture's data was written since it was hashed.
static bool tex_current(TexEntry* e)
{
    u32 now = ps3_mem_stamp();

    if (e->efb || now == e->stamp) {
        return true;
    }
    if (ps3_mem_written_since(e->addr, e->bytes, e->stamp)) {
        return false;
    }
    e->stamp = now;
    return true;
}

// The hash of n TMEM TLUT entries at byte off, kept until the next TLUT load.
static u32 tlut_hash_at(u32 off, u32 n)
{
    static struct {
        bool ok;
        u32 off, n, loads, hash;
    } memo_tlut[8];
    static int next;
    int i;

    for (i = 0; i < 8; i++) {
        if (memo_tlut[i].ok && memo_tlut[i].off == off && memo_tlut[i].n == n && memo_tlut[i].loads == tlut_loads) {
            return memo_tlut[i].hash;
        }
    }
    i = next;
    next = (next + 1) % 8;
    memo_tlut[i].ok = true;
    memo_tlut[i].off = off;
    memo_tlut[i].n = n;
    memo_tlut[i].loads = tlut_loads;
    memo_tlut[i].hash = hash_words(tmem_tlut + off, n * 2, 2166136261u);
    return memo_tlut[i].hash;
}

static u32 log2u(u32 v)
{
    u32 n = 0;

    while ((1u << n) < v) {
        n++;
    }
    return n;
}

// Single-level power-of-two textures swizzled too (1), or linear as before (0): the debug menu's A/B. The RSX's
// texture cache works on swizzled blocks; a linear texture read minified misses it on most fetches.
static volatile int swizzle_all = 1, swizzle_all_changed;

void gx_rsx_set_swizzle_all(int on)
{
    swizzle_all = on;
    __atomic_store_n(&swizzle_all_changed, 1, __ATOMIC_RELEASE);
}

int gx_rsx_swizzle_all(void)
{
    return swizzle_all;
}

static bool pow2(u32 v)
{
    return v != 0 && (v & (v - 1)) == 0;
}

// CMPR is the GameCube's DXT1: the same blocks, in 8x8 tiles, big-endian, the first texel in the high bits. The RSX reads
// DXT1 itself, at an eighth of the memory traffic of A8R8G8B8 and as much more of the picture in its texture cache. The
// two in-between colours of a block are then at thirds instead of 3/8 and 5/8, as the PC build has them. A texture with
// transparent texels stays decoded: those keep a colour here and are black in DXT1, which filtering brings out as dark
// edges. Returns the bytes in tex_temp, or 0.
static volatile int tex_dxt_on = 1;
static u32 tex_dxts, tex_dxt_not;

void gx_rsx_set_tex_dxt(int on)
{
    tex_dxt_on = on;
    __atomic_store_n(&swizzle_all_changed, 1, __ATOMIC_RELEASE);
}

// The formats with less than 32 bits of content keep one or two bytes a texel (mode 2 of tex_dxt_on: only DXT1).
static u32 tex_kind(const TexEntry* e, const u8* src)
{
    u32 i;

    if (tex_dxt_on != 1) {
        return DEV_TEX_ARGB8;
    }
    switch (e->fmt) {
    case TF_I4:
    case TF_I8:
        return DEV_TEX_I8;
    case TF_IA4:
    case TF_IA8:
        return DEV_TEX_AI8;
    case TF_RGB565:
        return DEV_TEX_RGB565;
    case TF_RGB5A3:
        // The top bit: an opaque texel of 5 bits a colour; without it 4, and an alpha.
        for (i = 0; i < e->bytes; i += 2) {
            if (!(src[i] & 0x80)) {
                return DEV_TEX_ARGB8;
            }
        }
        return DEV_TEX_RGB555;
    default:
        return DEV_TEX_ARGB8;
    }
}

static u32 tex_dxt(const TexEntry* e, const u8* src)
{
    u8* out = (u8*) tex_temp;
    u32 level, total = 0;

    for (level = 0; level < e->levels; level++) {
        u32 w = e->width >> level ? e->width >> level : 1, h = e->height >> level ? e->height >> level : 1;
        u32 bw = (w + 3) / 4, bh = (h + 3) / 4, tx, ty, i, k;

        for (ty = 0; ty < bh; ty += 2) {
            for (tx = 0; tx < bw; tx += 2) {
                for (i = 0; i < 4; i++, src += 8) {
                    u32 x = tx + (i & 1), y = ty + (i >> 1);
                    u8* d = out + (y * bw + x) * 8;

                    if (x >= bw || y >= bh) {
                        continue;
                    }
                    if ((src[0] << 8 | src[1]) <= (src[2] << 8 | src[3])) {
                        for (k = 4; k < 8; k++) {
                            if (src[k] & (src[k] >> 1) & 0x55) {
                                return 0;
                            }
                        }
                    }
                    d[0] = src[1];
                    d[1] = src[0];
                    d[2] = src[3];
                    d[3] = src[2];
                    for (k = 4; k < 8; k++) {
                        u32 b = src[k];

                        b = (b & 0x33) << 2 | ((b >> 2) & 0x33);
                        d[k] = (u8) (b << 4 | b >> 4);
                    }
                }
            }
        }
        out += bw * bh * 8;
        total += bw * bh * 8;
    }
    return total;
}

// Where column x and row y of a swizzled 2^lw x 2^lh image go: at = swz_x[x] | swz_y[y]. The place of each texel worked out
// by itself took 220 ns, and two 512x512 textures new to the view held the picture for 150 ms (hardware, 2026-12-17).
static u32 swz_x[MAX_TEX_SIZE], swz_y[MAX_TEX_SIZE];

static void swz_tables(u32 w, u32 h, u32 lw, u32 lh)
{
    u32 i;

    for (i = 0; i < w; i++) {
        swz_x[i] = tex_swizzle(i, 0, lw, lh);
    }
    for (i = 0; i < h; i++) {
        swz_y[i] = tex_swizzle(0, i, lw, lh);
    }
}

// The formats the RSX has as they are, from the GameCube's tiles straight to their places.
static bool swz_direct(u32 kind, u32 fmt, const u8* src, u32 dst, u32 w, u32 h)
{
    const u32 tw = fmt == TF_I4 || fmt == TF_I8 || fmt == TF_IA4 ? 8 : 4, th = fmt == TF_I4 ? 8 : 4;
    u8* s8 = (u8*) tex_swz + dst;
    u16* s16 = (u16*) tex_swz + dst;
    u32 tx, ty, x, y;

    if (kind == DEV_TEX_ARGB8 || (fmt != TF_I4 && fmt != TF_I8 && fmt != TF_IA4 && fmt != TF_IA8 && fmt != TF_RGB565 &&
                                  fmt != TF_RGB5A3)) {
        return false;
    }
    for (ty = 0; ty < h; ty += th) {
        for (tx = 0; tx < w; tx += tw, src += 32) {
            const u32 xn = w - tx < tw ? w - tx : tw, yn = h - ty < th ? h - ty : th;

            for (y = 0; y < yn; y++) {
                const u32* xt = swz_x + tx;
                const u32 yt = swz_y[ty + y];

                if (tw == 4) {
                    const u16* p = (const u16*) src + 4 * y;

                    for (x = 0; x < xn; x++) {
                        s16[xt[x] | yt] = p[x];
                    }
                } else if (fmt == TF_I8) {
                    const u8* p = src + 8 * y;

                    for (x = 0; x < xn; x++) {
                        s8[xt[x] | yt] = p[x];
                    }
                } else if (fmt == TF_IA4) {
                    const u8* p = src + 8 * y;

                    for (x = 0; x < xn; x++) {
                        s16[xt[x] | yt] = (u16) ((p[x] >> 4) * 0x1100 | (p[x] & 15) * 0x11);
                    }
                } else {
                    const u8* p = src + 4 * y;

                    for (x = 0; x < xn; x++) {
                        s8[xt[x] | yt] = (u8) (((x & 1) ? p[x >> 1] & 15 : p[x >> 1] >> 4) * 0x11);
                    }
                }
            }
        }
    }
    return true;
}

// Decodes and uploads a texture; mipmapped ones are swizzled, and with swizzle_all the single-level power-of-two
// ones too; the others linear (pitch != 0 marks a linear texture).
static bool tex_upload(TexEntry* e, const u8* src, const u8* tlut, u32 tlut_entries)
{
    u32 w = e->width, h = e->height, level, size = 0, x, y;

    if (e->fmt == TF_CMPR && tex_dxt_on && pow2(w) && pow2(h)) {
        size = tex_dxt(e, src);
        tex_dxts += size != 0;
        tex_dxt_not += size == 0;
        if (((tex_dxts + tex_dxt_not) & 127) == 0) {
            ps3_log("backend: compressed textures: %u kept as DXT1, %u with transparency decoded\n", tex_dxts, tex_dxt_not);
        }
    }
    if (size != 0) {
        e->pitch = 0;
        e->kind = DEV_TEX_DXT1;
        e->mem = tex_alloc(size, &e->offset);
        if (e->mem == NULL) {
            return false;
        }
        dev_write_local(e->mem, tex_temp, size);
    } else if (e->levels > 1 || (swizzle_all && pow2(w) && pow2(h))) {
        u32 lw = log2u(w), lh = log2u(h), dst = 0, kind = tex_kind(e, src);

        for (level = 0; level < e->levels; level++) {
            u32 sw = w >> level ? w >> level : 1, sh = h >> level ? h >> level : 1;
            u32 slw = lw > level ? lw - level : 0, slh = lh > level ? lh - level : 0;

            swz_tables(sw, sh, slw, slh);
            if (!swz_direct(kind, e->fmt, src, dst, sw, sh)) {
                // Only A8R8G8B8 is left: tex_kind gives the others to the formats above.
                const u32* p = tex_temp;

                tex_decode(tex_temp, sw * 4, src, e->fmt, sw, sh, tlut, e->tlut_fmt, tlut_entries);
                for (y = 0; y < sh; y++, p += sw) {
                    u32* to = tex_swz + dst;
                    const u32 yt = swz_y[y];

                    for (x = 0; x < sw; x++) {
                        to[swz_x[x] | yt] = p[x];
                    }
                }
            }
#ifdef TEX_SWZ_CHECK
            // Lab: every texel against the slow way.
            {
                static u32 same, differ;
                u32 bad = 0;

                tex_decode(tex_temp, sw * 4, src, e->fmt, sw, sh, tlut, e->tlut_fmt, tlut_entries);
                for (y = 0; y < sh; y++) {
                    for (x = 0; x < sw; x++) {
                        const u32 at = dst + tex_swizzle(x, y, slw, slh), c = tex_temp[y * sw + x];

                        switch (kind) {
                        case DEV_TEX_I8: bad += ((u8*) tex_swz)[at] != (u8) c; break;
                        case DEV_TEX_AI8: bad += ((u16*) tex_swz)[at] != (u16) ((c >> 16 & 0xFF00) | (c & 0xFF)); break;
                        case DEV_TEX_RGB565:
                            bad += ((u16*) tex_swz)[at] != (u16) ((c >> 8 & 0xF800) | (c >> 5 & 0x07E0) | (c >> 3 & 0x1F));
                            break;
                        case DEV_TEX_RGB555:
                            bad += ((u16*) tex_swz)[at] != (u16) (0x8000 | (c >> 9 & 0x7C00) | (c >> 6 & 0x03E0) | (c >> 3 & 0x1F));
                            break;
                        default: bad += tex_swz[at] != c; break;
                        }
                    }
                }
                same += bad == 0;
                differ += bad != 0;
                ps3_log("TEXSWZ %s: fmt %u kind %u %ux%u, %u texels differ (%u same, %u differ)\n", bad == 0 ? "same" : "DIFFERS",
                        e->fmt, kind, sw, sh, bad, same, differ);
            }
#endif
            dst += sw * sh;
            src += tex_size(e->fmt, sw, sh);
        }
        size = kind == DEV_TEX_ARGB8 ? dst * 4 : kind == DEV_TEX_I8 ? (dst + 3) & ~3u : (dst * 2 + 3) & ~3u;
        e->kind = (u8) kind;
        e->pitch = 0;
        e->mem = tex_alloc(size, &e->offset);
        if (e->mem == NULL) {
            return false;
        }
        dev_write_local(e->mem, tex_swz, size);
    } else {
        // Linear textures keep a 64-byte aligned pitch.
        e->pitch = (w * 4 + 63) & ~63u;
        tex_decode(tex_temp, e->pitch, src, e->fmt, w, h, tlut, e->tlut_fmt, tlut_entries);
        e->mem = tex_alloc(e->pitch * h, &e->offset);
        if (e->mem == NULL) {
            return false;
        }
        dev_write_local(e->mem, tex_temp, e->pitch * h);
        size = e->pitch * h;
    }
    stats.texture_uploads++;
    ps3_prof.upload_bytes += size;
    return true;
}

static TexEntry* find_efb_texture(u32 addr, u32 w, u32 h)
{
    s16 i;

    for (i = tex_bucket[tex_bucket_of(addr)]; i >= 0; i = tex_cache[i].next) {
        TexEntry* e = &tex_cache[i];

        if (e->efb && e->addr == addr && e->width == w && e->height == h) {
            return e;
        }
    }
    return NULL;
}

// The entry for this data at addr; with check, only one whose data is unwritten since, else one of that hash.
static TexEntry* find_texture(u32 addr, u32 fmt, u32 w, u32 h, u32 levels, u32 tlut_fmt, u32 tlut_hash, bool check,
                              u32 hash)
{
    s16 i;

    for (i = tex_bucket[tex_bucket_of(addr)]; i >= 0; i = tex_cache[i].next) {
        TexEntry* t = &tex_cache[i];

        if (!t->efb && t->addr == addr && t->fmt == fmt && t->width == w && t->height == h && t->levels == levels &&
            t->tlut_hash == tlut_hash && t->tlut_fmt == tlut_fmt && (check ? tex_current(t) : t->hash == hash)) {
            return t;
        }
    }
    return NULL;
}

// Data rewritten in place (animated textures) leaves a version per content: past TEX_VERSIONS the oldest goes.
static void tex_limit_versions(u32 addr, u32 fmt, u32 w, u32 h, u32 levels, u32 tlut_fmt)
{
    TexEntry* oldest = NULL;
    int n = 0;
    s16 i;

    for (i = tex_bucket[tex_bucket_of(addr)]; i >= 0; i = tex_cache[i].next) {
        TexEntry* t = &tex_cache[i];

        if (!t->efb && t->addr == addr && t->fmt == fmt && t->width == w && t->height == h && t->levels == levels &&
            t->tlut_fmt == tlut_fmt)
        {
            n++;
            oldest = oldest == NULL || t->frame < oldest->frame ? t : oldest;
        }
    }
    if (n >= TEX_VERSIONS) {
        tex_evict(oldest);
    }
}

// An EFB copy read as a colour index texture (the maps: an R8 copy drawn as C8 with a palette). Every channel of
// the copy holds the index scaled to 0..1; a pass looks each one up in the TLUT, decoded as an N x 1 texture, and
// draws the colours into a texture of the copy's size. All on the RSX: no readback of the copy.
#define CI_MARK 0xFFFFFFE0u
static const VtxLayout* bound_layout;
#define CI_OUT_FMT 0x100u
#define CI_PAL_FMT 0x101u

static const FpEntry* ci_program(u32 n)
{
    static FpEntry progs[2];
    static bool built[2];
    int k = n == 16 ? 0 : 1, c, slots;
    FpProg* p = &fp_scratch;
    FpSrc z = fp_t(0, NULL);

    if (built[k]) {
        return &progs[k];
    }
    fp_init(p);
    fp_tex(p, 1, 0, 0);
    // The index i = r * (n - 1); its palette texel's centre (i + 0.5) / n.
    c = fp_const(p, (float) (n - 1) / (float) n, 0.5f / (float) n, 0.5f, 0.0f);
    fp_op(p, FOP_MAD, 2, 1, false, fp_t(1, "xxxx"), fp_c(c, "xxxx"), fp_c(c, "yyyy"));
    fp_op(p, FOP_MOV, 2, 2, false, fp_c(c, "zzzz"), z, z);
    fp_tex_t(p, 3, 2, 1);
    fp_op(p, FOP_MOV, FP_OUT, 0xF, false, fp_t(3, NULL), z, z);
    slots = fp_end(p);
    if (p->err != 0 || fp_build(&progs[k], slots) == NULL) {
        return NULL;
    }
    built[k] = true;
    return &progs[k];
}

// A marker entry (CI_MARK address, fmt) that no texture load finds; tag tells its owner.
static bool ci_entry_ok(s16 idx1, u32 fmt, u32 tag)
{
    const TexEntry* e = idx1 > 0 ? &tex_cache[idx1 - 1] : NULL;

    return e != NULL && e->used && !e->efb && e->addr == CI_MARK && e->fmt == fmt && e->hash == tag;
}

static TexEntry* efb_ci_texture(const GpState* s, TexEntry* efb, u32 fmt, const u8* tlut, u32 tlut_fmt,
                                u32 tlut_entries, u32 tlut_hash)
{
    static const float clip[4][2] = { { -1, 1 }, { 1, 1 }, { 1, -1 }, { -1, -1 } };
    static u8 idx[32 * 32];
    u32 n = fmt == TF_C4 ? 16 : 256, tag = (u32) (efb - tex_cache) + 1, b, x, io;
    u32 w = efb->tex_w != 0 ? efb->tex_w : efb->width, h = efb->tex_h != 0 ? efb->tex_h : efb->height;
    float scale[4] = { w * 0.5f, h * -0.5f, 0.5f, 0.0f };
    float offset[4] = { w * 0.5f, h * 0.5f, 0.5f, 0.0f };
    const FpEntry* fp = ci_program(n);
    VpEntry* saved_vp = (VpEntry*) vp_current;
    const FpEntry* saved_fp = fp_current;
    TexEntry *out, *pal;
    DevTarget t;
    DevTexture dt;
    CopyVertex* q;
    int i;

    if (fp == NULL || fmt == TF_C14X2) {
        return NULL;
    }
    out = ci_entry_ok(efb->ci_out, CI_OUT_FMT, tag) ? &tex_cache[efb->ci_out - 1] : NULL;
    if (out != NULL && efb->ci_seq == efb->copy_seq && efb->ci_fmt == fmt && efb->ci_tlut_hash == tlut_hash) {
        return out;
    }
    if (out == NULL) {
        out = tex_slot();
        memset(out, 0, sizeof(*out));
        out->addr = CI_MARK;
        out->fmt = CI_OUT_FMT;
        out->hash = tag;
        out->width = efb->width;
        out->height = efb->height;
        out->tex_w = w;
        out->tex_h = h;
        out->levels = 1;
        out->pitch = (w * 4 + 63) & ~63u;
        out->mem = tex_alloc(out->pitch * h, &out->offset);
        if (out->mem == NULL) {
            return NULL;
        }
        out->used = true;
        tex_link(out);
        efb->ci_out = (s16) (out - tex_cache) + 1;
    }
    out->frame = frame;
    // The palette: index image 0..n-1 (one row of 8-texel blocks), decoded with the TLUT.
    memset(idx, 0, sizeof(idx));
    for (b = 0; b < n / 8; b++) {
        for (x = 0; x < 8; x++) {
            u32 v = b * 8 + x;

            if (fmt == TF_C4) {
                idx[b * 32 + x / 2] |= (x & 1) ? v : v << 4;
            } else {
                idx[b * 32 + x] = (u8) v;
            }
        }
    }
    pal = tex_slot();
    memset(pal, 0, sizeof(*pal));
    pal->addr = CI_MARK;
    pal->fmt = fmt;
    pal->width = n;
    pal->height = 1;
    pal->levels = 1;
    pal->tlut_fmt = tlut_fmt;
    if (!tex_upload(pal, idx, tlut, tlut_entries)) {
        return NULL;
    }
    pal->fmt = CI_PAL_FMT;
    pal->hash = tag;
    pal->used = true;
    pal->frame = frame;
    tex_link(pal);
    if (!ci_entry_ok(efb->ci_out, CI_OUT_FMT, tag)) {
        // The palette's slot was the output's.
        return NULL;
    }

    q = dev_ring_alloc(4 * sizeof(CopyVertex), &io);
    if (q == NULL) {
        return NULL;
    }
    for (i = 0; i < 4; i++) {
        q[i].pos[0] = clip[i][0];
        q[i].pos[1] = clip[i][1];
        q[i].pos[2] = 0.5f;
        q[i].pos[3] = 1.0f;
        q[i].tc[0] = (i == 1 || i == 2) ? 1.0f : 0.0f;
        q[i].tc[1] = i >= 2 ? 1.0f : 0.0f;
    }
    dev_barrier();
    memset(&t, 0, sizeof(t));
    t.color_offset = out->offset;
    t.color_pitch = out->pitch;
    t.width = (u16) w;
    t.height = (u16) h;
    dev_target(&t);
    efb_bound = false;
    dev_viewport(scale, offset);
    dev_scissor(0, 0, w, h);
    dev_depth(false, DEV_FUNC_NEVER + 7, false);
    dev_blend(false, DEV_ONE, DEV_ZERO, DEV_EQ_ADD);
    dev_alpha_test(false, 0, 0);
    dev_color_mask(true, true);
    dev_cull(false, false);
    memset(&dt, 0, sizeof(dt));
    dt.offset = efb->offset;
    dt.pitch = efb->pitch;
    dt.width = (u16) w;
    dt.height = (u16) h;
    dt.levels = 1;
    dt.wrap_s = dt.wrap_t = DEV_WRAP_CLAMP;
    dt.min_filter = dt.mag_filter = DEV_FILTER_NEAREST;
    dev_texture(0, &dt);
    dt.offset = pal->offset;
    dt.pitch = pal->pitch;
    dt.swizzled = pal->pitch == 0;
    dt.width = (u16) n;
    dt.height = 1;
    dev_texture(1, &dt);
    use_vp(&copy_vp);
    use_fp(fp);
    for (i = 0; i < 16; i++) {
        dev_attrib(i, 0, 0, 0, VTX_F32);
    }
    dev_attrib(VA_POS, io, sizeof(CopyVertex), 4, VTX_F32);
    dev_attrib(VA_TEX0, io + 16, sizeof(CopyVertex), 2, VTX_F32);
    dev_draw(DEV_PRIM_QUADS, 4);
    dev_barrier();
    stats.efb_copies++;

    // The draw being set up had its state, programs and earlier units bound: all again.
    efb->ci_seq = efb->copy_seq;
    efb->ci_fmt = fmt;
    efb->ci_tlut_hash = tlut_hash;
    bound_layout = NULL;
    apply_state(s);
    if (saved_vp != NULL) {
        use_vp(saved_vp);
    }
    if (saved_fp != NULL) {
        use_fp(saved_fp);
    }
    for (i = 0; i < 8; i++) {
        if (bound[i] != NULL) {
            ((TexEntry*) bound[i])->frame = frame;
        }
        bound[i] = NULL;
    }
    // bind_textures starts over, binding the units before this one again.
    tex_frees++;
    // The palette goes once the RSX is done with it: the next tex_slot takes it (an old frame) first.
    pal->frame = frame;
    return out;
}

// The texture on GX map unit, from its BP registers; NULL when it cannot be read.
static TexEntry* tex_get(const GpState* s, int unit, DevTexture* d)
{
    static const u8 ids[5][8] = {
        { 0x80, 0x81, 0x82, 0x83, 0xA0, 0xA1, 0xA2, 0xA3 }, { 0x84, 0x85, 0x86, 0x87, 0xA4, 0xA5, 0xA6, 0xA7 },
        { 0x88, 0x89, 0x8A, 0x8B, 0xA8, 0xA9, 0xAA, 0xAB }, { 0x94, 0x95, 0x96, 0x97, 0xB4, 0xB5, 0xB6, 0xB7 },
        { 0x98, 0x99, 0x9A, 0x9B, 0xB8, 0xB9, 0xBA, 0xBB },
    };
    static const u8 wrap[4] = { DEV_WRAP_CLAMP, DEV_WRAP_REPEAT, DEV_WRAP_MIRROR, DEV_WRAP_CLAMP };
    u32 mode0 = s->bp[ids[0][unit]], mode1 = s->bp[ids[1][unit]], image0 = s->bp[ids[2][unit]];
    u32 addr = (s->bp[ids[3][unit]] & 0xFFFFFF) << 5, tlut_reg = s->bp[ids[4][unit]];
    u32 w = (image0 & 0x3FF) + 1, h = ((image0 >> 10) & 0x3FF) + 1, fmt = (image0 >> 20) & 0xF;
    u32 minf = (mode0 >> 5) & 7, maxlod = (mode1 >> 8) & 0xFF, levels = 1, hash = 0, tlut_hash = 0, tlut_fmt = 0;
    u32 tlut_entries = 0, stamp = 0, i;
    uint64_t t_hash = 0, t_up;
    const u8* tlut = NULL;
    const u8* src;
    TexEntry* e;
    bool mip = (minf & 3) != 0 && maxlod > 0;

    TexEntry* efb = NULL;

    e = find_efb_texture(addr, w, h);
    if (e != NULL) {
        e->copy_read = true;
    }
    if (e != NULL && tex_is_ci(fmt) && fmt != TF_C14X2) {
        efb = e;
        e = NULL;
    }
    if (e == NULL) {
        u32 size, maxlevels;

        if (tex_size(fmt, w, h) == 0 || w > MAX_TEX_SIZE || h > MAX_TEX_SIZE) {
            unsupported(U_TEX_FORMAT, "a texture format");
            return NULL;
        }
        maxlevels = log2u(w > h ? w : h) + 1;
        if (mip && efb == NULL && (w & (w - 1)) == 0 && (h & (h - 1)) == 0) {
            levels = maxlod / 16 + 1;
            levels = levels > maxlevels ? maxlevels : levels;
        }
        size = 0;
        for (i = 0; i < levels; i++) {
            size += tex_size(fmt, w >> i ? w >> i : 1, h >> i ? h >> i : 1);
        }
        src = efb != NULL ? NULL : OSPhysicalToCached(addr);
        if (efb == NULL && src == NULL) {
            return NULL;
        }
        if (tex_is_ci(fmt)) {
            u32 off = (tlut_reg & 0x3FF) << 9;

            tlut_fmt = (tlut_reg >> 10) & 3;
            tlut_entries = fmt == TF_C4 ? 16 : fmt == TF_C8 ? 256 : 16384;
            if (off + tlut_entries * 2 > sizeof(tmem_tlut)) {
                tlut_entries = (sizeof(tmem_tlut) - off) / 2;
            }
            tlut = tmem_tlut + off;
            tlut_hash = tlut_hash_at(off, tlut_entries);
        }
        if (efb != NULL) {
            e = efb_ci_texture(s, efb, fmt, tlut, tlut_fmt, tlut_entries, tlut_hash);
            if (e == NULL) {
                return NULL;
            }
        } else {
            e = find_texture(addr, fmt, w, h, levels, tlut_fmt, tlut_hash, true, 0);
        }
        if (e == NULL && efb == NULL) {
            // Written since, or new: the data is hashed, and an entry with that hash is current again.
            stamp = ps3_mem_stamp();
            t_hash = ps3_prof_now();
            hash = tex_hash(src, size);
            t_hash = ps3_prof_now() - t_hash;
            e = find_texture(addr, fmt, w, h, levels, tlut_fmt, tlut_hash, false, hash);
            if (e != NULL) {
                e->stamp = stamp;
            }
            ps3_prof.tex_hashes++;
        }
        if (e == NULL) {
            tex_limit_versions(addr, fmt, w, h, levels, tlut_fmt);
            e = tex_slot();
            memset(e, 0, sizeof(*e));
            e->addr = addr;
            e->fmt = fmt;
            e->width = w;
            e->height = h;
            e->levels = levels;
            e->bytes = size;
            e->hash = hash;
            e->stamp = stamp;
            e->tlut_hash = tlut_hash;
            e->tlut_fmt = tlut_fmt;
            t_up = ps3_prof_now();
            if (!tex_upload(e, src, tlut, tlut_entries)) {
                return NULL;
            }
            if (ps3_opt_texdump != 0 && w == (u32) ps3_opt_texdump && h == (u32) ps3_opt_texdump && size <= 256) {
                // Lab: the GX bytes and the decoded ARGB8 texels of small square textures.
                static char hx[2 * 1024 + 1];
                u32 k, n = w * h;

                for (k = 0; k < size; k++) {
                    snprintf(hx + 2 * k, 3, "%02x", src[k]);
                }
                ps3_log("TEXDUMP addr %08x fmt %u %ux%u kind %u tlut %u: raw %s\n", addr, fmt, w, h, e->kind, tlut_fmt, hx);
                tex_decode(tex_temp, w * 4, src, fmt, w, h, tlut, tlut_fmt, tlut_entries);
                for (k = 0; k < n && k < 256; k++) {
                    snprintf(hx + 8 * k, 9, "%08x", tex_temp[k]);
                }
                ps3_log("TEXDUMP addr %08x argb %s\n", addr, hx);
            }
            {
                extern volatile int ps3_opt_longframe;

                if (ps3_opt_longframe < 100) {
                    ps3_log("TEXUP fmt %u %ux%u levels %u kind %u pitch %u: hash %u us, convert %u us\n", fmt, w, h, levels, e->kind,
                            e->pitch, (u32) (t_hash * 10 / 798), (u32) ((ps3_prof_now() - t_up) * 10 / 798));
                }
            }
            e->used = true;
            tex_link(e);
            stats.textures++;
            if (ps3_opt_gpuprof > 1 && fmt == 5 && w == 32 && h == 32) {
                u32 set = 0;

                for (i = 0; i < size; i++) {
                    set += src[i] != 0;
                }
                ps3_log("TEXDIAG unit %d addr %08x mode0 %06x mode1 %06x levels %u size %u bytes set %u, first %02x%02x%02x%02x, alpha test %06x\n",
                        unit, addr, mode0, mode1, levels, size, set, src[0], src[1], src[2], src[3], s->bp[0xF3]);
            }
        }
    }
    e->frame = frame;
    memset(d, 0, sizeof(*d));
    d->offset = e->offset;
    d->pitch = e->pitch;
    d->width = (u16) (e->tex_w != 0 ? e->tex_w : e->width);
    d->height = (u16) (e->tex_h != 0 ? e->tex_h : e->height);
    d->levels = (u8) e->levels;
    d->swizzled = e->pitch == 0;
    d->kind = e->kind;
    d->wrap_s = wrap[mode0 & 3];
    d->wrap_t = wrap[(mode0 >> 2) & 3];
    d->mag_filter = (mode0 >> 4) & 1 ? DEV_FILTER_LINEAR : DEV_FILTER_NEAREST;
    if (e->levels > 1) {
        static const u8 mins[8] = { DEV_FILTER_NEAREST, DEV_FILTER_NEAREST_MIP_NEAREST, DEV_FILTER_NEAREST_MIP_LINEAR,
                                    DEV_FILTER_NEAREST, DEV_FILTER_LINEAR, DEV_FILTER_LINEAR_MIP_NEAREST,
                                    DEV_FILTER_LINEAR_MIP_LINEAR, DEV_FILTER_LINEAR };
        d->min_filter = mins[minf];
    } else {
        d->min_filter = (minf & 4) ? DEV_FILTER_LINEAR : DEV_FILTER_NEAREST;
    }
    // GX LODs are in 1/16, the bias in 1/32: both to 4.8.
    d->min_lod = (u16) ((mode1 & 0xFF) << 4);
    d->max_lod = (u16) ((e->levels - 1) << 8);
    if (((mode1 >> 8) & 0xFF) << 4 < d->max_lod) {
        d->max_lod = (u16) (((mode1 >> 8) & 0xFF) << 4);
    }
    d->lod_bias = (s16) ((s8) ((mode0 >> 9) & 0xFF) * 8);
    return e;
}

#ifdef GX_TCACHE_CHECK
// Check build (host): textures bind at each draw, and each one's data must still have the hash it was cached with.
static void tex_check(const TexEntry* e)
{
    static u32 checks, errors, logged, last;
    const u8* src = OSPhysicalToCached(e->addr);

    if (e->efb || src == NULL) {
        return;
    }
    if (tex_hash(src, e->bytes) != e->hash && ++errors != 0 && e->addr != last && logged++ < 200) {
        last = e->addr;
        ps3_log("tcache check: texture %08x (%ux%u format %u) drawn with changed data\n", e->addr, e->width,
                e->height, e->fmt);
    }
    if (++checks % 1000000 == 0) {
        ps3_log("tcache check: %u textures drawn, %u with changed data\n", checks, errors);
    }
}
#endif

// A/B: a white 16x16 texture with d's sampling, in place of a fighter's shadow copy; made at the first use.
static const DevTexture* white_for(const DevTexture* d)
{
    static DevTexture w;
    static u32 texels[16 * 16], off;
    static bool made;

    if (!made) {
        void* mem = dev_local_alloc(128, sizeof(texels), &off);

        if (mem == NULL) {
            return d;
        }
        memset(texels, 0xFF, sizeof(texels));
        dev_write_local(mem, texels, sizeof(texels));
        made = true;
    }
    w = *d;
    w.offset = off;
    w.pitch = 64;
    w.width = w.height = 16;
    w.levels = 1;
    w.swizzled = 0;
    return &w;
}

// GX map unit's BP register k: mode 0, mode 1, image 0, image 3, TLUT.
static u32 tex_reg(const GpState* s, int unit, int k)
{
    static const u8 base[2] = { 0x80, 0xA0 };
    static const u8 off[5] = { 0x00, 0x04, 0x08, 0x14, 0x18 };

    return s->bp[base[unit >> 2] + off[k] + (unit & 3)];
}

#ifdef GX_TCACHE_CHECK
// dev_texture calls by bind_textures.
static u32 tex_binds;
#endif

// The last bind_textures: a unit reads an EFB copy made in the frame being recorded (twin_mark tells the SPU).
static bool draw_reads_copy;

// Returns the units the config samples.
static u32 bind_textures(const GpState* s, const TevConfig* cfg)
{
    bool used[8] = { false };
    u32 frees = tex_frees, restarts = 0, mask = 0;
    int i, k;

    for (i = 0; i < cfg->nstages; i++) {
        if (cfg->st[i].tex >= 0) {
            used[cfg->st[i].tex] = true;
            mask |= 1u << cfg->st[i].tex;
        }
        if (cfg->st[i].ind_on && cfg->st[i].ind_stage < cfg->nind) {
            used[cfg->ind_tex[cfg->st[i].ind_stage]] = true;
            mask |= 1u << cfg->ind_tex[cfg->st[i].ind_stage];
        }
    }
    for (i = 0; i < 8; i++) {
        u32 regs[5];
        bool same;

        if (!used[i]) {
            continue;
        }
        for (k = 0; k < 5; k++) {
            regs[k] = tex_reg(s, i, k);
        }
        same = tex_memo[i].e != NULL && tex_memo[i].tlut_loads == tlut_loads &&
               memcmp(tex_memo[i].regs, regs, sizeof(regs)) == 0 && tex_current(tex_memo[i].e);
        if (!same) {
            tex_memo[i].e = tex_get(s, i, &tex_memo[i].d);
            if (tex_memo[i].e == NULL) {
                // The unit is off: it samples black.
                ps3_prof.tex_failures++;
            }
            memcpy(tex_memo[i].regs, regs, sizeof(regs));
            tex_memo[i].tlut_loads = tlut_loads;
            if (tex_frees != frees && restarts++ < 4) {
                // The lookup freed textures, maybe ones bound for earlier units: all of them again.
                frees = tex_frees;
                i = -1;
                continue;
            }
        }
        if (tex_memo[i].e != NULL) {
            tex_memo[i].e->frame = frame;
            tex_memo[i].e->copy_read = true;
#ifdef GX_TCACHE_CHECK
            tex_check(tex_memo[i].e);
#endif
        }
        if (!same || !textures_bound || bound[i] != tex_memo[i].e) {
            const TexEntry* e = tex_memo[i].e;
            const DevTexture* d = e != NULL ? &tex_memo[i].d : NULL;

            if (draw_ab & 256) {
                dev_barrier();
            }
            // A/B: the fighters' shadows (lbshadow.c's 256x256 EFB copies) sample white.
            if ((draw_ab & 262144) && e != NULL && e->efb && e->width == 256 && e->height == 256) {
                d = white_for(d);
            }
#ifdef GX_TCACHE_CHECK
            tex_binds++;
#endif
            dev_texture(i, d);
            tex_bind(i, e);
        }
    }
    // Past the last restart, a free emptied bound[]: the units count as unbound.
    textures_bound = tex_frees == frees;
    draw_reads_copy = false;
    for (i = 0; i < 8; i++) {
        const TexEntry* e = tex_memo[i].e;

        if (used[i] && e != NULL && e->efb && e->copy_cur == twin.cur) {
            draw_reads_copy = true;
        }
    }
    return mask;
}

// The used units' texture registers as at the last bind_textures.
static bool tex_regs_same(const GpState* s)
{
    u32 used = memo.tex_used;
    int i, k;

    for (i = 0; used != 0; i++, used >>= 1) {
        if (used & 1) {
            for (k = 0; k < 5; k++) {
                if (memo.tex_regs[i][k] != tex_reg(s, i, k)) {
                    return false;
                }
            }
        }
    }
    return true;
}

// Draws

static u32 prim_type(int prim)
{
    static const u8 types[8] = { DEV_PRIM_QUADS, DEV_PRIM_QUADS, DEV_PRIM_TRIANGLES, DEV_PRIM_TRIANGLE_STRIP,
                                 DEV_PRIM_TRIANGLE_FAN, DEV_PRIM_LINES, DEV_PRIM_LINE_STRIP, DEV_PRIM_POINTS };
    return types[prim & 7];
}

// The RSX family of GX primitive prim: batches draw triangles, lines or points.
static u32 prim_family(int prim)
{
    return prim <= GP_TRIANGLE_FAN ? DEV_PRIM_TRIANGLES : prim == GP_POINTS ? DEV_PRIM_POINTS : DEV_PRIM_LINES;
}

// Indices of count vertices of GX primitive prim in its family.
static u32 index_count(int prim, u32 count)
{
    switch (prim) {
    case GP_QUADS:
    case GP_QUADS2:
        return count / 4 * 6;
    case GP_TRIANGLES:
        return count / 3 * 3;
    case GP_TRIANGLE_STRIP:
    case GP_TRIANGLE_FAN:
        return count >= 3 ? 3 * (count - 2) : 0;
    case GP_LINES:
        return count / 2 * 2;
    case GP_LINE_STRIP:
        return count >= 2 ? 2 * (count - 1) : 0;
    default:
        return count;
    }
}

// The triangles as the RSX splits quads, strips and fans: each keeps the facing it had.
static void put_indices(u16* d, int prim, u32 b, u32 count)
{
    u32 i, n;

    switch (prim) {
    case GP_QUADS:
    case GP_QUADS2:
        for (i = 0; i + 3 < count; i += 4, d += 6) {
            d[0] = (u16) (b + i);
            d[1] = (u16) (b + i + 1);
            d[2] = (u16) (b + i + 2);
            d[3] = (u16) (b + i);
            d[4] = (u16) (b + i + 2);
            d[5] = (u16) (b + i + 3);
        }
        break;
    case GP_TRIANGLE_STRIP:
        // Odd triangles swap their first two vertices.
        for (i = 0; i + 2 < count; i++, d += 3) {
            d[0] = (u16) (b + i + (i & 1));
            d[1] = (u16) (b + i + 1 - (i & 1));
            d[2] = (u16) (b + i + 2);
        }
        break;
    case GP_TRIANGLE_FAN:
        for (i = 1; i + 1 < count; i++, d += 3) {
            d[0] = (u16) b;
            d[1] = (u16) (b + i);
            d[2] = (u16) (b + i + 1);
        }
        break;
    case GP_LINE_STRIP:
        for (i = 0; i + 1 < count; i++, d += 2) {
            d[0] = (u16) (b + i);
            d[1] = (u16) (b + i + 1);
        }
        break;
    default:
        // Triangles, lines and points in order, whole primitives only.
        n = index_count(prim, count);
        for (i = 0; i < n; i++) {
            d[i] = (u16) (b + i);
        }
        break;
    }
}

// The layout of the RSX's vertex bindings; NULL after a copy or present pass bound its own.
static const VtxLayout* bound_layout;

#ifdef GX_ATTRIB_CHECK
// Check build (host): after each bind the device's registers must hold what the old per-slot dev_attrib calls set.
static void attrib_check(const VtxLayout* l, u32 io)
{
    static u32 checks, errors;
    u32 format[16], offset[16], i;

    dev_debug_attribs(format, offset);
    checks++;
    for (i = 0; i < 16; i++) {
        bool on = (l->attrs >> i) & 1;
        u32 a = on ? io + l->attr[i].offset : 0, f = VTX_F32, o;

        // As librsx's rsxBindVertexArrayAttrib encodes dev_attrib's arguments.
        if (on) {
            f = (u32) (u8) l->out_size << 8 | (u32) (u8) l->attr[i].count << 4 | (u8) l->attr[i].type;
        }
        o = (a & ~DEV_LOCAL) | ((a & DEV_LOCAL) ? 0 : 1u << 31);
        if (format[i] != f || offset[i] != o) {
            if (errors++ < 20) {
                ps3_log("attrib check: bind %u slot %u: %08x %08x against %08x %08x\n", checks, i, format[i],
                        offset[i], f, o);
            }
            break;
        }
    }
    if (checks % 100000 == 0) {
        ps3_log("attrib check: %u binds, %u differ\n", checks, errors);
    }
}
#endif

static void bind_attribs(const VtxLayout* l, u32 io)
{
    u32 i;

    // A/B: the RSX finishes its draws before the vertex format changes (offsets change at nearly every draw).
    if ((ps3_diag.gx_ab & 32768) && l != bound_layout) {
        dev_barrier();
    }
    bound_layout = l;
    if (!(ps3_diag.gx_ab & 67108864)) {
        dev_attribs(layout_attribs[l - layouts].format, layout_attribs[l - layouts].offset, io, l->attrs);
    } else {
        // A/B: a librsx call per slot.
        for (i = 0; i < 16; i++) {
            if ((l->attrs >> i) & 1) {
                dev_attrib((int) i, io + l->attr[i].offset, l->out_size, l->attr[i].count, l->attr[i].type);
            } else {
                dev_attrib((int) i, 0, 0, 0, VTX_F32);
            }
        }
    }
#ifdef GX_ATTRIB_CHECK
    attrib_check(l, io);
#endif
}

// A/B after an RSX draw (diag.h): the PPE waits for it (8); the RSX waits for its own backend after every draw (16),
// after cached list draws (4096) or after ring draws (8192); or the commands go to the RSX at once (32).
static void after_rsx_draw(bool cached)
{
    unsigned ab = ps3_diag.gx_ab;

    if (ab & 8) {
        dev_finish();
    } else if ((ab & 16) || (ab & (cached ? 4096u : 8192u))) {
        dev_barrier();
    } else if (ab & 32) {
        dev_flush();
    }
}

// RSX draws since the last display copy, and the display copies so far (GX frames).
static u32 frame_draws, gx_frame;

// A/B: each RSX draw of a frame lies 2 depth steps nearer than the one before, so a later draw wins a near tie, as
// GX's equal depths with "less or equal" do. Called before each RSX draw of the GX draws.
static void before_rsx_draw(void)
{
    static bool on;

    if (ps3_diag.gx_ab & 1048576) {
        dev_depth_bias(-2.0f * (float) frame_draws);
        on = true;
    } else if (on) {
        dev_depth_bias(0.0f);
        on = false;
    }
    frame_draws++;
}

// The grass: thousands of crossed sheets whose blades the alpha test cuts out. The test comes after the pixel program, so
// the RSX shaded every sheet behind the blades too. Such a draw goes twice: first the depth alone, with a program that
// only reads the texture; then the colours of just the pixels in front. The first pass's program, or NULL for one pass.
#define CUTOUT_MIN 600
static bool cutout_alpha(const GpState* s)
{
    return ((s->bp[0x41] >> 4) & 1) && efb_has_alpha(s);
}

static const FpEntry* cutout_of(const GpState* s, u32 nidx)
{
    const u32 z = s->bp[0x40], c = s->bp[0x41], at = s->bp[0xF3];

    if (!(ps3_opt_cutout > 2 ? tri_ab : ps3_opt_cutout) || nidx < CUTOUT_MIN || memo.f == NULL || (s->bp[0x7F] & 0xFF) != 0) {
        return NULL;
    }
    // Nearer or equal wins and writes its depth; not mixed; an alpha test.
    if ((z & 0x1F) != 0x17 || (c & 3) != 0 || (c & (1u << 11)) || !(c & 8) || (((at >> 16) & 7) == 7 && ((at >> 19) & 7) == 7)) {
        return NULL;
    }
    return cutout_program(memo.f);
}

static void cutout_first(const FpEntry* cut)
{
    use_fp(cut);
    dev_color_mask(false, false);
}

static void cutout_second(bool alpha)
{
    use_fp(memo.f);
    dev_color_mask(true, alpha);
    // "Nearer or equal" again, not "equal": the RSX skips no hidden pixel by that. The clear texels of the sheet in front
    // are nearer than the depth behind them, so the alpha test stays; without a depth write it costs no early rejection.
    dev_depth(true, DEV_FUNC_NEVER + 3, false);
    // The next draw sets its state again.
    memo.state_ok = false;
    ps3_cutouts++;
}

// The depth of field's blur (GXPs3Mark 5 .. 6, m_Do_graphic.cpp drawDepth2): one full-screen draw whose alpha comes
// from its depth texture on unit 0, and a pixel it does not pass changes nothing. The same draw onto a corner the size
// of that texture (one pixel a texel), nothing written, passes pixels when any part of the screen is far enough; when it
// passes none the RSX skips the full-screen draw itself (conditional rendering, no waiting on the PPU).
// lab: 2 also counts how often it skips; 3 checks without skipping: "missed" counts pictures the corner passed nothing
// but the full draw passed pixels (must stay 0).
volatile int ps3_opt_dofskip = 0;
#define DOF_SLOT 600 // stamp slots 600..607 (the in-between picture's 856..863)
static bool dof_armed;
static u32 dof_round, dof_slot, dof_w, dof_h;
static struct { u32 rounds, empty, missed, missed_px, over; } dof_ck;

static void dof_check_read(void)
{
    // The slots of 3 rounds ago, both pictures: done by now (the RSX is at most a frame behind).
    u32 r, k;

    if (dof_round < 3) {
        return;
    }
    r = dof_round - 3;
    for (k = 0; k < 2; k++) {
        const u32 at = DOF_SLOT + 2 * (r % 4) + (k ? 256 : 0);
        const u32 q = dev_stamp_pixels(at), drawn = dev_stamp_pixels(at + 1) - q;

        dof_ck.rounds++;
        dof_ck.empty += q == 0;
        if (ps3_opt_dofskip == 3) {
            dof_ck.missed += q == 0 && drawn != 0;
            dof_ck.missed_px += q == 0 ? drawn : 0;
            dof_ck.over += q != 0 && drawn == 0;
        }
    }
    if (dof_ck.rounds >= 240) {
        ps3_log("lab: blur check: %u pictures, %u with nothing far, missed %u (%u px), corner passed but screen not %u, corner %ux%u\n",
                dof_ck.rounds, dof_ck.empty, dof_ck.missed, dof_ck.missed_px, dof_ck.over, dof_w, dof_h);
        memset(&dof_ck, 0, sizeof(dof_ck));
    }
}

// Before the blur's own draw: true if the counting draw is to go first (the caller draws, then dof_after_query).
static bool dof_query(void)
{
    u32 w, h;

    if (!dof_armed || ps3_opt_dofskip == 0) {
        return false;
    }
    dev_texture_size(0, &w, &h);
    if (w == 0 || h == 0) {
        return false;
    }
    if (ps3_opt_dofskip >= 2) {
        dof_check_read();
    }
    dof_slot = DOF_SLOT + 2 * (dof_round % 4);
    dof_w = w;
    dof_h = h;
    dev_pixel_count_start();
    dev_depth_count(true);
    dev_view_small(w, h);
    return true;
}

static void dof_after_query(void)
{
    dev_stamp(dof_slot);
    dev_view_again();
    // The full draw is counted only in the lab's modes.
    if (ps3_opt_dofskip < 2) {
        dev_depth_count(false);
    }
    if (ps3_opt_dofskip != 3) {
        dev_render_if(dof_slot);
    }
}

static void dof_after_draw(void)
{
    if (ps3_opt_dofskip >= 2) {
        dev_stamp(dof_slot + 1);
        dev_depth_count(false);
    }
    if (ps3_opt_dofskip != 3) {
        dev_render_always();
    }
    dof_round++;
}

// Sends the open batch. Each backend call that sends other RSX commands, or waits for the RSX, calls it first.
static void batch_flush(void)
{
    bool dof;
    u32 at;

    if (!batch.open) {
        return;
    }
    batch.open = false;
    at = (batch.verts * batch.l->out_size + 15) & ~15u;
    if (batch.nidx == 0) {
        dev_ring_commit(0);
        return;
    }
    memcpy(batch.base + at, batch_idx, batch.nidx * 2);
    dev_ring_commit(at + batch.nidx * 2);
    bind_attribs(batch.l, batch.io);
    before_rsx_draw();
    if (batch.cut != NULL && batch.nidx >= CUTOUT_MIN) {
        cutout_first(batch.cut);
        dev_draw_indexed(batch.family, batch.io + at, batch.nidx);
        stats.rsx_draws++;
        cutout_second(batch.cut_alpha);
    }
    dof = batch.cut == NULL && dof_query();
    if (dof) {
        dev_draw_indexed(batch.family, batch.io + at, batch.nidx);
        dof_after_query();
    }
    dev_draw_indexed(batch.family, batch.io + at, batch.nidx);
    if (dof) {
        dof_after_draw();
    }
    stats.rsx_draws++;
    after_rsx_draw(false);
}

static bool batch_open(const GpState* s, const VtxLayout* l, int vat, u32 count, u32 family, u32 nidx)
{
    batch.base = dev_ring_reserve(count * l->out_size + 16 + nidx * 2, &batch.avail, &batch.io);
    if (batch.base == NULL) {
        return false;
    }
    batch.open = true;
    batch.family = family;
    batch.writes = s->writes;
    batch.vat = vat;
    batch.l = l;
    batch.verts = 0;
    batch.nidx = 0;
    batch.cut = family == DEV_PRIM_TRIANGLES ? cutout_of(s, CUTOUT_MIN) : NULL;
    batch.cut_alpha = cutout_alpha(s);
    return true;
}

// False when the draw does not fit in the open batch.
// Where the vertex work goes (ps3/reference_gx.c logs and clears it): 0 cache conversions, 1 draws too large for a
// batch, 2 draws added to batches, 3 cached lists drawn; time, vertices, count.
uint64_t ps3_vtx_ticks[4];
u32 ps3_vtx_verts[4], ps3_vtx_count[4];
// Of the conversions: lists that were in the cache before and went stale.
u32 ps3_vtx_stale, ps3_vtx_stale_verts;
#define VTX_PATH(i, t0, n) \
    do { ps3_vtx_ticks[i] += ps3_prof_now() - (t0); ps3_vtx_verts[i] += (n); ps3_vtx_count[i]++; } while (0)

// Solid level draws: all, mixing with what is behind, without depth; sky draws: all, writing depth.
volatile int ps3_opt_vtx_split = 1; // lab A/B: 0 converts draws over one SPU entry on the PPU, as before

// A draw's vertices into out (16-byte aligned) on the vertex SPU, in as many entries as it takes: one entry holds
// 16 KB, and a whole draw over that (the grass: one draw of tens of thousands of vertices) went to the PPU.
static bool put_vertices(const VtxLayout* l, const GpState* s, const u8* data, u32 count, u8* out)
{
    // Room for the header and the layout and array blocks; a multiple of 16 vertices keeps each piece's output
    // on a 16-byte line.
    u32 room = VX_MAX_ENTRY - sizeof(VxEntry) - sizeof(VxLayoutBlock) - sizeof(VxArraysBlock) - VX_ENTRY_ALIGN;
    u32 per = (room / (l->in_size != 0 ? l->in_size : 1)) & ~15u, at = 0;

    if (!ps3_opt_vtx_split || count <= per || per == 0) {
        return vx_submit(l, s, data, count, out) || vtx_convert(l, s, data, count, out);
    }
    while (at < count) {
        u32 n = count - at < per ? count - at : per;
        const u8* in = data + at * l->in_size;
        u8* o = out + at * l->out_size;

        if (!vx_submit(l, s, in, n, o) && !vtx_convert(l, s, in, n, o)) {
            return false;
        }
        at += n;
    }
    return true;
}

static bool batch_add(const GpState* s, int prim, u32 count, const u8* data, u32 nidx)
{
    // The SPU writes whole 16-byte lines: each draw's vertices start on one, the vertices between go unused.
    u32 first = vx_align(batch.verts, batch.l->out_size), verts = first + count, total = batch.nidx + nidx;
    u8* out = batch.base + first * batch.l->out_size;

    if (verts > BATCH_VERTICES || total > BATCH_INDICES ||
        ((verts * batch.l->out_size + 15) & ~15u) + total * 2 > batch.avail) {
        return false;
    }
    uint64_t path_t = ps3_prof_now();
    if (!put_vertices(batch.l, s, data, count, out)) {
        stats.dropped_draws++;
        return true;
    }
    put_indices(batch_idx + batch.nidx, prim, first, count);
    VTX_PATH(2, path_t, count);
    batch.verts = verts;
    batch.nidx = total;
    return true;
}

// Lights whose colour adds nothing: bits 0-7 RGB black, 8-15 alpha 0 (XF light colour word at 0x603 + 16 n).
volatile int ps3_opt_blacklights = 1; // lab: 0 keeps every enabled light in the vertex programs
static u32 black_lights(const GpState* s)
{
    u32 m = 0, li;

    for (li = 0; li < 8; li++) {
        const u32 w = s->xf_mem[0x603 + li * 16];

        m |= ((w & 0xFFFFFF00u) == 0 ? 1u : 0u) << li;
        m |= ((w & 0xFFu) == 0 ? 0x100u : 0u) << li;
    }
    return m;
}

// An XF channel control word without the lights of mask m (lights 0-3 in bits 2-5, 4-7 in bits 11-14).
static u32 drop_lights(u32 r, u32 m)
{
    return r & ~(((m & 0xFu) << 2) | (((m >> 4) & 0xFu) << 11));
}

// Colour channel 0 of large lit draws on the vertex SPU (vtx_light.h): the grass is tens of thousands of vertices with
// 7 spot lights, 215 vertex program instructions each on the RSX. The RSX gets the lit colour as the vertex colour
// (4 floats where the normal and the vertex colour were) and a program with lighting off.
volatile int ps3_opt_spulight = 1; // lab: 0 lights every draw on the RSX
static u32 s_lit_chan[2]; // XF colour 0 and alpha 0 control of the lit draw
static VxLightBlock lit_block;
static VtxLayout lit_layout;
static bool draw_lit;
static bool lit_allowed; // set by draw() only: cached lists keep the vertices they converted
static u32 lit_draws, lit_verts, lit_ppe; // since the last report

// Whether the draw qualifies: one colour channel, lit, spot or no attenuation, no matrix indices in the vertex, float
// position and normal with its RGBA8 colour right after the normal, no texgen from the normal.
static bool lit_check(const GpState* s, const VtxLayout* l, int prim, u32 count)
{
    const VxlChan c = vxl_chan(s->xf_regs[0x0E] & 0x7FFF), a = vxl_chan(s->xf_regs[0x10] & 0x7FFF);
    const u32 ntg = s->xf_regs[0x3F] & 0xF, nrm = l->attr[VA_NRM].offset;
    u32 i;

    if (!lit_allowed || !ps3_opt_spulight || count < 1024 || prim >= GP_LINES || (s->xf_regs[0x09] & 3) != 1 || !vx_running()) {
        return false;
    }
    if (!((c.enable && c.mask) || (a.enable && a.mask)) || (c.enable && c.mask && c.attn == VXL_ATTN_SPEC) ||
        (a.enable && a.mask && a.attn == VXL_ATTN_SPEC)) {
        return false;
    }
    if ((l->attrs & ((1u << VA_MIDX_A) | (1u << VA_MIDX_B))) || !l->pos3 || !((l->attrs >> VA_POS) & 1) ||
        !((l->attrs >> VA_NRM) & 1) || !((l->attrs >> VA_COL0) & 1)) {
        return false;
    }
    if (l->attr[VA_POS].type != VTX_F32 || l->attr[VA_POS].count != 3 || l->attr[VA_NRM].type != VTX_F32 ||
        l->attr[VA_NRM].count != 3 || l->attr[VA_COL0].type != VTX_U8_NORM || l->attr[VA_COL0].count != 4 ||
        l->attr[VA_COL0].offset != nrm + 12 || (nrm & 3) != 0) {
        return false;
    }
    for (i = 0; i < ntg && i < 8; i++) {
        const u32 info = s->xf_regs[0x40 + i], row = (info >> 7) & 0x1F;

        if (((info >> 4) & 7) == 1 || (((info >> 4) & 7) == 0 && (row == 1 || row == 3 || row == 4))) {
            return false;
        }
    }
    return true;
}

// The block for the draw, from the constants just uploaded, and its layout for the RSX.
static void lit_fill(const VtxLayout* l)
{
    const int a0 = (int) vc[C_MIDX][0];
    int i;

    memset(&lit_block, 0, sizeof(lit_block));
    for (i = 0; i < 3; i++) {
        memcpy(lit_block.mtx[i], vc[C_MTX + a0 + i], 16);
        memcpy(lit_block.nrm[i], vc[C_NRM + a0 + i], 16);
    }
    memcpy(lit_block.amb, vc[C_CHAN], 16);
    memcpy(lit_block.mat, vc[C_CHAN + 2], 16);
    memcpy(lit_block.light, vc[C_LIGHT], sizeof(lit_block.light));
    lit_block.dq_pos = vc[C_DQ][0];
    lit_block.dq_nrm = vc[C_DQ][1];
    lit_block.chan_c = (u32) (s_lit_chan[0]);
    lit_block.chan_a = (u32) (s_lit_chan[1]);
    lit_block.pos_off = l->attr[VA_POS].offset;
    lit_block.nrm_off = l->attr[VA_NRM].offset;
    lit_block.col_off = l->attr[VA_COL0].offset;
    lit_block.has_col = 1;
    lit_layout = *l;
    lit_layout.attrs &= (u16) ~(1u << VA_NRM);
    lit_layout.attr[VA_COL0].offset = l->attr[VA_NRM].offset;
    lit_layout.attr[VA_COL0].type = VTX_F32;
    lit_layout.attr[VA_COL0].count = 4;
}

// A lit draw: its vertices on the vertex SPU with the lighting, in as many entries as it takes (else the PPE).
static void draw_lit_direct(const GpState* s, const VtxLayout* l, int prim, u32 count, const u8* data)
{
    u32 io, room = VX_MAX_ENTRY - sizeof(VxEntry) - sizeof(VxLayoutBlock) - sizeof(VxArraysBlock) - sizeof(VxLightBlock) -
                   VX_ENTRY_ALIGN;
    u32 per = (room / (l->in_size != 0 ? l->in_size : 1)) & ~15u, at = 0, k;
    u32 format[16], offset[16];
    u8* out = dev_ring_alloc(count * l->out_size, &io);
    uint64_t path_t = ps3_prof_now();

    if (out == NULL || per == 0) {
        stats.dropped_draws++;
        return;
    }
    vx_set_light(ps3_opt_spulight == 2 ? NULL : &lit_block); // lab: 2 times the path without the lighting math
    while (at < count) {
        u32 n = count - at < per ? count - at : per;
        const u8* in = data + at * l->in_size;
        u8* o = out + at * l->out_size;

        if (!vx_submit(l, s, in, n, o)) {
            if (!vtx_convert(l, s, in, n, o)) {
                vx_set_light(NULL);
                stats.dropped_draws++;
                return;
            }
            for (k = 0; k < n; k++) {
                vtx_light_vertex(&lit_block, o + k * l->out_size);
            }
            lit_ppe += n;
        }
        at += n;
    }
    vx_set_light(NULL);
    VTX_PATH(1, path_t, count);
    for (k = 0; k < 16; k++) {
        const bool on = (lit_layout.attrs >> k) & 1;

        format[k] = on ? dev_attrib_format(lit_layout.out_size, lit_layout.attr[k].count, lit_layout.attr[k].type)
                       : dev_attrib_format(0, 0, VTX_F32);
        offset[k] = on ? lit_layout.attr[k].offset : 0;
    }
    bound_layout = NULL;
    dev_attribs(format, offset, io, lit_layout.attrs);
    before_rsx_draw();
    dev_draw(prim_type(prim), count);
    stats.rsx_draws++;
    after_rsx_draw(false);
    lit_draws++;
    lit_verts += count;
}

// A draw too large for a batch, as it is.
static void draw_direct(const GpState* s, const VtxLayout* l, int prim, u32 count, const u8* data)
{
    const FpEntry* cut;
    u32 io;
    u8* out = dev_ring_alloc(count * l->out_size, &io);
    uint64_t path_t = ps3_prof_now();

    if (out == NULL || !(ps3_opt_vtx_split ? put_vertices(l, s, data, count, out) : vtx_convert(l, s, data, count, out))) {
        stats.dropped_draws++;
        return;
    }
    VTX_PATH(1, path_t, count);
    bind_attribs(l, io);
    before_rsx_draw();
    if (prim == GP_TRIANGLES && (cut = cutout_of(s, count)) != NULL) {
        cutout_first(cut);
        dev_draw(prim_type(prim), count);
        stats.rsx_draws++;
        cutout_second(cutout_alpha(s));
    }
    dev_draw(prim_type(prim), count);
    stats.rsx_draws++;
    after_rsx_draw(false);
}


// The layout of VAT vat under the current VCD, kept while VCD and VAT stay.
static VtxLayout* current_layout(const GpState* s, int vat)
{
    if (!memo.layout_ok || memo.layout_cp != s->cp_gen || memo.layout_vat != vat) {
        memo.layout = get_layout(s, vat);
        memo.layout_cp = s->cp_gen;
        memo.layout_vat = vat;
        memo.layout_ok = true;
        memo.consts_ok = false;
    }
    return memo.layout;
}

// The RSX state of a draw that does not join the open batch: programs, raster state, constants, textures. Its
// layout, or NULL when the draw is not drawn (the caller counts it as dropped).
// The texcoord offsets of a point or line draw, for the TEV config: TCO_* << 16 | the divisor << 8 | the texcoords
// that take it (SU_SSIZE point and line offset bits). 0 when none.
static u32 tex_offsets(const GpState* s, int prim)
{
    static const u8 divisor[8] = { 0, 16, 8, 4, 2, 1, 1, 1 };
    u32 lp = s->bp[0x22], kind, d, mask = 0, bit, i;

    if (prim == GP_POINTS) {
        kind = TCO_POINT;
        d = divisor[(lp >> 19) & 7];
        bit = 19;
    } else if (prim == GP_LINES || prim == GP_LINE_STRIP) {
        kind = TCO_LINE;
        d = divisor[(lp >> 16) & 7];
        bit = 18;
    } else {
        return 0;
    }
    for (i = 0; i < 8; i++) {
        mask |= ((s->bp[0x30 + 2 * i] >> bit) & 1) << i;
    }
    return d == 0 || mask == 0 ? 0 : kind << 16 | d << 8 | mask;
}

static const VtxLayout* draw_setup(GpState* s, int prim, int vat, u32 count, uint64_t* t)
{
    VtxLayout* l;
    const FpEntry* f;
    VpEntry* v;
    XfKey key;
    u32 numtexgens = s->xf_regs[0x3F] & 0xF, stamp, tex_ab, tco;
    bool tev_hit, tex_hit, reused = true, nospec, olddepth;
    u32 black;
    int i, k;

    draw_ab = ps3_diag.gx_ab;

    cloud_step(s, true);
    l = current_layout(s, vat);
    if (!(l->attrs & (1u << VA_POS)) || (((s->bp[0x00] >> 14) & 3) == 3 && prim <= 4)) {
        return NULL;
    }
    numtexgens = numtexgens > 8 ? 8 : numtexgens;
    ps3_diag.gp_site = "draw: TEV";
    tco = tex_offsets(s, prim);
    if (fog_current(s)) {
        memo.tev_ok = false;
    }
    tev_hit = memo.tev_ok && memo.tev_gen == s->tev_gen && memo.tev_tco == tco &&
              (!memo.tev_ind || tev_sizes_same(s));
    if (!tev_hit) {
        reused = false;
        tev_setup(s, numtexgens, tco);
    }
    ind_draws += memo.tev_ind;
#ifdef GX_TEV_CHECK
    if (memo.tev_ok) {
        tev_check(s, numtexgens, tco);
    }
#endif
    f = memo.f;
    ps3_prof_lap(PROF_DRAW_TEV, t);
    ps3_diag.gp_site = "draw: XF";
    nospec = (draw_ab & 2048) != 0;
    olddepth = (draw_ab & 4194304) != 0;
    draw_lit = lit_check(s, l, prim, count);
    black = ps3_opt_blacklights ? black_lights(s) : 0;
    if (draw_lit) {
        s_lit_chan[0] = s->xf_regs[0x0E] & 0x7FFF;
        s_lit_chan[1] = s->xf_regs[0x10] & 0x7FFF;
    }
    if (!memo.vp_ok || memo.vp_xf != s->xf_gen || memo.vp_attrs != l->attrs || memo.vp_pos3 != l->pos3 ||
        memo.vp_tev != memo.tev_mask || memo.vp_nospec != nospec || memo.vp_olddepth != olddepth ||
        memo.vp_lit != draw_lit || memo.vp_black != black) {
        reused = false;
        xf_make_key(s, draw_lit ? (u16) (l->attrs & ~(1u << VA_NRM)) : l->attrs, l->pos3, memo.tev_mask, &key);
        key.old_depth = olddepth;
        // Lights adding nothing leave the program: RGB black ones from the colour channels, alpha 0 ones from the
        // alpha channels (GX adds attenuation times 0).
        for (i = 0; i < 2; i++) {
            key.chan[i] = drop_lights(key.chan[i], black & 0xFF);
            key.chan[2 + i] = drop_lights(key.chan[2 + i], black >> 8);
        }
        if (draw_lit) {
            // The colour comes lit: channel 0 unlit, its material the vertex colour.
            key.chan[0] = 1;
            key.chan[2] = 1;
        }
        if (nospec) {
            // A/B: specular channels (attenuation on, spot off) light nothing and give their ambient colour.
            for (i = 0; i < 4; i++) {
                if (((key.chan[i] >> 9) & 3) == 1) {
                    key.chan[i] &= ~0x783Cu;
                }
            }
        }
        memo.v = vp_get(&key);
        memo.vp_ok = memo.v != NULL;
        memo.vp_xf = s->xf_gen;
        memo.vp_attrs = l->attrs;
        memo.vp_pos3 = l->pos3;
        memo.vp_tev = memo.tev_mask;
        memo.vp_nospec = nospec;
        memo.vp_olddepth = olddepth;
        memo.vp_lit = draw_lit;
        memo.vp_black = black;
    }
    v = memo.v;
    ps3_prof_lap(PROF_DRAW_XF, t);
    ps3_diag.gp_site = "draw: state";
    if (ps3_opt_gpuprof && ps3_opt_gpudraws == (int) (s->bp[0x7E] & 0x7F) && f != NULL &&
        gp_draw_no++ - gp_draw_from < GP_DRAWS) {
        const u32 fr = gp_frame % GP_FRAMES, n = gp_marks[fr].n;
        u32 units = 0;

        for (i = 0; i < f->cfg.nstages; i++) {
            units |= f->cfg.st[i].tex >= 0 ? 1u << f->cfg.st[i].tex : 0;
        }

        if (gp_draw_no - 1 == gp_draw_from) {
            dev_pixel_count_start(); // (something between the flip and here turns it off)
        }
        stage_to(128 + (n & 127));
        if (n < GP_MARKS) {
            gp_draw[fr][n].verts = (u32) (f - fp_cache);
            gp_draw[fr][n].no = gp_draw_no - 1;
            gp_draw[fr][n].instrs = f->words / 4;
            gp_draw[fr][n].blend = s->bp[0x41] & 0xFFFFF;
            gp_draw[fr][n].z = s->bp[0x40] & 0x1F;
            gp_draw[fr][n].tex = units;
            gp_draw[fr][n].count = count;
            gp_draw[fr][n].mode = s->bp[0x80]; // texture 0's wrap, filters, LOD bias
            gp_draw[fr][n].ras = s->bp[0] >> 14 & 3; // culled sides
            gp_draw[fr][n].atest = s->bp[0xF3] & 0xFFFFFF; // alpha compare: refs, functions, logic
            gp_draw[fr][n].tev[0] = s->bp[0xC0] & 0xFFFFFF; // lab: the first two stages' colour and alpha settings, swap/konst 0
            gp_draw[fr][n].tev[1] = s->bp[0xC1] & 0xFFFFFF;
            gp_draw[fr][n].tev[2] = s->bp[0xC2] & 0xFFFFFF;
            gp_draw[fr][n].tev[3] = s->bp[0xC3] & 0xFFFFFF;
            gp_draw[fr][n].tev[4] = s->bp[0x00] & 0xFFFFFF;
            gp_draw[fr][n].tev[5] = s->bp[0xF6] & 0xFFFFFF;
            gp_draw[fr][n].vpn = v->n;
            gp_draw[fr][n].chan = v->key.chan[0];
            {
                // Lab: the lights of colour 0 (XF light colour word at 0x603 + 16 n).
                u32 off = 0, li;

                for (li = 0; li < 8; li++) {
                    if (s->xf_mem[0x603 + li * 16] == 0) {
                        off |= 1u << li;
                    }
                    if ((s->xf_mem[0x603 + li * 16] & 0xFFFFFF00u) == 0) {
                        off |= 0x100u << li; // RGB black
                    }
                }
                gp_draw[fr][n].lightsoff = off;
            }
            for (i = 0; i < 4; i++) {
                const u32 im = s->bp[0x88 + i];

                gp_draw[fr][n].tw[i] = (units >> i) & 1 ? (im & 0x3FF) + 1 : 0;
                gp_draw[fr][n].th[i] = (units >> i) & 1 ? ((im >> 10) & 0x3FF) + 1 : 0;
            }
        }
    } else {
        stage_to(s->bp[0x7E] & 0x7F);
    }
    if (f == NULL || v == NULL) {
        return NULL;
    }
    // The viewport's depth follows the program's depth output (apply_state). Other BP or XF writes keep the state.
    if (!memo.state_ok || memo.state_olddepth != olddepth ||
        ((memo.state_bp != s->bp_gen || memo.state_xf != s->xf_gen) && !state_same(s))) {
        reused = false;
        memo.state_pass = apply_state(s);
        state_save(s);
        memo.state_olddepth = olddepth;
        memo.state_ok = true;
    }
#ifdef GX_STATE_CHECK
    else if (memo.state_bp != s->bp_gen || memo.state_xf != s->xf_gen) {
        state_check(s);
    }
#endif
    memo.state_bp = s->bp_gen;
    memo.state_xf = s->xf_gen;
    // What would make drawing the sky after the level differ from before it: level draws that mix with what is
    // behind them, or leave no depth (the sky would cover them), and sky draws that write depth.
    if ((s->bp[0x7F] & 0xFF) != 0) {
        u32 z = s->bp[0x40], c = s->bp[0x41];
        bool mixes = (c & (1u << 11)) || ((c & 1) && ((c >> 5) & 7) != 0);

        if ((s->bp[0x7F] & 0xFF) == 1) {
            ps3_phase_count[0]++;
            ps3_phase_count[1] += mixes;
            ps3_phase_count[2] += (z & 0x11) != 0x11 && ((c >> 3) & 1);
        } else if ((s->bp[0x7F] & 0xFF) == 2) {
            ps3_phase_count[3]++;
            ps3_phase_count[4] += (z & 0x11) == 0x11;
        }
    }
    if (!memo.state_pass) {
        return NULL;
    }
    if (reused) {
        ps3_prof.state_reuses++;
    }
    ps3_prof_lap(PROF_DRAW_STATE, t);
    ps3_diag.gp_site = "draw: constants";
    twin_mark(s, v, f, prim);
    update_constants(s, l, memo.tev, memo.tev_mask);
    if (draw_lit) {
        lit_fill(l);
    }
    ps3_prof_lap(PROF_DRAW_CONST, t);
    ps3_diag.gp_site = "draw: programs and textures";
    use_vp(v);
    if ((s->bp[0x7F] & 0xFF) == 3 && depth_program() != NULL) {
        // Depth only: no pixel program to speak of and no textures.
        use_fp(depth_program());
        ps3_prof_lap(PROF_DRAW_TEX, t);
        return l;
    }
    use_fp(f);
    dev_point_sprite(prim == GP_POINTS && (tco >> 16) == TCO_POINT);
    // The textures are checked again after a write to their registers, a TLUT load or a memory write
    // (bind_textures).
    stamp = ps3_mem_stamp();
    tex_ab = draw_ab & (256 | 262144);
    tex_hit = memo.tex_ok && textures_bound && memo.tex_stamp == stamp && memo.tex_tluts == tlut_loads &&
              memo.tex_ab == tex_ab && (memo.tex_bp == s->bp_gen || tex_regs_same(s));
#ifdef GX_TCACHE_CHECK
    {
        // Check build: the textures bind at each draw; where the memo keeps them, nothing may change.
        static u32 kept, errors;
        const TexEntry* was[8];
        u32 binds = tex_binds;

        memcpy(was, bound, sizeof(was));
        memo.tex_used = bind_textures(s, &f->cfg);
        if (tex_hit && (tex_binds != binds || memcmp(was, bound, sizeof(was)) != 0) && errors++ < 20) {
            ps3_log("tcache check: kept bindings %u changed\n", kept);
        }
        if (tex_hit && ++kept % 100000 == 0) {
            ps3_log("tcache check: %u kept bindings, %u changed\n", kept, errors);
        }
        tex_hit = false;
    }
#endif
    if (!tex_hit) {
#ifndef GX_TCACHE_CHECK
        memo.tex_used = bind_textures(s, &f->cfg);
#endif
        for (i = 0; i < 8; i++) {
            if ((memo.tex_used >> i) & 1) {
                for (k = 0; k < 5; k++) {
                    memo.tex_regs[i][k] = tex_reg(s, i, k);
                }
            }
        }
        memo.tex_stamp = stamp;
        memo.tex_tluts = tlut_loads;
        memo.tex_ab = tex_ab;
        // A free after bind_textures' last pass cleared bound[]: bind again at the next draw.
        memo.tex_ok = textures_bound;
    }
    memo.tex_bp = s->bp_gen;
    ps3_prof_lap(PROF_DRAW_TEX, t);
    if (trace_left != 0) {
        trace_left--;
        ps3_log("backend: draw %u prim %d vat %d count %u attrs %#x size %u vp %u fp %u\n", stats.draws, prim,
                vat, count, l->attrs, l->out_size, v->n, f->offset);
    }
    return l;
}

static void draw(GpState* s, int prim, int vat, u32 count, const u8* data)
{
    const VtxLayout* l;
    u32 family = prim_family(prim), nidx = index_count(prim, count);
    uint64_t t0 = ps3_prof_now(), t = t0;

    stats.draws++;
    stats.vertices += count;
    if (nidx == 0) {
        return;
    }
    ps3_diag.gp_draw = stats.draws;
    if (batch.open && batch.writes == s->writes && batch.vat == vat && batch.family == family &&
        !(ps3_diag.gx_ab & 1)) {
        ps3_diag.gp_site = "draw: batch";
        ps3_prof.batched++;
        if (!batch_add(s, prim, count, data, nidx)) {
            // The reservation is full: the batch so far goes, the state stays for the next one.
            const VtxLayout* bl = batch.l;

            batch_flush();
            if (!memo.state_ok) {
                apply_state(s); // a cut-out draw left its second pass's
            }
            if (!batch_open(s, bl, vat, count, family, nidx) || !batch_add(s, prim, count, data, nidx)) {
                stats.dropped_draws++;
            }
        }
        ps3_prof_lap(PROF_DRAW_VTX, &t);
        ps3_prof.ticks[PROF_DRAW] += t - t0;
        return;
    }
    batch_flush();
    lit_allowed = true;
    l = draw_setup(s, prim, vat, count, &t);
    lit_allowed = false;
    if (l == NULL) {
        stats.dropped_draws++;
        return;
    }
    ps3_diag.gp_site = "draw: vertices";
    if (draw_lit) {
        draw_lit_direct(s, l, prim, count, data);
    } else if (count > BATCH_VERTICES || nidx > BATCH_INDICES || (ps3_diag.gx_ab & 1)) {
        draw_direct(s, l, prim, count, data);
    } else if (!batch_open(s, l, vat, count, family, nidx) || !batch_add(s, prim, count, data, nidx)) {
        stats.dropped_draws++;
    }
    ps3_prof_lap(PROF_DRAW_VTX, &t);
    ps3_prof.ticks[PROF_DRAW] += t - t0;
}

// Display list cache

// The vertices and indices of a display list made only of draws, converted once into local memory and drawn from
// there while the list, its arrays and the state they were read with stay. The memory is a ring: the oldest go.
#define VC_HEAP (16u << 20)
#define VC_ENTRIES 4096
#define VC_BUCKETS 4096
// Fountain of Dreams' star field is one list of 1,852 point draws.
#define VC_MAX_DRAWS 4096
// The largest entry: vertices, then indices.
#define VC_STAGE (1u << 20)

typedef struct VcEntry {
    u32 paddr, size;
    // used: the slot is taken; linked: in its hash chain. A stale cached entry keeps its slot until its heap
    // space goes.
    bool used, linked;
    // false: a list run as commands (other commands, several VATs or families, too large)
    bool cached;
    u8 vat, prim;
    u32 family;
    // The arrays the vertices were converted with (the rest of that state is in its VcKey).
    u16 arrays;
    u32 base[VTX_ARRAYS];
    u8 stride[VTX_ARRAYS];
    // The physical bytes read from each array, and the ps3_mem_stamp they were read at.
    u32 read_at[VTX_ARRAYS], read_len[VTX_ARRAYS];
    u32 stamp;
    // Of the list and the array bytes it read, when converted (opt vchash): a page write that left them as they
    // were does not make the entry stale.
    uint64_t hash;
    // Local memory: off from the heap start, the indices at off + idx_at.
    u32 off, bytes, idx_at;
    u32 nidx, ndraws, nverts;
    u32 frame; // last drawn in this frame
    // Its positions and indices in main memory, for the culling SPU (0: none), good while cull_gen is the arena's;
    // and the culled index list of the last draw, for the same matrices in the same frame.
    u32 cull_pos, cull_idx, cull_gen;
    u32 cull_frame, cull_io;
    float cull_face, cull_m[3][4];
    // The flicker detector's GX frame and draw count of this list in it.
    u32 watch_frame;
    u16 watch_occ;
} VcEntry;

static VcEntry vc_entries[VC_ENTRIES];
// What vc_find compares of each entry, apart, so a chain walk reads a few lines. The VAT words and default matrix
// indices only as far as the conversion read them (vc_masks).
typedef struct VcKey {
    u32 paddr, size, vcd_lo, vcd_hi;
    u32 vat_a, vat_b, vat_c, mtx_a, mtx_b;
    s32 next; // hash chain
    bool cached;
    u8 vat;
} VcKey;
static VcKey vc_keys[VC_ENTRIES];
static s32 vc_bucket[VC_BUCKETS];
static s32 vc_free[VC_ENTRIES];
static u32 vc_nfree;
// The entries in the heap, oldest first.
static s32 vc_order[VC_ENTRIES];
static u32 vc_order_first, vc_order_count;
// The first vc_dropped entries of the order are out of their chains already (vc_retire).
static u32 vc_dropped;
static void* vc_mem;
static u32 vc_mem_off, vc_head;
static u8* vc_stage;
static GpListDraw vc_draws[VC_MAX_DRAWS];

static u32 vc_hash(u32 paddr, u32 size)
{
    return ((paddr >> 5) ^ (size * 2654435761u)) % VC_BUCKETS;
}

static void vc_reset(void)
{
    u32 i;

    for (i = 0; i < VC_BUCKETS; i++) {
        vc_bucket[i] = -1;
    }
    for (i = 0; i < VC_ENTRIES; i++) {
        vc_entries[i].used = false;
        vc_free[i] = (s32) (VC_ENTRIES - 1 - i);
    }
    vc_nfree = VC_ENTRIES;
    vc_order_first = vc_order_count = vc_dropped = 0;
    vc_head = 0;
}

// ---- Triangle culling on an SPU (ps3/spu/job_cull.c) -------------------------------------------------------------
volatile int ps3_opt_cull = 2; // 0 off, 1 the solid level only, 2 every cached list
#define CULL_ARENA (5u << 20)
#define CULL_MIN_IDX 150
static u8* cull_arena;
static u32 cull_at, cull_gen = 1, cull_seq, cull_rebuilt_frame, cull_rebuilt;
u32 ps3_cull_draws, ps3_cull_resets;

// Before anything goes to the RSX: the index lists it will read must be written.
static void cull_drain(void)
{
    if (cull_seq != 0) {
        ps3_spujob_wait(SPUQ_GP, cull_seq);
        cull_seq = 0;
    }
}

static void flush_jobs(void)
{
    vx_drain();
    cull_drain();
}

// Keeps what the culling needs of the list just converted into vc_stage.
static void cull_keep(VcEntry* e, const VtxLayout* l, u32 idx_at)
{
    u32 size = e->nverts * 16 + ((e->nidx * 2 + 15) & ~15u), i;
    const u8* p = vc_stage + l->attr[VA_POS].offset;
    float* d;

    e->cull_pos = 0;
    if (cull_arena == NULL || e->family != DEV_PRIM_TRIANGLES || e->nidx < CULL_MIN_IDX || e->nverts > CULL_MAX_VERTS ||
        (l->attrs & (1u << VA_MIDX_A)) || (l->attr[VA_POS].type != VTX_F32 && l->attr[VA_POS].type != VTX_S16)) {
        return;
    }
    if (cull_at + size > CULL_ARENA) {
        // Full: it starts again, and the lists drawn from now on are kept again as they come (call_list).
        cull_drain();
        cull_gen++;
        cull_at = 0;
        ps3_cull_resets++;
    }
    d = (float*) (cull_arena + cull_at);
    e->cull_pos = (u32) (uintptr_t) d;
    for (i = 0; i < e->nverts; i++, p += l->out_size, d += 4) {
        if (l->attr[VA_POS].type == VTX_F32) {
            memcpy(d, p, l->pos3 ? 12 : 8);
            d[0] *= l->dq[0];
            d[1] *= l->dq[0];
        } else {
            s16 v[3] = { 0, 0, 0 };

            memcpy(v, p, l->pos3 ? 6 : 4);
            d[0] = (float) v[0] * l->dq[0];
            d[1] = (float) v[1] * l->dq[0];
            d[2] = (float) v[2];
        }
        d[2] = l->pos3 ? d[2] * l->dq[0] : 0.0f;
        d[3] = 1.0f;
    }
    e->cull_idx = e->cull_pos + e->nverts * 16;
    memcpy((void*) (uintptr_t) e->cull_idx, vc_stage + idx_at, e->nidx * 2);
    e->cull_gen = cull_gen;
    cull_at += size;
}

// The index list for this draw of e, culled: its ring offset, or 0 to draw the whole list. The constants of the draw
// are up to date in vc.
static u32 cull_draw(const GpState* s, VcEntry* e)
{
    static CullJob jobs[2 * SPUJOB_RING];
    static u32 next;
    u32 phase = s->bp[0x7F] & 0xFF, cull = (s->bp[0x00] >> 14) & 3, io, seq;
    const float (*eye)[4] = (const float (*)[4]) vc[C_MTX + (int) vc[C_MIDX][0]];
    float m[3][4], m2[3][4], face;
    bool two = false;
    SpuJob job;
    CullJob* j;
    void* out;
    int r, k;

    if (ps3_opt_cull == 0 || e->cull_pos == 0 || e->cull_gen != cull_gen || (ps3_opt_cull == 1 && phase != 1 && phase != 3)) {
        return 0;
    }
    for (r = 0; r < 3; r++) {
        const float* p = vc[C_PROJ + (r == 2 ? 3 : r)];

        for (k = 0; k < 4; k++) {
            m[r][k] = p[0] * eye[0][k] + p[1] * eye[1][k] + p[2] * eye[2][k] + (k == 3 ? p[3] : 0.0f);
        }
    }
    // GX front faces are clockwise on the screen: a negative determinant with y up. A mirrored viewport turns them.
    face = cull == 1 ? 1.0f : cull == 2 ? -1.0f : 0.0f;
    if (u2f(s->xf_regs[0x1A]) * u2f(s->xf_regs[0x1B]) > 0.0f) {
        face = -face;
    }
    if (twin.half_ok && dev_capturing() && vc[C_PROJ + 3][2] == -1.0f) {
        // Half way to the last camera, as spu/twin.c places it.
        float h[3][4];

        for (r = 0; r < 3; r++) {
            for (k = 0; k < 4; k++) {
                h[r][k] = twin.half[r][0] * eye[0][k] + twin.half[r][1] * eye[1][k] + twin.half[r][2] * eye[2][k] +
                          (k == 3 ? twin.half[r][3] : 0.0f);
            }
        }
        for (r = 0; r < 3; r++) {
            const float* p = vc[C_PROJ + (r == 2 ? 3 : r)];

            for (k = 0; k < 4; k++) {
                m2[r][k] = p[0] * h[0][k] + p[1] * h[1][k] + p[2] * h[2][k] + (k == 3 ? p[3] : 0.0f);
            }
        }
        two = true;
    }
    if (e->cull_frame == gx_frame && e->cull_io != 0 && e->cull_face == face && memcmp(e->cull_m, m, sizeof(m)) == 0) {
        return e->cull_io;
    }
    out = dev_ring_alloc((e->nidx * 2 + 15) & ~15u, &io);
    if (out == NULL) {
        return 0;
    }
    // Twice the queue's length: a slot is never written while its job may still be read.
    j = &jobs[next++ % (2 * SPUJOB_RING)];
    j->pos_ea = e->cull_pos;
    j->nverts = e->nverts;
    j->idx_ea = e->cull_idx;
    j->nidx = e->nidx;
    j->out_ea = (u32) (uintptr_t) out;
    j->face = face;
    memcpy(j->m, m, sizeof(m));
    j->twin = two;
    {
        // Solid: tested against the depth (nearer wins) and written to it, not mixed, every pixel kept.
        const u32 z = s->bp[0x40], c = s->bp[0x41], at = s->bp[0xF3];

        j->sort = (ps3_opt_trisort > 2 ? tri_ab : ps3_opt_trisort) && (z & 0x11) == 0x11 && ((z >> 1) & 7) == 3 &&
                  (c & 3) == 0 && ((at >> 16) & 7) == 7 && ((at >> 19) & 7) == 7;
    }
    if (two) {
        memcpy(j->m2, m2, sizeof(m2));
    }
    memset(&job, 0, sizeof(job));
    job.type = SPUJOB_CULL;
    job.a[0] = (u32) (uintptr_t) j;
    seq = ps3_spujob_submit(SPUQ_GP, &job);
    if (seq == 0) {
        return 0;
    }
    cull_seq = seq;
    ps3_cull_draws++;
    e->cull_frame = gx_frame;
    e->cull_io = io;
    e->cull_face = face;
    memcpy(e->cull_m, m, sizeof(m));
    return io;
}

static void vc_unlink(VcEntry* e)
{
    s32 idx = (s32) (e - vc_entries);
    s32* p = &vc_bucket[vc_hash(e->paddr, e->size)];

    while (*p != idx && *p >= 0) {
        p = &vc_keys[*p].next;
    }
    if (*p == idx) {
        *p = vc_keys[idx].next;
    } else {
        ps3_log("backend: vertex cache entry %d was not in its chain\n", (int) idx);
    }
    e->linked = false;
}

static void vc_release(VcEntry* e)
{
    if (e->linked) {
        vc_unlink(e);
    }
    e->used = false;
    vc_free[vc_nfree++] = (s32) (e - vc_entries);
}

// A list that no longer matches its memory: a cached one keeps its heap space until vc_evict_oldest.
static void vc_drop(VcEntry* e)
{
    if (e->cached) {
        if (e->linked) {
            vc_unlink(e);
        }
    } else {
        vc_release(e);
    }
}

#define VC_AHEAD (1u << 20)

// The heap is a ring, and the list that comes up for reuse is as likely as not one the RSX draws every frame. Waiting for
// it would cut the frame's recording (no in-between picture). So lists leave their chains a megabyte before the space is
// needed: the next draw converts them again, into new space, and the old space has been idle for frames when it comes up.
static void vc_retire(void)
{
    while (vc_dropped < (u32) vc_order_count) {
        VcEntry* e = &vc_entries[vc_order[(vc_order_first + vc_dropped) % VC_ENTRIES]];

        if ((e->off + VC_HEAP - vc_head) % VC_HEAP >= VC_AHEAD) {
            break;
        }
        if (e->linked) {
            vc_unlink(e);
        }
        vc_dropped++;
    }
}

// The oldest entry in the heap goes. True when the RSX may still read it.
static bool vc_evict_oldest(void)
{
    VcEntry* e = &vc_entries[vc_order[vc_order_first]];
    bool busy = rsx_may_use(e->frame);

    vc_order_first = (vc_order_first + 1) % VC_ENTRIES;
    vc_order_count--;
    vc_dropped -= vc_dropped != 0;
    vc_release(e);
    ps3_prof.list_evictions++;
    return busy;
}

// A free slot for a list, linked into its chain.
static VcEntry* vc_new(u32 paddr, u32 size)
{
    u32 h = vc_hash(paddr, size), i;
    VcEntry* e;
    VcKey* k;

    if (vc_nfree == 0) {
        // The lists run as commands go first: they are found again with one parse each.
        for (i = 0; i < VC_ENTRIES; i++) {
            if (vc_entries[i].used && !vc_entries[i].cached) {
                vc_release(&vc_entries[i]);
            }
        }
    }
    if (vc_nfree == 0 && vc_evict_oldest()) {
        // Its heap space leaves the order, so no later allocation waits for it.
        dev_finish();
    }
    e = &vc_entries[vc_free[--vc_nfree]];
    k = &vc_keys[e - vc_entries];
    memset(e, 0, sizeof(*e));
    memset(k, 0, sizeof(*k));
    e->paddr = k->paddr = paddr;
    e->size = k->size = size;
    e->used = true;
    e->linked = true;
    k->next = vc_bucket[h];
    vc_bucket[h] = (s32) (e - vc_entries);
    return e;
}

// size bytes of heap at *off, 16-byte aligned; the entries there go.
static bool vc_alloc(u32 size, u32* off)
{
    u32 at = vc_head;
    bool busy = false;

    if (size > VC_HEAP) {
        return false;
    }
    if (at + size > VC_HEAP) {
        // The tail is too short: its entries, the oldest, go, and the heap starts again at 0.
        while (vc_order_count != 0 && vc_entries[vc_order[vc_order_first]].off >= at) {
            busy |= vc_evict_oldest();
        }
        at = 0;
    }
    // The oldest entry is the first one at or after at; there are none ahead before the first wrap.
    while (vc_order_count != 0) {
        const VcEntry* o = &vc_entries[vc_order[vc_order_first]];

        if (o->off < at || o->off >= at + size) {
            break;
        }
        busy |= vc_evict_oldest();
    }
    if (busy) {
        dev_finish();
    }
    *off = at;
    vc_head = (at + size + 15) & ~15u;
    vc_retire();
    return true;
}

// The VAT A, B and C bits and the default matrix indices (XF 0x18, 0x19) that converting vertices under this VCD
// reads: the counts and formats of the attributes present. Fractions only scale, in the constants (vtx.c dq).
static const u32* vc_masks(u32 lo, u32 hi)
{
    static const u8 word[8] = { 0, 1, 1, 1, 1, 2, 2, 2 };
    static const u8 shift[8] = { 21, 0, 9, 18, 27, 5, 14, 23 };
    static u32 last_lo, last_hi, m[5];
    static bool ok;
    u32 i;

    if (ok && lo == last_lo && hi == last_hi) {
        return m;
    }
    ok = true;
    last_lo = lo;
    last_hi = hi;
    memset(m, 0, sizeof(m));
    m[0] |= ((lo >> 9) & 3) ? 0xFu : 0;
    // Normal: NBT and format; NBT3 only with indices.
    m[0] |= ((lo >> 11) & 3) ? 0x1E00u : 0;
    m[0] |= ((lo >> 11) & 3) >= 2 ? 0x80000000u : 0;
    m[0] |= ((lo >> 13) & 3) ? 0x1C000u : 0;
    m[0] |= ((lo >> 15) & 3) ? 0x1C0000u : 0;
    for (i = 0; i < 8; i++) {
        if ((hi >> (2 * i)) & 3) {
            m[word[i]] |= 0xFu << shift[i];
        }
    }
    // As vtx_layout: MIDX_A (position, texcoords 0-2) goes out when any index is in the vertex, MIDX_B (texcoords
    // 3-6) when one of its own is; a missing index takes its default.
    for (i = 0; i < 8; i++) {
        if (!((lo >> i) & 1) && (lo & (i < 4 ? 0xFFu : 0xF0u)) != 0) {
            if (i < 5) {
                m[3] |= 0x3Fu << (6 * i);
            } else {
                m[4] |= 0x3Fu << (6 * (i - 5));
            }
        }
    }
    return m;
}

// The entry for the list under the current state: its VCD, the VAT, arrays and default matrix indices it read.
static VcEntry* vc_find(const GpState* s, u32 paddr, u32 size)
{
    const u32* m = vc_masks(s->vcd_lo, s->vcd_hi);
    s32 i;

    for (i = vc_bucket[vc_hash(paddr, size)]; i >= 0; i = vc_keys[i].next) {
        const VcKey* c = &vc_keys[i];
        VcEntry* e;
        u32 k;

        if (c->paddr != paddr || c->size != size || c->vcd_lo != s->vcd_lo || c->vcd_hi != s->vcd_hi) {
            continue;
        }
        e = &vc_entries[i];
        if (!c->cached) {
            return e;
        }
        if (c->vat_a != (s->vat_a[c->vat] & m[0]) || c->vat_b != (s->vat_b[c->vat] & m[1]) ||
            c->vat_c != (s->vat_c[c->vat] & m[2]) || c->mtx_a != (s->xf_regs[0x18] & m[3]) ||
            c->mtx_b != (s->xf_regs[0x19] & m[4])) {
            continue;
        }
        for (k = 0; k < VTX_ARRAYS; k++) {
            if (((e->arrays >> k) & 1) && (e->base[k] != s->array_base[k] || e->stride[k] != s->array_stride[k])) {
                break;
            }
        }
        if (k == VTX_ARRAYS) {
            return e;
        }
    }
    return NULL;
}

// False when the list or the array bytes it read were written since it was converted.
volatile int ps3_opt_vchash = 2; // lab: 0 off, 1 counts lists found stale whose bytes did not change, 2 keeps them
u32 ps3_vc_same, ps3_vc_changed, ps3_vc_hash_us;

static uint64_t vc_hash_bytes(uint64_t h, const u8* p, u32 n)
{
    while (n != 0 && ((uintptr_t) p & 7) != 0) {
        h = (h ^ *p++) * 0x100000001B3ull;
        n--;
    }
    for (; n >= 8; n -= 8, p += 8) {
        h = (h ^ *(const uint64_t*) p) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 31;
    }
    while (n-- != 0) {
        h = (h ^ *p++) * 0x100000001B3ull;
    }
    return h;
}

static uint64_t vc_bytes_hash(const VcEntry* e)
{
    const u8* p = OSPhysicalToCached(e->paddr);
    uint64_t h = 0xCBF29CE484222325ull ^ e->size;
    u32 k;

    if (p == NULL) {
        return 0;
    }
    h = vc_hash_bytes(h, p, e->size);
    for (k = 0; k < VTX_ARRAYS; k++) {
        if ((e->arrays >> k) & 1) {
            const u8* a = OSPhysicalToCached(e->read_at[k]);

            if (a == NULL) {
                return 0;
            }
            h = vc_hash_bytes(h ^ k, a, e->read_len[k]);
        }
    }
    return h;
}

static bool vc_same_bytes(VcEntry* e)
{
    const uint64_t t0 = ps3_prof_now();
    const bool same = e->hash != 0 && vc_bytes_hash(e) == e->hash;

    ps3_vc_hash_us += (u32) ((ps3_prof_now() - t0) / 80);
    if (same) {
        ps3_vc_same++;
    } else {
        ps3_vc_changed++;
    }
    return same && ps3_opt_vchash == 2;
}

static bool vc_current(VcEntry* e)
{
    u32 now = ps3_mem_stamp(), k;

    if (now == e->stamp) {
        return true;
    }
    if (ps3_mem_written_since(e->paddr, e->size, e->stamp)) {
        goto written;
    }
    for (k = 0; k < VTX_ARRAYS; k++) {
        if (((e->arrays >> k) & 1) && ps3_mem_written_since(e->read_at[k], e->read_len[k], e->stamp)) {
            goto written;
        }
    }
    e->stamp = now;
    return true;
written:
    if (ps3_opt_vchash && e->cached && vc_same_bytes(e)) {
        e->stamp = now;
        return true;
    }
    return false;
}

// Converts the n list draws in vc_draws into vc_stage: the vertices, then at *idx_at the indices. Their sizes,
// or false when an array maps to nothing.
static bool vc_convert(GpState* s, const VtxLayout* l, u32 n, u32* nverts, u32* nidx, u32* idx_at, u32* bytes)
{
    u32 v = 0, x = 0, i, at;

    for (i = 0; i < n; i++) {
        v += vc_draws[i].count;
        x += index_count(vc_draws[i].prim, vc_draws[i].count);
    }
    at = (v * l->out_size + 15) & ~15u;
    *nverts = v;
    *nidx = x;
    *idx_at = at;
    *bytes = at + ((x * 2 + 15) & ~15u);
    if (v > BATCH_VERTICES || *bytes > VC_STAGE) {
        return false;
    }
    // The padding too, so a check build compares equal bytes.
    memset(vc_stage, 0, *bytes);
    v = 0;
    x = 0;
    for (i = 0; i < n; i++) {
        const GpListDraw* d = &vc_draws[i];

        if (!vtx_convert(l, s, d->data, d->count, vc_stage + v * l->out_size)) {
            return false;
        }
        put_indices((u16*) (vc_stage + at) + x, d->prim, v, d->count);
        v += d->count;
        x += index_count(d->prim, d->count);
    }
    return true;
}

// A new entry for the list: cached when it holds only draws of one VAT and family that fit; NULL when its arrays
// map to nothing or no slot is free.
static VcEntry* vc_build(GpState* s, u32 paddr, const u8* list, u32 size)
{
    u32 n, i, k, nverts, nidx, idx_at, bytes, off;
    u32 lo[VTX_ARRAYS], hi[VTX_ARRAYS];
    const VtxLayout* l;
    const u32* m;
    VcEntry* e = vc_new(paddr, size);
    VcKey* c;

    if (e == NULL) {
        return NULL;
    }
    c = &vc_keys[e - vc_entries];
    c->vcd_lo = s->vcd_lo;
    c->vcd_hi = s->vcd_hi;
    // Read before the memory, so a write during the conversion makes the entry stale.
    e->stamp = ps3_mem_stamp();
    n = gp_list_draws(s, list, size, vc_draws, VC_MAX_DRAWS);
    for (i = 1; i < n; i++) {
        if (vc_draws[i].vat != vc_draws[0].vat || prim_family(vc_draws[i].prim) != prim_family(vc_draws[0].prim)) {
            break;
        }
    }
    if (n == 0 || i < n) {
        return e;
    }
    l = current_layout(s, vc_draws[0].vat);
    if (!(l->attrs & (1u << VA_POS))) {
        return e;
    }
    if (!vc_convert(s, l, n, &nverts, &nidx, &idx_at, &bytes)) {
        if (nverts > BATCH_VERTICES || bytes > VC_STAGE) {
            return e;
        }
        vc_release(e);
        return NULL;
    }
    if (nidx == 0 || !vc_alloc(bytes, &off)) {
        return e;
    }
    for (k = 0; k < VTX_ARRAYS; k++) {
        lo[k] = ~0u;
        hi[k] = 0;
    }
    for (i = 0; i < n; i++) {
        vtx_index_range(l, vc_draws[i].data, vc_draws[i].count, lo, hi);
    }
    for (k = 0; k < VTX_ARRAYS; k++) {
        if (l->extent[k] != 0 && lo[k] <= hi[k]) {
            e->arrays |= (u16) (1u << k);
            e->base[k] = s->array_base[k];
            e->stride[k] = (u8) s->array_stride[k];
            e->read_at[k] = s->array_base[k] + lo[k] * s->array_stride[k];
            e->read_len[k] = (hi[k] - lo[k]) * s->array_stride[k] + l->extent[k];
        }
    }
    dev_write_local((u8*) vc_mem + off, vc_stage, bytes);
    e->cached = true;
    e->hash = ps3_opt_vchash ? vc_bytes_hash(e) : 0;
    e->vat = vc_draws[0].vat;
    e->prim = vc_draws[0].prim;
    e->family = prim_family(e->prim);
    m = vc_masks(s->vcd_lo, s->vcd_hi);
    c->cached = true;
    c->vat = e->vat;
    c->vat_a = s->vat_a[e->vat] & m[0];
    c->vat_b = s->vat_b[e->vat] & m[1];
    c->vat_c = s->vat_c[e->vat] & m[2];
    c->mtx_a = s->xf_regs[0x18] & m[3];
    c->mtx_b = s->xf_regs[0x19] & m[4];
    e->off = off;
    e->bytes = bytes;
    e->idx_at = idx_at;
    e->nidx = nidx;
    e->ndraws = n;
    e->nverts = nverts;
    cull_keep(e, l, idx_at);
    vc_order[(vc_order_first + vc_order_count++) % VC_ENTRIES] = (s32) (e - vc_entries);
    return e;
}

#ifdef GX_VCACHE_CHECK
// Check build (host): each cached draw converts its list again and compares the bytes with the cached ones.
static void vc_check(GpState* s, const VcEntry* e, const u8* list, u32 size)
{
    static u32 hits, errors;
    u32 n = gp_list_draws(s, list, size, vc_draws, VC_MAX_DRAWS), nverts = 0, nidx = 0, idx_at = 0, bytes = 0;
    bool same = n == e->ndraws && vc_convert(s, current_layout(s, e->vat), n, &nverts, &nidx, &idx_at, &bytes) &&
                bytes == e->bytes && nidx == e->nidx && memcmp(vc_stage, (u8*) vc_mem + e->off, bytes) == 0;

    hits++;
    if (!same && ++errors <= 20) {
        ps3_log("vcache check: list %08x size %u differs (%u draws, %u bytes; cached %u, %u)\n", e->paddr, e->size, n,
                bytes, e->ndraws, e->bytes);
    }
    if (hits % 100000 == 0) {
        ps3_log("vcache check: %u cached draws, %u differ\n", hits, errors);
    }
}
#endif

// A/B, the black flicker detector: each cached list draw's setup, less the matrices, keyed by list and its count in
// the GX frame. A setup that changes for one frame and then comes back goes to the log with what changed.
#define WATCH_SLOTS 8192
enum { W_DRAWN, W_VP, W_FP, W_TEX, W_ZMODE, W_CMODE, W_ALPHA, W_CULL, W_VIEW, W_CHAN, W_LIGHT, W_TEV, W_COUNT };

typedef struct WatchEntry {
    u32 paddr, size, occ, frame;
    u32 s[2][W_COUNT]; // two frames back, then the last frame
    float tev[2][XF_TEV_CONSTS][4];
    u8 n; // setups held
} WatchEntry;

static WatchEntry watch[WATCH_SLOTS];

static void watch_setup(const GpState* s, bool drawn, u32* w)
{
    u32 h = 2166136261u;
    int i;

    memset(w, 0, sizeof(u32) * W_COUNT);
    w[W_DRAWN] = drawn;
    if (!drawn) {
        return;
    }
    w[W_VP] = (u32) (uintptr_t) memo.v;
    w[W_FP] = (u32) (uintptr_t) memo.f;
    w[W_TEX] = hash_words(bound, sizeof(bound), h);
    w[W_ZMODE] = s->bp[0x40] & 0xFFFFFF;
    w[W_CMODE] = s->bp[0x41] & 0xFFFFFF;
    w[W_ALPHA] = s->bp[0xF3] & 0xFFFFFF;
    w[W_CULL] = (s->bp[0x00] >> 14) & 3;
    w[W_VIEW] = hash_words(&s->xf_regs[0x1A], 24, hash_words(&s->bp[0x20], 8, h ^ s->bp[0x59]));
    w[W_CHAN] = hash_words(vc[C_CHAN], 64, h);
    for (i = 0; i < 8; i++) {
        h = hash_words(vc[C_LIGHT + LIGHT_STRIDE * i], 16, h);
    }
    w[W_LIGHT] = h;
    w[W_TEV] = hash_words(memo.tev, sizeof(memo.tev), 2166136261u ^ memo.tev_mask);
}

static void watch_draw(const GpState* s, VcEntry* e, bool drawn)
{
    static const char* const names[W_COUNT] = { "drawn", "VP",   "FP",   "textures", "zmode",  "cmode0",
                                                "alpha", "cull", "view", "channels", "lights", "TEV values" };
    static u32 found, lines, last;
    u32 cur[W_COUNT], occ, h, i, k;
    WatchEntry* w = NULL;

    if (!(ps3_diag.gx_ab & 2097152)) {
        return;
    }
    if (e->watch_frame != gx_frame) {
        e->watch_frame = gx_frame;
        e->watch_occ = 0;
    }
    occ = e->watch_occ++;
    h = (e->paddr >> 5) * 2654435761u ^ e->size * 40503u ^ occ * 2246822519u;
    for (i = 0; i < 64; i++) {
        WatchEntry* c = &watch[(h + i) % WATCH_SLOTS];

        if (c->n == 0 && c->frame == 0) {
            c->paddr = e->paddr;
            c->size = e->size;
            c->occ = occ;
            w = c;
            break;
        }
        if (c->paddr == e->paddr && c->size == e->size && c->occ == occ) {
            w = c;
            break;
        }
    }
    if (w == NULL || w->frame == gx_frame) {
        return;
    }
    watch_setup(s, drawn, cur);
    if (w->n > 0 && w->frame + 1 != gx_frame) {
        w->n = 0;
    }
    if (w->n == 2) {
        if (memcmp(cur, w->s[0], sizeof(cur)) == 0 && memcmp(w->s[1], w->s[0], sizeof(cur)) != 0) {
            char buf[400];
            int len;

            found++;
            // Fighters' colour animations alone give about 20 lines a second (host).
            if (lines < 60) {
                lines++;
                len = snprintf(buf, sizeof(buf), "watch: frame %u list %08x (at %p) size %u #%u, for one frame:",
                               gx_frame - 1, e->paddr, OSPhysicalToCached(e->paddr), e->size, occ);
                for (k = 0; k < W_COUNT && len < (int) sizeof(buf) - 40; k++) {
                    if (w->s[1][k] != w->s[0][k]) {
                        len += snprintf(buf + len, sizeof(buf) - len, " %s %x->%x", names[k], w->s[0][k], w->s[1][k]);
                    }
                }
                ps3_log("%s\n", buf);
                // The TEV value rows that changed (K0-K3, PREV and REG0-REG2 start values, fog), in 1/255 steps.
                for (k = 0; k < XF_TEV_CONSTS; k++) {
                    const float* a = w->tev[0][k];
                    const float* b = w->tev[1][k];

                    if (memcmp(a, b, 16) != 0) {
                        ps3_log("watch:   TEV row %u: %d %d %d %d -> %d %d %d %d\n", k, (int) (a[0] * 255.0f),
                                (int) (a[1] * 255.0f), (int) (a[2] * 255.0f), (int) (a[3] * 255.0f),
                                (int) (b[0] * 255.0f), (int) (b[1] * 255.0f), (int) (b[2] * 255.0f),
                                (int) (b[3] * 255.0f));
                    }
                }
            }
        }
        memcpy(w->s[0], w->s[1], sizeof(cur));
        memcpy(w->s[1], cur, sizeof(cur));
        memcpy(w->tev[0], w->tev[1], sizeof(w->tev[0]));
        memcpy(w->tev[1], memo.tev, sizeof(w->tev[1]));
    } else {
        memcpy(w->tev[w->n], memo.tev, sizeof(w->tev[0]));
        memcpy(w->s[w->n++], cur, sizeof(cur));
    }
    w->frame = gx_frame;
    if (gx_frame - last >= 60) {
        ps3_log("watch: %u one-frame setup changes in the last %u frames\n", found, gx_frame - last);
        found = lines = 0;
        last = gx_frame;
    }
}

static bool call_list(GpState* s, u32 paddr, const u8* list, u32 size, u32* draws, u32* vertices)
{
    const VtxLayout* l;
    VcEntry* e;
    uint64_t t0, t;

    if (vc_mem == NULL || (ps3_diag.gx_ab & (1 | 1024))) {
        return false;
    }
    t0 = t = ps3_prof_now();
    e = vc_find(s, paddr, size);
    if (e != NULL && !vc_current(e)) {
        ps3_vtx_stale++;
        ps3_vtx_stale_verts += e->nverts;
        vc_drop(e);
        e = NULL;
    }
    if (e != NULL && e->cached && e->cull_pos != 0 && e->cull_gen != cull_gen) {
        // The culling arena started again: the list is converted again to be kept in it, a few a frame.
        if (cull_rebuilt_frame != gx_frame) {
            cull_rebuilt_frame = gx_frame;
            cull_rebuilt = 0;
        }
        if (cull_rebuilt++ < 6) {
            vc_drop(e);
            e = NULL;
        }
    }
    if (e == NULL) {
        // A heap eviction may wait for the RSX: the open batch goes first.
        batch_flush();
        {
            uint64_t path_t = ps3_prof_now();

            e = vc_build(s, paddr, list, size);
            VTX_PATH(0, path_t, e != NULL && e->cached ? e->nverts : 0);
        }
        ps3_prof.list_builds++;
    }
    if (e == NULL || !e->cached) {
        ps3_prof.list_runs++;
        return false;
    }
#ifdef GX_VCACHE_CHECK
    vc_check(s, e, list, size);
#endif
    batch_flush();
    stats.draws += e->ndraws;
    stats.vertices += e->nverts;
    *draws += e->ndraws;
    *vertices += e->nverts;
    ps3_diag.gp_draw = stats.draws;
    ps3_prof.list_hits++;
    // The lookup and any conversion count as vertex work.
    ps3_prof_lap(PROF_DRAW_VTX, &t);
    twin_list = paddr;
    l = draw_setup(s, e->prim, e->vat, e->nverts, &t);
    twin_list = 0;
    watch_draw(s, e, l != NULL);
    if (l == NULL) {
        stats.dropped_draws += e->ndraws;
        return true;
    }
    ps3_diag.gp_site = "draw: cached list";
    bind_attribs(l, (vc_mem_off + e->off) | DEV_LOCAL);
    before_rsx_draw();
    {
        u32 culled = cull_draw(s, e);

        dev_draw_indexed(e->family, culled != 0 ? culled : (vc_mem_off + e->off + e->idx_at) | DEV_LOCAL, e->nidx);
    }
    stats.rsx_draws++;
    e->frame = frame;
    after_rsx_draw(true);
    ps3_prof_lap(PROF_DRAW_VTX, &t);
    ps3_prof.ticks[PROF_DRAW] += t - t0;
    return true;
}

// EFB copies

// The colour matrix of a copy to texture format fmt (copy_gen): columns per output channel, then add, mask, 1/mask.
static bool copy_colmat(u32 fmt, bool intensity, float m[28])
{
    static const float ky[3] = { 0.257f, 0.504f, 0.098f };
    float bits = 255.0f;
    int ch, k;

    memset(m, 0, 28 * sizeof(float));
    if (intensity && fmt <= 3) {
        bits = (fmt == 0 || fmt == 2) ? 15.0f : 255.0f;
        for (ch = 0; ch < 4; ch++) {
            if (ch == 3 && fmt >= 2) {
                m[12 + 3] = 1.0f;
                continue;
            }
            for (k = 0; k < 3; k++) {
                m[4 * ch + k] = ky[k];
            }
            m[16 + ch] = 16.0f / 255.0f;
        }
    } else {
        switch (fmt) {
        case 6: // RGBA8
        case 5: // RGB5A3
            for (ch = 0; ch < 4; ch++) {
                m[5 * ch] = 1.0f;
            }
            bits = fmt == 5 ? 31.0f : 255.0f;
            break;
        case 4: // RGB565
            for (ch = 0; ch < 3; ch++) {
                m[5 * ch] = 1.0f;
            }
            m[19] = 1.0f;
            bits = 31.0f;
            break;
        case 0: // R4
        case 1: // R8
        case 8:
            for (ch = 0; ch < 4; ch++) {
                m[4 * ch] = 1.0f;
            }
            bits = fmt == 0 ? 15.0f : 255.0f;
            break;
        case 2: // RA4
        case 3: // RA8
            for (ch = 0; ch < 3; ch++) {
                m[4 * ch] = 1.0f;
            }
            m[15] = 1.0f;
            bits = fmt == 2 ? 15.0f : 255.0f;
            break;
        case 7: // A8
        case 9: // G8
        case 10: // B8
            for (ch = 0; ch < 4; ch++) {
                m[4 * ch + (fmt == 7 ? 3 : fmt == 9 ? 1 : 2)] = 1.0f;
            }
            break;
        case 11: // RG8
        case 12: // GB8
            for (ch = 0; ch < 3; ch++) {
                m[4 * ch + fmt - 11] = 1.0f;
            }
            m[12 + fmt - 10] = 1.0f;
            break;
        default:
            return false;
        }
    }
    for (ch = 0; ch < 4; ch++) {
        m[20 + ch] = bits;
        m[24 + ch] = 1.0f / bits;
    }
    if (fmt == 4 && !intensity) {
        m[21] = 63.0f;
        m[25] = 1.0f / 63.0f;
    }
    return true;
}

static const FpEntry* copy_program(const float colmat[28], bool depth)
{
    static struct {
        float m[28];
        bool depth;
        FpEntry e;
        bool used;
    } cache[16];
    static int next;
    int i;

    for (i = 0; i < 16; i++) {
        if (cache[i].used && cache[i].depth == depth && memcmp(cache[i].m, colmat, sizeof(cache[i].m)) == 0) {
            return &cache[i].e;
        }
    }
    i = next;
    next = (next + 1) % 16;
    if (cache[i].used) {
        dev_finish();
        dev_local_free(cache[i].e.mem);
        cache[i].used = false;
    }
    memcpy(cache[i].m, colmat, sizeof(cache[i].m));
    cache[i].depth = depth;
    if (fp_build(&cache[i].e, copy_gen(colmat, depth, &fp_scratch)) == NULL) {
        return NULL;
    }
    cache[i].used = true;
    return &cache[i].e;
}

// Draws the src rectangle of the EFB's colour, or of its depth buffer, into all of dst (dw x dh).
// Lab: 1 = a full wait for the RSX's earlier draws before and after each copy pass (dev_barrier), 0 = none (the
// target switch on each side already makes the next draw flush the texture cache): what the waits cost.
volatile int ps3_opt_copybar = 0;

static void copy_pass(const DevTarget* dst, u32 sx, u32 sy, u32 sw, u32 sh, const FpEntry* fp, bool linear,
                      bool depth)
{
    static const float clip[4][2] = { { -1, 1 }, { 1, 1 }, { 1, -1 }, { -1, -1 } };
    float scale[4] = { dst->width * 0.5f, dst->height * -0.5f, 0.5f, 0.0f };
    float offset[4] = { dst->width * 0.5f, dst->height * 0.5f, 0.5f, 0.0f };
    // Native EFB pixels into the scaled surface, which is rounded up to whole pixels.
    float u0 = (float) sx * efb_sx / (float) efb_w, u1 = (float) (sx + sw) * efb_sx / (float) efb_w;
    float v0 = (float) sy * efb_sy / (float) efb_h, v1 = (float) (sy + sh) * efb_sy / (float) efb_h;
    const float tc[4][2] = { { u0, v0 }, { u1, v0 }, { u1, v1 }, { u0, v1 } };
    CopyVertex* q;
    DevTexture t;
    u32 io;
    int i;

    q = dev_ring_alloc(4 * sizeof(CopyVertex), &io);
    if (q == NULL) {
        return;
    }
    for (i = 0; i < 4; i++) {
        q[i].pos[0] = clip[i][0];
        q[i].pos[1] = clip[i][1];
        q[i].pos[2] = 0.5f;
        q[i].pos[3] = 1.0f;
        q[i].tc[0] = tc[i][0];
        q[i].tc[1] = tc[i][1];
    }
    // The EFB is read as a texture: the draws into it must be done.
    if (ps3_opt_copybar) {
        dev_barrier();
    }
    // A/B: no texture unit holds the destination while the copy renders into it, as Dolphin's PR 1689 (D3D).
    if (ps3_diag.gx_ab & 65536) {
        for (i = 1; i < 8; i++) {
            dev_texture(i, NULL);
        }
    }
    dev_target(dst);
    efb_bound = false;
    dev_viewport(scale, offset);
    dev_scissor(0, 0, dst->width, dst->height);
    dev_depth(false, DEV_FUNC_NEVER + 7, false);
    dev_blend(false, DEV_ONE, DEV_ZERO, DEV_EQ_ADD);
    dev_alpha_test(false, 0, 0);
    dev_color_mask(true, true);
    dev_cull(false, false);
    memset(&t, 0, sizeof(t));
    t.offset = depth ? efb_target.depth_offset : draw_target->color_offset;
    t.pitch = EFB_PITCH;
    t.width = (u16) efb_w;
    t.height = (u16) efb_h;
    t.levels = 1;
    t.wrap_s = t.wrap_t = DEV_WRAP_CLAMP;
    // Depth bytes cannot be filtered.
    t.min_filter = t.mag_filter = linear && !depth ? DEV_FILTER_LINEAR : DEV_FILTER_NEAREST;
    dev_texture(0, &t);
    tex_bind(0, NULL);
    use_vp(&copy_vp);
    use_fp(fp);
    for (i = 0; i < 16; i++) {
        dev_attrib(i, 0, 0, 0, VTX_F32);
    }
    dev_attrib(VA_POS, io, sizeof(CopyVertex), 4, VTX_F32);
    dev_attrib(VA_TEX0, io + 16, sizeof(CopyVertex), 2, VTX_F32);
    bound_layout = NULL;
    dev_draw(DEV_PRIM_QUADS, 4);
    // Later draws may sample dst.
    if (ps3_opt_copybar) {
        dev_barrier();
    }
}

// The clouds' finished layer over the sky: every pixel the level leaves free, the layer's own pixels blended between.
static void cloud_over(void)
{
    static const float ident[28] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0,
                                     255, 255, 255, 255, 1 / 255.0f, 1 / 255.0f, 1 / 255.0f, 1 / 255.0f };
    static const float clip[4][2] = { { -1, 1 }, { 1, 1 }, { 1, -1 }, { -1, -1 } };
    const u32 lw = (efb_w + 1) / 2, lh = (efb_h + 1) / 2, f = cloud.frame % CLOUD_FRAMES;
    const float u1 = (float) efb_w * 0.5f / (float) lw, v1 = (float) efb_h * 0.5f / (float) lh;
    // Depth 1.0, as the buffer holds where nothing was drawn.
    const float scale[4] = { (float) efb_w * 0.5f, (float) efb_h * -0.5f, 0.0f, 0.0f };
    const float offset[4] = { (float) efb_w * 0.5f, (float) efb_h * 0.5f, 1.0f, 0.0f };
    const FpEntry* fp = copy_program(ident, false);
    const bool front = cloud.mode == 4;
    CopyVertex* q;
    DevTexture t;
    u32 io;
    int i;

    if (!cloud.bound || fp == NULL || (q = dev_ring_alloc(4 * sizeof(CopyVertex), &io)) == NULL) {
        (front ? cloud.front : cloud.kind)[f] = 0;
        return;
    }
    for (i = 0; i < 4; i++) {
        q[i].pos[0] = clip[i][0];
        q[i].pos[1] = clip[i][1];
        q[i].pos[2] = 0.5f;
        q[i].pos[3] = 1.0f;
        q[i].tc[0] = i == 1 || i == 2 ? u1 : 0.0f;
        q[i].tc[1] = i >= 2 ? v1 : 0.0f;
    }
    if (front) {
        dev_stamp(FRONT_SLOT + 2 * f + 1);
    }
    // The layer's draws must be done before it is read.
    dev_barrier();
    dev_target(draw_target);
    dev_viewport(scale, offset);
    dev_scissor(cloud.x0, cloud.y0, cloud.x1 - cloud.x0, cloud.y1 - cloud.y0);
    dev_only_uncovered(!front);
    dev_depth(!front, front ? DEV_FUNC_NEVER + 7 : DEV_FUNC_NEVER + 3, false);
    dev_blend_over();
    dev_alpha_test(false, 0, 0);
    dev_color_mask(true, false);
    dev_cull(false, false);
    memset(&t, 0, sizeof(t));
    t.offset = scratch_off;
    t.pitch = EFB_PITCH;
    t.width = (u16) lw;
    t.height = (u16) lh;
    t.levels = 1;
    t.wrap_s = t.wrap_t = DEV_WRAP_CLAMP;
    t.min_filter = t.mag_filter = DEV_FILTER_LINEAR;
    dev_texture(0, &t);
    tex_bind(0, NULL);
    use_vp(&copy_vp);
    use_fp(fp);
    for (i = 0; i < 16; i++) {
        dev_attrib(i, 0, 0, 0, VTX_F32);
    }
    dev_attrib(VA_POS, io, sizeof(CopyVertex), 4, VTX_F32);
    dev_attrib(VA_TEX0, io + 16, sizeof(CopyVertex), 2, VTX_F32);
    bound_layout = NULL;
    if (!front) {
        dev_pixel_count_start();
        dev_stamp(CLOUD_SLOT + 2 * f);
    }
    dev_draw(DEV_PRIM_QUADS, 4);
    if (!front) {
        dev_stamp(CLOUD_SLOT + 2 * f + 1);
    }
    // The glow draws into the same picture later.
    dev_barrier();
    fp_current = NULL;
    memo.state_ok = false;
    tex_forget();
}

// The other scanout buffers, at the first frame that can use them.
static bool scan_make(void)
{
    u32 k;

    if (scan_ready != 0) {
        return scan_ready > 0;
    }
    if (!efb_tiled || efb_color != tile_color_mem) {
        return false;
    }
    scan[0].mem = tile_color_mem;
    scan[0].off = tile_color_off;
    for (k = 1; k < DEV_SCAN_BUFS; k++) {
        scan[k].mem = dev_local_alloc(TILE_ALIGN, tile_color_size, &scan[k].off);
        if (scan[k].mem == NULL || !dev_tile(k + 1, scan[k].off, tile_color_size, tile_pitch)) {
            ps3_log("backend: no scanout buffers: the picture is copied to the display\n");
            scan_ready = -1;
            return false;
        }
    }
    for (k = 0; k < DEV_SCAN_BUFS; k++) {
        if (!dev_scan_register(k, scan[k].mem, scan[k].off, tile_pitch)) {
            ps3_log("backend: the display does not take scanout buffer %u\n", k);
            scan_ready = -1;
            return false;
        }
    }
    scan_cur = 0;
    scan_ready = 1;
    {
        u32 size = (tile_color_size / 2 + TILE_ALIGN - 1) & ~(TILE_ALIGN - 1);

        scratch_mem = dev_local_alloc(TILE_ALIGN, size, &scratch_off);
        ps3_scratch_ready = scratch_mem != NULL && dev_tile(DEV_SCAN_BUFS + 1, scratch_off, size, tile_pitch);
        ps3_log("backend: scratch picture %s\n", ps3_scratch_ready ? "ready" : "not available");
    }
    ps3_log("backend: %u scanout buffers of %u KB, pitch %u: frames are shown without a copy\n", DEV_SCAN_BUFS,
            tile_color_size >> 10, tile_pitch);
    return true;
}

// A buffer neither drawn, waiting to be shown nor on the screen; -1 when none comes free.
static int scan_free(void)
{
    u32 waited, k;

    for (waited = 0; waited < 100000; waited += 100) {
        for (k = 0; k < DEV_SCAN_BUFS; k++) {
            // Shown: free once a later flip has replaced it on the screen.
            if (scan[k].state == SCAN_SHOWN && (s32) (dev_flips_done() - scan[k].flip) > 0) {
                scan[k].state = SCAN_FREE;
            }
            if (k != scan_cur && scan[k].state == SCAN_FREE) {
                return (int) k;
            }
        }
        usleep(100);
    }
    return -1;
}

static void xfb_unscan(Xfb* x)
{
    if (x->scan != 0) {
        if (scan[x->scan - 1].state == SCAN_COPIED) {
            scan[x->scan - 1].state = SCAN_FREE;
        }
        x->scan = 0;
    }
}

// A display copy of the whole picture, cleared after, at the TV's size: the EFB becomes the picture for addr and the
// next frame gets another buffer. False: not such a copy, or no buffer.
static bool scan_out(u32 addr, u32 w, u32 h)
{
    Xfb* x = NULL;
    int i, next;

    // Below the TV's size (internal 720p or 448p) the same buffers are used and each shown picture is a scaled copy of
    // one (twin_flip, gx_rsx_present): twin frames need these buffers, and without them 60 fps fell back to the main
    // thread drawing every frame twice, slower than 1080p (the user, 2026-12-17).
    if (!ps3_opt_scanout || scan_ready < 0 || !(dev_scan_size(w, h) || (w * 4 <= tile_pitch && h * tile_pitch <= tile_color_size)) ||
        !scan_make() || !efb_tiled) {
        return false;
    }
    next = scan_free();
    if (next < 0) {
        return false;
    }
    for (i = 0; i < XFBS; i++) {
        if ((xfbs[i].mem != NULL || xfbs[i].scan != 0) && xfbs[i].addr == addr) {
            x = &xfbs[i];
        }
    }
    if (x == NULL) {
        x = &xfbs[xfb_next];
        xfb_next = (xfb_next + 1) % XFBS;
    }
    xfb_unscan(x);
    x->twin = false;
    x->addr = addr;
    x->width = (u16) w;
    x->height = (u16) h;
    x->scan = (s8) (scan_cur + 1);
    scan[scan_cur].state = SCAN_COPIED;
    twin.w = w;
    twin.h = h;
    twin.shown = scan_cur;
    twin.next = (u32) next;
    scan_cur = (u32) next;
    efb_color = scan[next].mem;
    efb_target.color_offset = scan[next].off;
    efb_bound = false;
    return true;
}

static Xfb* xfb_for(u32 addr)
{
    Xfb* x = NULL;
    int i;

    for (i = 0; i < XFBS && x == NULL; i++) {
        if ((xfbs[i].mem != NULL || xfbs[i].scan != 0) && xfbs[i].addr == addr) {
            x = &xfbs[i];
        }
    }
    if (x == NULL) {
        x = &xfbs[xfb_next];
        xfb_next = (xfb_next + 1) % XFBS;
    }
    xfb_unscan(x);
    x->twin = false;
    x->addr = addr;
    if (x->mem == NULL) {
        x->mem = dev_local_alloc(128, EFB_PITCH * xfb_max_h, &x->offset);
        if (x->mem == NULL) {
            return NULL;
        }
    }
    return x;
}

// A/B: reads a fighter's shadow copy back once the RSX wrote it, as the black floor's suspect. Its 2-pixel border is
// always white on the GameCube; the inside is white but for the fighter. The PPE waits for the RSX at each one.
static void check_shadow(const TexEntry* e)
{
    static u32 copies, dark, dark_edge, lines, last;
    const volatile u8* m = e->mem;
    u32 x, y, in = 0, in_dark = 0, edge = 0, edge_dark = 0, sum = 0;

    dev_finish();
    for (y = 8; y < 248; y += 8) {
        for (x = 8; x < 248; x += 8) {
            u32 r = (*(const volatile u32*) (m + y * e->pitch + x * 4) >> 16) & 0xFF;

            in++;
            in_dark += r < 64;
            sum += r;
        }
    }
    for (x = 0; x < 256; x += 8) {
        u32 r[4] = { *(const volatile u32*) (m + x * 4), *(const volatile u32*) (m + 255 * e->pitch + x * 4),
                     *(const volatile u32*) (m + x * e->pitch), *(const volatile u32*) (m + x * e->pitch + 255 * 4) };
        int k;

        for (k = 0; k < 4; k++) {
            edge++;
            edge_dark += ((r[k] >> 16) & 0xFF) < 64;
        }
    }
    copies++;
    dark += in_dark * 2 > in;
    dark_edge += edge_dark * 10 > edge;
    if ((in_dark * 2 > in || edge_dark * 10 > edge) && lines < 30) {
        lines++;
        ps3_log("shadow check: present %u copy to %08x dark: inside %u of %u (mean %u), border %u of %u\n",
                stats.presents, e->addr, in_dark, in, sum / in, edge_dark, edge);
    }
    if (stats.presents - last >= 60) {
        ps3_log("shadow check: %u copies, %u mostly dark inside, %u with a dark border\n", copies, dark, dark_edge);
        copies = dark = dark_edge = lines = 0;
        last = stats.presents;
    }
}

static void efb_copy(GpState* s)
{
    u32 v = s->bp[BP_EFB_COPY], tl = s->bp[0x49], wh = s->bp[0x4A];
    u32 sx = tl & 0x3FF, sy = (tl >> 10) & 0x3FF, sw = (wh & 0x3FF) + 1, sh = ((wh >> 10) & 0x3FF) + 1;
    u32 addr = (s->bp[0x4B] & 0xFFFFFF) << 5;
    uint64_t t = ps3_prof_now();
    bool scanned = false;

    batch_flush();
    cloud_step(s, false);
    stage_to((v >> 14) & 1 ? 100 : (s->bp[0x7E] & 0x7F) == 0 ? 97 : s->bp[0x7E] & 0x7F);
    stats.efb_copies++;
    if (trace_left != 0) {
        trace_left--;
        ps3_log("backend: EFB copy %#x from (%u, %u) %ux%u to %08x, stage %u, gx frame %u\n", v, sx, sy, sw, sh, addr,
                s->bp[0x7E] & 0x7F, gx_frame);
    }
    if (sx + sw > EFB_WIDTH) {
        sw = EFB_WIDTH - sx;
    }
    if (sy + sh > EFB_HEIGHT) {
        sh = EFB_HEIGHT - sy;
    }
    if ((v >> 14) & 1) {
        // The GX frame ends here, not at the present, which may come during the next frame's draws.
        frame_draws = 0;
        gx_frame++;
        cloud_frame();
        // Display copy: an RSX surface for the XFB at addr, the lines scaled as the copy's Y scale says.
        u32 ys = s->bp[0x4E] & 0x1FF;
        float yscale = ys == 0 ? 1.0f : ((v >> 10) & 1) ? 256.0f / (float) ys : (float) ys / 256.0f;
        u32 lines = (u32) (1.0f + (float) (sh - 1) * yscale);
        Xfb* x;

        ps3_diag.gp_site = "EFB copy: XFB lookup";
        lines = lines > XFB_MAX_HEIGHT ? XFB_MAX_HEIGHT : lines;
        if (((v >> 11) & 1) && sx == 0 && sy == 0 && lines == sh && scan_out(addr, scale_x(sw), scale_y(sh))) {
            x = NULL;
            scanned = true;
        } else {
            twin_stop();
            ps3_twin_ready = 0;
            x = xfb_for(addr);
        }
        if (x != NULL) {
            static const float ident[28] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0,
                                             255, 255, 255, 255, 1 / 255.0f, 1 / 255.0f, 1 / 255.0f, 1 / 255.0f };
            u32 out_w = scale_x(sw), out_h = scale_y(lines);
            out_h = out_h > xfb_max_h ? xfb_max_h : out_h;
            DevTarget t = { x->offset, EFB_PITCH, 0, 0, (u16) out_w, (u16) out_h };
            const FpEntry* fp = copy_program(ident, false);

            x->width = (u16) out_w;
            x->height = (u16) out_h;
            if (fp != NULL) {
                ps3_diag.gp_site = "EFB copy: XFB pass";
                copy_pass(&t, sx, sy, sw, sh, fp, out_h != scale_y(sh), false);
            }
            stats.xfb_copies++;
        }
    } else {
        // Texture copy: an RSX texture registered for addr, which texture loads at addr then use.
        u32 tpf = (v >> 3) & 0xF, fmt = tpf / 2 + (tpf & 1) * 8;
        bool intensity = (v >> 15) & 1, half = (v >> 9) & 1;
        u32 dw = half ? (sw + 1) / 2 : sw, dh = half ? (sh + 1) / 2 : sh;
        float colmat[28];
        TexEntry* e;
        // PE pixel format Z24: GXCopyTex of a z format, the formats as for colour (Dolphin).
        bool depth = (s->bp[0x43] & 7) == 3;

        if (!copy_colmat(fmt, intensity && !depth, colmat)) {
            unsupported(depth ? U_DEPTH_COPY : U_COPY_FORMAT, depth ? "a depth copy format" : "an EFB copy format");
        } else {
            const FpEntry* fp = copy_program(colmat, depth);

            // At the internal resolution: the GX size stays the key, the RSX texture is scaled.
            u32 tw = scaled_copies ? scale_x(dw) : dw, th = scaled_copies ? scale_y(dh) : dh;

            tw = tw < 1 ? 1 : tw;
            th = th < 1 ? 1 : th;
            ps3_diag.gp_site = "EFB copy: find texture";
            e = find_efb_texture(addr, dw, dh);
            if (e == NULL) {
                ps3_diag.gp_site = "EFB copy: new texture slot";
                e = tex_slot();
                memset(e, 0, sizeof(*e));
                e->pitch = (tw * 4 + 63) & ~63u;
                e->mem = tex_alloc(e->pitch * th, &e->offset);
                if (e->mem != NULL) {
                    e->used = true;
                    e->efb = true;
                    e->addr = addr;
                    e->width = dw;
                    e->height = dh;
                    e->tex_w = tw;
                    e->tex_h = th;
                    e->levels = 1;
                    tex_link(e);
                }
            }
            if (e != NULL && e->used && fp != NULL) {
                DevTarget t = { e->offset, e->pitch, 0, 0, (u16) e->tex_w, (u16) e->tex_h };

                e->frame = frame;
                e->copy_seq++;
                ps3_diag.gp_site = "EFB copy: texture pass";
                // The copy before, if nothing read it: the recorded frame jumps over it.
                if (e->copy_to != 0 && !e->copy_read && e->copy_cur == twin.cur && dev_capturing()) {
                    dev_skip_patch(twin.stream[twin.cur % TWIN_STREAMS], twin.stream_io[twin.cur % TWIN_STREAMS],
                                   e->copy_from, e->copy_to);
                    twin_skipped[0]++;
                }
                {
                    DevSkip skip;

                    dev_skip_begin(&skip);
                    copy_pass(&t, sx, sy, sw, sh, fp, half, depth);
                    e->copy_cur = twin.cur;
                    e->copy_from = skip.at;
                    e->copy_to = dev_skip_end(&skip);
                    e->copy_read = false;
                    if (e->copy_to != 0) {
                        // What the pass set may not have been set.
                        dev_state_forget();
                        if (copy_vp.slot >= 0) {
                            vp_slots[copy_vp.slot] = NULL;
                            copy_vp.slot = -1;
                        }
                        vp_current = NULL;
                    }
                }
                // lbshadow.c's shadows are 256x256.
                if ((ps3_diag.gx_ab & 131072) && dw == 256 && dh == 256) {
                    check_shadow(e);
                }
            }
        }
    }
    ps3_diag.gp_site = "EFB copy: clear";
    if ((v >> 11) & 1) {
        u32 ar = s->bp[0x4F], gb = s->bp[0x50], cm0 = s->bp[0x41];
        u32 argb = ((ar >> 8) & 0xFF) << 24 | (ar & 0xFF) << 16 | ((gb >> 8) & 0xFF) << 8 | (gb & 0xFF);

        if (!efb_has_alpha(s)) {
            argb |= 0xFF000000;
        }
        twin.clear = argb;
        dev_target(draw_target);
        efb_bound = true;
        dev_scissor(scale_x(sx), scale_y(sy), scale_x(sx + sw) - scale_x(sx), scale_y(sy + sh) - scale_y(sy));
        if (scanned && ps3_opt_gpuprof > 2) {
            dev_stamp(500);
            dev_barrier();
            dev_stamp(501);
        }
        if (scanned && ps3_opt_gpuprof > 2) {
            // Timed apart: the depth, then (below) the colour.
            dev_clear(false, false, (s->bp[0x40] >> 4) & 1, argb, s->bp[0x51] & 0xFFFFFF);
            dev_barrier();
            dev_stamp(509);
        }
        dev_clear((cm0 >> 3) & 1, ((cm0 >> 4) & 1) && efb_has_alpha(s),
                  ((s->bp[0x40] >> 4) & 1) && !(scanned && ps3_opt_gpuprof > 2), argb, s->bp[0x51] & 0xFFFFFF);
        if (scanned && ps3_opt_gpuprof > 2) {
            dev_barrier();
            dev_stamp(502);
        }
    }
    // The pass changed the RSX state the GX draws keep, and a texture at addr may now be the copy.
    fp_current = NULL;
    memo.state_ok = false;
    tex_forget();
    if (scanned) {
        twin_frame(addr);
    }
    ps3_prof_lap(PROF_COPY, &t);
}

static void tlut_load(GpState* s)
{
    u32 addr = (s->bp[0x64] & 0xFFFFFF) << 5, t = s->bp[BP_LOAD_TLUT1];
    u32 off = (t & 0x3FF) << 9, bytes = ((t >> 10) & 0x7FF) << 5;
    const u8* src = OSPhysicalToCached(addr);

    if (src == NULL || off >= sizeof(tmem_tlut)) {
        return;
    }
    if (off + bytes > sizeof(tmem_tlut)) {
        bytes = sizeof(tmem_tlut) - off;
    }
    memcpy(tmem_tlut + off, src, bytes);
    tlut_loads++;
}

static void tex_invalidate(GpState* s)
{
    // Textures are found by content, so a TMEM invalidate changes nothing here.
    (void) s;
}

// The textures read from [addr, addr + size) go, so the next use decodes the new data (movie frames).
static void mem_changed(GpState* s, u32 addr, u32 size)
{
    bool waited = false;
    int i;

    (void) s;
    batch_flush();
    for (i = 0; i < TEX_CACHE; i++) {
        TexEntry* e = &tex_cache[i];

        if (!e->used || e->efb || e->addr >= addr + size || addr >= e->addr + e->bytes) {
            continue;
        }
        // Earlier draws may still sample it.
        if (!waited) {
            dev_finish();
            waited = true;
        }
        tex_free(e);
    }
    if (waited) {
        tex_forget();
    }
}

static void finish(GpState* s)
{
    (void) s;
    batch_flush();
    if (trace_left != 0) {
        ps3_log("backend: finish %u waits for the RSX\n", frame);
    }
    if (ps3_opt_pipeline) {
        const u32 lag = twin.recording ? FENCE_LAG_TWIN : FENCE_LAG;

        frame_fence[frame % (FENCE_LAG_TWIN + 1)] = dev_fence();
        if (frame >= lag && frame_fence[(frame - lag) % (FENCE_LAG_TWIN + 1)] != 0) {
            dev_fence_wait(frame_fence[(frame - lag) % (FENCE_LAG_TWIN + 1)]);
            if ((s32) (frame - lag - done_frame) > 0) {
                done_frame = frame - lag;
            }
        }
    } else {
        dev_finish();
        frame_fence[frame % (FENCE_LAG_TWIN + 1)] = 0;
        done_frame = frame;
    }
    if (trace_left != 0) {
        ps3_log("backend: finish %u done\n", frame);
    }
    frame++;
}

static void present(GpState* s, u32 xfb)
{
    gx_rsx_present(xfb);
}

static const GpBackend backend = { draw, efb_copy, tlut_load, tex_invalidate, finish, present, mem_changed,
                                   call_list };

const GpBackend* gx_rsx_backend(void)
{
    return &backend;
}

bool gx_rsx_init(void)
{
    u32 off;
    VpSrc z;

    if (initialized) {
        return true;
    }
    if (!dev_init()) {
        return false;
    }
    fp_set_text(false);
    vp_set_text(false);
    // As tall as the largest XFB copy, whose target borrows this depth buffer (alloc_efb).
    alloc_efb();
    off = efb_target.depth_offset;
    tex_temp = memalign(128, MAX_TEX_SIZE * MAX_TEX_SIZE * 4);
    tex_swz = memalign(128, MAX_TEX_SIZE * MAX_TEX_SIZE * 4 * 4 / 3 + 64);
    if (efb_color == NULL || efb_depth == NULL || tex_temp == NULL || tex_swz == NULL) {
        OSReport("GX RSX: no memory for the EFB and texture buffers\n");
        return false;
    }
    memset(tex_bucket, 0xFF, sizeof(tex_bucket));
    // Without its memory the display list cache stays off: lists run as commands.
    vc_reset();
    vc_mem = dev_local_alloc(128, VC_HEAP, &vc_mem_off);
    vc_stage = memalign(128, VC_STAGE);
    if (vc_mem == NULL || vc_stage == NULL) {
        OSReport("GX RSX: no memory for the display list cache\n");
        dev_local_free(vc_mem);
        vc_mem = NULL;
    }
    efb_target.color_pitch = EFB_PITCH;
    efb_target.depth_offset = off;
    efb_target.depth_pitch = EFB_PITCH;
    efb_target.width = (u16) efb_w;
    efb_target.height = (u16) efb_h;
    // The copy pass program: position and texcoord 0 as they are.
    z = vp_t(0, NULL);
    vp_init(&vp_scratch);
    vp_op(&vp_scratch, VOP_MOV, VP_OUT(VO_POS), 0xF, false, vp_in(VA_POS, NULL), z, z);
    vp_op(&vp_scratch, VOP_MOV, VP_OUT(VO_TC0), 0xF, false, vp_in(VA_TEX0, NULL), z, z);
    vp_end(&vp_scratch);
    copy_vp.ucode = malloc(16u * vp_scratch.n);
    memcpy(copy_vp.ucode, vp_scratch.w, 16u * vp_scratch.n);
    copy_vp.n = (u16) vp_scratch.n;
    copy_vp.slot = -1;
    copy_vp.regs = 1;
    copy_vp.inputs = vp_scratch.input_mask;
    copy_vp.outputs = vp_scratch.output_mask;
    {
        static FpEntry plain;

        if (fp_build(&plain, plain_gen(&fp_scratch)) == NULL) {
            return false;
        }
        dev_set_present_programs((const u32(*)[4]) copy_vp.ucode, copy_vp.n, copy_vp.inputs, copy_vp.outputs,
                                 plain.offset, plain.regs, plain.texcoords);
    }
    // A black EFB with the far depth, alpha 1, as an RGB8 EFB reads.
    dev_target(&efb_target);
    efb_bound = true;
    dev_scissor(0, 0, efb_w, efb_h);
    dev_color_mask(true, true);
    dev_clear(true, true, true, 0xFF000000, 0xFFFFFF);
    // The ring draws' vertices from the SPU, written before the RSX may read them.
    vx_init();
    dev_set_flush_hook(flush_jobs);
    cull_arena = memalign(128, CULL_ARENA);
    ps3_log("backend: triangle culling arena %s\n", cull_arena != NULL ? "ready" : "not available: no culling");
    initialized = true;
    return true;
}

// Internal resolution changes from the debug menu: asked on any thread, applied on the GP thread after a present,
// when the RSX is done with the EFB and the XFBs. EFB copies stay at the GameCube size, so only those buffers go.
static float efb_req_sx, efb_req_sy;
static volatile int efb_req_pending;
// The buffers are made again even at the same scale (a tiling change).
static bool efb_realloc;

void gx_rsx_set_efb_tiling(int on)
{
    efb_tiling = on;
    efb_realloc = true;
    efb_req_sx = efb_sx;
    efb_req_sy = efb_sy;
    __atomic_store_n(&efb_req_pending, 1, __ATOMIC_RELEASE);
}

int gx_rsx_efb_tiling(void)
{
    return efb_tiling;
}
// EFB copies at the internal resolution (1) or the GameCube's (0, as before 2026-11-26): the debug menu's A/B for
// their RSX cost. A change frees the textures at the next present, so every copy is made again at the new size.
static volatile int scaled_copies = 1, scaled_copies_changed;
// Fragment program register compaction (fpgen.c) on or off; a change rebuilds every program at the next present.
static volatile int fp_compact = 1, fp_compact_changed;

// The TEV stages in their shortest form (tevgen.c); a change rebuilds every program at the next present.
static volatile int fp_simple = 1;
// Half-precision temps (fp_set_half) and the fog factor from the vertex program (fog_line): A/B.
static volatile int fp_half = 1, fog_vertex_wanted = 1;
void gx_rsx_set_fp_half(int mode)
{
    fp_half = mode;
    __atomic_store_n(&fp_compact_changed, 1, __ATOMIC_RELEASE);
}

void gx_rsx_set_fog_vertex(int on)
{
    fog_vertex_wanted = on;
    __atomic_store_n(&fp_compact_changed, 1, __ATOMIC_RELEASE);
}

void gx_rsx_set_fp_simple(int on)
{
    fp_simple = on;
    __atomic_store_n(&fp_compact_changed, 1, __ATOMIC_RELEASE);
}

// The short form of the common indirect stage (tevgen.c ind_quick): lab A/B; a change rebuilds every program.
static volatile int fp_ind_fast = 1;
void gx_rsx_set_ind_fast(int on)
{
    fp_ind_fast = on;
    __atomic_store_n(&fp_compact_changed, 1, __ATOMIC_RELEASE);
}

int gx_rsx_fp_simple(void)
{
    return fp_simple;
}

void gx_rsx_set_fp_compaction(int on)
{
    fp_compact = on;
    __atomic_store_n(&fp_compact_changed, 1, __ATOMIC_RELEASE);
}

int gx_rsx_fp_compaction(void)
{
    return fp_compact;
}

void gx_rsx_set_scaled_copies(int on)
{
    scaled_copies = on;
    __atomic_store_n(&scaled_copies_changed, 1, __ATOMIC_RELEASE);
}

int gx_rsx_scaled_copies(void)
{
    return scaled_copies;
}

void gx_rsx_request_efb_scale(float sx, float sy)
{
    efb_req_sx = sx;
    efb_req_sy = sy;
    __atomic_store_n(&efb_req_pending, 1, __ATOMIC_RELEASE);
}


static void untile_efb(void)
{
    dev_zcull_unbind();
    if (efb_tiled) {
        dev_untile(TILE_EFB_COLOR);
        dev_untile(TILE_EFB_DEPTH);
        if (scan_ready > 0) {
            for (u32 k = 1; k < DEV_SCAN_BUFS; k++) {
                dev_untile(k + 1);
            }
        }
        efb_tiled = false;
    }
}

// The EFB's buffers go before a new size or layout. The tiled pair stays allocated (and bound while tiling stays
// on): only buffers of the untiled layout are freed.
static void release_efb(void)
{
    bool tiled_buffers = efb_color != NULL && (efb_color == tile_color_mem || (scan_ready > 0 && efb_color == scan[scan_cur].mem));

    if (tiled_buffers && efb_tiling && efb_pitch == tile_pitch) {
        dev_zcull_unbind();
    } else {
        untile_efb();
        if (!tiled_buffers) {
            dev_local_free(efb_color);
            dev_local_free(efb_depth);
        }
    }
    efb_color = efb_depth = NULL;
}

// The tiled buffers, made at the first use: large enough for the largest EFB and its display copies.
static bool tiled_buffers_ready(void)
{
    u32 max_h = (u32) (EFB_HEIGHT * MAX_EFB_SY + 0.999f), max_xfb_h = (u32) (576 * MAX_EFB_SY + 0.999f);

    if (tile_color_mem != NULL) {
        return efb_pitch == tile_pitch;
    }
    tile_pitch = efb_pitch;
    tile_color_size = (tile_pitch * max_h + TILE_ALIGN - 1) & ~(TILE_ALIGN - 1);
    tile_depth_size = (tile_pitch * (max_xfb_h > max_h ? max_xfb_h : max_h) + TILE_ALIGN - 1) & ~(TILE_ALIGN - 1);
    tile_color_mem = dev_local_alloc(TILE_ALIGN, tile_color_size, &tile_color_off);
    tile_depth_mem = dev_local_alloc(TILE_ALIGN, tile_depth_size, &tile_depth_off);
    if (tile_color_mem == NULL || tile_depth_mem == NULL) {
        dev_local_free(tile_color_mem);
        dev_local_free(tile_depth_mem);
        tile_color_mem = tile_depth_mem = NULL;
        ps3_log("backend: no memory for the tiled EFB (%u + %u KB): untiled from now on\n", tile_color_size >> 10,
                tile_depth_size >> 10);
        return false;
    }
    return true;
}

static bool alloc_efb(void)
{
    u32 off;
    bool tile = efb_tiling && dev_tiled_pitch(EFB_PITCH) == EFB_PITCH;
    u32 csize = EFB_PITCH * efb_h, dsize = EFB_PITCH * (xfb_max_h > efb_h ? xfb_max_h : efb_h);

    if (tile && !tiled_buffers_ready()) {
        // No tiled buffers: the untiled layout, with its own pitch.
        efb_tiling = 0;
        gx_rsx_set_efb_scale(efb_sx, efb_sy);
        tile = false;
        csize = EFB_PITCH * efb_h;
        dsize = EFB_PITCH * (xfb_max_h > efb_h ? xfb_max_h : efb_h);
    }
    if (tile) {
        efb_color = scan_ready > 0 ? scan[scan_cur].mem : tile_color_mem;
        efb_depth = tile_depth_mem;
        efb_target.color_offset = scan_ready > 0 ? scan[scan_cur].off : tile_color_off;
        off = tile_depth_off;
        if (!efb_tiled) {
            efb_tiled = dev_tile(TILE_EFB_COLOR, tile_color_off, tile_color_size, tile_pitch);
            efb_tiled = dev_tile(TILE_EFB_DEPTH, tile_depth_off, tile_depth_size, tile_pitch) && efb_tiled;
            if (scan_ready > 0) {
                for (u32 k = 1; k < DEV_SCAN_BUFS; k++) {
                    dev_tile(k + 1, scan[k].off, tile_color_size, tile_pitch);
                }
            }
        }
    } else {
        efb_color = dev_local_alloc(128, csize, &efb_target.color_offset);
        efb_depth = dev_local_alloc(128, dsize, &off);
        if (efb_color == NULL || efb_depth == NULL) {
            dev_local_free(efb_color);
            dev_local_free(efb_depth);
            efb_color = efb_depth = NULL;
            return false;
        }
    }
    // ZCull covers the EFB's own size (the XFB copies that borrow this depth buffer do not test depth).
    dev_zcull_bind(off, efb_w, efb_h);
    efb_target.color_pitch = EFB_PITCH;
    efb_target.depth_offset = off;
    efb_target.depth_pitch = EFB_PITCH;
    efb_target.width = (u16) efb_w;
    efb_target.height = (u16) efb_h;
    return true;
}

static void apply_efb_scale(void)
{
    float old_sx = efb_sx, old_sy = efb_sy;
    int i;

    if (!__atomic_exchange_n(&efb_req_pending, 0, __ATOMIC_ACQUIRE)) {
        return;
    }
    gx_rsx_set_efb_scale(efb_req_sx, efb_req_sy);
    if (efb_sx == old_sx && efb_sy == old_sy && !efb_realloc) {
        return;
    }
    efb_realloc = false;
    batch_flush();
    dev_finish();
    // The EFB copies were made at the old scale.
    free_textures(false);
    release_efb();
    for (i = 0; i < XFBS; i++) {
        if (xfbs[i].scan != 0) {
            scan[xfbs[i].scan - 1].state = SCAN_FREE;
        }
        dev_local_free(xfbs[i].mem);
        memset(&xfbs[i], 0, sizeof(xfbs[i]));
    }
    if (!alloc_efb()) {
        ps3_log("backend: no memory for a %ux%u EFB, back to the previous size\n", efb_w, efb_h);
        gx_rsx_set_efb_scale(old_sx, old_sy);
        if (!alloc_efb()) {
            gx_rsx_set_efb_scale(1.0f, 1.0f);
            alloc_efb();
        }
    }
    ps3_log("backend: EFB now %ux%u (scale %.2f x %.2f)\n", efb_w, efb_h, efb_sx, efb_sy);
    if (efb_color != NULL) {
        dev_target(&efb_target);
        efb_bound = true;
        dev_scissor(0, 0, efb_w, efb_h);
        dev_color_mask(true, true);
        dev_clear(true, true, true, 0xFF000000, 0xFFFFFF);
    }
    efb_bound = false;
    memo.state_ok = false;
}

// Twin frames ------------------------------------------------------------------------------------------------------------

u32 ps3_twin_part[4]; // the frames not whole: too many setups, not the TV's shape, nothing drawn, no camera
u32 ps3_twin_count[8]; // frames doubled; not: no history, not a whole frame, broken stream, no buffer, SPU error, program lost
static u32 twin_picks; // draws the twin SPU matched among several with one key
static u32 twin_jumps; // texture scrolls that jumped by other than a whole number (half_tex)
u32 ps3_twin_stat[8];  // sums: moved, camera, still, seeks, stream words, written words, the GP's wait in us

static void twin_mark(const GpState* s, const void* vp, const void* fp, int prim)
{
    TwinRec* r;
    u32 key, obj = s->bp[0x7C] & 0xFFFFFF;

    if (!dev_capturing()) {
        return;
    }
    if (twin.nrecs >= TWIN_MAX_RECS) {
        twin.overflow = true;
        return;
    }
    key = obj * 2654435769u ^ (u32) (uintptr_t) vp * 31u ^ (u32) (uintptr_t) fp * 17u ^ twin_list * 40503u ^ (u32) prim;
    key ^= key >> 15;
    // TWIN_KEY_COPY: the draw reads a copy of this frame's screen.
    key = draw_reads_copy ? key | TWIN_KEY_COPY : key & ~TWIN_KEY_COPY;
    r = &twin.recs[twin.cur % TWIN_STREAMS][twin.nrecs++];
    r->key = obj != 0 ? key | 0x80000000u : key & 0x7FFFFFFFu;
    r->at = dev_capture_at();
}

// GP thread, in order with the draws: the camera of this frame.
void gx_rsx_view(const float view[12])
{
    const float (*v)[4] = (const float (*)[4]) view;
    int r, c;

    batch_flush();
    memcpy(twin.view, view, 48);
    twin.view_ok = true;
    twin.half_ok = twin.last_view_ok;
    if (!twin.half_ok) {
        return;
    }
    // last view * inverse of this one, and half way from there to the identity.
    for (r = 0; r < 3; r++) {
        const float* p = twin.last_view[r];
        float d[4];

        for (c = 0; c < 3; c++) {
            d[c] = p[0] * v[c][0] + p[1] * v[c][1] + p[2] * v[c][2];
        }
        d[3] = p[3] - (d[0] * v[0][3] + d[1] * v[1][3] + d[2] * v[2][3]);
        for (c = 0; c < 4; c++) {
            twin.half[r][c] = (d[c] + (r == c ? 1.0f : 0.0f)) * 0.5f;
        }
    }
}

static void twin_mark_forget(void);
// GP thread: GXPs3Mark.
void gx_rsx_mark(u32 mark)
{
    static DevSkip same;

    batch_flush();
    // A clouds' layer still open is laid over the picture now: the glow's target is the layer's own memory, and over itself
    // the RSX hangs.
    cloud_step(NULL, false);
    switch (mark) {
    case 1:
    case 2:
        if (mark == 1 && ps3_scratch_ready) {
            scratch_target = efb_target;
            scratch_target.color_offset = scratch_off;
            draw_target = &scratch_target;
        } else {
            dev_barrier();
            draw_target = &efb_target;
        }
        efb_bound = false;
        memo.state_ok = false;
        break;
    case 3:
        dev_skip_begin(&same);
        break;
    case 5:
        dof_armed = true;
        break;
    case 6:
        dof_armed = false;
        break;

    case 4: {
        u32 to = dev_skip_end(&same);

        if (to == 0) {
            break;
        }
        if (twin.nsame < 8) {
            twin.same[twin.nsame][0] = same.at;
            twin.same[twin.nsame++][1] = to;
        }
        twin_mark_forget();
        break;
    }
    }
}

static bool twin_alloc(void)
{
    u32 io, i, off = 0;
    u8 *p, *q;

    if (twin.mem != 0) {
        return twin.mem > 0;
    }
    twin.mem = -1;
    p = dev_stream_alloc(2 * TWIN_STREAMS * TWIN_STREAM_BYTES, &io);
    q = p != NULL ? memalign(128, TWIN_STREAMS * (TWIN_MAX_RECS * 8 + 128 + TWIN_MAX_RECS * 4 + 128 + TWIN_LOG_BYTES + TWIN_CKPT_BYTES)) : NULL;
    if (q == NULL) {
        ps3_log("backend: no memory for the twin frames\n");
        return false;
    }
    for (i = 0; i < 2 * TWIN_STREAMS; i++) {
        u32* at = (u32*) (p + i * TWIN_STREAM_BYTES);

        if (i < TWIN_STREAMS) {
            twin.stream[i] = at;
            twin.stream_io[i] = io + i * TWIN_STREAM_BYTES;
        } else {
            twin.out[i - TWIN_STREAMS] = at;
            twin.out_io[i - TWIN_STREAMS] = io + i * TWIN_STREAM_BYTES;
        }
    }
    for (i = 0; i < TWIN_STREAMS; i++) {
        twin.recs[i] = (TwinRec*) (q + off);
        twin.hist[i].recs_ea = (u32) (uintptr_t) (q + off);
        off += TWIN_MAX_RECS * 8 + 128;
        twin.hist[i].pos_ea = (u32) (uintptr_t) (q + off);
        off += TWIN_MAX_RECS * 4 + 128;
        twin.hist[i].log_ea = (u32) (uintptr_t) (q + off);
        off += TWIN_LOG_BYTES;
        twin.hist[i].ckpt_ea = (u32) (uintptr_t) (q + off);
        off += TWIN_CKPT_BYTES;
    }
    twin.mem = 1;
    ps3_log("backend: twin frames ready\n");
    return true;
}

// The next frame's commands are recorded from here. The RSX has just been given a whole frame.
static void twin_record(void)
{
    u32 k = twin.cur % TWIN_STREAMS;

    twin.nrecs = 0;
    twin.overflow = false;
    if (twin.fence[k] != 0) {
        dev_fence_wait(twin.fence[k]);
    }
    // The job after this buffer's last one read its history; both are over long since, as a rule.
    if (twin.seq[(k + 1) % TWIN_STREAMS] != 0) {
        ps3_spujob_wait(SPUQ_TWIN, twin.seq[(k + 1) % TWIN_STREAMS]);
    }
    dev_capture_begin(twin.stream[k], twin.stream_io[k], TWIN_STREAM_BYTES);
    twin.nsame = 0;
    dev_state_forget();
    // The stream loads every vertex program it uses: they take each other's place in the RSX's 512 slots during a
    // frame, and the second run would find the wrong ones.
    vp_forget();
    vp_current = NULL;
}

// The stream so far goes to the RSX and the rest of the frame after it, as without twin frames.
static void twin_stop(void)
{
    if (dev_capturing() && dev_capture_end() != 0) {
        dev_call(twin.stream_io[twin.cur % TWIN_STREAMS]);
    }
    if (twin.recording) {
        twin.fence[twin.cur % TWIN_STREAMS] = dev_fence();
        twin.cur++;
    }
    twin.recording = twin.old_ok = twin.last_view_ok = twin.half_ok = twin.view_ok = false;
    dev_flips_ahead = 0;
}

uint64_t ps3_twin_wait[4]; // the same, never cleared
static uint64_t twin_us[4]; // GP waits: a free buffer, the output stream, the flips, the next stream
// ---- Uncapped: flip pacing ----
// Without v-sync a flip happens as soon as the RSX gets to it, so the pictures of a frame would come in a burst. Each
// flip waits instead for its slot: six a game frame (two refreshes), released by a thread on the TV's refreshes.
// Twin frames take a slot every 3 (60 a second); uncapped with a second picture in between every 2 (90 a second).
// A slot's label is one of 32 in turn: it is written only once the RSX is past the flip that last waited on it.
volatile int ps3_uncapped;          // the menu: Uncapped is the frame rate
volatile int ps3_opt_extra = 1;     // lab: 0 no second picture in between
u32 ps3_pace_stat[4];               // pictures paced, late ones, frames with a second picture in between, without
static volatile u32 pace_now;       // the last slot released
static u32 pace_last;               // the GP's last slot given to a flip
static volatile u32 pace_ring[16], pace_head, pace_tail; // the slots given, oldest first, for the late check
static volatile u32 pace_late;
static volatile int pace_started;
extern u32 ps3_vblank_count(void);

static void pace_release_to(u32 slot)
{
    const u32 passed = dev_pace_passed(), arrived = dev_pace_arrived();

    while ((s32) (pace_now - slot) < 0) {
        const u32 n = pace_now + 1;
        const u32 tail = pace_tail;

        // Slot n - 32 shares the label: not while a flip still waits for it.
        if (tail != pace_head && (s32) (n - 32 - pace_ring[tail % 16]) >= 0 && (s32) (pace_ring[tail % 16] - passed) > 0) {
            break;
        }
        dev_pace_release(n);
        pace_now = n;
    }
    // Done or late: a picture that was not there a slot after its own.
    while (pace_tail != pace_head) {
        const u32 t = pace_ring[pace_tail % 16];

        if ((s32) (arrived - t) >= 0) {
            pace_tail++;
        } else if ((s32) (pace_now - t) > 1) {
            pace_late++;
            ps3_pace_stat[1]++;
            pace_tail++;
        } else {
            break;
        }
    }
}

static void pace_main(void* arg)
{
    const uint64_t third = 5561ull * 798 / 10; // a third of a refresh, in time base ticks
    u32 v = ps3_vblank_count();

    (void) arg;
    for (;;) {
        u32 n, i;
        uint64_t t0;

        while ((n = ps3_vblank_count()) == v) {
            usleep(200);
        }
        v = n;
        t0 = ps3_prof_now();
        for (i = 0; i < 3; i++) {
            while (ps3_prof_now() - t0 < i * third) {
                usleep(200);
            }
            pace_release_to(64 + 3 * v + i);
        }
    }
}

// GP thread: the slot of the next flip, `step` slots after the last one (now, when that is past).
static void pace_flip(u32 step)
{
    u32 t;

    if (!pace_started) {
        const u32 now = 64 + 3 * ps3_vblank_count();

        dev_pace_init(now);
        pace_now = pace_last = now;
        pace_started = 1;
        if (ps_thread_start(pace_main, NULL, "flip pace") != 0) {
            pace_started = -1;
        }
        ps3_log("backend: flip pacing %s\n", pace_started > 0 ? "started" : "did not start");
    }
    if (pace_started < 0 || pace_head - pace_tail >= 15) {
        return;
    }
    t = pace_last + step;
    if ((s32) (t - pace_now) < 0) {
        t = pace_now;
    }
    pace_last = t;
    pace_ring[pace_head % 16] = t;
    __asm__ volatile("sync" ::: "memory");
    pace_head++;
    ps3_pace_stat[0]++;
    dev_pace_flip(t);
}

static u32 twin_pace_step; // 0: flips as v-sync takes them; else the slots between this frame's pictures

volatile int ps3_present_kind; // 1: the picture being shown is an in-between one of twin frames, 2: a real one

static void twin_flip(u32 k, const GxRsxScreen* screen)
{
    uint64_t t0 = ps3_prof_now();

    ps3_present_kind = k == twin.shown ? 2 : 1;
    if (twin_pace_step != 0) {
        pace_flip(twin_pace_step);
    }
    scan[k].state = SCAN_COPIED;
    if (ps3_opt_gpuprof > 2) {
        dev_stamp(k == twin.shown ? 503 : 506);
    }
    dev_barrier();
    if (ps3_opt_gpuprof > 2) {
        dev_stamp(k == twin.shown ? 504 : 507);
    }
    // Shown as it is only at the TV's size: a smaller picture is scaled up by the copy.
    if (!screen->wide || !dev_scan_size(twin.w, twin.h) || !dev_present_scan(k, &screen->overlay)) {
        dev_present(scan[k].off, tile_pitch, twin.w, twin.h, screen->wide, &screen->overlay);
    }
    if (ps3_opt_gpuprof > 2) {
        dev_stamp(k == twin.shown ? 505 : 508);
        if (k == twin.shown && stats.presents % 40 < 2) {
            uint64_t t[9];
            int i;

            for (i = 0; i < 9; i++) {
                t[i] = dev_stamp_read(500 + i);
            }
            ps3_log("lab: picture's end: us: depth clear %d, to the clear %d, the clear %d, to the flip's barrier %d, barrier %d, flip %d; twin: barrier %d, flip %d, from its flip to the own clear %d\n",
                    (int) ((s64) (dev_stamp_read(509) - t[1]) / 1000),
                    (int) ((s64) (t[1] - t[0]) / 1000), (int) ((s64) (t[2] - t[1]) / 1000), (int) ((s64) (t[3] - t[2]) / 1000),
                    (int) ((s64) (t[4] - t[3]) / 1000), (int) ((s64) (t[5] - t[4]) / 1000), (int) ((s64) (t[7] - t[6]) / 1000),
                    (int) ((s64) (t[8] - t[7]) / 1000), (int) ((s64) (t[0] - t[8]) / 1000));
        }
    }
    scan[k].state = SCAN_SHOWN;
    scan[k].flip = dev_flips_queued();
    scan_shown++;
    stats.presents++;
    twin_us[2] += ps3_prof_now() - t0;
    ps3_twin_wait[2] += ps3_prof_now() - t0;
}

// The SPU's part: the in-between frame of the stream, into twin.out. The buffer it is drawn in, or -1.
volatile int ps3_wipe_visible; // the main thread (warp_bridge.cpp)

static float twin_weight = 0.5f; // how much of the last frame the picture in between takes (1/3 with a second one)

// Uncapped: the outputs of the second picture in between, at its first use. False: no memory, none made.
static bool twin_alloc2(void)
{
    u32 io, i;
    u8* p;

    if (twin.mem2 != 0) {
        return twin.mem2 > 0;
    }
    twin.mem2 = -1;
    p = dev_stream_alloc(TWIN_STREAMS * TWIN_STREAM_BYTES, &io);
    if (p == NULL) {
        ps3_log("backend: no memory for a second picture in between: uncapped stays at two pictures a frame\n");
        return false;
    }
    for (i = 0; i < TWIN_STREAMS; i++) {
        twin.out2[i] = (u32*) (p + i * TWIN_STREAM_BYTES);
        twin.out2_io[i] = io + i * TWIN_STREAM_BYTES;
    }
    twin.mem2 = 1;
    return true;
}

// Uncapped: the picture 1/3 of the way from the last frame, before the one at 2/3 (twin_make). Its job goes first and
// leaves the stream as it is (no jumps over the same parts: the second job reads it after). The buffer, or -1.
static int twin_make2(u32 k, u32 words)
{
    static TwinJob jobs[TWIN_STREAMS];
    static TwinResult results[TWIN_STREAMS];
    TwinJob* j = &jobs[k];
    TwinHist* now = &twin.hist[k];
    SpuJob job;
    int mid;

    if (!twin.old_ok || !twin_alloc2()) {
        return -1;
    }
    mid = scan_free();
    if (mid < 0) {
        return -1;
    }
    // Not given out again before its flip.
    scan[mid].state = SCAN_COPIED;
    now->count = twin.nrecs;
    memcpy(now->view, twin.view, 48);
    memset(j, 0, sizeof(*j));
    j->stream_ea = (u32) (uintptr_t) twin.stream[k];
    j->words = words;
    j->stream_io = twin.stream_io[k];
    j->now = *now;
    j->before = twin.hist[(twin.cur + TWIN_STREAMS - 1) % TWIN_STREAMS];
    j->out_ea = (u32) (uintptr_t) twin.out2[k];
    j->out_io = twin.out2_io[k];
    j->out_bytes = TWIN_STREAM_BYTES;
    j->weight = 2.0f / 3.0f;
    j->flags = (u32) ps3_opt_bakedmatch;
    *(volatile u32*) twin.out2[k] = 0x20000000u | twin.out2_io[k];
    __asm__ volatile("sync" ::: "memory");
    j->from0 = scan[twin.shown].off;
    j->to0 = scan[mid].off;
    j->from1 = scan[twin.next].off;
    j->to1 = scan[twin.shown].off;
    memset(&job, 0, sizeof(job));
    job.type = SPUJOB_TWIN;
    job.a[0] = (u32) (uintptr_t) j;
    job.a[1] = (u32) (uintptr_t) &results[k];
    results[k].status = 0;
    if (ps3_spujob_submit(SPUQ_TWIN, &job) == 0) {
        scan[mid].state = SCAN_FREE;
        return -1;
    }
    return mid;
}

static int twin_make(u32 k, u32 words, u32* why)
{
    static TwinJob jobs[TWIN_STREAMS];
    static TwinResult results[TWIN_STREAMS];
    static u32 last_seq, last;
    const TwinResult result = results[last];
    const bool done = last_seq != 0 && ps3_spujob_done(SPUQ_TWIN, last_seq);
    u32 seq;
    TwinJob* j = &jobs[k];
    TwinHist* now = &twin.hist[k];
    uint64_t t0 = ps3_prof_now();
    SpuJob job;
    int mid = -1;

    *why = !twin.old_ok ? 1 : 0;
    if (*why == 0) {
        mid = scan_free();
        twin_us[0] += ps3_prof_now() - t0;
        ps3_twin_wait[0] += ps3_prof_now() - t0;
        *why = mid < 0 ? 4 : 0;
    }
    now->count = twin.nrecs;
    memcpy(now->view, twin.view, 48);
    memset(j, 0, sizeof(*j));
    j->stream_ea = (u32) (uintptr_t) twin.stream[k];
    j->words = words;
    j->stream_io = twin.stream_io[k];
    j->now = *now;
    j->weight = twin_weight;
    j->flags = (u32) ps3_opt_bakedmatch;
    if (*why == 0) {
        // (The output buffer is free: twin_record waited for the fence behind both of this number's streams.)
        j->before = twin.hist[(twin.cur + TWIN_STREAMS - 1) % TWIN_STREAMS];
        j->out_ea = (u32) (uintptr_t) twin.out[k];
        j->out_io = twin.out_io[k];
        j->out_bytes = TWIN_STREAM_BYTES;
        j->nsame = twin.nsame;
        memcpy(j->same, twin.same, sizeof(j->same));
        // The RSX stays at the first word until the SPU writes the real one.
        *(volatile u32*) twin.out[k] = 0x20000000u | twin.out_io[k];
        __asm__ volatile("sync" ::: "memory");
        j->from0 = scan[twin.shown].off;
        j->to0 = scan[mid].off;
        j->from1 = scan[twin.next].off;
        j->to1 = scan[twin.shown].off;
    }
    memset(&job, 0, sizeof(job));
    job.type = SPUJOB_TWIN;
    job.a[0] = (u32) (uintptr_t) j;
    job.a[1] = (u32) (uintptr_t) &results[k];
    if (results[k].status != 0 && twin.cur % 60 == 0) {
        // (this stream number's last job: done, as twin_record waited for its fence)
        ps3_log("backend: twin job: %u setups, %u picks, %u seeks, %u chain steps, %u log reads, status %u, log %u KB; "
                "SPU us: all %u, match+blend %u (copy %u, pick %u, seek %u, rows %u), rows out %u, log %u\n",
                results[k].recs, results[k].picks, results[k].seeks, results[k].walks, results[k].logs, results[k].status,
                results[k].max_log * 16 / 1024, results[k].t_all / 80, results[k].t_blend / 80, results[k].t_copy / 80, results[k].t_pick / 80,
                results[k].t_seek / 80, results[k].t_rows / 80, results[k].t_emit / 80,
                results[k].t_log / 80);
    }
    results[k].status = 0;
    seq = ps3_spujob_submit(SPUQ_TWIN, &job);
    last_seq = twin.seq[k] = seq;
    last = k;
    ps3_twin_stat[6] += (u32) ((ps3_prof_now() - t0) * 10 / 798);
    // How the last one went: its frame in between was skipped if badly (it showed an older picture).
    if (seq == 0 || (done && result.status != TWIN_OK)) {
        static u32 told;

        if (told++ < 20) {
            ps3_log("backend: twin frame: SPU status %u (job %u)\n", result.status, seq);
        }
        ps3_twin_count[5]++;
    }
    if (seq == 0) {
        *why = 5;
        twin.old_ok = false;
        return -1;
    }
    twin.old_ok = true;
    if (*why != 0) {
        return -1;
    }
    if (!done) {
        return mid;
    }
    ps3_twin_stat[0] += result.moved;
    ps3_twin_stat[1] += result.camera;
    ps3_twin_stat[2] += result.still;
    ps3_twin_stat[3] += result.seeks;
    ps3_twin_stat[7] += result.wraps;
    twin_picks += result.picks;
    if (result.jumps != 0 && twin_jumps < 3000) {
        u32 n = result.jumps < 4 ? result.jumps : 4, i;

        for (i = 0; i < n; i++) {
            ps3_log("backend: twin change %d: %.4f was %.4f, key %06x\n", (int) result.jump[i][0], result.jump[i][1],
                    result.jump[i][2], (u32) result.jump[i][3]);
        }
    }
    twin_jumps += result.jumps;
    ps3_twin_stat[4] += words;
    ps3_twin_stat[5] += result.out_words;
    {
        static bool told;

        if (!told) {
            ps3_log("backend: first twin frame: %u words -> %u, %u targets, %u labels, %u setups\n", words,
                    result.out_words, result.targets, result.labels, twin.nrecs);
            told = true;
        }
    }
    return mid;
}

// At the display copy to xfb, which the EFB itself became (scan_out): the recorded frame goes to the RSX and is shown,
// and before it the frame in between. Then the recording starts again.
// Uncapped: the RSX's time for each picture, by time stamps around each one's commands (4 frames of 3, read 4 frames
// later), and whether a frame may have a second picture in between: three pictures have to fit in a game frame.
#define PACE_STAMP 520
static u32 pace_frame, pace_pics[4];
static u32 pace_pic_us; // the RSX's time for a picture, smoothed; 0 not known
static int pace_two;

static void pace_measure(void)
{
    const u32 f = pace_frame % 4;
    u32 i, sum = 0;

    for (i = 0; i < pace_pics[f]; i++) {
        const uint64_t a = dev_stamp_read(PACE_STAMP + f * 6 + i * 2), b = dev_stamp_read(PACE_STAMP + f * 6 + i * 2 + 1);

        sum += b > a && b - a < 100000000ull ? (u32) ((b - a) / 1000) : 0;
    }
    if (pace_pics[f] != 0) {
        const u32 us = sum / pace_pics[f];

        pace_pic_us = pace_pic_us == 0 ? us : (pace_pic_us * 3 + us) / 4;
    }
    pace_pics[f] = 0;
    // Uncapped: as many pictures as the RSX has room for. A 33.3 ms frame holds 2 (60 a second) or 3 (90); in
    // between, the share of frames with 3 follows the room left (error diffusion), with 8% kept free.
    {
        static float acc;
        float extra = pace_pic_us != 0 ? 33333.0f * 0.92f / (float) pace_pic_us - 2.0f : 0.0f;

        extra = extra < 0.0f ? 0.0f : extra > 1.0f ? 1.0f : extra;
        acc += extra;
        pace_two = acc >= 1.0f;
        if (pace_two) {
            acc -= 1.0f;
        }
    }
}

static void pace_stamp(bool end)
{
    const u32 f = pace_frame % 4;

    if (pace_pics[f] < 3) {
        dev_stamp(PACE_STAMP + f * 6 + pace_pics[f] * 2 + end);
        pace_pics[f] += end;
    }
}

static void twin_frame(u32 xfb)
{
    GxRsxScreen screen = { false, { NULL, 0, 0, 0 } };
    u32 k = twin.cur % TWIN_STREAMS, words, why = 0;
    int i, mid = -1, mid2 = -1;

    ps3_tl('G', "twin begins");
    ps3_twin_ready = ps3_opt_twin;
    if (!ps3_twin_wanted || !ps3_opt_twin || !twin_alloc()) {
        twin_stop();
        return;
    }
    if (screen_fn != NULL) {
        screen_fn(&screen);
    }
    xf_widescreen = false;
    if (twin.recording) {
        const bool flat = !twin.view_ok && ps3_wipe_visible;

        words = dev_capture_end();
        if (flat) {
            memset(twin.view, 0, sizeof(twin.view));
            twin.view[0][0] = twin.view[1][1] = twin.view[2][2] = 1.0f;
        }
        if (flat != twin.flat) {
            twin.old_ok = false; // from a scene to its still, or back
            twin.flat = flat;
        }
        if (words == 0) {
            why = 3; // broken on the way: all of it is with the RSX already
            twin.old_ok = false;
        } else if (twin.overflow || (!twin.view_ok && !flat) || twin.nrecs == 0 || !screen.wide) {
            why = 2;
            // Which: a black screen while loading has no camera and no setups; a visible one would show up here.
            ps3_twin_part[twin.overflow ? 0 : !screen.wide ? 1 : twin.nrecs == 0 ? 2 : 3]++;
            twin.old_ok = false;
        } else {
            const bool paced = ps3_uncapped && !dev_vsync();
            bool two;

            if (paced) {
                pace_frame++;
                pace_measure();
            } else {
                pace_pic_us = 0;
                pace_two = 0;
            }
            two = paced && ps3_opt_extra && pace_two;

            mid2 = two ? twin_make2(k, words) : -1;
            twin_weight = mid2 >= 0 ? 1.0f / 3.0f : 0.5f;
            mid = twin_make(k, words, &why);
            ps3_pace_stat[mid2 >= 0 ? 2 : 3] += ps3_uncapped && !dev_vsync();
        }
        twin_pace_step = dev_vsync() ? 0 : mid2 >= 0 ? 2 : 3;
        if (mid2 >= 0) {
            DevTarget target = efb_target;

            target.color_offset = scan[mid2].off;
            dev_target(&target);
            dev_scissor(0, 0, twin.w, twin.h);
            dev_clear(true, true, false, twin.clear, 0);
            pace_stamp(false);
            dev_call(twin.out2_io[k]);
            pace_stamp(true);
            twin_flip((u32) mid2, &screen);
        }
        if (mid >= 0) {
            DevTarget target = efb_target;

            target.color_offset = scan[mid].off;
            dev_target(&target);
            dev_scissor(0, 0, twin.w, twin.h);
            dev_clear(true, true, false, twin.clear, 0);
            if (ps3_uncapped && !dev_vsync()) {
                pace_stamp(false);
            }
            dev_call(twin.out_io[k]);
            if (ps3_uncapped && !dev_vsync()) {
                pace_stamp(true);
            }
            twin_flip((u32) mid, &screen);
            // (The second frame goes without what the first one left the same: the SPU's jumps.)
            twin_skipped[1] += twin.nsame;
        }
        ps3_twin_count[why]++;
        if (words != 0) {
            const bool stamp = ps3_uncapped && !dev_vsync() && why == 0;

            if (stamp) {
                pace_stamp(false);
            }
            dev_call(twin.stream_io[k]);
            if (stamp) {
                pace_stamp(true);
            }
        }
        twin_flip(twin.shown, &screen);
        // One fence behind both: one in between would come before the stream's own, which have lower numbers.
        twin.fence[k] = dev_fence();
        twin.cur++;
    } else {
        // Recording starts with the next frame.
        twin_pace_step = dev_vsync() ? 0 : 3;
        twin.old_ok = false;
        twin_flip(twin.shown, &screen);
    }
    stage_frame();
    memcpy(twin.last_view, twin.view, sizeof(twin.view));
    twin.last_view_ok = twin.old_ok && !twin.flat;
    twin.view_ok = twin.half_ok = false;
    for (i = 0; i < XFBS; i++) {
        if (xfbs[i].scan != 0 && xfbs[i].addr == xfb) {
            xfbs[i].twin = true;
        }
    }
    after_present();
    twin.recording = true;
    ps3_tl('G', "twin done");
    {
        uint64_t t1 = ps3_prof_now();

        twin_record();
        twin_us[3] += ps3_prof_now() - t1;
        ps3_twin_wait[3] += ps3_prof_now() - t1;
    }
    dev_flips_ahead = 1;
    if (twin.cur % 12 == 0) {
        // (a running count: the difference over 12 frames)
        static u32 ring_last;

        dev_ring_used = (dev_ring_total - ring_last) / 12;
        ring_last = dev_ring_total;
    }
    if (twin.cur % 120 == 0) {
        ps3_log("backend: twin waits per frame: buffer %u us, out %u, flips %u, stream %u; vertex ring %u KB per frame; left out: %u copies, %u passes\n",
                (u32) (twin_us[0] / 9576), (u32) (twin_us[1] / 9576), (u32) (twin_us[2] / 9576),
                (u32) (twin_us[3] / 9576), dev_ring_used >> 10, twin_skipped[0] / 120, twin_skipped[1] / 120);
        twin_skipped[0] = twin_skipped[1] = 0;
        memset(twin_us, 0, sizeof(twin_us));
        ps3_log("backend: twin scrolls that started again 2+ pictures away: %u so far, wraps %u; draws matched among "
                "several of one key %u\n", ps3_twin_stat[7], twin_jumps, twin_picks);
        {
            extern u32 dev_zc_invalidates;

            ps3_log("backend: draws with indirect texturing %u, with a two-compare alpha test %u; ZCull invalidated %u "
                    "times in 120 frames\n", ind_draws, at2_draws, dev_zc_invalidates);
            {
                static u32 last_t[3], last_v;
                u32 t[3], v;

                vx_light_stats(t, &v);
                static u32 last_loads;

                ps3_log("backend: vertex program loads per frame %u\n", (stats.vp_loads - last_loads) / 120);
                ps3_log("backend: cached lists found written: %u with the same bytes, %u changed, hashing %u us in 120 "
                        "frames (opt vchash %d)\n", ps3_vc_same, ps3_vc_changed, ps3_vc_hash_us, ps3_opt_vchash);
                ps3_vc_same = ps3_vc_changed = ps3_vc_hash_us = 0;
                last_loads = stats.vp_loads;
                ps3_log("backend: lit on the vertex SPU: %u draws, %u vertices (%u on the PPE) in 120 frames; SPU us "
                        "per frame: gather %u, light %u, write %u (%u vertices)\n", lit_draws, lit_verts, lit_ppe,
                        (t[0] - last_t[0]) / 80 / 120, (t[1] - last_t[1]) / 80 / 120, (t[2] - last_t[2]) / 80 / 120,
                        (v - last_v) / 120);
                memcpy(last_t, t, sizeof(t));
                last_v = v;
            }
            if (lit_draws != 0) {
                char b[1024];
                int n = snprintf(b, sizeof(b), "chan %04x %04x amb %.3g %.3g %.3g %.3g mat %.3g %.3g %.3g %.3g dq %g %g;",
                                 (unsigned) lit_block.chan_c, (unsigned) lit_block.chan_a, lit_block.amb[0],
                                 lit_block.amb[1], lit_block.amb[2], lit_block.amb[3], lit_block.mat[0], lit_block.mat[1],
                                 lit_block.mat[2], lit_block.mat[3], lit_block.dq_pos, lit_block.dq_nrm);
                for (int li = 0; li < 8 && n < (int) sizeof(b) - 120; li++) {
                    const float(*L)[4] = lit_block.light[li];

                    n += snprintf(b + n, sizeof(b) - n, " L%d c %.2g %.2g %.2g %.2g k %.3g %.3g %.3g d %.3g %.3g %.3g;", li,
                                  L[0][0], L[0][1], L[0][2], L[0][3], L[1][0], L[1][1], L[1][2], L[2][0], L[2][1], L[2][2]);
                }
                ps3_log("backend: lit block %s\n", b);
            }
            lit_draws = lit_verts = lit_ppe = 0;
            dev_zc_invalidates = 0;
        }
        ind_draws = at2_draws = 0;
        if (ps3_pace_stat[0] != 0) {
            ps3_log("backend: paced flips %u (after their slot %u); frames with 2 pictures in between %u, with 1 %u; RSX %u us a picture\n",
                    ps3_pace_stat[0], ps3_pace_stat[1], ps3_pace_stat[2], ps3_pace_stat[3], pace_pic_us);
        }
    }
}

static void after_present(void);
static void pending_changes(void);

static void twin_mark_forget(void)
{
    after_present();
    vp_forget();
    dev_state_forget();
}

static void after_present(void)
{
    // The present pass leaves its own state, and the console's flip runs gcm's state reset (all texture units
    // off). The present can come mid-frame, so every binding goes; A/B: the old way, which drew those black.
    efb_bound = false;
    fp_current = NULL;
    vp_current = NULL;
    bound_layout = NULL;
    if (ps3_diag.gx_ab & 16777216) {
        textures_bound = false;
    } else {
        tex_forget();
    }
    vc_valid = false;
    memo.state_ok = false;
    // The XMB draws at the flip with its own vertex program, over the loaded ones (the libgcm way loads
    // the program at each set, so the system need not keep them); the constants go up again already.
    if (overlay_on) {
        overlay_presents = OVERLAY_TAIL;
    }
    if (overlay_presents != 0) {
        overlay_presents--;
        vp_forget();
    }
}

static void pending_changes(void)
{
    apply_efb_scale();
    if (__atomic_exchange_n(&scaled_copies_changed, 0, __ATOMIC_ACQ_REL)) {
        free_textures(false);
    }
    if (__atomic_exchange_n(&swizzle_all_changed, 0, __ATOMIC_ACQ_REL)) {
        free_textures(false);
    }
    if (__atomic_exchange_n(&fp_compact_changed, 0, __ATOMIC_ACQ_REL)) {
        fp_set_compaction(fp_compact != 0);
        tev_set_simplify(fp_simple != 0);
        tev_set_ind_fast(fp_ind_fast != 0);
        fp_set_propagation(fp_compact != 0);
        fp_set_half(fp_half);
        fog_vertex = fog_vertex_wanted;
        memo.fog_ok = false;
        memset(memo.fog_src, 0xFF, sizeof(memo.fog_src));
        clear_fp_cache();
    }
}

void gx_rsx_present(u32 xfb)
{
    uint64_t t = ps3_prof_now();
    GxRsxScreen screen = { false, { NULL, 0, 0, 0 } };
    int i;

    batch_flush();
    if (screen_fn != NULL) {
        screen_fn(&screen);
    }
    // From the next frame on: a present uploads all constants again (vc_valid).
    xf_widescreen = false;
    for (i = 0; i < XFBS; i++) {
        if ((xfbs[i].mem != NULL || xfbs[i].scan != 0) && xfbs[i].addr == xfb) {
            if (xfbs[i].twin) {
                if (efb_req_pending || scaled_copies_changed || swizzle_all_changed || fp_compact_changed) {
                    twin_stop();
                    pending_changes();
                }
                return;
            }
            twin_stop();
            dev_barrier();
#ifdef PS3_DUMP_FRAMES
            if ((stats.presents + 1) % PS3_DUMP_FRAMES == 0 && stats.presents < 6 * PS3_DUMP_FRAMES) {
                dev_debug_dump("xfb", stats.presents + 1, xfbs[i].mem, EFB_PITCH, xfbs[i].width, xfbs[i].height);
            }
#endif
            stage_to(101);
            ps3_present_kind = 2;
            if (xfbs[i].scan != 0) {
                const u32 k = (u32) xfbs[i].scan - 1;

                if (!screen.wide || !dev_scan_size(xfbs[i].width, xfbs[i].height) ||
                    !dev_present_scan(k, &screen.overlay)) {
                    dev_present(scan[k].off, tile_pitch, xfbs[i].width, xfbs[i].height, screen.wide, &screen.overlay);
                }
                // Shown (or read for the copy) until a later flip is done.
                scan[k].state = SCAN_SHOWN;
                scan[k].flip = dev_flips_queued();
                scan_shown++;
            } else {
                dev_present(xfbs[i].offset, EFB_PITCH, xfbs[i].width, xfbs[i].height, screen.wide, &screen.overlay);
            }
            stage_frame();
            if (ps3_diag.gx_ab & 512) {
                dev_finish();
            }
            stats.presents++;
            after_present();
            pending_changes();
            ps3_prof_lap(PROF_PRESENT, &t);
            return;
        }
    }
}

void gx_rsx_set_overlay(bool on)
{
    overlay_on = on;
}

void gx_rsx_set_screen(void (*fn)(GxRsxScreen* out))
{
    screen_fn = fn;
}

unsigned ps3_rsx_presents(void)
{
    return stats.presents;
}

void gx_rsx_get_stats(GxRsxStats* out)
{
    *out = stats;
}
