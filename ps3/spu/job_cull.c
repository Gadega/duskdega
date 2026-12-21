// Triangle culling for the RSX: the positions of a cached display list go through the draw's matrices, and the index
// list comes out without the triangles that face away or lie wholly outside the view. The RSX then runs its vertex
// program only for what is left. The rest of the output is triangles of one point, which cost it next to nothing.
#include <spu_intrinsics.h>
#include <string.h>

#include "../spujob.h"
#include "job_spu.h"

typedef vec_float4 V;
typedef vec_uchar16 B;

#define POS_CHUNK 1024
#define IDX_CHUNK 8160 // whole triangles, a multiple of 16 bytes

static CullJob c __attribute__((aligned(128)));
static V pos[POS_CHUNK] __attribute__((aligned(128)));
static V clip[CULL_MAX_VERTS] __attribute__((aligned(128))); // x, y, w, -
static uint8_t code[CULL_MAX_VERTS];
// Triangles the first of two matrices shows, a bit each (more than this: the second is not looked at, all stay).
#define SEEN_TRIS 65536
static uint8_t seen[SEEN_TRIS / 8];
static uint16_t idx[IDX_CHUNK] __attribute__((aligned(128)));
static uint16_t out[IDX_CHUNK + 8] __attribute__((aligned(128)));

static uint16_t ordered[IDX_CHUNK] __attribute__((aligned(128)));
static uint8_t bin[IDX_CHUNK / 3 + 1]; // each triangle's distance: 4 steps to a doubling

uint32_t cull_in, cull_kept;

// The first n of out[] by their bins, as they came within one.
static const uint16_t* by_distance(uint32_t n)
{
    uint16_t at[64];
    uint32_t i, sum = 0;

    memset(at, 0, sizeof(at));
    for (i = 0; i < n / 3; i++) {
        at[bin[i]]++;
    }
    for (i = 0; i < 64; i++) {
        uint32_t k = at[i];

        at[i] = (uint16_t) sum;
        sum += k;
    }
    for (i = 0; i < n / 3; i++) {
        uint32_t to = at[bin[i]]++ * 3;

        ordered[to] = out[3 * i];
        ordered[to + 1] = out[3 * i + 1];
        ordered[to + 2] = out[3 * i + 2];
    }
    return ordered;
}

static inline V splat(V v, int i)
{
    static const B s[3] = { { 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3 },
                            { 4, 5, 6, 7, 4, 5, 6, 7, 4, 5, 6, 7, 4, 5, 6, 7 },
                            { 8, 9, 10, 11, 8, 9, 10, 11, 8, 9, 10, 11, 8, 9, 10, 11 } };

    return spu_shuffle(v, v, s[i]);
}

int job_cull(uint32_t ea)
{
    static const B yzx = { 4, 5, 6, 7, 8, 9, 10, 11, 0, 1, 2, 3, 12, 13, 14, 15 };
    static const B zxy = { 8, 9, 10, 11, 0, 1, 2, 3, 4, 5, 6, 7, 12, 13, 14, 15 };
    static const B xyab = { 0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23 };
    const V absmask = (V) spu_splats(0x7FFFFFFFu), margin = spu_splats(1.002f), neg = (V) spu_splats(0x80000000u);
    const V tol = spu_splats(1e-5f);
    uint32_t v, i, n, done, written = 0, fill = 0, pass, last;
    V c0, c1, c2, c3, face;

    job_get(&c, ea, sizeof(c));
    if (c.nverts == 0 || c.nverts > CULL_MAX_VERTS || c.nidx % 3 != 0) {
        return 0;
    }
    last = c.twin && c.nidx / 3 <= SEEN_TRIS ? 1 : 0;
    if (last) {
        memset(seen, 0, sizeof(seen));
    }
    face = spu_splats(c.face);
    for (pass = 0; pass <= last; pass++) {
    uint32_t tri = 0;

    if (pass == 1) {
        memcpy(c.m, c.m2, sizeof(c.m));
    }
    // Columns of the rows x, y, w.
    c0 = (V) { c.m[0][0], c.m[1][0], c.m[2][0], 0 };
    c1 = (V) { c.m[0][1], c.m[1][1], c.m[2][1], 0 };
    c2 = (V) { c.m[0][2], c.m[1][2], c.m[2][2], 0 };
    c3 = (V) { c.m[0][3], c.m[1][3], c.m[2][3], 0 };
    for (v = 0; v < c.nverts; v += n) {
        n = c.nverts - v < POS_CHUNK ? c.nverts - v : POS_CHUNK;
        job_get(pos, c.pos_ea + v * 16, n * 16);
        for (i = 0; i < n; i++) {
            V p = pos[i];
            V q = spu_madd(splat(p, 0), c0, spu_madd(splat(p, 1), c1, spu_madd(splat(p, 2), c2, c3)));
            V w = splat(q, 2);
            V ab = spu_shuffle(q, spu_xor(q, neg), xyab); // x, y, -x, -y

            clip[v + i] = q;
            // Outside the right, top, left, bottom plane; behind the eye.
            code[v + i] = (uint8_t) (spu_extract(spu_gather(spu_cmpgt(ab, spu_mul(w, margin))), 0) |
                                     (spu_extract(spu_gather(spu_cmpgt(spu_splats(0.0f), w)), 0) & 1) << 4);
        }
    }
    for (done = 0; done < c.nidx; done += n) {
        n = c.nidx - done < IDX_CHUNK ? c.nidx - done : IDX_CHUNK;
        job_get(idx, c.idx_ea + done * 2, (n * 2 + 15) & ~15u);
        for (i = 0; i < n; i += 3, tri++) {
            uint32_t ia = idx[i], ib = idx[i + 1], ic = idx[i + 2], keep;
            V a = clip[ia], b = clip[ib], d = clip[ic];
            V p = spu_mul(spu_shuffle(b, b, yzx), spu_shuffle(d, d, zxy));
            V m = spu_mul(spu_shuffle(b, b, zxy), spu_shuffle(d, d, yzx));
            V t = spu_mul(a, spu_sub(p, m));
            V s = spu_mul(spu_and(a, absmask), spu_add(spu_and(p, absmask), spu_and(m, absmask)));

            // det(a, b, d) over x, y, w: the side the triangle shows, right across the eye plane too. Within the
            // rounding of the terms the RSX decides.
            t = spu_add(spu_add(t, splat(t, 1)), splat(t, 2));
            s = spu_add(spu_add(s, splat(s, 1)), splat(s, 2));
            keep = (code[ia] & code[ib] & code[ic]) == 0;
            keep &= ia != ib && ib != ic && ia != ic;
            keep &= ~spu_extract(spu_gather(spu_cmpgt(spu_mul(t, face), spu_mul(s, tol))), 0) >> 3;
            if (pass != last) {
                seen[tri >> 3] |= (uint8_t) ((keep & 1) << (tri & 7));
                continue;
            }
            if (last) {
                keep |= seen[tri >> 3] >> (tri & 7);
            }
            if (c.sort) {
                // The nearest corner's w: its exponent and two more bits.
                V near = spu_sel(a, b, spu_cmpgt(a, b));
                int k;

                near = spu_sel(near, d, spu_cmpgt(near, d));
                k = (spu_extract((vec_int4) near, 2) >> 21) - 508;
                bin[fill / 3] = (uint8_t) (k < 0 ? 0 : k > 63 ? 63 : k);
            }
            out[fill] = (uint16_t) ia;
            out[fill + 1] = (uint16_t) ib;
            out[fill + 2] = (uint16_t) ic;
            fill += keep & 1 ? 3 : 0;
            if (fill == IDX_CHUNK) {
                job_put(c.sort ? by_distance(fill) : out, c.out_ea + written * 2, IDX_CHUNK * 2);
                written += IDX_CHUNK;
                fill = 0;
            }
        }
    }
    }
    cull_in += c.nidx / 3;
    cull_kept += (written + fill) / 3;
    if (c.sort && fill != 0) {
        memcpy(out, by_distance(fill), fill * 2);
    }
    while (written < c.nidx) {
        uint32_t left = c.nidx - written;

        n = left < IDX_CHUNK ? left : IDX_CHUNK;
        memset(out + fill, 0, (IDX_CHUNK - fill) * 2);
        job_put(out, c.out_ea + written * 2, (n * 2 + 15) & ~15u);
        written += n;
        fill = 0;
    }
    return 1;
}
