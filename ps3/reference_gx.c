#include "reference_gx.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/systime.h>

#include "gx/backend.h"
#include "gx/fifo.h"
#include "gx/fpgen.h"
#include "gx/gp.h"
#include "gx/rsxdev.h"
#include "gx_pipe.h"
#include "os/intr.h"
#include "os/mem.h"
#include "os/prof.h"
#include "os/udplog.h"

static uintptr_t arena_base;
static size_t arena_size;

uint32_t ps3_gx_vertex_size(uint32_t low, uint32_t high, uint32_t a, uint32_t b, uint32_t c)
{
    GpState state = {0};
    state.vcd_lo = low;
    state.vcd_hi = high;
    state.vat_a[0] = a;
    state.vat_b[0] = b;
    state.vat_c[0] = c;
    state.vtx_size[0] = 0xffff;
    return gp_vertex_size(&state, 0);
}

void ps3_log(const char* format, ...)
{
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
}

// The executable's first LOAD segment maps the ELF file from offset 0, so its headers are readable
// at __executable_start. Each loaded segment (text, relro, rodata, data+bss) becomes one GX region
// sized exactly to what lv2 backs, so static tables are reachable and nothing unbacked is.
extern char __executable_start[];

#define PS3_PT_LOAD 1

typedef struct {
    unsigned char ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} Ps3ElfHeader;

typedef struct {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
} Ps3ProgramHeader;

static int add_image_segments(void)
{
    const Ps3ElfHeader* elf = (const Ps3ElfHeader*)__executable_start;
    if (memcmp(elf->ident, "\177ELF", 4) != 0 || elf->phentsize != sizeof(Ps3ProgramHeader)) {
        printf("Dusklight PS3: executable headers are not mapped at %p\n", (void*)__executable_start);
        return 0;
    }
    const Ps3ProgramHeader* ph = (const Ps3ProgramHeader*)(__executable_start + elf->phoff);
    for (uint16_t i = 0; i < elf->phnum; ++i) {
        if (ph[i].type != PS3_PT_LOAD || ph[i].vaddr == 0 || ph[i].memsz == 0) {
            continue;
        }
        if (!ps3_mem_add_region((void*)(uintptr_t)ph[i].vaddr, (uint32_t)ph[i].memsz)) {
            return 0;
        }
    }
    return 1;
}

static int widescreen = 1;

void gx_rsx_set_efb_scale(float sx, float sy);

// Twilight Princess draws a 608x448 frame. The EFB is rendered at 1280x720 for that frame:
// the full 16:9 output when the picture is anamorphic widescreen, 960x720 when it is 4:3.
#define PS3_GAME_FRAME_W 608.0f
#define PS3_GAME_FRAME_H 448.0f
#define PS3_OUTPUT_H 720.0f

// Dusklight lays the picture out anamorphically at 16:9 inside the 608x448 EFB.
static const uint32_t* volatile overlay_pixels;
static volatile uint32_t overlay_serial;

static void describe_screen(GxRsxScreen* out)
{
    const uint32_t* pixels = overlay_pixels;

    out->wide = widescreen != 0;
    out->overlay.pixels = pixels;
    out->overlay.w = pixels != NULL ? 960 : 0;
    out->overlay.h = pixels != NULL ? 540 : 0;
    out->overlay.fullscreen = true;
    out->overlay.serial = overlay_serial;
}

static volatile int call_lists = 1;

void ps3_gx_set_call_lists(int on)
{
    call_lists = on;
}

int ps3_gx_call_lists(void)
{
    return call_lists;
}

uint32_t ps3_gx_call_list_address(const void* data, uint32_t size)
{
    return call_lists ? ps3_gx_data_address(data, size) : 0;
}

void ps3_gx_set_overlay(const uint32_t* pixels, uint32_t serial)
{
    overlay_serial = serial;
    __atomic_store_n(&overlay_pixels, pixels, __ATOMIC_RELEASE);
}

void ps3_gx_request_screenshot(void (*done)(const uint32_t* pixels, uint32_t w, uint32_t h, uint32_t pitch))
{
    dev_request_capture(done);
}

void ps3_gx_set_widescreen(int wide)
{
    widescreen = wide;
}

// Internal resolution: the EFB is drawn this many lines tall (448 is the GameCube's own).
static uint32_t render_height = (uint32_t) PS3_OUTPUT_H;

void gx_rsx_request_efb_scale(float sx, float sy);
const char* ps3_menu_settings(void);
void ps3_game_profile_report(unsigned n, unsigned frames, unsigned long long ticks_per_ms);

static void efb_scale_for(uint32_t height, float* sx, float* sy)
{
    const float h = (float) height;
    const float out_w = widescreen ? h * 16.0f / 9.0f : h * 4.0f / 3.0f;
    *sx = out_w / PS3_GAME_FRAME_W;
    *sy = h / PS3_GAME_FRAME_H;
}

void ps3_gx_set_render_height(uint32_t height)
{
    float sx, sy;

    render_height = height;
    efb_scale_for(height, &sx, &sy);
    gx_rsx_request_efb_scale(sx, sy);
}

uint32_t ps3_gx_render_height(void)
{
    return render_height;
}

int ps3_gx_start(void* arena, uint32_t size)
{
    if (!ps3_mem_add_region(arena, size)) {
        return 0;
    }
    // Static vertex tables, display lists and texture buffers live in the executable image.
    if (!add_image_segments()) {
        return 0;
    }
    ps3_intr_init();
    {
        float sx, sy;
        efb_scale_for(render_height, &sx, &sy);
        gx_rsx_set_efb_scale(sx, sy);
    }
    if (!gx_rsx_init()) {
        return 0;
    }
    gx_rsx_set_screen(describe_screen);
    gp_init(gx_rsx_backend(), 1024 * 1024);
    arena_base = (uintptr_t)arena;
    arena_size = size;
    return 1;
}

uint32_t ps3_gx_data_address(const void* address, size_t size)
{
    uint32_t start = ps3_gx_cached_to_physical((void*)address);
    if (start == 0 || size == 0) {
        return start;
    }
    // Both ends must translate into the same region.
    uint32_t last = ps3_gx_cached_to_physical((void*)((const char*)address + size - 1));
    return last == start + (uint32_t)(size - 1) ? start : 0;
}

void ps3_gx_submit(const void* commands, size_t size)
{
    const unsigned char* source = commands;
    while (size != 0) {
        unsigned char* destination = __GXPipeBegin();
        size_t available = (size_t)(__GXPipeLimit - destination);
        size_t chunk = size < available ? size : available;
        memcpy(destination, source, chunk);
        __GXPipeEnd(destination + chunk);
        source += chunk;
        size -= chunk;
    }
    __GXPipeFlush();
}

void ps3_gx_present(void* framebuffer)
{
    gp_fifo_sync();
    gp_post_present(ps3_gx_data_address(framebuffer, 1));
}

void ps3_gx_mark_written(const void* address, uint32_t size)
{
    ps3_mem_written(address, size);
}

void ps3_gx_wait(void)
{
    gp_fifo_sync();
}

void ps3_gx_set_vblank_callback(void (*callback)(void))
{
    dev_set_vblank(callback);
}

int ps3_gx_report(void)
{
    GpStats fifo;
    GxRsxStats rsx;
    gp_get_stats(&fifo);
    gx_rsx_get_stats(&rsx);
    printf("Dusklight PS3: GX %u draws, %u vertices, %u unknown opcodes, %u bad addresses; RSX %u draws, %u presents, %u dropped draws, %u texture uploads\n",
           fifo.draws, fifo.vertices, fifo.unknown_opcodes, fifo.bad_addresses, rsx.rsx_draws, rsx.presents,
           rsx.dropped_draws, rsx.texture_uploads);
    return rsx.presents != 0 && rsx.rsx_draws != 0 && fifo.unknown_opcodes == 0 &&
        fifo.bad_addresses == 0 && rsx.dropped_draws == 0;
}

void ps3_gx_stop(void)
{
    gp_stop();
}

// ---- Frame profiler -------------------------------------------------------------------------------------------
// The renderer (gp.c, fifo.c, rsxdev, rsx_backend.c) already fills ps3_prof; the port adds the main-loop phases.
// Every two seconds the heartbeat logs the deltas, so a log from real hardware shows which thread limits the frame.

static const int perf_phase[] = {
    [PS3_PERF_VBLANK] = PROF_MAIN_VBLANK,
    [PS3_PERF_PACE] = PROF_MAIN_PACE,
    [PS3_PERF_GAME] = PROF_MAIN_GAME,
    [PS3_PERF_PAINT] = PROF_MAIN_PAINT,
    [PS3_PERF_AUDIO] = PROF_MAIN_AUDIO,
    [PS3_PERF_MIX] = PROF_AUDIO_MIX,
};

uint64_t ps3_perf_now(void)
{
    return ps3_prof_now();
}

void ps3_perf_add(int phase, uint64_t start)
{
    __atomic_fetch_add(&ps3_prof.ticks[perf_phase[phase]], ps3_prof_now() - start, __ATOMIC_RELAXED);
}

void ps3_perf_frame(uint64_t start)
{
    uint64_t length = ps3_prof_now() - start;

    ps3_prof.logic_frames++;
    if (length > ps3_prof.logic_max) {
        ps3_prof.logic_max = length;
    }
}

void ps3_perf_heartbeat(void)
{
    static uint64_t last_time, last_ticks[PROF_COUNT], last_bytes;
    static uint32_t last_frames, n;
    static GpStats last_gp;
    static GxRsxStats last_rsx;
    static uint32_t last_tev_builds, last_tex_hashes, last_spu_jobs, last_spu_ppe, last_spu_waits, last_tex_waits;
    static uint32_t last_hits, last_builds, last_runs, last_evictions, last_lists;
    static uint64_t tb_ms;
    uint64_t now = ps3_prof_now(), span, d[PROF_COUNT];
    uint32_t frames, presents, i;
    GpStats gp;
    GxRsxStats rsx;

    if (tb_ms == 0) {
        tb_ms = sysGetTimebaseFrequency() / 1000;
        if (tb_ms == 0) {
            tb_ms = 79800;
        }
    }
    if (last_time == 0) {
        last_time = now;
        memcpy(last_ticks, (const void*)ps3_prof.ticks, sizeof(last_ticks));
        last_frames = ps3_prof.logic_frames;
        gp_get_stats(&last_gp);
        gx_rsx_get_stats(&last_rsx);
        return;
    }
    span = now - last_time;
    if (span < tb_ms * 2000) {
        return;
    }
    gp_get_stats(&gp);
    gx_rsx_get_stats(&rsx);
    for (i = 0; i < PROF_COUNT; i++) {
        uint64_t v = ps3_prof.ticks[i];
        d[i] = v - last_ticks[i];
        last_ticks[i] = v;
    }
    frames = ps3_prof.logic_frames - last_frames;
    presents = rsx.presents - last_rsx.presents;
    n++;

    {
        // Main thread, ms per frame (x10 for one decimal).
        uint64_t f = frames ? frames : 1;
#define MS10(x) ((unsigned)((x) * 10 / tb_ms / f))
        uint64_t waits = d[PROF_MAIN_VBLANK] + d[PROF_MAIN_PACE] + d[PROF_MAIN_RING] + d[PROF_MAIN_COPY];
        uint64_t busy = span > waits ? span - waits : 0;
        uint64_t logic = d[PROF_MAIN_GAME] > d[PROF_MAIN_PAINT] ? d[PROF_MAIN_GAME] - d[PROF_MAIN_PAINT] : 0;
        uint64_t max = __atomic_exchange_n(&ps3_prof.logic_max, 0, __ATOMIC_RELAXED);

        printf("perf %u: settings: %s\n", n, ps3_menu_settings());
        printf("perf %u: %u.%u fps shown, %u.%u game frames/s, longest frame %u ms\n", n,
               (unsigned)(presents * 10000ull * tb_ms / span / 10), (unsigned)(presents * 10000ull * tb_ms / span % 10),
               (unsigned)(frames * 10000ull * tb_ms / span / 10), (unsigned)(frames * 10000ull * tb_ms / span % 10),
               (unsigned)(max / tb_ms));
        printf("perf %u: main ms/frame: BUSY %u.%u = logic %u.%u + paint %u.%u + audio %u.%u + other; "
               "waiting: vblank %u.%u, limiter %u.%u, GX ring full %u.%u, EFB copy %u.%u\n", n,
               MS10(busy) / 10, MS10(busy) % 10, MS10(logic) / 10, MS10(logic) % 10,
               MS10(d[PROF_MAIN_PAINT]) / 10, MS10(d[PROF_MAIN_PAINT]) % 10,
               MS10(d[PROF_MAIN_AUDIO]) / 10, MS10(d[PROF_MAIN_AUDIO]) % 10,
               MS10(d[PROF_MAIN_VBLANK]) / 10, MS10(d[PROF_MAIN_VBLANK]) % 10,
               MS10(d[PROF_MAIN_PACE]) / 10, MS10(d[PROF_MAIN_PACE]) % 10,
               MS10(d[PROF_MAIN_RING]) / 10, MS10(d[PROF_MAIN_RING]) % 10,
               MS10(d[PROF_MAIN_COPY]) / 10, MS10(d[PROF_MAIN_COPY]) % 10);
#undef MS10
    }
    {
        // GP thread, per mille of wall time.
#define PM(x) ((unsigned)((x) * 1000 / span))
        uint64_t idle = d[PROF_GP_IDLE] + d[PROF_GP_RSX] + d[PROF_GP_FLIP];
        printf("perf %u: GP thread per mille: BUSY %u (draws %u: tev %u, xf %u, state %u, vtx %u, const %u, tex %u; "
               "EFB copies %u, present %u); waiting: for main %u, for RSX %u, for flip %u\n", n,
               span > idle ? PM(span - idle) : 0, PM(d[PROF_DRAW]), PM(d[PROF_DRAW_TEV]), PM(d[PROF_DRAW_XF]),
               PM(d[PROF_DRAW_STATE]), PM(d[PROF_DRAW_VTX]), PM(d[PROF_DRAW_CONST]), PM(d[PROF_DRAW_TEX]),
               PM(d[PROF_COPY]), PM(d[PROF_PRESENT]), PM(d[PROF_GP_IDLE]), PM(d[PROF_GP_RSX]), PM(d[PROF_GP_FLIP]));
        // Per mille of wall time is also ms per second.
        printf("perf %u: audio mixer thread busy %u ms per second\n", n, PM(d[PROF_AUDIO_MIX]));
#undef PM
    }
    {
        uint32_t f = frames ? frames : 1;
        printf("perf %u: per frame: %u GX draws, %u RSX draws, %u vertices, %u texture uploads (%u KB); "
               "per 2 s: %u new vertex programs, %u new fragment programs, %u TEV builds, %u texture hashes, "
               "%u texture waits; SPU vertex jobs %u, on PPU %u, GP waited for SPU %u times\n", n,
               (gp.draws - last_gp.draws) / f, (rsx.rsx_draws - last_rsx.rsx_draws) / f,
               (gp.vertices - last_gp.vertices) / f, (rsx.texture_uploads - last_rsx.texture_uploads) / f,
               (unsigned)((ps3_prof.upload_bytes - last_bytes) >> 10) / f,
               rsx.vertex_programs - last_rsx.vertex_programs, rsx.fragment_programs - last_rsx.fragment_programs,
               ps3_prof.tev_builds - last_tev_builds, ps3_prof.tex_hashes - last_tex_hashes,
               ps3_prof.tex_waits - last_tex_waits, ps3_prof.spu_jobs - last_spu_jobs,
               ps3_prof.spu_ppe - last_spu_ppe, ps3_prof.spu_waits - last_spu_waits);
    }
    {
        uint32_t f = frames ? frames : 1;
        printf("perf %u: display lists per frame: %u called, %u drawn from the cache, %u converted, %u run as commands, "
               "%u evicted (calls %s)\n", n, (gp.display_lists - last_lists) / f, (ps3_prof.list_hits - last_hits) / f,
               (ps3_prof.list_builds - last_builds) / f, (ps3_prof.list_runs - last_runs) / f,
               (ps3_prof.list_evictions - last_evictions) / f, call_lists ? "on" : "off (copied)");
        last_lists = gp.display_lists;
        printf("perf %u: fragment programs: %u instructions -> %u after copy propagation; %u compacted (%u left as "
               "built), average %u.%u -> %u.%u registers\n", n, fp_stats_instr_before, fp_stats_instr_after,
               fp_stats_programs, fp_stats_skipped,
               fp_stats_programs ? fp_stats_regs_before * 10 / fp_stats_programs / 10 : 0,
               fp_stats_programs ? fp_stats_regs_before * 10 / fp_stats_programs % 10 : 0,
               fp_stats_programs ? fp_stats_regs_after * 10 / fp_stats_programs / 10 : 0,
               fp_stats_programs ? fp_stats_regs_after * 10 / fp_stats_programs % 10 : 0);
        ps3_game_profile_report(n, frames, tb_ms);
        last_hits = ps3_prof.list_hits;
        last_builds = ps3_prof.list_builds;
        last_runs = ps3_prof.list_runs;
        last_evictions = ps3_prof.list_evictions;
    }
    last_time = now;
    last_frames = ps3_prof.logic_frames;
    last_gp = gp;
    last_rsx = rsx;
    last_bytes = ps3_prof.upload_bytes;
    last_tev_builds = ps3_prof.tev_builds;
    last_tex_hashes = ps3_prof.tex_hashes;
    last_tex_waits = ps3_prof.tex_waits;
    last_spu_jobs = ps3_prof.spu_jobs;
    last_spu_ppe = ps3_prof.spu_ppe;
    last_spu_waits = ps3_prof.spu_waits;
}
