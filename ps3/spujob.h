// The work queue between the PPU and the port's job SPU (ps3/spujob.c, ps3/spu/job_main.c). Jobs are work the
// PPU's two hardware threads have no time for: the first is the grass (ps3/spu/job_grass.c). Both sides are
// big-endian; stdint types only. Every address is below 4 GB and every block the SPU reads or writes is 16-byte
// aligned with a size that is a multiple of 16 (MFC transfers).
#ifndef PS3_SPUJOB_H
#define PS3_SPUJOB_H

#include <stdint.h>

#define SPUJOB_RING 256

enum {
    SPUJOB_NOP = 0,
    SPUJOB_GRASS = 1, // a[0]: a GrassJob's address
    SPUJOB_AUDIO = 2, // a[0]: an AudioJob's address (the audio SPU only)
    SPUJOB_CULL = 3,  // a[0]: a CullJob's address
    SPUJOB_PTCL = 5,  // a[0]: a PtclJob's address
    SPUJOB_MTX = 6,   // a[0]: a MtxJob's address
    SPUJOB_TWIN = 4,  // a[0]: a TwinJob's address, a[1]: its TwinResult's (twin.h; the twin SPU only)
};

typedef struct SpuJob {
    uint32_t type;
    uint32_t a[15];
} __attribute__((aligned(64))) SpuJob;

// The PPU writes the first 128 bytes, the SPU the second, so neither transfer overwrites the other's line.
typedef struct SpuJobShared {
    uint32_t ring_ea;
    uint32_t head; // jobs queued
    uint32_t ppu_pad[30];

    uint32_t tail; // jobs finished
    uint32_t errors;
    uint32_t busy_us; // time spent in jobs
    uint32_t cull_in, cull_kept; // triangles
    uint32_t spu_pad[27];
} __attribute__((aligned(128))) SpuJobShared;

// ---- Grass ------------------------------------------------------------------------------------------------------
// One blade of grass: its model matrix and what its colour is made from (d_grass.inc blade_amb_color).
typedef struct GrassBlade {
    float model[3][4];
    // Grass: add_col is the blade's colour word. Flowers: the four bytes are the blade's RGBA.
    int16_t add_col;
    uint16_t pad0;
    float pos_x, pos_z;
    uint32_t pad1;
} __attribute__((aligned(16))) GrassBlade; // 64 bytes

#define GRASS_MAX_VTX 192
#define GRASS_MAX_POS_REFS 64
#define GRASS_MAX_POS 256
#define GRASS_VTX_BYTES 18 // position 3 x f32, normal index, colour RGBA8, texture coordinate index
// Flowers: position, normal index, colour 0 index, colour 1 RGBA8, texture coordinate index.
#define FLOWER_VTX_BYTES 19
#define GRASS_MODE_GRASS 0
#define GRASS_MODE_FLOWER 1

// A batch of blades that share a leaf template. The SPU writes the display list at out_ea: draws of at most
// 65535 vertices (GX_TRIANGLES, vertex format 1), then zeros up to out_size.
typedef struct GrassJob {
    float view[3][4];
    uint32_t blades_ea, blade_count;
    uint32_t out_ea, out_size;
    uint16_t vtx_count; // per blade
    uint8_t pos_ref_count;
    uint8_t wolf;       // wolf power-up colours
    uint8_t amb[3];     // the room's ambient colour
    uint8_t mode;       // GRASS_MODE_*
    float bg_amb[3];    // g_env_light.bg_amb_col[0] / 255
    uint8_t prim;       // the draws' GX opcode: 0x91 triangles, 0x81 quads (vertex format 1); 0 is 0x91
    uint8_t pad0[3];
    uint32_t pad1[2];   // to 96 bytes
    uint8_t vtx[GRASS_MAX_VTX][4]; // pos, nrm, clr, tex indices
    uint8_t pos_refs[GRASS_MAX_POS_REFS];
    float pos[GRASS_MAX_POS][3];
    uint8_t alpha[GRASS_MAX_POS]; // the colour array's alphas
} __attribute__((aligned(128))) GrassJob;

// ---- Particles ---------------------------------------------------------------------------------------------------
enum {
    PTCL_BILLBOARD, PTCL_ROT_BILLBOARD, PTCL_Y_BILLBOARD, PTCL_ROT_Y_BILLBOARD, PTCL_D_BILLBOARD, PTCL_ROTATION,
    PTCL_DIRECTION, PTCL_ROT_DIRECTION, PTCL_SHAPES
};
// An emitter's particles as one draw: GX_QUADS, vertex format 1, position 3 x f32, colours RGBA8, texture ST 2 x f32.
typedef struct PtclJob {
    uint32_t node_ea, count, backwards; // the list's first (or last) node
    uint32_t out_ea, out_size;          // room for all of them behind a word, to 16 bytes
    uint32_t shape, dir, rot, plane;    // PTCL_*, mDirType, mRotType, mPlaneType
    uint32_t vtx_count, clr0, clr1, tex; // corners; which colours they have; texture coordinates moved by age
    uint32_t prm_from_ptcl, prm_anm, env_from_ptcl;
    uint32_t prm, env, global_prm, global_env; // RGBA
    float scale_x, scale_y, emtr_dir[3], emtr_pos[3];
    float cam[3][4], ybb[4]; // mPosCamMtx; mYBBCamMtx [1][1] [1][2] [2][1] [2][2]
    float tile[2], trans_x[2], trans_y[2], size_x[2], size_y[2], turn[2]; // per frame of age, at the start
    float vtx[8][5]; // x, y, z, s, t
    uint32_t pad[8];
} __attribute__((aligned(128))) PtclJob;

// ---- Model matrices ----------------------------------------------------------------------------------------------
// Behind it, count words: a joint matrix's address, + 1 when its axes are as long as each other (the
// normal matrix is then the matrix itself). The SPU writes 96 bytes for each: 12 floats, and 9 for the normals.
typedef struct MtxJob {
    float base[3][4];
    uint32_t count, out_ea, pad[2];
} __attribute__((aligned(16))) MtxJob;

// ---- The audio mixer ---------------------------------------------------------------------------------------------
#define MIX_FRAMES 80 // DSP_SUBFRAME_SIZE
#define AUDIO_CHANNELS 64

// JASDsp::TChannel as the game lays it out (DuskDsp.cpp checks it): the SPU reads the game's own table.
typedef struct AudioChannel {
    uint16_t active, finished, pitch, reset;
    int16_t pause;
    struct { uint16_t bus, target, current, progress; } out[6];
    uint16_t pan_dolby, fx_mix, init_volume, volume, mixer_set;
    uint16_t samples_per_block, pad0;
    uint32_t sample_position, stream_position, samples_left;
    uint16_t bytes_per_block, loop_flag;
    int16_t loop_last, loop_penult;
    uint16_t filter_mode, forced_stop;
    uint32_t pad1, loop_start, end_sample, wave_address, sample_count;
    int16_t fir[8], iir[8];
    uint32_t base_ea;
} AudioChannel;

#define AUDIO_PLAYED 1
#define AUDIO_FINISHED 2
typedef struct AudioResult {
    uint32_t samples_left, sample_position, stream_position, flags;
} AudioResult;

// One subframe. The SPU keeps the voices' and the reverb's state from job to job; first: it starts anew.
typedef struct AudioJob {
    uint32_t channels_ea, filters_ea, results_ea, out_ea; // out: MIX_FRAMES pairs of floats
    uint32_t storage_ea, first, reverb_on, pad0;
    uint32_t reset[2]; // the voices that start again, a bit each
    float level, master_from, master_to;
    float rev_gain, rev_feedback, rev_damp1, rev_damp2, rev_wet1, rev_wet2;
} __attribute__((aligned(128))) AudioJob;

// ---- Triangle culling -----------------------------------------------------------------------------------------------
#define CULL_MAX_VERTS 8704
typedef struct CullJob {
    uint32_t pos_ea, nverts; // four floats each: x, y, z, 1
    uint32_t idx_ea, nidx;   // 16-bit, three a triangle
    uint32_t out_ea;         // nidx of them, rounded up to 16 bytes
    float face;              // 1 drops triangles with a positive determinant, -1 a negative one, 0 neither
    uint32_t twin;           // a triangle stays when m or m2 shows it
    uint32_t sort;           // nearest first, 2720 at a time: for a solid draw the RSX skips the pixels they hide
    float m[3][4];           // model to clip: the rows x, y, w
    float m2[3][4];          // the same for the in-between frame
} __attribute__((aligned(128))) CullJob;

// Each queue has an SPU thread of its own and exactly one PPU thread that submits to it.
enum { SPUQ_MAIN = 0, SPUQ_AUDIO = 1, SPUQ_GP = 2, SPUQ_TWIN = 3, SPUQ_MTX = 4, SPUQ_COUNT };

#ifdef __cplusplus
extern "C" {
#endif
// Starts both SPU threads. Once, before the threads that use them.
void ps3_spujob_init(void);
// The way out to the XMB: stops every SPU thread group the game started.
void ps3_spu_stop_all(void);
// PPU side. 0 when there is none (the caller does the work itself).
// Returns the job's sequence number for ps3_spujob_wait.
uint32_t ps3_spujob_submit(int q, const SpuJob* job);
// Until the job with that number has finished.
void ps3_spujob_wait(int q, uint32_t seq);
// The same for a thread that should give its time away: asleep for as long as the last job took, then in short steps.
void ps3_spujob_sleep(int q, uint32_t seq);
int ps3_spujob_done(int q, uint32_t seq);
// Microseconds the SPU spent in jobs since the last call, and how many jobs it ran.
// Triangles the culling read and kept since the last call.
void ps3_spujob_cull_stats(uint32_t* in, uint32_t* kept);
void ps3_spujob_stats(int q, uint32_t* busy_us, uint32_t* jobs, uint32_t* errors);
#ifdef __cplusplus
}
#endif

#endif
