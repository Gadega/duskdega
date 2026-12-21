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
#include "os/diag.h"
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

// Twilight Princess draws a 608x448 frame. The EFB is rendered at the internal resolution for that frame:
// the full 16:9 width when the picture is anamorphic widescreen, 4:3 otherwise.
#define PS3_GAME_FRAME_W 608.0f
#define PS3_GAME_FRAME_H 448.0f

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

uint32_t ps3_gx_data_address_for_list(const void* data, uint32_t size)
{
    return ps3_gx_data_address(data, size);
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

// Internal resolution: the EFB is drawn this many lines tall (448 is the GameCube's own). The game starts at 1080
// (with 60 fps, the port's standard); ps3_gx_start lowers it to what the TV shows when that is less.
static uint32_t render_height = 1080;
uint32_t dev_output_height(void);
bool dev_output_available(uint32_t height);
void dev_request_output(uint32_t height);

void gx_rsx_request_efb_scale(float sx, float sy);
const char* ps3_menu_settings(void);
void ps3_game_profile_report(unsigned n, unsigned frames, unsigned long long ticks_per_ms);
void ps3_mixer_profile_report(unsigned n, unsigned long long ticks_per_ms, unsigned long long span);
extern uint64_t ps3_vtx_ticks[4];
extern uint32_t ps3_phase_count[5], ps3_cull_draws, ps3_cull_resets;
void ps3_spujob_cull_stats(uint32_t* in, uint32_t* kept);
extern uint32_t ps3_twin_count[8], ps3_twin_stat[8], ps3_twin_part[4], ps3_map_stat[6], ps3_map_bytes, ps3_gx_repeat_stat[3];
extern uint64_t ps3_stage_ns[102], ps3_stage_pixels[102];
extern uint32_t ps3_stage_frames;
const char* ps3_stage_name(int id);
extern uint32_t ps3_vtx_verts[4], ps3_vtx_count[4], ps3_vtx_stale, ps3_vtx_stale_verts;
void ps3_spujob_stats(int q, uint32_t* busy_us, uint32_t* jobs, uint32_t* errors);
void ps3_report_memory_free(unsigned n);
extern uint32_t ps3_gp_publishes, ps3_gp_wakes;
extern unsigned ps3_interp_recorded, ps3_interp_blends, ps3_interp_wrong;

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
    {
        // The port's standard is 1080p out as well: a TV that takes 1080 is switched to it at the first present
        // (as the menu's Output row does), whatever the XMB is set to. A TV that does not keeps the XMB's mode and
        // the inside follows it: 720 lines for a 720p TV, the GameCube's 448 for an SD one.
        const uint32_t out = dev_output_height();

        if (out != 0 && out < 1080 && dev_output_available(1080)) {
            dev_request_output(1080);
        } else if (out != 0 && out < render_height) {
            ps3_gx_set_render_height(out >= 720 ? 720 : 448);
        }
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

// In order with the drawing commands: the main thread goes on to the game's logic while the GP works, as on the
// GameCube. 0: wait for the GP here (A/B).
volatile int ps3_opt_presentq = 1;

void ps3_gx_present_queued(void* framebuffer)
{
    uint32_t address = ps3_gx_data_address(framebuffer, 1);
    unsigned char command[5] = { 0x7B, address >> 24, address >> 16, address >> 8, address };

    if (!ps3_opt_presentq) {
        ps3_gx_present(framebuffer);
        return;
    }
    ps3_gx_submit(command, sizeof(command));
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
    extern void dev_shutdown(void);

    gp_stop();
    dev_shutdown();
}

// lab: the GP thread's time since the last call, in the parts ps3_prof has, as text.
void ps3_gp_frame_parts(char* out, unsigned size)
{
    static uint64_t was[PROF_COUNT];
    static const struct { int id; const char* name; } parts[] = {
        { PROF_GP_IDLE, "idle" }, { PROF_GP_RSX, "RSX" }, { PROF_GP_FLIP, "flip" }, { PROF_DRAW, "draws" },
        { PROF_DRAW_VTX, "vtx" }, { PROF_DRAW_TEX, "tex" }, { PROF_DRAW_TEV, "tev" }, { PROF_COPY, "copies" },
        { PROF_PRESENT, "present" } };
    unsigned i, len = 0;

    out[0] = 0;
    for (i = 0; i < sizeof(parts) / sizeof(parts[0]) && len < size - 20; i++) {
        const uint64_t v = ps3_prof.ticks[parts[i].id];

        len += (unsigned) snprintf(out + len, size - len, " %s %.1f", parts[i].name, (double) (v - was[parts[i].id]) / 79800.0);
        was[parts[i].id] = v;
    }
    {
        extern uint64_t ps3_twin_wait[4];
        extern volatile uint32_t dev_shown[5];
        uint32_t dev_flips_queued(void), dev_flips_done(void), VIGetRetraceCount(void);
        static uint64_t w[4];
        static uint32_t q, r;
        const uint32_t nq = dev_flips_queued(), nr = VIGetRetraceCount();

        if (len < size - 100) {
            len += (unsigned) snprintf(out + len, size - len, "; waits: buffer %.1f flips %.1f stream %.1f; +%u pictures, +%u retraces, %u flips pending",
                                       (double) (ps3_twin_wait[0] - w[0]) / 79800.0, (double) (ps3_twin_wait[2] - w[2]) / 79800.0,
                                       (double) (ps3_twin_wait[3] - w[3]) / 79800.0, nq - q, nr - r, nq - dev_flips_done());
        }
        for (i = 0; i < 4; i++) {
            w[i] = ps3_twin_wait[i];
        }
        q = nq;
        r = nr;
    }
}

// ---- Timeline ----------------------------------------------------------------------------------------------------
#define TL_MARKS 256
static struct {
    unsigned long long t;
    const char* what;
    char who;
} tl[TL_MARKS];
static unsigned tl_n;

void ps3_tl_at(char who, const char* what, unsigned long long t)
{
    unsigned i = __atomic_fetch_add(&tl_n, 1, __ATOMIC_RELAXED) % TL_MARKS;

    tl[i].t = t;
    tl[i].who = who;
    tl[i].what = what;
}

void ps3_tl(char who, const char* what)
{
    ps3_tl_at(who, what, ps3_prof_now());
}

// The marks of the last two whole ticks, in the order of their time.
static void tl_report(unsigned n)
{
    unsigned end = __atomic_load_n(&tl_n, __ATOMIC_RELAXED), begin = end > 200 ? end - 200 : 0, i, k, ticks = 0, len = 0;
    static unsigned order[TL_MARKS];
    static char line[1500];
    unsigned count = 0;
    unsigned long long t0 = 0;

    for (i = end; i-- > begin && ticks < 3;) {
        const unsigned m = i % TL_MARKS;

        for (k = count; k > 0 && tl[order[k - 1]].t < tl[m].t; k--) {
            order[k] = order[k - 1];
        }
        order[k] = m;
        count++;
        if (tl[m].who == 'M' && strcmp(tl[m].what, "tick") == 0) {
            ticks++;
        }
    }
    if (count == 0) {
        return;
    }
    t0 = tl[order[count - 1]].t;
    for (i = count; i-- > 0 && len < sizeof(line) - 60;) {
        len += (unsigned) snprintf(line + len, sizeof(line) - len, " %c %s %.1f;", tl[order[i]].who, tl[order[i]].what,
                                   (double) (tl[order[i]].t - t0) / 79800.0);
    }
    printf("perf %u: timeline (ms):%s\n", n, line);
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

// GP thread: until a job on the job SPU has written the list that comes next.
void ps3_spujob_wait(int q, uint32_t seq);
int ps3_spujob_done(int q, uint32_t seq);
static uint32_t gp_job_waits, gp_job_wait_ticks;
void ps3_gp_wait_job(uint32_t seq)
{
    if (!ps3_spujob_done(0, seq)) {
        const uint64_t t0 = ps3_perf_now();

        ps3_spujob_wait(0, seq);
        gp_job_waits++;
        gp_job_wait_ticks += (uint32_t) (ps3_perf_now() - t0);
    }
}

// The same for the matrices' SPU (SPUQ_MTX).
static uint32_t gp_mtx_waits, gp_mtx_wait_ticks;
uint32_t ps3_mtx_stat[4]; // J3DShapeMtx.cpp: matrices on the SPU, on the main thread, checked, wrong
void ps3_gp_wait_mtx(uint32_t seq)
{
    if (!ps3_spujob_done(4, seq)) {
        const uint64_t t0 = ps3_perf_now();

        ps3_spujob_wait(4, seq);
        gp_mtx_waits++;
        gp_mtx_wait_ticks += (uint32_t) (ps3_perf_now() - t0);
    }
}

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
        {
            extern volatile uint32_t dev_shown[5];
            static uint32_t before[4];
            uint32_t d[4];
            int i;

            for (i = 0; i < 4; i++) {
                d[i] = dev_shown[i] - before[i];
                before[i] += d[i];
            }
            printf("perf %u: pictures shown for 1 refresh: %u, 2: %u, 3: %u, more: %u; the longest %u\n", n, d[0], d[1], d[2],
                   d[3], __atomic_exchange_n(&dev_shown[4], 0, __ATOMIC_RELAXED));
            {
                extern volatile uint32_t dev_segments[3];

                printf("perf: command buffer: %u segments, %u had to wait, the longest change %u us\n",
                       __atomic_exchange_n(&dev_segments[0], 0, __ATOMIC_RELAXED), __atomic_exchange_n(&dev_segments[1], 0, __ATOMIC_RELAXED),
                       __atomic_exchange_n(&dev_segments[2], 0, __ATOMIC_RELAXED));
            }
        }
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
        tl_report(n);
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
        {
            static uint32_t last_publishes, last_wakes;
            printf("perf %u: GP hand-offs per frame: %u, of which %u woke it through the kernel\n", n,
                   (ps3_gp_publishes - last_publishes) / f, (ps3_gp_wakes - last_wakes) / f);
            if (ps3_interp_recorded) {
                static unsigned last_blends;
                printf("perf %u: interpolation: %u matrices recorded, %u blended per frame, %u wrong\n", n,
                       ps3_interp_recorded, (ps3_interp_blends - last_blends) / f, ps3_interp_wrong);
                last_blends = ps3_interp_blends;
            }
            last_publishes = ps3_gp_publishes;
            last_wakes = ps3_gp_wakes;
        }
        printf("perf %u: fragment programs: %u instructions -> %u after copy propagation; %u compacted (%u left as "
               "built), average %u.%u -> %u.%u registers\n", n, fp_stats_instr_before, fp_stats_instr_after,
               fp_stats_programs, fp_stats_skipped,
               fp_stats_programs ? fp_stats_regs_before * 10 / fp_stats_programs / 10 : 0,
               fp_stats_programs ? fp_stats_regs_before * 10 / fp_stats_programs % 10 : 0,
               fp_stats_programs ? fp_stats_regs_after * 10 / fp_stats_programs / 10 : 0,
               fp_stats_programs ? fp_stats_regs_after * 10 / fp_stats_programs % 10 : 0);
        if (ps3_twin_count[0] + ps3_twin_count[1] + ps3_twin_count[2] + ps3_twin_count[3] + ps3_twin_count[4] +
            ps3_twin_count[5] + ps3_twin_count[6] != 0) {
            const uint32_t* c = ps3_twin_count;
            uint32_t k = c[0] ? c[0] : 1, us, jobs, errs;

            ps3_spujob_stats(3, &us, &jobs, &errs);
            printf("perf %u: twin frames: %u doubled; not: %u first, %u not whole, %u broken, %u no buffer, %u SPU error, "
                   "%u program lost; per frame: %u setups moved, %u with the camera, %u still, %u seeks, %u KB -> %u KB, "
                   "SPU %u us, GP waited %u us\n", n, c[0], c[1], c[2], c[3], c[4], c[5], c[6], ps3_twin_stat[0] / k,
                   ps3_twin_stat[1] / k, ps3_twin_stat[2] / k, ps3_twin_stat[3] / k, ps3_twin_stat[4] / k / 256,
                   ps3_twin_stat[5] / k / 256, us / k, ps3_twin_stat[6] / k);
            if (c[2] != 0) {
                printf("perf %u: not whole: %u with too many setups, %u not the TV's shape, %u with nothing drawn, %u "
                       "without a camera\n", n, ps3_twin_part[0], ps3_twin_part[1], ps3_twin_part[2], ps3_twin_part[3]);
                memset(ps3_twin_part, 0, sizeof(ps3_twin_part));
            }
            {
                // Each place in the backend that made the CPU wait inside a frame (rsxdev_cell.c note_break).
                extern volatile uint32_t ps3_capture_breaks[8][2];
                unsigned b;

                for (b = 0; b < 8 && ps3_capture_breaks[b][1] != 0; b++) {
                    printf("perf %u: recording broken by %u: %u times\n", n, ps3_capture_breaks[b][0], ps3_capture_breaks[b][1]);
                    ps3_capture_breaks[b][0] = ps3_capture_breaks[b][1] = 0;
                }
            }
            memset(ps3_twin_count, 0, sizeof(ps3_twin_count));
            memset(ps3_twin_stat, 0, sizeof(ps3_twin_stat));
        }
        printf("perf %u: minimap rooms: %u copied; drawn: %u new, %u GX state, %u switches, %u a shape; %u wrong\n", n,
               ps3_map_stat[0], ps3_map_stat[1], ps3_map_stat[2], ps3_map_stat[3], ps3_map_stat[4], ps3_map_stat[5]);
        printf("perf %u: minimap copied %u KB per frame\n", n, ps3_map_bytes / 1024 / 120);
        ps3_map_bytes = 0;
        memset(ps3_map_stat, 0, sizeof(ps3_map_stat));
        printf("perf %u: GX resets: %u copied, %u run, %u wrong\n", n, ps3_gx_repeat_stat[0], ps3_gx_repeat_stat[1],
               ps3_gx_repeat_stat[2]);
        memset(ps3_gx_repeat_stat, 0, sizeof(ps3_gx_repeat_stat));
        ps3_mixer_profile_report(n, tb_ms, span);
        {
            uint32_t busy_us, jobs, errors;

            ps3_spujob_stats(1, &busy_us, &jobs, &errors);
            printf("perf %u: audio SPU: %u jobs, %u us busy per second, %u errors in all\n", n, jobs,
                   (unsigned)(busy_us * 1000ull * tb_ms / span), errors);
            ps3_spujob_stats(0, &busy_us, &jobs, &errors);
            ps3_report_memory_free(n);
            {
                uint32_t f = frames ? frames : 1;
                printf("perf %u: sky last: per frame: level draws %u (%u mix with what is behind, %u leave no depth), sky "
                       "draws %u (%u write depth)\n", n, ps3_phase_count[0] / f, ps3_phase_count[1] / f,
                       ps3_phase_count[2] / f, ps3_phase_count[3] / f, ps3_phase_count[4] / f);
                memset(ps3_phase_count, 0, sizeof(ps3_phase_count));
                {
                    extern uint32_t ps3_cloud_stat[4];
                    extern uint32_t ps3_picture_count[3];

                    if (ps3_picture_count[0] != 0) {
                        printf("perf %u: RSX pictures timed %u, over 14 ms %u, over 16.6 ms %u\n", n, ps3_picture_count[0],
                               ps3_picture_count[1], ps3_picture_count[2]);
                        memset(ps3_picture_count, 0, sizeof(ps3_picture_count));
                    }

                    if (ps3_cloud_stat[0] + ps3_cloud_stat[1] != 0) {
                        printf("perf %u: clouds: %u frames in a layer (over %u K pixels), %u drawn as ever (%u us)\n", n,
                               ps3_cloud_stat[0], ps3_cloud_stat[2] / 1000, ps3_cloud_stat[1], ps3_cloud_stat[3]);
                    }
                    memset(ps3_cloud_stat, 0, sizeof(ps3_cloud_stat));
                    {
                        extern uint32_t ps3_front_stat[4];

                        if (ps3_front_stat[0] + ps3_front_stat[1] != 0) {
                            printf("perf %u: low clouds: %u frames in a layer (%u us), %u drawn as ever (%u us)\n", n,
                                   ps3_front_stat[0], ps3_front_stat[2], ps3_front_stat[1], ps3_front_stat[3]);
                        }
                        memset(ps3_front_stat, 0, sizeof(ps3_front_stat));
                    }
                }
                {
                    uint32_t in, kept, us, jobs, errs;

                    ps3_spujob_cull_stats(&in, &kept);
                    ps3_spujob_stats(2, &us, &jobs, &errs);
                    printf("perf %u: culling SPU: per frame %u lists, %u triangles in, %u kept (%u%%), %u us; %u arena "
                           "restarts, %u errors\n", n, ps3_cull_draws / f, in / f, kept / f, in ? kept * 100 / in : 0,
                           us / f, ps3_cull_resets, errs);
                    ps3_cull_draws = 0;
                }
                if (ps3_stage_frames != 0) {
                    // The RSX's time by painter stage, most expensive first.
                    static char line[1300];
                    uint64_t total = 0;
                    int k, len, id;

                    for (id = 0; id < 102; id++) {
                        total += ps3_stage_ns[id];
                    }
                    len = snprintf(line, sizeof(line), "perf %u: RSX stages ms/frame (%.2f in all):", n,
                                   (double)total / 1e6 / ps3_stage_frames);
                    for (k = 0; k < 26 && len < (int)sizeof(line) - 80; k++) {
                        int best = 0;

                        for (id = 1; id < 102; id++) {
                            best = ps3_stage_ns[id] > ps3_stage_ns[best] ? id : best;
                        }
                        if (ps3_stage_ns[best] == 0) {
                            break;
                        }
                        len += snprintf(line + len, sizeof(line) - len, " %.40s %.2f[%.1f]", ps3_stage_name(best),
                                        (double)ps3_stage_ns[best] / 1e6 / ps3_stage_frames,
                                        (double)ps3_stage_pixels[best] / ps3_stage_frames / 2073600.0);
                        ps3_stage_ns[best] = 0;
                    }
                    puts(line);
                    memset(ps3_stage_ns, 0, sizeof(ps3_stage_ns));
                    memset(ps3_stage_pixels, 0, sizeof(ps3_stage_pixels));
                    ps3_stage_frames = 0;
                }
                #define US(i) ((unsigned)(ps3_vtx_ticks[i] * 1000 / tb_ms / f))
                printf("perf %u: vertex paths per frame: cache conversions %u us (%u lists, %u verts; stale %u, %u verts), "
                       "large draws on the PPU %u us (%u, %u verts), batched %u us (%u, %u verts)\n", n,
                       US(0), ps3_vtx_count[0] / f, ps3_vtx_verts[0] / f, ps3_vtx_stale / f, ps3_vtx_stale_verts / f,
                       US(1), ps3_vtx_count[1] / f, ps3_vtx_verts[1] / f, US(2), ps3_vtx_count[2] / f, ps3_vtx_verts[2] / f);
                #undef US
                memset(ps3_vtx_ticks, 0, sizeof(ps3_vtx_ticks));
                memset(ps3_vtx_verts, 0, sizeof(ps3_vtx_verts));
                memset(ps3_vtx_count, 0, sizeof(ps3_vtx_count));
                ps3_vtx_stale = ps3_vtx_stale_verts = 0;
            }
            printf("perf %u: job SPU: %u jobs, %u us per frame busy, %u errors in all; the GP waited for it %u times, "
                   "%u us per frame\n", n, jobs / (frames ? frames : 1), busy_us / (frames ? frames : 1), errors,
                   gp_job_waits / (frames ? frames : 1),
                   (unsigned)(gp_job_wait_ticks * 1000ull / tb_ms / (frames ? frames : 1)));
            gp_job_waits = gp_job_wait_ticks = 0;
            {
                const uint32_t f = frames ? frames : 1;

                ps3_spujob_stats(4, &busy_us, &jobs, &errors);
                printf("perf %u: matrix SPU: per frame %u jobs, %u matrices, %u us (%u matrices on the main thread); %u "
                       "errors; the GP waited %u times, %u us; checked %u, %u wrong\n", n, jobs / f, ps3_mtx_stat[0] / f,
                       busy_us / f, ps3_mtx_stat[1] / f, errors, gp_mtx_waits / f,
                       (unsigned)(gp_mtx_wait_ticks * 1000ull / tb_ms / f), ps3_mtx_stat[2], ps3_mtx_stat[3]);
                memset(ps3_mtx_stat, 0, sizeof(ps3_mtx_stat));
                gp_mtx_waits = gp_mtx_wait_ticks = 0;
            }
        }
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

// The main loop shows no frame (ps3/lab.cpp's watchdog): where the renderer's threads are.
void ps3_gx_stall_report(unsigned seconds)
{
    GpStats gp;
    GxRsxStats rsx;

    gp_get_stats(&gp);
    gx_rsx_get_stats(&rsx);
    printf("lab: STALL %u s without a frame: main waits %u (0 not in GX, 2 GP to drain the ring, 3 an EFB copy), ring "
           "space wait %u; GP waits %u (0 working, 1 ring data, 2 a flip, 3 an RSX label), GP step %s, opcode %02x, "
           "draw %u; totals: %u GX draws, %u presents\n",
           seconds, ps3_diag.main_wait, ps3_diag.ring_space_wait, ps3_diag.gp_wait,
           ps3_diag.gp_site != NULL ? ps3_diag.gp_site : "-", ps3_diag.gp_op, ps3_diag.gp_draw, gp.draws, rsx.presents);
    {
        extern volatile int ps3_where[8], ps3_where_depth, ps3_where_step;
        static const char* const kinds[4] = { "runs", "draws", "created", "deleted" };
        int i;
        const int n = ps3_where_depth < 8 ? ps3_where_depth : 8;

        printf("lab: STALL main thread inside %d processes (step %d):", ps3_where_depth, ps3_where_step);
        for (i = 0; i < n; i++) {
            printf(" [%s profile %d]", kinds[(ps3_where[i] >> 16) & 3], ps3_where[i] & 0xFFFF);
        }
        printf("\n");
    }
}

// Lab A/B switches (ps3/debug_menu.cpp `opt`): each turns one piece of work off (or the late sync on), so a run on
// a console measures what that piece costs before anything is rewritten for it.
volatile int ps3_opt_zcomp = 0; // the depth buffer compressed (takes effect when the EFB is tiled again)
volatile int ps3_opt_prepass = 0; // the solid level's depth before its colour
volatile int ps3_opt_skylast = 2; // the sky after the solid level, only where nothing covers it
volatile int ps3_opt_mix_spu = 1, ps3_opt_mix_check = 0; // the mixer on the audio SPU; check: both, compared
volatile int ps3_opt_grass_spu = 1; // the grass blades on the job SPU (0: on the main thread)
volatile int ps3_opt_grass = 1, ps3_opt_flower = 1, ps3_opt_minimap = 1, ps3_opt_mixer = 1, ps3_opt_latesync = 0;
// Bytes of commands that gather before a display list call wakes the GP (0 every call); matrices written whole.
volatile int ps3_opt_gxbatch = 1024, ps3_opt_wholeload = 1;
