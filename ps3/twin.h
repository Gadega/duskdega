// Twin frames: the game runs and paints at 30 Hz, the RSX renders two frames from each paint. The GP thread records
// the paint's RSX commands (rsx_backend.c); the twin SPU (spu/twin.c) compares their constants with the last paint's
// and writes a second command stream with the matrices half way in between. The RSX draws that one first.
#ifndef PS3_TWIN_H
#define PS3_TWIN_H

#include <stdint.h>

#define TWIN_ROWS 229      // vertex program constants (xfgen.h C_COUNT)
#define TWIN_MAX_RECS 4096 // places where a frame sets up a draw (the Palace of Twilight has 3000+: its particles)
#define TWIN_CKPT 32       // a copy of all constants every so many of them
#define TWIN_CKPT_BYTES ((TWIN_MAX_RECS / TWIN_CKPT) * TWIN_ROWS * 16)
#define TWIN_LOG_BYTES (640u << 10)
#define TWIN_STREAM_BYTES (1u << 20)

// One draw setup: the constants of the draws that follow begin at word `at` of the stream. key names the object and
// its material; 0x80000000 set: the game said which object it is (not only which programs it uses).
// 0x40000000 set (TWIN_KEY_COPY): the draw reads a copy of the screen made in this frame.
#define TWIN_KEY_COPY 0x40000000u
typedef struct TwinRec {
    uint32_t key, at;
} TwinRec;

// A frame's constants: pos[i] the first 16-byte unit of record i in log, count + 1 of them. log: a byte n and n row
// numbers (at most 15), then n rows. ckpt: all rows after records 0, 32, 64...
typedef struct TwinHist {
    uint32_t recs_ea, pos_ea, log_ea, ckpt_ea;
    uint32_t count;
    uint32_t pad[3];
    float view[3][4];
} TwinHist; // 80 bytes

enum { TWIN_OK = 1, TWIN_E_STREAM = 2, TWIN_E_LOG = 3, TWIN_E_OUT = 4, TWIN_E_RECS = 5 };

typedef struct TwinJob {
    uint32_t stream_ea, words;
    uint32_t out_ea, out_bytes; // out_ea 0: only the history
    // Colour buffer offsets: this frame's becomes the in-between frame's; the next frame's becomes this frame's.
    uint32_t from0, to0, from1, to1;
    TwinHist now, before; // before.count 0: no earlier frame
    uint32_t stream_io; // the RSX's address of the stream: jumps in it lead over parts to leave out
    // The RSX's address of the output. Its first word is a jump to itself until the SPU is done: the RSX may be sent
    // there before. After a failure it is a return.
    uint32_t out_io;
    // Parts of the stream both frames have the same (from, to): the SPU makes them jumps once it has read the stream.
    uint32_t nsame, same[8][2];
    // How much of the last frame the picture takes: 0.5 half way (0: the same); uncapped also makes 2/3 and 1/3.
    float weight;
    uint32_t flags; // 1: match draws in the camera's space too (as before lab174)
    uint32_t pad[19];
} __attribute__((aligned(128))) TwinJob; // 384 bytes

typedef struct TwinResult {
    uint32_t status, out_words;
    uint32_t moved, camera, still;  // draw setups: matched with the last frame, moved with the camera only, as they were
    uint32_t seeks, targets, labels, max_log;
    uint32_t cut;
    uint32_t wraps; // texture scrolls that started again more than one picture's width away (half_tex)
    uint32_t jumps; // texture scrolls that jumped by other than a whole number (half_tex: the new place is kept)
    float jump[4][4]; // lab: samples of those jumps: row (index in the matrix rows), new and old translation, new x
    uint32_t picks; // draws matched among several of one key (pick)
    uint32_t walks, logs, recs; // lab: hash chain steps (find, pick), log reads from main memory (log_at), draw setups
    // lab: SPU time in timebase ticks (79.8 MHz): all, matching + blending, writing rows out, logging rows + checkpoints
    uint32_t t_all, t_blend, t_emit, t_log;
    uint32_t t_pick, t_seek, t_rows, t_copy; // lab: inside blend: pick, seek + match_error, the row loop; copy_words
} __attribute__((aligned(128))) TwinResult;

#endif
