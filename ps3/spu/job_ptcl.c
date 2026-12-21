// Particles on the job SPU: a whole emitter's (JPAResource.cpp draw_particle_batch): follows the emitter's list of
// particles, places each one's corners in front of the camera and writes them out as one GX draw. The formulas are
// those of JPABaseShape.cpp, shape by shape.
#include <string.h>

#include "../spujob.h"
#include "job_spu.h"

#ifdef PTCL_HOST
#include <math.h>
#define SQRTF sqrtf
#else
#include <spu_intrinsics.h>
// The estimate and one Newton step, as exact as a float gets here.
static inline float SQRTF(float x)
{
    vector float v = spu_promote(x, 0), e = spu_rsqrte(v), y = spu_mul(v, e), h = spu_mul(e, spu_splats(0.5f));

    return spu_extract(spu_madd(h, spu_nmsub(y, y, v), y), 0);
}
#endif

#define OUT_BYTES 8192
// JPANode<JPABaseParticle>, words: the list's links, then the particle.
#define NODE_BYTES 0xA0
#define N_PREV 0
#define N_NEXT 1
#define N_POS 2
#define N_LOCAL 5
#define N_VEL 11
#define N_AXIS 23
#define N_SCALE 26
#define N_STATUS 33

typedef struct { float x, y, z; } V3;

static PtclJob g __attribute__((aligned(128)));
static uint8_t node_buf[2][NODE_BYTES + 16] __attribute__((aligned(128)));
static uint32_t out[OUT_BYTES / 4 + 64] __attribute__((aligned(128)));
static uint32_t head[4] __attribute__((aligned(16)));

// JMath's table: 8192 steps a turn.
static float sin_step(int32_t i)
{
    const float a = (float) ((i & 8191) < 4096 ? (i & 8191) : (i & 8191) - 8192) * (6.28318530718f / 8192.0f);
    // To -pi/2 .. pi/2, then the series.
    const float b = a > 1.57079632679f ? 3.14159265359f - a : a < -1.57079632679f ? -3.14159265359f - a : a;
    const float q = b * b;

    return b * (1.0f + q * (-1.0f / 6 + q * (1.0f / 120 + q * (-1.0f / 5040 + q * (1.0f / 362880 - q / 39916800.0f)))));
}

static void sin_cos(uint32_t angle, float* s, float* c)
{
    const int32_t i = (angle & 0xFFFF) >> 3;

    *s = sin_step(i);
    *c = sin_step(i + 2048);
}

static const float* node_at(uint8_t* buf, uint32_t ea)
{
    const uint32_t off = ea & 15;

    job_get(buf, ea - off, (NODE_BYTES + off + 15) & ~15u);
    return (const float*) (buf + off);
}

static inline V3 v3(const float* p) { V3 v = { p[0], p[1], p[2] }; return v; }
static inline V3 cross(V3 a, V3 b)
{
    V3 v = { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
    return v;
}
static inline float squared(V3 a) { return a.x * a.x + a.y * a.y + a.z * a.z; }
#define EPSILON (32.0f * 1.1920929e-7f)
static V3 normal(V3 a, float sq)
{
    const float k = 1.0f / SQRTF(sq);
    V3 v = { a.x * k, a.y * k, a.z * k };
    return sq <= EPSILON ? a : v;
}

static V3 direction(const float* n, const uint32_t* nw)
{
    V3 d;

    switch (g.dir) {
    case 0: return v3(n + N_VEL);
    case 1: return v3(n + N_LOCAL);
    case 2: d = v3(n + N_LOCAL); d.x = -d.x; d.y = -d.y; d.z = -d.z; return d;
    case 3: return v3(g.emtr_dir);
    default:
        // To the particle before it in the list, or the emitter.
        d = nw[N_PREV] != 0 ? v3(node_at(node_buf[1], nw[N_PREV]) + N_POS) : v3(g.emtr_pos);
        d.x -= n[N_POS];
        d.y -= n[N_POS + 1];
        d.z -= n[N_POS + 2];
        return d;
    }
}

// p_rot and p_plane.
static void rotation(uint32_t angle, float w, float h, float r[3][3])
{
    float s, c, t, u, v;
    int i;

    sin_cos(angle, &s, &c);
    memset(r, 0, 9 * sizeof(float));
    switch (g.rot) {
    case 1: r[0][0] = 1.0f; r[1][1] = c; r[1][2] = -s; r[2][1] = s; r[2][2] = c; break;
    case 2: r[0][0] = c; r[0][1] = -s; r[1][0] = s; r[1][1] = c; r[2][2] = 1.0f; break;
    case 3:
        t = 0.33333298563957214f * (1.0f - c);
        u = 0.57735f * s;
        v = t + u;
        u = t - u;
        t += c;
        r[0][0] = t; r[0][1] = u; r[0][2] = v;
        r[1][0] = v; r[1][1] = t; r[1][2] = u;
        r[2][0] = u; r[2][1] = v; r[2][2] = t;
        break;
    default: r[0][0] = c; r[0][2] = -s; r[1][1] = 1.0f; r[2][0] = s; r[2][2] = c; break;
    }
    for (i = 0; i < 3; i++) {
        r[i][0] *= w;
        r[i][1] *= g.plane == 1 ? 1.0f : h;
        r[i][2] *= g.plane == 1 ? h : g.plane == 2 ? w : 1.0f;
    }
}

// The matrix of a particle's corners in front of the camera; 0 when it is not drawn.
static int place(const float* n, const uint32_t* nw, uint32_t node_ea, float m[3][4])
{
    const float w = g.scale_x * n[N_SCALE], h = g.scale_y * n[N_SCALE + 1];
    const uint32_t angle = nw[(0x8 + 0x88) / 4] >> 16;
    const V3 p = v3(n + N_POS);
    float s, c, r[3][3], a[3][3];
    int i, k;

    for (i = 0; i < 3; i++) {
        m[i][3] = g.cam[i][3] + ((g.cam[i][2] * p.z) + ((g.cam[i][0] * p.x) + (g.cam[i][1] * p.y)));
        m[i][0] = m[i][1] = m[i][2] = 0.0f;
    }
    switch (g.shape) {
    case PTCL_BILLBOARD:
        m[0][0] = w; m[1][1] = h; m[2][2] = 1.0f;
        return 1;
    case PTCL_ROT_BILLBOARD:
        sin_cos(angle, &s, &c);
        m[0][0] = c * w; m[0][1] = -s * h;
        m[1][0] = s * w; m[1][1] = c * h;
        m[2][2] = 1.0f;
        return 1;
    case PTCL_Y_BILLBOARD:
        m[0][0] = w;
        m[1][1] = g.ybb[0] * h; m[1][2] = g.ybb[1];
        m[2][1] = g.ybb[2] * h; m[2][2] = g.ybb[3];
        return 1;
    case PTCL_ROT_Y_BILLBOARD:
        sin_cos(angle, &s, &c);
        m[0][0] = c * w; m[0][1] = -s * h;
        m[1][0] = s * w * g.ybb[0]; m[1][1] = c * h * g.ybb[0]; m[1][2] = -g.ybb[2];
        m[2][0] = s * w * g.ybb[2]; m[2][1] = c * h * g.ybb[2]; m[2][2] = g.ybb[0];
        return 1;
    case PTCL_D_BILLBOARD: {
        const V3 z = { g.cam[2][0], g.cam[2][1], g.cam[2][2] };
        V3 d = cross(direction(n, nw), z);
        const float sq = squared(d);
        float x, y;

        if (sq <= EPSILON) {
            return 0;
        }
        d = normal(d, sq);
        x = g.cam[0][0] * d.x + g.cam[0][1] * d.y + g.cam[0][2] * d.z;
        y = g.cam[1][0] * d.x + g.cam[1][1] * d.y + g.cam[1][2] * d.z;
        m[0][0] = x * w; m[0][1] = -y * h;
        m[1][0] = y * w; m[1][1] = x * h;
        m[2][2] = 1.0f;
        return 1;
    }
    case PTCL_ROTATION:
        rotation(angle, w, h, r);
        break;
    default: {
        V3 y = direction(n, nw), z, x;
        float sq = squared(y);
        float* axis = (float*) n + N_AXIS;

        if (sq <= EPSILON) {
            return 0;
        }
        y = normal(y, sq);
        z = cross(v3(axis), y);
        sq = squared(z);
        if (sq <= EPSILON) {
            return 0;
        }
        z = normal(z, sq);
        x = cross(y, z);
        x = normal(x, squared(x));
        // The particle keeps it for its next frame.
        axis[0] = x.x;
        axis[1] = x.y;
        axis[2] = x.z;
        job_put_words(axis, node_ea + N_AXIS * 4, 3);
        a[0][0] = x.x; a[0][1] = y.x; a[0][2] = z.x;
        a[1][0] = x.y; a[1][1] = y.y; a[1][2] = z.y;
        a[2][0] = x.z; a[2][1] = y.z; a[2][2] = z.z;
        if (g.shape == PTCL_ROT_DIRECTION) {
            float b[3][3];

            rotation(angle, w, h, b);
            for (i = 0; i < 3; i++) {
                for (k = 0; k < 3; k++) {
                    r[i][k] = a[i][0] * b[0][k] + a[i][1] * b[1][k] + a[i][2] * b[2][k];
                }
            }
        } else {
            for (i = 0; i < 3; i++) {
                r[i][0] = a[i][0] * w;
                r[i][1] = a[i][1] * (g.plane == 1 ? 1.0f : h);
                r[i][2] = a[i][2] * (g.plane == 1 ? h : g.plane == 2 ? w : 1.0f);
            }
        }
        break;
    }
    }
    for (i = 0; i < 3; i++) {
        for (k = 0; k < 3; k++) {
            m[i][k] = g.cam[i][0] * r[0][k] + g.cam[i][1] * r[1][k] + g.cam[i][2] * r[2][k];
        }
    }
    return 1;
}

// COLOR_MULTI, on four bytes; the alpha also by `alpha`.
static uint32_t tint(uint32_t c, uint32_t by)
{
    uint32_t v = 0;
    int s;

    for (s = 0; s < 32; s += 8) {
        v |= ((((c >> s) & 0xFF) * (((by >> s) & 0xFF) + 1)) >> 8 & 0xFF) << s;
    }
    return v;
}

static inline uint32_t bits(float f)
{
    union { float f; uint32_t u; } v;

    v.f = f;
    return v.u;
}

int job_ptcl(uint32_t job_ea)
{
    uint32_t node_ea, left, len, out_ea, out_left, vtx = 0, first = 1, i;

    job_get(&g, job_ea, sizeof(g));
    if (g.vtx_count == 0 || g.vtx_count > 8 || (g.out_size & 15) != 0 || g.out_size < 16) {
        return 0;
    }
    node_ea = g.node_ea;
    out_ea = g.out_ea;
    out_left = g.out_size;
    len = 1; // words; the first is the draw's header
    out[0] = 0;
    for (left = g.count; left != 0 && node_ea != 0; left--) {
        const float* n = node_at(node_buf[0], node_ea);
        const uint32_t* nw = (const uint32_t*) n;
        const uint32_t next = nw[g.backwards ? N_PREV : N_NEXT];
        uint32_t clr0 = 0, clr1 = 0;
        float m[3][4], t[2][3] = {{ 0.0f }};

        if ((nw[N_STATUS] & 8) == 0 && place(n, nw, node_ea, m)) {
            if (g.clr0) {
                clr0 = tint(g.prm_from_ptcl ? nw[(0x8 + 0x8C) / 4] : g.prm, g.global_prm);
                if (g.prm_anm) {
                    clr0 = (clr0 & ~0xFFu) | (((clr0 & 0xFF) * ((nw[(0x8 + 0x94) / 4] >> 8 & 0xFF) + 1)) >> 8 & 0xFF);
                }
                if (g.clr1) {
                    const uint32_t env = g.env_from_ptcl ? nw[(0x8 + 0x90) / 4] : g.env;

                    clr1 = (tint(env, g.global_env) & ~0xFFu) | (env & 0xFF);
                }
            }
            if (g.tex) {
                const float age = (float) (int16_t) (nw[(0x8 + 0x80) / 4] >> 16);
                const float cs = g.tile[0], ct = g.tile[1];
                const float tx = age * g.trans_x[0] + g.trans_x[1], ty = age * g.trans_y[0] + g.trans_y[1];
                const float sx = age * g.size_x[0] + g.size_x[1], sy = age * g.size_y[0] + g.size_y[1];
                float s, c;

                sin_cos((uint32_t) (int32_t) (age * g.turn[0] + g.turn[1]), &s, &c);
                t[0][0] = sx * c;
                t[0][1] = -sx * s;
                t[0][2] = cs + sx * (s * (ct + ty) - c * (cs + tx));
                t[1][0] = sy * s;
                t[1][1] = sy * c;
                t[1][2] = ct + -sy * (s * (cs + tx) + c * (ct + ty));
            }
            for (i = 0; i < g.vtx_count; i++) {
                const float x = g.vtx[i][0], y = g.vtx[i][1], z = g.vtx[i][2];
                float s = g.vtx[i][3], q = g.vtx[i][4];

                out[len++] = bits(m[0][3] + ((m[0][2] * z) + ((m[0][0] * x) + (m[0][1] * y))));
                out[len++] = bits(m[1][3] + ((m[1][2] * z) + ((m[1][0] * x) + (m[1][1] * y))));
                out[len++] = bits(m[2][3] + ((m[2][2] * z) + ((m[2][0] * x) + (m[2][1] * y))));
                if (g.clr0) {
                    out[len++] = clr0;
                }
                if (g.clr1) {
                    out[len++] = clr1;
                }
                if (g.tex) {
                    const float s0 = s;

                    s = t[0][0] * s0 + t[0][1] * q + t[0][2];
                    q = t[1][0] * s0 + t[1][1] * q + t[1][2];
                }
                out[len++] = bits(s);
                out[len++] = bits(q);
            }
            vtx += g.vtx_count;
            if (len * 4 >= OUT_BYTES) {
                if (OUT_BYTES > out_left) {
                    return 0;
                }
                if (first) {
                    memcpy(head, out, 16);
                    first = 0;
                }
                job_put(out, out_ea, OUT_BYTES);
                out_ea += OUT_BYTES;
                out_left -= OUT_BYTES;
                len -= OUT_BYTES / 4;
                memmove(out, out + OUT_BYTES / 4, len * 4);
            }
        }
        node_ea = next;
    }
    // GX_QUADS, vertex format 1, after a no-op that puts the corners on whole words. Zeros fill the list up.
    if (first) {
        out[0] = vtx != 0 ? 0x00810000u | vtx : 0;
    }
    while (out_left != 0) {
        uint32_t n = out_left < OUT_BYTES ? out_left : OUT_BYTES;

        if (len * 4 > n) {
            return 0;
        }
        memset(out + len, 0, n - len * 4);
        job_put(out, out_ea, n);
        out_ea += n;
        out_left -= n;
        len = 0;
    }
    if (!first) {
        head[0] = 0x00810000u | vtx;
        job_put(head, g.out_ea, 16);
    }
    return 1;
}
