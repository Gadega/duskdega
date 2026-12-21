// The twin SPU (ps3/twin.h): reads the RSX commands of this paint and the constants of the last one, and writes the
// commands of the frame half way between them. Also built on the PC for its test (tests/twin_test.c, TWIN_HOST).
#ifndef TWIN_HOST
#pragma GCC optimize("O3")
#endif
#include <string.h>

#ifndef TWIN_HOST
#include <spu_intrinsics.h>
#include <spu_mfcio.h>
#include "job_spu.h"
#define TICKS() spu_read_decrementer()
#else
#define TICKS() 0u
#endif
#include "../twin.h"

#ifdef TWIN_HOST
typedef float V __attribute__((vector_size(16)));
void job_get(void* ls, uint32_t ea, uint32_t size);
void job_put(const void* ls, uint32_t ea, uint32_t size);
static inline V splat(float f) { return (V) { f, f, f, f }; }
static inline int same(V a, V b) { return memcmp(&a, &b, 16) == 0; }
#else
typedef vec_float4 V;
static inline V splat(float f) { return spu_splats(f); }
static inline int same(V a, V b)
{
    return spu_extract(spu_gather(spu_cmpeq((vec_uint4) a, (vec_uint4) b)), 0) == 15;
}
#endif

// Equal as numbers: -0 is 0.
static inline int equal(V a, V b)
{
#ifdef TWIN_HOST
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2] && a[3] == b[3];
#else
    return spu_extract(spu_gather(spu_cmpeq(a, b)), 0) == 15;
#endif
}

static inline int same4(const V* a, const V* b)
{
#ifdef TWIN_HOST
    return memcmp(a, b, 64) == 0;
#else
    vec_uint4 e = spu_and(spu_and(spu_cmpeq((vec_uint4) a[0], (vec_uint4) b[0]), spu_cmpeq((vec_uint4) a[1], (vec_uint4) b[1])),
                          spu_and(spu_cmpeq((vec_uint4) a[2], (vec_uint4) b[2]), spu_cmpeq((vec_uint4) a[3], (vec_uint4) b[3])));

    return spu_extract(spu_gather(e), 0) == 15;
#endif
}

// Rows (xfgen.h).
#define R_MTX 0
#define R_TEX 30 // texture matrices in the position matrix memory
#define R_NRM 64
#define R_POST 96
#define R_LIGHT 160
#define R_PROJ 200
#define R_CHAN 204
#define R_DQ 208
#define R_MIDX 211
#define R_TEV 215

#define WIN 4096 // words of each stream window
#define SPAN 2112 // more than the longest command, and than a draw setup's constants
#define LOGQ 512 // 16-byte units of each log window

static TwinJob j __attribute__((aligned(128)));
static TwinResult res __attribute__((aligned(128)));
static TwinRec recs[TWIN_MAX_RECS + 2] __attribute__((aligned(128)));
static uint32_t old_key[TWIN_MAX_RECS + 4] __attribute__((aligned(128)));
static uint32_t old_pos[TWIN_MAX_RECS + 4] __attribute__((aligned(128)));
static uint32_t new_pos[TWIN_MAX_RECS + 4] __attribute__((aligned(128)));
#define HASH 1024
static uint16_t head[HASH], next[TWIN_MAX_RECS + 2];
static uint8_t taken[TWIN_MAX_RECS + 2];

// The constants: this frame's (A), the last one's at the matching draw (B), what the RSX will have (R).
static V A[TWIN_ROWS] __attribute__((aligned(128))), B[TWIN_ROWS] __attribute__((aligned(128)));
static V R[TWIN_ROWS], M[TWIN_ROWS];
static int r_valid;

static uint32_t in[WIN] __attribute__((aligned(128)));
static uint32_t in_base; // word of in[0]
static uint32_t out[WIN + 64] __attribute__((aligned(128)));
static uint32_t out_n, out_done; // words in the window, words written
static V lo[LOGQ] __attribute__((aligned(128)));
static uint32_t lo_n, lo_done;
static V lb[LOGQ] __attribute__((aligned(128)));
static uint32_t lb_base, lb_n;

static float D[3][4], H[3][4]; // the last camera's space from this one's; half way there (W of the way)
static float W = 0.5f;          // how much of the last frame the picture takes (j.weight)
static uint32_t failed;

static uint32_t word(uint32_t at)
{
    if (at - in_base >= WIN) {
        uint32_t n;

        in_base = at & ~3u;
        n = j.words - in_base;
        n = n < WIN ? n : WIN;
        job_get(in, j.stream_ea + in_base * 4, (n * 4 + 15) & ~15u);
    }
    return in[at - in_base];
}

// The window holds the SPAN words from `at` (or the stream's end).
static inline void ensure(uint32_t at)
{
    if (at - in_base > WIN - SPAN) {
        uint32_t n;

        in_base = at & ~3u;
        n = j.words - in_base;
        n = n < WIN ? n : WIN;
        job_get(in, j.stream_ea + in_base * 4, (n * 4 + 15) & ~15u);
    }
}

// The four words from p on, wherever it points.
static inline V load4(const uint32_t* p)
{
#ifdef TWIN_HOST
    V v;

    memcpy(&v, p, 16);
    return v;
#else
    const vec_uchar16* q = (const vec_uchar16*) ((uint32_t) p & ~15u);
    const uint32_t by = (uint32_t) p & 15;

    return (V) spu_or(spu_slqwbyte(q[0], by), spu_rlmaskqwbyte(q[1], (int) by - 16));
#endif
}

static uint32_t first[4] __attribute__((aligned(16))); // the output's first words, written last
static void out_flush(int all)
{
    uint32_t n = all ? out_n : out_n & ~3u;

    if ((out_done + out_n) * 4 + 64 > j.out_bytes) {
        failed = TWIN_E_OUT;
        out_n = 0;
        return;
    }
    if (out_done == 0) {
        memcpy(first, out, 16);
        out[0] = 0x20000000u | j.out_io;
    }
    job_put(out, j.out_ea + out_done * 4, (n * 4 + 15) & ~15u);
    out_done += n;
    out_n -= n;
    if (out_n != 0) {
        memmove(out, out + n, out_n * 4);
    }
}

static inline void emit(uint32_t w)
{
    out[out_n++] = w;
    if (out_n >= WIN) {
        out_flush(0);
    }
}

// Words as they are: in the window already.
static void copy_words(uint32_t at, uint32_t n)
{
    const uint32_t* s = in + (at - in_base);

    while (n != 0) {
        uint32_t k = WIN - out_n, i = 0;
        uint32_t* d = out + out_n;

        k = k < n ? k : n;
        for (; i < k && ((uintptr_t) (d + i) & 15) != 0; i++) {
            d[i] = s[i];
        }
        for (; i + 4 <= k; i += 4) {
            *(V*) (d + i) = load4(s + i);
        }
        for (; i < k; i++) {
            d[i] = s[i];
        }
        out_n += k;
        s += k;
        n -= k;
        if (out_n >= WIN) {
            out_flush(0);
        }
    }
}

static void log_flush(void)
{
    if ((lo_done + lo_n) * 16 > TWIN_LOG_BYTES) {
        failed = TWIN_E_LOG;
        lo_n = 0;
        return;
    }
    job_put(lo, j.now.log_ea + lo_done * 16, lo_n * 16);
    lo_done += lo_n;
    lo_n = 0;
}

static void log_rows(const uint8_t* rows, uint32_t n)
{
    while (n != 0) {
        uint32_t k = n < 15 ? n : 15, i;
        uint8_t h[16] __attribute__((aligned(16)));

        if (lo_n + 16 > LOGQ) {
            log_flush();
        }
        memset(h, 0, 16);
        h[0] = (uint8_t) k;
        memcpy(h + 1, rows, k);
        memcpy(&lo[lo_n++], h, 16);
        for (i = 0; i < k; i++) {
            lo[lo_n++] = A[rows[i]];
        }
        rows += k;
        n -= k;
    }
}

static V log_at(uint32_t q)
{
    if (q - lb_base >= lb_n) {
        uint32_t end = old_pos[j.before.count];

        lb_base = q;
        lb_n = end - q < LOGQ ? end - q : LOGQ;
        job_get(lb, j.before.log_ea + q * 16, lb_n * 16);
        res.logs++;
    }
    return lb[q - lb_base];
}

// B becomes the last frame's constants at its record `to`.
static int cur = -1;
static void seek(int to)
{
    uint32_t q, end;

    if (to == cur) {
        return;
    }
    if (to < cur || cur < 0 || to - cur > TWIN_CKPT) {
        job_get(B, j.before.ckpt_ea + (uint32_t) (to / TWIN_CKPT) * TWIN_ROWS * 16, TWIN_ROWS * 16);
        cur = to - to % TWIN_CKPT;
        res.seeks++;
    }
    q = old_pos[cur + 1];
    end = old_pos[to + 1];
    while (q < end) {
        V hv = log_at(q++);
        uint8_t h[16] __attribute__((aligned(16)));
        uint32_t i;

        memcpy(h, &hv, 16);
        for (i = 0; i < h[0] && i < 15; i++) {
            V v = log_at(q++);

            if (h[i + 1] < TWIN_ROWS) {
                B[h[i + 1]] = v;
            }
        }
    }
    cur = to;
}

static inline float el(V v, int i)
{
#ifdef TWIN_HOST
    return v[i];
#else
    return spu_extract(v, i);
#endif
}

static inline V w_only(float f)
{
    return (V) { 0, 0, 0, f };
}

// The three rows at r of a matrix into this camera's space, taken half way to the last camera's.
static void to_half(int r, int translate)
{
    V a = A[r], b = A[r + 1], c = A[r + 2];
    int i;

    for (i = 0; i < 3; i++) {
        M[r + i] = a * splat(H[i][0]) + b * splat(H[i][1]) + c * splat(H[i][2]) + w_only(translate ? H[i][3] : 0.0f);
    }
}

static V point_half(V p, int translate)
{
    float x = el(p, 0), y = el(p, 1), z = el(p, 2), o[3];
    int i;

    for (i = 0; i < 3; i++) {
        o[i] = H[i][0] * x + H[i][1] * y + H[i][2] * z + (translate ? H[i][3] : 0.0f);
    }
    return (V) { o[0], o[1], o[2], el(p, 3) };
}

static inline int persp(void)
{
    V p = A[R_PROJ + 3];

    return el(p, 2) == -1.0f && el(p, 3) == 0.0f;
}

static int find(uint32_t key);
static int last_match = -1;
static int baked_alone = 1; // job flag: draws in the camera's space are not matched (lab: opt bakedmatch)

// How far the draw now in A is from the last frame's in B (seek'd), had only the camera moved: the squared distance of its
// position, and in *turn how differently it is turned or scaled (0 the same; a turn of 30 degrees is about 0.18).
static float match_error(float* turn)
{
    int r = (int) el(A[R_MIDX], 0), i, c;
    float off = 0.0f, diff = 0.0f, size = 0.0f, t[3];

    r = r >= 0 && r <= 27 ? r : 0;
    for (i = 0; i < 3; i++) {
        t[i] = el(A[r + i], 3);
    }
    for (i = 0; i < 3; i++) {
        float d = D[i][0] * t[0] + D[i][1] * t[1] + D[i][2] * t[2] + D[i][3] - el(B[r + i], 3);

        off += d * d;
        for (c = 0; c < 3; c++) {
            const float p = D[i][0] * el(A[r], c) + D[i][1] * el(A[r + 1], c) + D[i][2] * el(A[r + 2], c);
            const float e = p - el(B[r + i], c);

            diff += e * e;
            size += el(A[r + i], c) * el(A[r + i], c);
        }
    }
    *turn = size > 0.0f ? diff / size : 0.0f;
    return off;
}

// How differently A and B colour their draws: lighting channels and TEV registers, summed over all lanes.
static float color_distance(void)
{
    float sum = 0.0f;
    int i, l;

    for (i = R_CHAN; i < TWIN_ROWS; i++) {
        if (i >= R_DQ && i < R_TEV) {
            continue;
        }
        for (l = 0; l < 4; l++) {
            const float d = el(A[i], l) - el(B[i], l);

            sum += d < 0.0f ? -d : d;
        }
    }
    return sum;
}

// The last frame's draw this one continues. Draws with one key (the sky's layers, a flock) can come in another order:
// the closest of the first twelve, by position, turn and colour, and when equal the next after the last match. -1: none.
static int pick(uint32_t key)
{
    uint32_t i, n = 0;
    int cand[12], best = -1, first = -1, k;
    float best_e = 0.0f, best_c = 0.0f, c;

    const uint32_t h = key * 2654435769u >> 22;
    uint32_t prev = 0xFFFF;

    // A draw already matched leaves its chain as the walk passes it: with thousands of draws of one key (the Palace of
    // Twilight's particles) every walk went over all the matched ones again, 1.7 million steps a frame, 60 ms of SPU.
    // The chain keeps its order (up from the first draw).
    for (i = head[h]; i != 0xFFFF && n < 12; i = next[i]) {
        res.walks++;
        if (taken[i]) {
            if (prev == 0xFFFF) {
                head[h] = next[i];
            } else {
                next[prev] = next[i];
            }
            continue;
        }
        prev = i;
        if (old_key[i] == key) {
            cand[n++] = (int) i;
            // In order: the first after the last match (the chain runs up from the first draw).
            if (first < 0 && (int) i > last_match) {
                first = (int) i;
            }
        }
    }
    if (n <= 1) {
        return find(key);
    }
    if (first < 0) {
        first = cand[0];
    }
    // Most draws come in the same order: the one in order, if it is turned and coloured alike, without a look at the
    // others (each is a seek).
    {
        float turn, e;

        seek(first);
        e = match_error(&turn);
        if (turn < 0.02f && color_distance() < 0.15f && e < 1600.0f) {
            if (first > last_match) {
                last_match = first;
            }
            return first;
        }
    }
    for (k = 0; k < (int) n; k++) {
        float turn, e;

        seek(cand[k]);
        e = match_error(&turn);
        c = color_distance();
        e = e / 1600.0f + turn * 10.0f + c;
        if (best < 0 || e < best_e) {
            best = cand[k];
            best_e = e;
            best_c = c;
        }
    }
    res.picks++;
    // A layer that just appeared has no partner: the closest one is another layer, far brighter or darker.
    if (best_c > 0.3f) {
        return -1;
    }
    if (best > last_match) {
        last_match = best;
    }
    return best;
}

// The last frame's draw that this one continues: the next one with its key after the last match, else any. -1: none.
static int find(uint32_t key)
{
    const uint32_t h = key * 2654435769u >> 22;
    uint32_t i, first = 0xFFFF, prev = 0xFFFF;

    // (Matched draws leave the chain as in pick.)
    for (i = head[h]; i != 0xFFFF; i = next[i]) {
        res.walks++;
        if (taken[i]) {
            if (prev == 0xFFFF) {
                head[h] = next[i];
            } else {
                next[prev] = next[i];
            }
            continue;
        }
        prev = i;
        if (old_key[i] == key) {
            if ((int) i > last_match) {
                last_match = (int) i;
                return (int) i;
            }
            first = first == 0xFFFF ? i : first;
        }
    }
    return first == 0xFFFF ? -1 : (int) first;
}

static V half_row(V a, V b)
{
    return a + (b - a) * splat(W);
}

// A texture matrix row: a scroll that started again at the other end goes on in its own direction. A texture repeats
// every 1.0, so the jump of a scroll that started again is a whole number: 1, or more for a picture drawn several
// times over (the sky's clouds). Half of an odd jump put the in-between picture half a texture off: the sky flickered.
static int tex_row; // the row half_tex works on (blend)

static V half_tex(V a, V b)
{
    const float d = el(a, 3) - el(b, 3);
    const float n = (float) (int) (d + (d > 0.0f ? 0.5f : -0.5f));

    if (n != 0.0f && d - n < 0.25f && d - n > -0.25f) {
        b = b + w_only(n);
        if (n > 1.5f || n < -1.5f) {
            res.wraps++;
        }
    } else if (d > 0.5f || d < -0.5f) {
        // A jump that is no whole number: a scroll whose matrix scales the texture started again (J3D's SRT puts
        // the scale on the translation too). No scroll moves half a texture in a 30th of a second: the in-between
        // picture takes the new place rather than one halfway, which the texture never shows.
        return a;
    }
    return half_row(a, b);
}

// A texture matrix that projects (a 3x4 one with a real third row: the water's copy of the screen, shadows, light
// projections) is the camera's view times a projection: its numbers move with the camera, by any amount, and its plain
// blend is exactly what the positions get. The scroll rules of half_tex would shift it by whole numbers: the water
// showed Link a second time, slanted, and streaks. A scroll matrix's third row is (0 0 1 0), or never set.
static int tex_projects(int i)
{
    const int base = i < R_NRM ? R_TEX : R_POST, g = base + (i - base) / 3 * 3;
    const V q = A[g + 2];

    return !equal(q, (V) { 0, 0, 1, 0 }) && !equal(q, (V) { 0, 0, 0, 0 });
}

// Vertices already in the camera's space (grass, flowers, some effects: an identity matrix): both frames have the same
// matrix, and what moved between them is the camera. Left as they are they would stand at this frame's view in the
// in-between picture and shake against the ground.
static void baked_half(void)
{
    const V x = (V) { 1, 0, 0, 0 }, y = (V) { 0, 1, 0, 0 }, z = (V) { 0, 0, 1, 0 };
    int i;

    for (i = 0; i < R_TEX; i += 3) {
        if (equal(A[i], x) && equal(A[i + 1], y) && equal(A[i + 2], z)) {
            to_half(i, 1);
            to_half(R_NRM + i, 0);
        }
    }
}

static void blend(uint32_t rec)
{
    int i, m;
    {
        uint32_t t0 = TICKS();

        // (By quadwords: the SPU has no smaller loads or stores.)
        for (i = 0; i < TWIN_ROWS; i++) {
            M[i] = A[i];
        }
        res.t_copy += t0 - TICKS();
    }
    if (res.cut || !persp()) {
        res.still++;
        return;
    }
    {
        // Vertices already in the camera's space (particles, grass): every such draw looks the same to a match, so the
        // last frame's could be another particle, whose colour and fade the picture would take half of (the twilight
        // smoke went dark for one picture). They keep this frame's constants and move with the camera only.
        int r = (int) el(A[R_MIDX], 0);
        const V x = (V) { 1, 0, 0, 0 }, y = (V) { 0, 1, 0, 0 }, z = (V) { 0, 0, 1, 0 };

        uint32_t t0 = TICKS();

        r = r >= 0 && r <= 27 ? r : 0;
        // An effect (no object named) that reads this frame's copy of the screen (the Goron Mines' heat haze): it
        // stays where this frame drew it, so it reads the in-between picture's copy where it is drawn. Moved with the
        // camera it showed the copy half a step off: a second Link, streaks along the edges (the user, 2026-12-21).
        if ((recs[rec].key & (TWIN_KEY_COPY | 0x80000000u)) == TWIN_KEY_COPY) {
            res.t_pick += t0 - TICKS();
            res.still++;
            return;
        }
        m = equal(A[r], x) && equal(A[r + 1], y) && equal(A[r + 2], z) && baked_alone ? -1 : pick(recs[rec].key);
        res.t_pick += t0 - TICKS();
    }
    if (m >= 0) {
        float far = (recs[rec].key & 0x80000000u) ? 600.0f : 40.0f, off, turn;
        uint32_t t0 = TICKS();

        seek(m);
        off = match_error(&turn);
        res.t_seek += t0 - TICKS();
        if (off < far * far && turn < 0.25f && el(B[R_PROJ + 3], 2) == -1.0f) {
            uint32_t t1 = TICKS();

            taken[m] = 1;
            // Equal rows stay exactly as they are (and rows never set stay what they are).
            for (i = 0; i < TWIN_ROWS; i++) {
                if ((i & 3) == 0 && i + 4 <= TWIN_ROWS && same4(&A[i], &B[i])) {
                    i += 3;
                } else if ((i < R_DQ || i >= R_TEV) && !same(A[i], B[i])) {
                    tex_row = i;
                    if (((i >= R_TEX && i < R_NRM) || (i >= R_POST && i < R_LIGHT)) && tex_projects(i)) {
                        const float d = el(A[i], 3) - el(B[i], 3);
                        const int base = i < R_NRM ? R_TEX : R_POST, g = base + (i - base) / 3 * 3;

                        // Lab: a "projecting" matrix that moved by about a whole texture (a scroll that wrapped?).
                        if (0 && (d > 0.75f || d < -0.75f) && res.jumps < 4) {
                            res.jump[res.jumps][0] = (float) i;
                            res.jump[res.jumps][1] = d;
                            res.jump[res.jumps][2] = el(A[g + 2], 2);
                            res.jump[res.jumps][3] = el(A[g + 2], 3);
                            res.jumps++;
                        }
                        M[i] = half_row(A[i], B[i]);
                    } else {
                        M[i] = (i >= R_TEX && i < R_NRM) || (i >= R_POST && i < R_LIGHT) ? half_tex(A[i], B[i])
                                                                                      : half_row(A[i], B[i]);
                    }
                }
            }
            baked_half();
            res.t_rows += t1 - TICKS();
            res.moved++;
            return;
        }
    }
    for (i = 0; i < R_TEX; i += 3) {
        to_half(i, 1);
    }
    for (i = R_NRM; i < R_NRM + 30; i += 3) {
        to_half(i, 0);
    }
    for (i = 0; i < 8; i++) {
        M[R_LIGHT + 5 * i + 3] = point_half(A[R_LIGHT + 5 * i + 3], 1);
        M[R_LIGHT + 5 * i + 4] = point_half(A[R_LIGHT + 5 * i + 4], 0);
    }
    res.camera++;
}

#define M_CONST 0x1EFCu

static void emit_rows(void)
{
    int i = 0;

    while (i < TWIN_ROWS) {
        int n = 0, k;

        if (r_valid && i + 4 <= TWIN_ROWS && same4(&M[i], &R[i])) {
            i += 4;
            continue;
        }

        if (r_valid && same(M[i], R[i])) {
            i++;
            continue;
        }
        while (n < 8 && i + n < TWIN_ROWS && !(r_valid && same(M[i + n], R[i + n]))) {
            n++;
        }
        emit((uint32_t) (n * 4 + 1) << 18 | M_CONST);
        emit((uint32_t) i);
        for (k = 0; k < n; k++) {
            union { V v; uint32_t w[4]; } u;

            u.v = R[i + k] = M[i + k];
            emit(u.w[0]);
            emit(u.w[1]);
            emit(u.w[2]);
            emit(u.w[3]);
        }
        i += n;
    }
    r_valid = 1;
}

static uint32_t remap(uint32_t method, uint32_t v)
{
    if (method == 0x1800) {
        // The RSX profiler's time stamps (dev_stamp, 240 of them): the first picture's are the ones read.
        return v + (256u << 4);
    }
    if (method == 0x1E98 && (v >> 24) == 2) {
        // Conditional drawing on a stamp slot's pixel count (dev_render_if): the in-between picture's own count.
        return v + (256u << 4);
    }
    // The colour target, the texture units' offsets, the labels.
    if (method == 0x0210 || (method >= 0x1A00 && method < 0x1C00 && (method & 0x1F) == 0)) {
        if (v == j.from0) {
            res.targets++;
            return j.to0;
        }
        if (v == j.from1) {
            res.targets++;
            return j.to1;
        }
    } else if ((method == 0x1D6C || method == 0x0064) && (v == 200 * 16 || v == 201 * 16)) {
        // Labels 202 and 203: the frame itself, run after this one, releases 200 and 201.
        res.labels++;
        return v + 32;
    }
    return v;
}

static void camera(void)
{
    float (*t)[4] = j.now.view, (*p)[4] = j.before.view, trace;
    int r, c;

    for (r = 0; r < 3; r++) {
        for (c = 0; c < 3; c++) {
            D[r][c] = p[r][0] * t[c][0] + p[r][1] * t[c][1] + p[r][2] * t[c][2];
        }
    }
    for (r = 0; r < 3; r++) {
        D[r][3] = p[r][3] - (D[r][0] * t[0][3] + D[r][1] * t[1][3] + D[r][2] * t[2][3]);
        for (c = 0; c < 4; c++) {
            H[r][c] = D[r][c] * W + (r == c ? 1.0f - W : 0.0f);
        }
    }
    // A turn over 35 degrees or a jump over 1500 in a thirtieth of a second is a new shot.
    trace = D[0][0] + D[1][1] + D[2][2];
    res.cut = trace < 1.0f + 2.0f * 0.819f || D[0][3] * D[0][3] + D[1][3] * D[1][3] + D[2][3] * D[2][3] > 1500.0f * 1500.0f;
}

static void history(uint32_t rec)
{
    if (rec % TWIN_CKPT == 0) {
        job_put(A, j.now.ckpt_ea + rec / TWIN_CKPT * TWIN_ROWS * 16, TWIN_ROWS * 16);
    }
}

static uint32_t bad_recs; // the recording whose history is not there: its job failed
static int finish(uint32_t res_ea, int making, uint32_t status)
{
    uint32_t i;

    res.status = status;
    if (status != TWIN_OK) {
        bad_recs = j.now.recs_ea;
        first[0] = 0x00020000u; // return
        first[1] = first[2] = first[3] = 0;
    } else if (bad_recs == j.now.recs_ea) {
        bad_recs = 0;
    }
    if (status == TWIN_OK && making) {
        for (i = 0; i < j.nsame && i < 8; i++) {
            uint32_t q[4] __attribute__((aligned(16)));
            uint32_t ea = j.stream_ea + j.same[i][0] * 4;

            job_get(q, ea & ~15u, 16);
            q[(ea >> 2) & 3] = 0x20000000u | (j.stream_io + j.same[i][1] * 4);
            job_put(q, ea & ~15u, 16);
        }
    }
    job_put(&res, res_ea, sizeof(res));
    // The RSX goes on from here.
    if (j.out_ea != 0) {
        job_put(first, j.out_ea, 16);
    }
    return status == TWIN_OK;
}

int job_twin(uint32_t job_ea, uint32_t res_ea)
{
    uint32_t at = 0, from = 0, rec = 0, i, making; // from: copied up to there
    int no_old = 0;
    uint8_t rows[256];
    const uint32_t t_start = TICKS();

    memset(&res, 0, sizeof(res));
    job_get(&j, job_ea, sizeof(j));
    W = j.weight > 0.0f && j.weight < 1.0f ? j.weight : 0.5f;
    baked_alone = !(j.flags & 1);
    failed = 0;
    out_n = out_done = lo_n = lo_done = lb_n = lb_base = 0;
    in_base = 0x80000000u;
    cur = last_match = -1;
    r_valid = 0;
    making = j.out_ea != 0 && j.before.count != 0;
    if (j.now.count > TWIN_MAX_RECS || j.before.count > TWIN_MAX_RECS || j.now.count == 0) {
        return finish(res_ea, 0, TWIN_E_RECS);
    }
    if (j.out_ea != 0 && (!making || j.before.recs_ea == bad_recs)) {
        // Nothing to compare with: only this one's history.
        making = 0;
        no_old = 1;
    }
    memset(A, 0, sizeof(A));
    if (making) {
        job_get(recs, j.before.recs_ea, (j.before.count * 8 + 15) & ~15u);
        job_get(old_pos, j.before.pos_ea, ((j.before.count + 1) * 4 + 15) & ~15u);
        memset(head, 0xFF, sizeof(head));
        memset(taken, 0, sizeof(taken));
        for (i = j.before.count; i-- != 0;) {
            uint32_t h = recs[i].key * 2654435769u >> 22;

            old_key[i] = recs[i].key;
            next[i] = head[h];
            head[h] = (uint16_t) i;
        }
        camera();
    }
    job_get(recs, j.now.recs_ea, (j.now.count * 8 + 15) & ~15u);
    recs[j.now.count].at = 0xFFFFFFFFu;

    while (!failed) {
        uint32_t h, n, method, step, k;

        if (at - in_base > WIN - SPAN) {
            if (making && at != from) {
                copy_words(from, at - from);
            }
            from = at;
            ensure(at);
        }
        if (at >= recs[rec].at) {
            // A draw setup: its constants, all in one place.
            uint32_t nrows = 0;

            if (making && at != from) {
                copy_words(from, at - from);
            }
            new_pos[rec] = lo_done + lo_n;
            while (at < j.words && at < recs[rec + 1].at && (word(at) & 0x3FFFF) == M_CONST) {
                uint32_t count = (word(at) >> 18) & 0x7FF, row = word(at + 1);

                if (count % 4 != 1 || row + count / 4 > TWIN_ROWS || nrows + count / 4 > sizeof(rows)) {
                    failed = TWIN_E_STREAM;
                    break;
                }
                for (k = 0; k < count / 4; k++) {
                    A[row + k] = load4(in + (at + 2 + k * 4 - in_base));
                    rows[nrows++] = (uint8_t) (row + k);
                }
                at += count + 1;
            }
            {
                uint32_t t0 = TICKS(), t1, t2;

                log_rows(rows, nrows);
                history(rec);
                t1 = TICKS();
                res.t_log += t0 - t1;
                if (making) {
                    blend(rec);
                    t2 = TICKS();
                    res.t_blend += t1 - t2;
                    emit_rows();
                    res.t_emit += t2 - TICKS();
                }
            }
            rec++;
            from = at;
            continue;
        }
        if (at >= j.words) {
            break;
        }
        h = word(at);
        if ((h & 0xE0000003u) == 0x20000000u) {
            // A jump: over a copy nobody reads. Only forward, and no draw setup is in between.
            uint32_t to = ((h & 0x1FFFFFFCu) - j.stream_io) / 4;

            if (to <= at || to > j.words || to > recs[rec].at) {
                failed = TWIN_E_STREAM;
                break;
            }
            if (making && at != from) {
                copy_words(from, at - from);
            }
            at = from = to;
            continue;
        }
        if ((h & 0xA0000003u) != 0 || (h & 0x3FFFF) == M_CONST) {
            failed = TWIN_E_STREAM; // a jump or call, or constants outside a draw setup
            break;
        }
        n = (h >> 18) & 0x7FF;
        if (!making) {
            at += n + 1;
            continue;
        }
        method = h & 0x1FFC;
        step = (h & 0x40000000u) ? 0 : 4;
        if (method + (step != 0 ? n * 4 : 4) > 0x1A00 ? method < 0x1C00 || method == 0x1D6C || method == 0x1E98
                                                      : method <= 0x0210 || method == 0x1800) {
            copy_words(from, at - from);
            emit(h);
            for (k = 1; k <= n; k++, method += step) {
                emit(remap(method, word(at + k)));
            }
            from = at + n + 1;
        }
        at += n + 1;
    }
    if (!failed && rec != j.now.count) {
        failed = TWIN_E_RECS;
    }
    if (!failed) {
        new_pos[rec] = lo_done + lo_n;
        if (lo_n != 0) {
            log_flush();
        }
        job_put(new_pos, j.now.pos_ea, ((j.now.count + 1) * 4 + 15) & ~15u);
    }
    if (!failed && making) {
        copy_words(from, at - from);
        res.out_words = out_done + out_n;
        emit(0x00020000u); // return
        out_flush(1);
    }
    res.max_log = lo_done;
    res.recs = j.now.count;
    res.t_all = t_start - TICKS();
    if (no_old && !failed) {
        // The history is good again, the picture is not made.
        bad_recs = 0;
        res.status = TWIN_E_RECS;
        job_put(&res, res_ea, sizeof(res));
        first[0] = 0x00020000u;
        first[1] = first[2] = first[3] = 0;
        job_put(first, j.out_ea, 16);
        return 0;
    }
    return finish(res_ea, (int) making, failed ? failed : TWIN_OK);
}
