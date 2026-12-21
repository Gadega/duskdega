// The audio mixer on an SPU of its own: all of DuskDsp.cpp's DspRender for stereo output, a subframe a job. The SPU
// reads the voices' table itself and keeps what a voice carries from one subframe to the next, and the reverb's delay
// lines, in its local store. The PPU keeps the sequencer, which changes the table between two jobs.
#include <math.h>
#include <string.h>

#include "../spujob.h"
#include "job_spu.h"

#define DECODE_MAX 2048
#define KEEP 48 // samples decoded ahead: less than a block

static AudioJob j __attribute__((aligned(128)));
static AudioChannel ch[AUDIO_CHANNELS] __attribute__((aligned(128)));
static AudioResult res[AUDIO_CHANNELS] __attribute__((aligned(128)));
static float filters[AUDIO_CHANNELS][4] __attribute__((aligned(128))); // b1, b2, a1, a2
static float out[2 * MIX_FRAMES] __attribute__((aligned(128)));
static int16_t dec[DECODE_MAX + 64] __attribute__((aligned(16)));
static uint8_t src[DECODE_MAX * 2 + 64] __attribute__((aligned(128)));
static float dry[2][MIX_FRAMES], send[2][MIX_FRAMES];

static struct Voice {
    int16_t hist1, hist0, prev;
    uint16_t osc;
    float pos, in1, in2, out1, out2, vol[2];
    int32_t count;
    uint32_t fresh; // no volume yet
    int16_t keep[KEEP];
} voice[AUDIO_CHANNELS];

static const int16_t coef0[16] = { 0, 0x0800, 0, 0x0400, 0x1000, 0x0e00, 0x0c00, 0x1200,
                                   0x1068, 0x12c0, 0x1400, 0x0800, 0x0400, -0x0400, -0x0400, -0x0800 };
static const int16_t coef1[16] = { 0, 0, 0x0800, 0x0400, -0x0800, -0x0600, -0x0400, -0x0a00,
                                   -0x08c8, -0x08fc, -0x0c00, -0x0800, -0x0400, 0x0400, 0, 0 };

// The bytes at ea, through an aligned transfer.
static const uint8_t* fetch(uint32_t ea, uint32_t size)
{
    uint32_t lead = ea & 15;

    job_get(src, ea - lead, (lead + size + 15) & ~15u);
    return src + lead;
}

// One contiguous run (ReadChannelSamplesChunk): returns the samples added at dst.
static int read_chunk(AudioChannel* c, struct Voice* v, int desired, int16_t* dst, int room)
{
    uint32_t block = c->samples_per_block, pos = c->sample_position, skip = pos % block, n, i;
    uint32_t base = (c->base_ea != 0 ? c->base_ea : j.storage_ea) + c->wave_address;
    int count;

    desired += (int) skip;
    pos -= skip;
    c->samples_left += skip;
    c->sample_position -= skip;
    desired = (int) (((uint32_t) desired + block - 1) / block * block);
    n = c->samples_left < (uint32_t) desired ? c->samples_left : (uint32_t) desired;
    if (n > DECODE_MAX) {
        n = DECODE_MAX;
    }
    count = (int) n - (int) skip;
    count = count < room ? count : room;
    if (n == 0) {
        return 0;
    }
    if (block == 1) {
        const uint8_t* p = fetch(base + pos * 2, n * 2);

        for (i = 0; (int) i < count; i++) {
            dst[i] = (int16_t) (p[i * 2] << 8 | p[i * 2 + 1]);
        }
    } else {
        const uint8_t* p = fetch(base + pos / 16 * 9, (n + 15) / 16 * 9);
        int h1 = v->hist0, h2 = v->hist1;

        for (i = 0; i < n; i++) {
            const uint8_t* f = p + i / 16 * 9;
            uint32_t k = i & 15;
            int nib = (k & 1) ? f[1 + k / 2] & 0xF : f[1 + k / 2] >> 4, s;

            nib = nib >= 8 ? nib - 16 : nib;
            s = (int) (((uint32_t) (nib * (1 << (f[0] >> 4))) << 11) +
                       (uint32_t) (coef0[f[0] & 0xF] * h1 + coef1[f[0] & 0xF] * h2)) >> 11;
            s = s > 32767 ? 32767 : s < -32768 ? -32768 : s;
            h2 = h1;
            h1 = s;
            if (i >= skip && (int) (i - skip) < count) {
                dst[i - skip] = (int16_t) s;
            }
        }
        v->hist0 = (int16_t) h1;
        v->hist1 = (int16_t) h2;
    }
    c->samples_left -= n;
    c->sample_position += n;
    return count > 0 ? count : 0;
}

// RenderChannel. 1 when the wave has ended.
static int run_wave(AudioChannel* c, struct Voice* v, const float* f, float* buf)
{
    float step = (float) c->pitch / 4096.0f, pos = v->pos;
    int needed = (int) (pos + MIX_FRAMES * step) + 2, count = v->count, at = 0, i, stuck = 0, finished;
    int prev = v->prev, next;

    memcpy(dec, v->keep, (uint32_t) count * 2);
    while (count < needed && count < DECODE_MAX) {
        int got;

        if (c->samples_left == 0) {
            if (!c->loop_flag) {
                break;
            }
            c->samples_left = c->end_sample - c->loop_start;
            c->sample_position = c->loop_start;
            v->hist1 = c->loop_penult;
            v->hist0 = c->loop_last;
        }
        got = read_chunk(c, v, needed - count, dec + count, DECODE_MAX - count);
        count += got;
        // An empty loop would never fill the buffer.
        if (got == 0 && ++stuck > 4) {
            break;
        }
    }
    finished = count < needed;
    next = count > 0 ? dec[0] : prev;
    for (i = 0; i < MIX_FRAMES; i++) {
        buf[i] = ((float) prev + pos * (float) (next - prev)) / 32768.0f;
        pos += step;
        while (pos >= 1.0f) {
            pos -= 1.0f;
            prev = next;
            at++;
            next = at < count ? dec[at] : prev;
        }
    }
    v->pos = pos;
    v->prev = (int16_t) prev;
    if (c->filter_mode & 0x20) {
        float in1 = v->in1, in2 = v->in2, out1 = v->out1, out2 = v->out2;

        for (i = 0; i < MIX_FRAMES; i++) {
            float o = f[0] * in1 + f[1] * in2 + f[2] * out1 + f[3] * out2;

            o = o < -1.0f ? -1.0f : o > 1.0f ? 1.0f : o;
            in2 = in1;
            in1 = buf[i];
            out2 = out1;
            out1 = o;
            buf[i] = o;
        }
        v->in1 = in1;
        v->in2 = in2;
        v->out1 = out1;
        v->out2 = out2;
    }
    count = count > at ? count - at : 0;
    // More than the record holds cannot happen (a decode overshoots by less than a block); never write past it.
    count = count < KEEP ? count : KEEP;
    memcpy(v->keep, dec + at, (uint32_t) count * 2);
    v->count = count;
    return finished;
}

static int16_t harmonic[64];

// GenerateEvolvingHarmonic
static void evolve(void)
{
    uint32_t prev2, prev1, cur;
    int i;

    prev2 = (uint32_t) harmonic[62];
    prev1 = (uint32_t) harmonic[63];
    for (i = 0; i < 64; i += 2) {
        cur = (uint32_t) harmonic[i];
        harmonic[i] = (int16_t) ((int32_t) (prev2 * prev1 - (cur << 16)) >> 16);
        prev2 = prev1;
        prev1 = cur;
        cur = (uint32_t) harmonic[i + 1];
        harmonic[i + 1] = (int16_t) ((int32_t) (2u * (prev2 * prev1 + (cur << 16))) >> 16);
        prev2 = prev1;
        prev1 = cur;
    }
}

// RenderOscChannel
static void run_osc(const AudioChannel* c, struct Voice* v, float* buf)
{
    uint16_t p = v->osc, d = (uint16_t) (c->pitch >> 1);
    int i;

    for (i = 0; i < MIX_FRAMES; i++, p = (uint16_t) (p + d)) {
        switch (c->bytes_per_block) {
        case 0: buf[i] = p < 0x8000u ? 0.5f : -0.5f; break;
        case 3: buf[i] = p < 0x4000u ? 0.5f : -0.5f; break;
        case 1:
        case 12: buf[i] = (float) (int16_t) p / 32768.0f; break;
        case 7:
        case 10: buf[i] = sinf((float) p * (2.0f * 3.14159265358979f / 65536.0f)) * 0.5f; break;
        case 4: buf[i] = 0.5f - fabsf((float) (int16_t) p / 32768.0f); break;
        case 11: buf[i] = harmonic[p >> 10] / 32768.0f; break;
        default: buf[i] = 0.0f; d = 0; break;
        }
    }
    v->osc = p;
}

// CalcVoiceVolumes for two channels.
static void volumes(const AudioChannel* c, float target[2], float init[2])
{
    int i;

    target[0] = target[1] = init[0] = init[1] = 0.0f;
    if (c->mixer_set) {
        float right = (float) (c->pan_dolby >> 8) / 127.0f, left = 1.0f - right;
        float vol = (float) c->volume / j.level, from = (float) c->init_volume / j.level;

        target[0] = left * vol;
        target[1] = right * vol;
        init[0] = left * from;
        init[1] = right * from;
        return;
    }
    for (i = 0; i < 6; i++) {
        int k = c->out[i].bus == 0x0D00 ? 0 : c->out[i].bus == 0x0D60 ? 1 : -1;

        if (k >= 0) {
            target[k] = (float) c->out[i].target / j.level;
            init[k] = (float) c->out[i].current / j.level;
        }
    }
}

// ---- The reverb (freeverb: 8 comb filters and 4 allpasses a side) ----
#define SPREAD 34 // 23 at 32 kHz
#define SIDE(a) (a) + (a) + SPREAD
#define COMBS 8
#define PASSES 4
static const int comb_len[COMBS] = { 1674, 1782, 1915, 2034, 2133, 2236, 2335, 2425 };
static const int pass_len[PASSES] = { 834, 661, 511, 337 };
static float comb_mem[SIDE(1674) + SIDE(1782) + SIDE(1915) + SIDE(2034) + SIDE(2133) + SIDE(2236) + SIDE(2335) + SIDE(2425)];
static float pass_mem[SIDE(834) + SIDE(661) + SIDE(511) + SIDE(337)];
static struct Line { float* buf; int size, at; float store; } comb[2][COMBS], pass[2][PASSES];
static int tail;

static void reverb_init(void)
{
    float *c = comb_mem, *p = pass_mem;
    int i, s;

    memset(comb_mem, 0, sizeof(comb_mem));
    memset(pass_mem, 0, sizeof(pass_mem));
    for (i = 0; i < COMBS; i++) {
        for (s = 0; s < 2; s++) {
            comb[s][i] = (struct Line) { c, comb_len[i] + s * SPREAD, 0, 0.0f };
            c += comb_len[i] + s * SPREAD;
        }
    }
    for (i = 0; i < PASSES; i++) {
        for (s = 0; s < 2; s++) {
            pass[s][i] = (struct Line) { p, pass_len[i] + s * SPREAD, 0, 0.0f };
            p += pass_len[i] + s * SPREAD;
        }
    }
    tail = 0;
}

// Adds the reverb of send to dry. Every delay line is longer than a subframe, so each filter takes the subframe whole.
static void reverb(void)
{
    float in[MIX_FRAMES], sum[2][MIX_FRAMES], energy = 0.0f;
    int i, n, s;

    for (n = 0; n < MIX_FRAMES; n++) {
        in[n] = (send[0][n] + send[1][n]) * j.rev_gain;
    }
    for (s = 0; s < 2; s++) {
        memset(sum[s], 0, sizeof(sum[s]));
        for (i = 0; i < COMBS; i++) {
            struct Line* l = &comb[s][i];
            float store = l->store;
            int at = l->at;

            for (n = 0; n < MIX_FRAMES; n++) {
                float o = l->buf[at];

                store = o * j.rev_damp2 + store * j.rev_damp1;
                l->buf[at] = in[n] + store * j.rev_feedback;
                at = at + 1 >= l->size ? 0 : at + 1;
                sum[s][n] += o;
            }
            l->store = store;
            l->at = at;
        }
        for (i = 0; i < PASSES; i++) {
            struct Line* l = &pass[s][i];
            int at = l->at;

            for (n = 0; n < MIX_FRAMES; n++) {
                float b = l->buf[at], x = sum[s][n];

                l->buf[at] = x + b * 0.5f;
                at = at + 1 >= l->size ? 0 : at + 1;
                sum[s][n] = b - x;
            }
            l->at = at;
        }
    }
    for (n = 0; n < MIX_FRAMES; n++) {
        float l = sum[0][n] * j.rev_wet1 + sum[1][n] * j.rev_wet2, r = sum[1][n] * j.rev_wet1 + sum[0][n] * j.rev_wet2;

        energy += l * l + r * r;
        dry[0][n] += l;
        dry[1][n] += r;
    }
    // -80 dBFS, as DspRender has it.
    tail = energy >= 2.0f * MIX_FRAMES * 1e-8f;
}

int job_audio(uint32_t job_ea)
{
    uint32_t i;
    int n, k, any = 0, ok = 1;

    job_get(&j, job_ea, sizeof(j));
    job_get(ch, j.channels_ea, (sizeof(ch) + 15) & ~15u);
    job_get(filters, j.filters_ea, sizeof(filters));
    if (j.first) {
        memset(voice, 0, sizeof(voice));
        for (i = 0; i < AUDIO_CHANNELS; i++) {
            voice[i].fresh = 1;
        }
        memset(harmonic, 0, sizeof(harmonic));
        harmonic[62] = 8191;
        harmonic[63] = 16383;
        reverb_init();
    }
    evolve();
    memset(dry, 0, sizeof(dry));
    memset(send, 0, sizeof(send));
    memset(res, 0, sizeof(res));
    for (i = 0; i < AUDIO_CHANNELS; i++) {
        AudioChannel* c = &ch[i];
        struct Voice* v = &voice[i];
        const int osc = c->wave_address == 0 && c->base_ea == 0;
        float buf[MIX_FRAMES], target[2], init[2], gain;

        if (!c->active || c->pause) {
            continue;
        }
        if (c->forced_stop) {
            res[i].flags = AUDIO_FINISHED;
            continue;
        }
        if (j.reset[i >> 5] >> (i & 31) & 1) {
            memset(v, 0, sizeof(*v));
            v->fresh = 1;
            c->samples_left = c->end_sample - c->sample_position;
        }
        if (osc) {
            run_osc(c, v, buf);
            res[i].flags = AUDIO_PLAYED;
        } else if ((c->samples_per_block == 16 && c->bytes_per_block == 9) ||
                   (c->samples_per_block == 1 && c->bytes_per_block == 16)) {
            res[i].flags = run_wave(c, v, &filters[i][0], buf) ? AUDIO_PLAYED | AUDIO_FINISHED : AUDIO_PLAYED;
            n = (int) c->sample_position;
            n += n % c->samples_per_block != 0 ? c->samples_per_block : 0;
            res[i].stream_position = c->wave_address + (uint32_t) n / c->samples_per_block *
                                     (c->samples_per_block == 1 ? 2 : 9);
        } else {
            ok = 0; // no format the game has
            continue;
        }
        res[i].samples_left = c->samples_left;
        res[i].sample_position = c->sample_position;
        volumes(c, target, init);
        gain = j.reverb_on ? (float) (c->fx_mix >> 8) / 600.0f : 0.0f;
        any |= gain > 0.0f;
        for (k = 0; k < 2; k++) {
            float a = v->fresh ? init[k] : v->vol[k], d = (target[k] - a) / (float) MIX_FRAMES;

            v->vol[k] = target[k];
            if (a == 0.0f && target[k] == 0.0f) {
                continue;
            }
            for (n = 0; n < MIX_FRAMES; n++) {
                float s = buf[n] * (a + (float) n * d);

                dry[k][n] += s;
                send[k][n] += s * gain;
            }
        }
        v->fresh = 0;
    }
    if (j.reverb_on && (any || tail)) {
        reverb();
    }
    for (n = 0; n < MIX_FRAMES; n++) {
        float g = j.master_from + (float) n * (j.master_to - j.master_from) / (float) MIX_FRAMES;

        out[2 * n] = dry[0][n] * g;
        out[2 * n + 1] = dry[1][n] * g;
    }
    job_put(res, j.results_ea, sizeof(res));
    job_put(out, j.out_ea, sizeof(out));
    return ok;
}
