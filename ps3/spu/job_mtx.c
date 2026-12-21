// Model matrices for the GP (J3DShapeMtx.cpp): view or base matrix * joint matrix, and the normal matrix from it.
#include <spu_intrinsics.h>
#include <spu_mfcio.h>

#include "../spujob.h"
#include "job_spu.h"

#define BATCH 64
#define TAG 2

typedef vector float vf;
typedef vector double vd;

static MtxJob g __attribute__((aligned(128)));
static uint32_t entries[BATCH] __attribute__((aligned(128)));
static vf src[BATCH][4] __attribute__((aligned(128)));
static vf out[BATCH][6] __attribute__((aligned(128)));

// Products in double and rounded to nearest after each step are what the PPU's vector unit gets; the SPU's own
// single precision cuts off instead, and layers of one surface drawn both ways would not lie on each other.
#define RT(x) spu_extend(spu_roundtf(x))

static inline vf concat_row(const vd a[4], const vd even[3], const vd odd[3])
{
    const vd ue = RT(spu_madd(a[0], even[0], RT(spu_mul(a[1], even[1]))));
    const vd uo = RT(spu_madd(a[0], odd[0], RT(spu_mul(a[1], odd[1]))));
    const vf e = spu_roundtf(spu_add(ue, RT(spu_mul(a[2], even[2])))); // columns 0 and 2
    const vf o1 = spu_roundtf(spu_add(uo, RT(spu_mul(a[2], odd[2]))));  // column 1
    const vf o3 = spu_roundtf(spu_add(RT(spu_madd(a[2], odd[2], uo)), a[3])); // column 3
    static const vector unsigned char mix = { 0, 1, 2, 3, 16, 17, 18, 19, 8, 9, 10, 11, 128, 128, 128, 128 };
    static const vector unsigned char last = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 24, 25, 26, 27 };

    return spu_shuffle(spu_shuffle(e, o1, mix), o3, last);
}

static inline vf cross(vf a, vf b)
{
    static const vector unsigned char yzx = { 4, 5, 6, 7, 8, 9, 10, 11, 0, 1, 2, 3, 12, 13, 14, 15 };
    const vf t = spu_msub(a, spu_shuffle(b, b, yzx), spu_mul(spu_shuffle(a, a, yzx), b));

    return spu_shuffle(t, t, yzx);
}

int job_mtx(uint32_t job_ea)
{
    uint32_t done, i, k;
    vd a[3][4];

    job_get(&g, job_ea, sizeof(g));
    for (i = 0; i < 3; i++) {
        for (k = 0; k < 4; k++) {
            a[i][k] = spu_extend(spu_splats(g.base[i][k]));
        }
    }
    for (done = 0; done < g.count; done += BATCH) {
        const uint32_t n = g.count - done < BATCH ? g.count - done : BATCH;

        job_get(entries, job_ea + sizeof(MtxJob) + done * 4, (n * 4 + 15) & ~15u);
        for (i = 0; i < n; i++) {
            mfc_get(src[i], entries[i] & ~15u, 64, TAG, 0, 0); // it can start at any word
        }
        mfc_write_tag_mask(1 << TAG);
        mfc_read_tag_status_all();
        for (i = 0; i < n; i++) {
            vd even[3], odd[3];
            vf r[3], c[3];

            const int off = entries[i] & 12;

            for (k = 0; k < 3; k++) {
                const vf row = spu_or(spu_slqwbyte(src[i][k], off), spu_rlmaskqwbyte(src[i][k + 1], off - 16));

                even[k] = spu_extend(row);
                odd[k] = spu_extend(spu_rlqwbyte(row, 4));
            }
            for (k = 0; k < 3; k++) {
                r[k] = concat_row(a[k], even, odd);
                out[i][k] = r[k];
            }
            if (entries[i] & 1) {
                c[0] = r[0];
                c[1] = r[1];
                c[2] = r[2];
            } else {
                // The inverse transposed: cofactors over the determinant.
                vf d, inv;

                c[0] = cross(r[1], r[2]);
                c[1] = cross(r[2], r[0]);
                c[2] = cross(r[0], r[1]);
                d = spu_mul(r[0], c[0]);
                d = spu_splats(spu_extract(d, 0) + spu_extract(d, 1) + spu_extract(d, 2));
                inv = spu_re(d);
                inv = spu_madd(spu_nmsub(d, inv, spu_splats(1.0f)), inv, inv);
                inv = spu_madd(spu_nmsub(d, inv, spu_splats(1.0f)), inv, inv);
                inv = spu_sel(inv, spu_splats(0.0f), spu_cmpeq(d, spu_splats(0.0f)));
                c[0] = spu_mul(c[0], inv);
                c[1] = spu_mul(c[1], inv);
                c[2] = spu_mul(c[2], inv);
            }
            {
                static const vector unsigned char p0 = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 16, 17, 18, 19 };
                static const vector unsigned char p1 = { 4, 5, 6, 7, 8, 9, 10, 11, 16, 17, 18, 19, 20, 21, 22, 23 };
                static const vector unsigned char p2 = { 8, 9, 10, 11, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128 };

                out[i][3] = spu_shuffle(c[0], c[1], p0);
                out[i][4] = spu_shuffle(c[1], c[2], p1);
                out[i][5] = spu_shuffle(c[2], c[2], p2);
            }
        }
        job_put(out, g.out_ea + done * 96, n * 96);
    }
    return 1;
}
