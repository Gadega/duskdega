#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int ps3_gx_start(void* arena, uint32_t size);
uint32_t ps3_gx_cached_to_physical(void* address);
uint32_t ps3_gx_data_address(const void* address, size_t size);
void ps3_gx_submit(const void* commands, size_t size);
void ps3_gx_present(void* framebuffer);
void ps3_gx_present_queued(void* framebuffer);
void ps3_gx_wait(void);
// Presents the EFB stretched to 16:9 (anamorphic widescreen) instead of 4:3.
void ps3_gx_set_widescreen(int wide);
// Internal resolution as an EFB height in lines (448 native, 720, 1080). Applies at the next present.
void ps3_gx_set_render_height(uint32_t height);
// GXCallDisplayList as a real call (the GP's display list cache) or, off, the list copied into the FIFO (A/B).
void ps3_gx_set_call_lists(int on);
int ps3_gx_call_lists(void);
// EFB copies at the internal resolution (1, sharp bloom and blur) or the GameCube's (0): A/B for their RSX cost.
void gx_rsx_set_scaled_copies(int on);
int gx_rsx_scaled_copies(void);
// Fragment program register compaction (A/B): a change rebuilds the programs.
void gx_rsx_set_fp_compaction(int on);
int gx_rsx_fp_compaction(void);
void gx_rsx_set_fp_simple(int on);
void gx_rsx_set_ind_fast(int on);
void gx_rsx_copy_trace(int n);
int gx_rsx_fp_simple(void);
void gx_rsx_set_fp_half(int mode);
void gx_rsx_set_tex_dxt(int on);
void gx_rsx_set_fog_vertex(int on);
// The EFB colour and depth buffers in tiled RSX memory (A/B): a change makes them again at the next present.
void gx_rsx_set_efb_tiling(int on);
int gx_rsx_efb_tiling(void);
// Single-level power-of-two textures swizzled (A/B): a change uploads every texture again.
void gx_rsx_set_swizzle_all(int on);
int gx_rsx_swizzle_all(void);
// ZCull and the texture cache flush (rsxdev_cell.c): A/B toggles, effective at the next draw.
void dev_set_zcull(int on);
void dev_set_vsync(int on);
int dev_vsync(void);
// Flip pacing: the next flip waits until dev_pace_release(slot); the RSX reports the slots it got to.
void dev_pace_flip(uint32_t slot);
void dev_pace_release(uint32_t slot);
uint32_t dev_pace_arrived(void);
uint32_t dev_pace_passed(void);
void dev_pace_init(uint32_t slot);
int dev_zcull(void);
void dev_set_tex_flush_always(int on);
int dev_tex_flush_always(void);
// Painter stages the debug menu can skip (ps3/game_profile.cpp).
int ps3_paint_stage_count(void);
const char* ps3_paint_stage_name(int index);
int ps3_paint_stage_skipped(int index);
void ps3_paint_stage_set_skip(int index, int skip);
const char* ps3_paint_stages_skipped(void);
uint32_t ps3_gx_call_list_address(const void* data, uint32_t size);
uint32_t ps3_gx_render_height(void);
// Debug menu overlay: a 960x540 A8R8G8B8 picture (NULL: none) shown over the whole screen, and a screenshot
// request; both are read by the GP thread at each present.
void ps3_gx_set_overlay(const uint32_t* pixels, uint32_t serial);
// The next present saves its picture: done(pixels, width, height, pitch in bytes) runs on the GP thread with the
// shown frame (no overlay), then the pixels are freed.
void ps3_gx_request_screenshot(void (*done)(const uint32_t* pixels, uint32_t w, uint32_t h, uint32_t pitch));
// Tells the RSX texture/array caches that the CPU changed this memory.
void ps3_gx_mark_written(const void* address, uint32_t size);
// GX image base for texture data, staging unaligned data through an aligned copy.
uint32_t ps3_gx_texture_address(const void* data, uint32_t size);
// Dusklight's desktop renderer names copy textures with small integer IDs instead of pointers
// (GXCopyTex((void*)id)). Maps such an ID to a real buffer; other pointers pass through.
void* ps3_gx_resolve_copy_target(const void* data, uint32_t size);
void ps3_gx_set_vblank_callback(void (*callback)(void));
uint32_t ps3_gx_vertex_size(uint32_t low, uint32_t high, uint32_t a, uint32_t b, uint32_t c);
int ps3_gx_report(void);

// Frame profiler. Phases the port's C++ code times; see the heartbeat in reference_gx.c.
enum {
    PS3_PERF_VBLANK, // VIWaitForRetrace waiting for the vblank
    PS3_PERF_PACE,   // sleeping in a frame limiter
    PS3_PERF_GAME,   // fapGm_Execute
    PS3_PERF_PAINT,  // cAPIGph_Painter inside fapGm_Execute
    PS3_PERF_AUDIO,  // mDoAud_Execute
    PS3_PERF_MIX,    // the audio feeder running the DSP mixer
};
uint64_t ps3_perf_now(void);
// Adds the time since start to the phase.
void ps3_perf_add(int phase, uint64_t start);
// One main-loop frame ended (start = when it began).
void ps3_perf_frame(uint64_t start);
// Logs the profile every two seconds. Main thread, once per frame.
void ps3_perf_heartbeat(void);
void ps3_gx_stop(void);

#ifdef __cplusplus
}
#endif
