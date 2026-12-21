// PC test of spu/twin.c: random frames; the written stream, replayed, must give every draw the constants worked out
// the plain way, and every other command as it was.
//   gcc -O1 -m32 is not needed: addresses are offsets into one arena.
//   gcc -O1 -g -fsanitize=address,undefined -DTWIN_HOST -o twin_test tests/twin_test.c -lm
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "../spu/twin.c"

static uint8_t arena[16 << 20] __attribute__((aligned(128)));
void job_get(void* ls, uint32_t ea, uint32_t size)
{
    if ((ea & 15) || (size & 15) || ((uintptr_t) ls & 15) || ea + size > sizeof(arena)) { printf("bad get %x %u\n", ea, size); abort(); }
    memcpy(ls, arena + ea, size);
}
void job_put(const void* ls, uint32_t ea, uint32_t size)
{
    if ((ea & 15) || (size & 15) || ((uintptr_t) ls & 15) || ea + size > sizeof(arena)) { printf("bad put %x %u\n", ea, size); abort(); }
    memcpy(arena + ea, ls, size);
}
static float rf(float a, float b) { return a + (b - a) * (float) rand() / (float) RAND_MAX; }

typedef struct { float c[TWIN_ROWS][4]; uint32_t key; int id; } Draw;
typedef struct { Draw* d; int n; uint32_t* s; uint32_t words; uint32_t stream_ea, recs_ea, pos_ea, log_ea, ckpt_ea; float view[3][4]; } Frame;
#define OBJ 900
static struct { uint32_t key; float rot, x, y, z, vx, vz, tex, dtex; } obj[OBJ];

static void mat(float m[3][4], float a, float x, float y, float z)
{
    float t[3][4] = { { cosf(a), 0, sinf(a), x }, { 0, 1, 0, y }, { -sinf(a), 0, cosf(a), z } };
    memcpy(m, t, sizeof(t));
}
static void mul(float o[3][4], float a[3][4], float b[3][4])
{
    int r, c;
    for (r = 0; r < 3; r++) for (c = 0; c < 4; c++)
        o[r][c] = a[r][0] * b[0][c] + a[r][1] * b[1][c] + a[r][2] * b[2][c] + (c == 3 ? a[r][3] : 0);
}

static void make(Frame* f, int t, float cam, int shuffle, int hide)
{
    static float shadow[TWIN_ROWS][4];
    TwinRec* recs = (TwinRec*) (arena + f->recs_ea);
    uint32_t* s = (uint32_t*) (arena + f->stream_ea), w = 0;
    int i, r, k, n = 0, order[OBJ];
    for (i = 0; i < OBJ; i++) order[i] = i;
    for (i = 0; i < shuffle; i++) { int a = rand() % OBJ, b = rand() % OBJ, x = order[a]; order[a] = order[b]; order[b] = x; }
    mat(f->view, cam * t, 10 * t, 3, -5 * t);
    memset(shadow, 0xFF, sizeof(shadow));
    s[w++] = 1 << 18 | 0x0210; s[w++] = 0x1000;
    for (k = 0; k < OBJ; k++) {
        int o = order[k], all = n == 0;
        float m[3][4], mv[3][4];
        Draw* d;
        i = o;
        if (hide && rand() % hide == 0) continue;
        d = &f->d[n];
        mat(m, obj[i].rot + 0.01f * t, obj[i].x + obj[i].vx * t, obj[i].y, obj[i].z + obj[i].vz * t);
        mul(mv, f->view, m);
        if (i % 20 == 11) mat(mv, 0, 0, 0, 0); // vertices in the camera's space already, as grass and flowers
        if (n == 0) { memset(d->c, 0, sizeof(d->c)); } else memcpy(d->c, f->d[n - 1].c, sizeof(d->c));
        memcpy(d->c[0], mv, 48);
        for (r = 0; r < 3; r++) { memcpy(d->c[64 + r], mv[r], 12); d->c[64 + r][3] = 0; }
        d->c[30][0] = 1; d->c[30][3] = fmodf(obj[i].tex + obj[i].dtex * t, 1.0f);
        d->c[200][0] = 1.3f; d->c[201][1] = 1.9f; d->c[202][2] = -0.1f;
        if (i % 50 == 7) { d->c[203][2] = 0; d->c[203][3] = 1; } else { d->c[203][2] = -1; d->c[203][3] = 0; }
        d->c[215 + i % 10][1] = i * 0.01f + t * 0.1f;
        d->key = obj[i].key; d->id = i;
        recs[n].key = d->key; recs[n].at = w;
        for (r = 0; r < TWIN_ROWS;) {
            int q = 0;
            while (q < 8 && r + q < TWIN_ROWS && (all || memcmp(shadow[r + q], d->c[r + q], 16))) q++;
            if (q) { s[w++] = (uint32_t) (q * 4 + 1) << 18 | 0x1EFC; s[w++] = (uint32_t) r; memcpy(s + w, d->c[r], q * 16); memcpy(shadow[r], d->c[r], q * 16); w += q * 4; r += q; } else r++;
        }
        // Other commands: a texture at the colour target now and then, a label, a long one, the draw.
        s[w++] = 8 << 18 | (0x1A00 + 0x20 * (i % 4));
        for (r = 0; r < 8; r++) s[w++] = r == 0 && i % 9 == 0 ? 0x1000 : (uint32_t) rand();
        if (i % 40 == 0) { s[w++] = 1 << 18 | 0x1D6C; s[w++] = 200 * 16; s[w++] = 1 << 18 | 0x1D70; s[w++] = (uint32_t) k; s[w++] = 0; }
        if (i % 30 == 0) { int q = rand() % 500; s[w++] = 0x40000000u | (uint32_t) q << 18 | 0x0B80; while (q--) s[w++] = (uint32_t) rand(); }
        if (i % 25 == 3) { uint32_t q = 1 + rand() % 60; s[w] = 0x20000000u | (0x300000u + (w + q) * 4); w++; while (--q) s[w++] = 0xFFFFFFFFu; }
        s[w++] = 1 << 18 | 0x1808; s[w++] = (uint32_t) i;
        n++;
    }
    s[w++] = 1 << 18 | 0x0210; s[w++] = 0x2000;
    f->n = n; f->words = w; f->s = s;
}

static int errs;
static void check(Frame* now, Frame* old, uint32_t out_ea, const TwinResult* r)
{
    uint32_t* o = (uint32_t*) (arena + out_ea), a = 0, b = 0;
    float c[TWIN_ROWS][4]; int n = 0, i, k, matched = 0;
    float Di[3][4], Vi[3][4], Hh[3][4];
    memset(c, 0xFF, sizeof(c));
    // inverse of the view
    for (i = 0; i < 3; i++) { for (k = 0; k < 3; k++) Vi[i][k] = now->view[k][i]; Vi[i][3] = -(now->view[0][i] * now->view[0][3] + now->view[1][i] * now->view[1][3] + now->view[2][i] * now->view[2][3]); }
    mul(Di, old->view, Vi);
    for (i = 0; i < 3; i++) for (k = 0; k < 4; k++) Hh[i][k] = (Di[i][k] + (i == k)) / 2;
    for (;;) {
        while (b < now->words && (now->s[b] & 0x3FFFF) == 0x1EFC) b += ((now->s[b] >> 18) & 0x7FF) + 1;
        while (b < now->words && (now->s[b] >> 29) == 1) { b = ((now->s[b] & 0x1FFFFFFC) - 0x300000) / 4; while (b < now->words && (now->s[b] & 0x3FFFF) == 0x1EFC) b += ((now->s[b] >> 18) & 0x7FF) + 1; }
        while (a < r->out_words && (o[a] & 0x3FFFF) == 0x1EFC) { uint32_t q = (o[a] >> 18) & 0x7FF; memcpy(c[o[a + 1]], o + a + 2, (q - 1) * 4); a += q + 1; }
        if (a >= r->out_words || b >= now->words) break;
        uint32_t h = now->s[b], q = (h >> 18) & 0x7FF;
        if (o[a] != h) { printf("header %x for %x at %u\n", o[a], h, a); errs++; return; }
        for (i = 1; i <= (int) q; i++) {
            uint32_t want = now->s[b + i], m = h & 0x1FFC;
            if (i == 1 && (m == 0x0210 || (m >= 0x1A00 && m < 0x1C00)) && want == 0x1000) want = 0x9000;
            else if (m == 0x0210 && want == 0x2000) want = 0x1000;
            else if (m == 0x1D6C) want += 32;
            if (o[a + i] != want) { printf("word\n"); errs++; return; }
        }
        if ((h & 0x1FFC) == 0x1808) {
            Draw *d = &now->d[n++], *p = NULL; float want[TWIN_ROWS][4];
            for (i = 0; i < old->n; i++) if (old->d[i].id == d->id) p = &old->d[i];
            memcpy(want, d->c, sizeof(want));
            if (d->c[203][2] == -1 && !r->cut) {
                if (p) { matched++;
                    for (i = 0; i < TWIN_ROWS; i++) for (k = 0; k < 4; k++) want[i][k] = (d->c[i][k] + p->c[i][k]) / 2;
                    float dt = d->c[30][3] - p->c[30][3]; if (dt < -0.75f) want[30][3] += 0.5f; if (dt > 0.75f) want[30][3] -= 0.5f;
                    if (d->id % 20 == 11) for (i = 0; i < 3; i++) for (k = 0; k < 4; k++) { want[i][k] = Hh[i][k]; want[64 + i][k] = k < 3 ? Hh[i][k] : 0; }
                } else { mul(want, Hh, d->c); for (i = 0; i < 3; i++) for (k = 0; k < 3; k++) want[64 + i][k] = Hh[i][0] * d->c[64][k] + Hh[i][1] * d->c[65][k] + Hh[i][2] * d->c[66][k]; }
            }
            for (i = 0; i < TWIN_ROWS; i++) {
                if ((i >= 3 && i < 30) || (i >= 67 && i < 200)) continue; // rows no draw here uses
                for (k = 0; k < 4; k++) if (!(fabsf(i == 30 && k == 3 ? remainderf(want[i][k] - c[i][k], 1.0f) : want[i][k] - c[i][k]) < 0.02f)) { if (errs++ < 10) printf("draw %d id %d row %d.%d: %g, want %g (%s)\n", n - 1, d->id, i, k, c[i][k], want[i][k], p ? "matched" : "new"); }
            }
        }
        a += q + 1; b += q + 1;
    }
    if (n != now->n || a != r->out_words || b != now->words || o[a] != 0x20000) { printf("length: %d of %d draws\n", n, now->n); errs++; }
    (void) matched;
}

int main(void)
{
    static Frame f[2]; int t, i, pass; TwinJob* jb = (TwinJob*) (arena + 1024); uint32_t out_ea = 8 << 20;
    for (i = 0; i < 2; i++) { uint32_t b = 1 << 20; b += i * (3 << 20); f[i].stream_ea = b; f[i].recs_ea = b + (2 << 20); f[i].pos_ea = f[i].recs_ea + 65536; f[i].log_ea = f[i].pos_ea + 65536; f[i].ckpt_ea = 12 * (1 << 20) + i * (1 << 20); f[i].d = calloc(OBJ, sizeof(Draw)); }
    for (pass = 0; pass < 40; pass++) {
        srand(pass);
        for (i = 0; i < OBJ; i++) { obj[i].key = 0x80000000u | (i % 3 ? i * 7 : 1000000 + i * 7); obj[i].rot = rf(0, 6); obj[i].x = rf(-5000, 5000); obj[i].y = rf(-500, 500); obj[i].z = rf(-5000, 5000); obj[i].vx = rf(-50, 50); obj[i].vz = rf(-50, 50); obj[i].tex = rf(0, 1); obj[i].dtex = rf(-0.05f, 0.05f); }
        for (t = 0; t < 4; t++) {
            Frame *n = &f[t & 1], *o = &f[(t + 1) & 1]; TwinResult* rr = (TwinResult*) (arena + 4096);
            make(n, t, pass % 10 == 9 ? 1.0f : 0.03f, pass * 3, pass % 3 ? 15 : 0);
            memset(jb, 0, sizeof(*jb));
            jb->stream_ea = n->stream_ea; jb->words = n->words; jb->stream_io = 0x300000; jb->out_ea = t ? out_ea : 0; jb->out_bytes = 2 << 20;
            jb->from0 = 0x1000; jb->to0 = 0x9000; jb->from1 = 0x2000; jb->to1 = 0x1000;
            jb->now = (TwinHist) { n->recs_ea, n->pos_ea, n->log_ea, n->ckpt_ea, (uint32_t) n->n, { 0 }, { { 0 } } }; memcpy(jb->now.view, n->view, 48);
            if (t) { jb->before = (TwinHist) { o->recs_ea, o->pos_ea, o->log_ea, o->ckpt_ea, (uint32_t) o->n, { 0 }, { { 0 } } }; memcpy(jb->before.view, o->view, 48); }
            job_twin(1024, 4096);
            if (rr->status != TWIN_OK) { printf("pass %d t %d status %u\n", pass, t, rr->status); errs++; continue; }
            if (t) { check(n, o, out_ea, rr); if (pass % 8 == 3 && t == 3) printf("pass %d: %d draws, %u words -> %u, moved %u camera %u still %u, seeks %u, log %u KB, cut %u\n", pass, n->n, n->words, rr->out_words, rr->moved, rr->camera, rr->still, rr->seeks, rr->max_log / 64, rr->cut); }
        }
    }
    printf("%d errors\n", errs);
    return errs != 0;
}
