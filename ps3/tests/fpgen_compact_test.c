// Host test for fpgen.c's copy propagation and register compaction: random TEV-like programs, built with and
// without them, must give the same colour output in a small NV40 ucode interpreter. Build (from this folder):
//   gcc -O1 -std=c11 -Ishim -I../../.ps3-sdk/melee-ps3/ps3/gx fpgen_compact_test.c ../../.ps3-sdk/melee-ps3/ps3/gx/fpgen.c -lm
// Also run the Melee tree's ps3/tests/prog_test.c (real TEV configs against tev_ref): both passes are on there.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fpgen.h"

static float clampf(float x) { return x < 0 ? 0 : x > 1 ? 1 : x; }

// Interprets the ucode in p (after fp_end): returns R0 (the colour output).
static void run(const FpProg* p, const float in[16][4], float out[4])
{
    float R[64][4];
    for (int i = 0; i < 64; i++) for (int j = 0; j < 4; j++) R[i][j] = NAN;
    for (int i = 0; i < 4; i++) R[0][i] = 0;
    for (int i = 0; i < p->n; i++) {
        const u32* w = p->w[i];
        int op = (w[0] >> 24) & 0x3F, dst = (w[0] >> 1) & 0x3F, mask = (w[0] >> 9) & 0xF, sat = w[0] >> 31;
        int input = (w[0] >> 13) & 0xF;
        float s[3][4];
        for (int k = 0; k < 3; k++) {
            u32 b = w[1 + k];
            int type = b & 3, idx = (b >> 2) & 0x3F, swz = (b >> 9) & 0xFF, neg = (b >> 17) & 1;
            float v[4];
            for (int c = 0; c < 4; c++) {
                if (type == FS_TEMP) v[c] = R[idx][c];
                else if (type == FS_CONST) v[c] = p->kc[i] >= 0 ? p->c[p->kc[i]][c] : 0;
                else v[c] = in[input][c];
            }
            for (int c = 0; c < 4; c++) { s[k][c] = v[(swz >> (2 * c)) & 3]; if (neg) s[k][c] = -s[k][c]; }
        }
        float r[4];
        for (int c = 0; c < 4; c++) {
            float a = s[0][c], b = s[1][c], cc = s[2][c];
            switch (op) {
            case FOP_MOV: r[c] = a; break;
            case FOP_MUL: r[c] = a * b; break;
            case FOP_ADD: r[c] = a + b; break;
            case FOP_MAD: r[c] = a * b + cc; break;
            case FOP_DP3: r[c] = s[0][0]*s[1][0] + s[0][1]*s[1][1] + s[0][2]*s[1][2]; break;
            case FOP_DP4: r[c] = s[0][0]*s[1][0] + s[0][1]*s[1][1] + s[0][2]*s[1][2] + s[0][3]*s[1][3]; break;
            case FOP_MIN: r[c] = a < b ? a : b; break;
            case FOP_MAX: r[c] = a > b ? a : b; break;
            case FOP_SLT: r[c] = a < b; break;
            case FOP_SGE: r[c] = a >= b; break;
            case FOP_FRC: r[c] = a - floorf(a); break;
            case FOP_FLR: r[c] = floorf(a); break;
            case FOP_RCP: r[c] = 1.0f / s[0][0]; break;
            case FOP_TEX: case FOP_TXP: {
                int unit = (w[0] >> 17) & 0xF;
                r[c] = sinf(s[0][0] * (3 + unit) + s[0][1] * 7 + c); break; }
            default: r[c] = 0;
            }
            if (sat) r[c] = clampf(r[c]);
        }
        for (int c = 0; c < 4; c++) if (mask & (1 << c)) R[dst][c] = r[c];
    }
    for (int c = 0; c < 4; c++) out[c] = R[0][c];
}

static unsigned seed;
static int rnd(int n) { seed = seed * 1103515245u + 12345u; return (int) ((seed >> 8) % (unsigned) n); }

static FpSrc pick(FpProg* p, const unsigned* def, bool allow_in, bool allow_c)
{
    static const char* sw[] = { NULL, "xxxx", "wwww", "yzxw", "zzzz", "xyzz" };
    for (;;) {
        int t = rnd(4);
        if (t <= 1) {
            int r = 1 + rnd(13);
            if (def[r] == 0xF) { FpSrc s = fp_t(r, sw[rnd(6)]); if (rnd(5) == 0) s = fp_neg(s); return s; }
        } else if (t == 2 && allow_in) {
            return fp_in(1 + rnd(3), sw[rnd(6)]);
        } else if (t == 3 && allow_c) {
            return fp_c(fp_const(p, (float) rnd(9) / 4, (float) rnd(9) / 4, 0.5f, 1.0f), sw[rnd(6)]);
        }
    }
}

// The same random program, built from the same seed.
static void build(FpProg* p, unsigned s0, bool compact)
{
    static const int ops[] = { FOP_MOV, FOP_MUL, FOP_ADD, FOP_MAD, FOP_DP3, FOP_DP4, FOP_MIN, FOP_MAX, FOP_SLT,
                               FOP_SGE, FOP_FRC, FOP_FLR };
    unsigned def[16] = { 0 };
    int n;
    seed = s0;
    fp_set_compaction(compact);
    fp_set_propagation(compact);
    fp_init(p);
    // A few registers set up from inputs, as REG0-2 and the first texel.
    fp_op(p, FOP_MOV, 1, 0xF, false, fp_in(FIN_COL0, NULL), fp_t(0, NULL), fp_t(0, NULL)); def[1] = 0xF;
    fp_tex(p, 5, 0, 0); def[5] = 0xF;
    n = 4 + rnd(40);
    for (int i = 0; i < n; i++) {
        int dst = 1 + rnd(13);
        int kind = rnd(10);
        if (kind == 0) { fp_tex(p, dst, rnd(3), rnd(4)); def[dst] = 0xF; continue; }
        if (kind == 1 && def[dst] == 0xF) { fp_tex_t(p, dst, dst, rnd(4)); continue; }
        int op = ops[rnd(12)];
        int mask = 0xF;
        if (def[dst] == 0xF && rnd(3) == 0) mask = 1 + rnd(15);
        // TEV's shape: colour (xyz) and alpha (w) written by separate instructions, often into a dead register.
        else if (rnd(2) == 0) mask = (def[dst] & 7) == 7 && !(def[dst] & 8) ? 8 : rnd(2) ? 7 : 8;
        FpSrc a = pick(p, def, true, true);
        bool used_in = a.type == FS_INPUT, used_c = a.type == FS_CONST;
        FpSrc b = pick(p, def, !used_in, !used_c);
        used_in |= b.type == FS_INPUT; used_c |= b.type == FS_CONST;
        FpSrc c = pick(p, def, !used_in, !used_c);
        fp_op(p, op, dst, mask, rnd(2), a, b, c);
        // A register is readable once all four lanes were written (since it was last free to be any value).
        def[dst] |= (unsigned) mask;
    }
    // The result: out = some defined register.
    for (int r = 13; r >= 1; r--) if (def[r] == 0xF) { fp_op(p, FOP_MOV, FP_OUT, 0xF, true, fp_t(r, NULL), fp_t(0, NULL), fp_t(0, NULL)); break; }
    fp_end(p);
}

int main(void)
{
    static FpProg a, b;
    int bad = 0;
    fp_set_text(false);
    for (unsigned t = 1; t <= 20000; t++) {
        build(&a, t * 7919u, false);
        build(&b, t * 7919u, true);
        if (a.err || b.err) { printf("error %u\n", t); bad++; continue; }
        for (int trial = 0; trial < 4; trial++) {
            float in[16][4], oa[4], ob[4];
            for (int i = 0; i < 16; i++) for (int c = 0; c < 4; c++) in[i][c] = (float) ((t * 31 + i * 7 + c * 3 + trial * 11) % 17) / 8.0f - 1.0f;
            run(&a, in, oa); run(&b, in, ob);
            for (int c = 0; c < 4; c++) {
                if (!(oa[c] == ob[c] || (isnan(oa[c]) && isnan(ob[c])))) {
                    if (bad < 5) printf("mismatch program %u lane %d: %g vs %g\n", t, c, oa[c], ob[c]);
                    bad++; c = 4; trial = 4;
                }
            }
        }
    }
    printf("instructions %u -> %u; skipped %u; programs %u, regs before %.2f avg, after %.2f avg, %d bad\n", fp_stats_instr_before, fp_stats_instr_after, fp_stats_skipped, fp_stats_programs,
           (double) fp_stats_regs_before / fp_stats_programs, (double) fp_stats_regs_after / fp_stats_programs, bad);
    (void) 0;
    return bad != 0;
}
