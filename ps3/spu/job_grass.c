// Grass on the job SPU: every blade's leaf template is transformed by the blade's matrix and written out as GX
// vertices, the work of d_grass.inc's transform_positions, blade_amb_color and blade_emit, which took the main
// thread 14.7 ms a frame in Hyrule Field (hardware, 2026-12-16).
#include <string.h>

#include "../spujob.h"
#include "job_spu.h"

#define BLADES_PER_READ 64
#define OUT_BYTES 16384

static GrassJob g __attribute__((aligned(128)));
static GrassBlade blades[BLADES_PER_READ] __attribute__((aligned(128)));
// One draw's worth of slack past the flush size: a blade is written whole, then full 16-byte lines go out.
static uint8_t out[OUT_BYTES + GRASS_MAX_VTX * FLOWER_VTX_BYTES + 64] __attribute__((aligned(128)));
static float xf[GRASS_MAX_POS][3];

static uint32_t out_len, out_ea, out_left;

// Sends the full 16-byte lines of out[] and keeps the rest.
static void flush(int all)
{
    uint32_t n = all ? (out_len + 15) & ~15u : out_len & ~15u;

    if (n > out_left) {
        n = out_left & ~15u;
    }
    if (n == 0) {
        return;
    }
    job_put(out, out_ea, n);
    out_ea += n;
    out_left -= n;
    if (n >= out_len) {
        out_len = 0;
    } else {
        memmove(out, out + n, out_len - n);
        out_len -= n;
    }
}

// d_grass.inc blade_amb_color.
static void blade_color(const GrassBlade* b, uint8_t rgb[3])
{
    int add = b->add_col, c, ix = (int) b->pos_x, iz = (int) b->pos_z;
    uint8_t amb[3] = { (uint8_t) ((add & 0x1F) * 2), (uint8_t) (((add >> 5) & 0x1F) * 2), (uint8_t) (((add >> 10) & 0x1F) * 2) };
    float room_scale = 1.0f - (float) (ix & 0xFF) * 0.001953125f;
    float col_scale = 1.1f - (float) (ix & 0xFF) / 2000.0f - (float) (iz & 0xFF) / 2000.0f;

    if (g.wolf) {
        for (c = 0; c < 3; c++) {
            float col = (float) (((add >> (5 * c)) & 0x1F) * 2 + 0x10);

            amb[c] = (uint8_t) (int) (col * (g.bg_amb[c] * 4.0f));
        }
    }
    if (col_scale > 1.0f) {
        col_scale = 1.0f;
    }
    for (c = 0; c < 3; c++) {
        if (amb[c] == 0x3E) {
            rgb[c] = (uint8_t) (int) ((float) g.amb[c] * room_scale);
        } else {
            rgb[c] = (uint8_t) (int) ((float) amb[c] * col_scale);
        }
    }
}

int job_grass(uint32_t job_ea)
{
    uint32_t done = 0, per_draw, in_draw = 0, i, k;

    job_get(&g, job_ea, sizeof(g));
    if (g.vtx_count == 0 || g.vtx_count > GRASS_MAX_VTX || g.pos_ref_count > GRASS_MAX_POS_REFS ||
        (g.out_size & 15) != 0) {
        return 0;
    }
    out_len = 0;
    out_ea = g.out_ea;
    out_left = g.out_size;
    // Blades per draw: a draw holds at most 65535 vertices.
    per_draw = 0xFFFF / g.vtx_count;
    while (done < g.blade_count) {
        uint32_t n = g.blade_count - done;

        n = n < BLADES_PER_READ ? n : BLADES_PER_READ;
        job_get(blades, g.blades_ea + done * sizeof(GrassBlade), n * sizeof(GrassBlade));
        for (i = 0; i < n; i++) {
            const GrassBlade* b = &blades[i];
            float m[3][4];
            uint8_t rgb[3];
            uint8_t* o;
            int r;

            if (in_draw == 0) {
                // The draw's header: GX_TRIANGLES or GX_QUADS with vertex format 1, then the vertex count.
                uint32_t left = g.blade_count - done - i, nb = left < per_draw ? left : per_draw, nv = nb * g.vtx_count;

                out[out_len++] = g.prim != 0 ? g.prim : 0x91;
                out[out_len++] = (uint8_t) (nv >> 8);
                out[out_len++] = (uint8_t) nv;
                in_draw = nb;
            }
            in_draw--;
            // view x model (both 3x4, the last row 0 0 0 1).
            for (r = 0; r < 3; r++) {
                const float* v = g.view[r];

                m[r][0] = v[0] * b->model[0][0] + v[1] * b->model[1][0] + v[2] * b->model[2][0];
                m[r][1] = v[0] * b->model[0][1] + v[1] * b->model[1][1] + v[2] * b->model[2][1];
                m[r][2] = v[0] * b->model[0][2] + v[1] * b->model[1][2] + v[2] * b->model[2][2];
                m[r][3] = v[0] * b->model[0][3] + v[1] * b->model[1][3] + v[2] * b->model[2][3] + v[3];
            }
            for (k = 0; k < g.pos_ref_count; k++) {
                uint32_t idx = g.pos_refs[k];
                const float* p = g.pos[idx];

                xf[idx][0] = m[0][0] * p[0] + m[0][1] * p[1] + m[0][2] * p[2] + m[0][3];
                xf[idx][1] = m[1][0] * p[0] + m[1][1] * p[1] + m[1][2] * p[2] + m[1][3];
                xf[idx][2] = m[2][0] * p[0] + m[2][1] * p[1] + m[2][2] * p[2] + m[2][3];
            }
            o = out + out_len;
            if (g.mode == GRASS_MODE_FLOWER) {
                const uint8_t* rgba = (const uint8_t*) &b->add_col;

                for (k = 0; k < g.vtx_count; k++) {
                    const uint8_t* v = g.vtx[k];

                    memcpy(o, xf[v[0]], 12);
                    o[12] = v[1];
                    o[13] = v[2];
                    o[14] = rgba[0];
                    o[15] = rgba[1];
                    o[16] = rgba[2];
                    o[17] = rgba[3];
                    o[18] = v[3];
                    o += FLOWER_VTX_BYTES;
                }
                out_len += g.vtx_count * FLOWER_VTX_BYTES;
            } else {
                blade_color(b, rgb);
                for (k = 0; k < g.vtx_count; k++) {
                    const uint8_t* v = g.vtx[k];

                    // Unaligned floats: byte copies.
                    memcpy(o, xf[v[0]], 12);
                    o[12] = v[1];
                    o[13] = rgb[0];
                    o[14] = rgb[1];
                    o[15] = rgb[2];
                    o[16] = g.alpha[v[2]];
                    o[17] = v[3];
                    o += GRASS_VTX_BYTES;
                }
                out_len += g.vtx_count * GRASS_VTX_BYTES;
            }
            if (out_len >= OUT_BYTES) {
                flush(0);
            }
        }
        done += n;
    }
    // The rest of the buffer is GX no-ops (zeros).
    while (out_left != 0) {
        uint32_t pad = out_left < OUT_BYTES ? out_left : OUT_BYTES;

        uint32_t end = (out_len + 15) & ~15u;

        end = end < pad ? pad : end;
        memset(out + out_len, 0, end - out_len);
        out_len = end;
        flush(1);
    }
    return 1;
}
