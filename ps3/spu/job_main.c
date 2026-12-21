// The job SPU: runs the jobs of ps3/spujob.h in order (spu-gcc only).
#include <spu_intrinsics.h>
#include <spu_mfcio.h>
#include <sys/spu_thread.h>

#include "../spujob.h"
#include "job_spu.h"

// memcpy, memmove and memset: spu/fastmem.c, linked into every SPU image.

#define TAG 1
#define MAX_DMA 16384
// The decrementer counts at the 79.8 MHz timebase.
#define TICKS_PER_US 80

static void dma(void* ls, uint32_t ea, uint32_t size, int put)
{
    uint8_t* p = ls;

    while (size != 0) {
        uint32_t n = size < MAX_DMA ? size : MAX_DMA;

        if (put) {
            mfc_put(p, ea, n, TAG, 0, 0);
        } else {
            mfc_get(p, ea, n, TAG, 0, 0);
        }
        p += n;
        ea += n;
        size -= n;
    }
    mfc_write_tag_mask(1 << TAG);
    mfc_read_tag_status_all();
}

void job_get(void* ls, uint32_t ea, uint32_t size)
{
    dma(ls, ea, size, 0);
}

void job_put(const void* ls, uint32_t ea, uint32_t size)
{
    dma((void*) ls, ea, size, 1);
}

void job_put_words(const void* ls, uint32_t ea, uint32_t count)
{
    uint32_t i;

    for (i = 0; i < count; i++) {
        mfc_put((void*) ((const uint8_t*) ls + 4 * i), ea + 4 * i, 4, TAG, 0, 0);
    }
    mfc_write_tag_mask(1 << TAG);
    mfc_read_tag_status_all();
}

static void wait_us(uint32_t us)
{
    uint32_t start = spu_read_decrementer();

    while (start - spu_read_decrementer() < us * TICKS_PER_US) {
    }
}

static SpuJobShared sh_in __attribute__((aligned(128)));
static struct {
    uint32_t tail, errors, busy_us, cull_in, cull_kept;
    uint32_t pad[27];
} sh_out __attribute__((aligned(128)));
static SpuJob job __attribute__((aligned(128)));

int main(uint64_t arg)
{
    uint32_t shared_ea = (uint32_t) arg, tail = 0, busy_ticks = 0;

    spu_write_decrementer(0xFFFFFFFF);
    for (;;) {
        uint32_t t0;

        job_get(&sh_in, shared_ea, 128);
        if (sh_in.head == tail) {
            wait_us(5);
            continue;
        }
        job_get(&job, sh_in.ring_ea + (tail % SPUJOB_RING) * sizeof(SpuJob), sizeof(SpuJob));
        t0 = spu_read_decrementer();
        switch (job.type) {
        case SPUJOB_NOP:
            break;
#ifdef TWIN_SPU
        case SPUJOB_TWIN:
            if (!job_twin(job.a[0], job.a[1])) {
                sh_out.errors++;
            }
            break;
#elif defined(CULL_SPU)
        case SPUJOB_CULL:
            if (!job_cull(job.a[0])) {
                sh_out.errors++;
            }
            break;
#elif defined(AUDIO_SPU)
        case SPUJOB_AUDIO:
            if (!job_audio(job.a[0])) {
                sh_out.errors++;
            }
            break;
#else
        case SPUJOB_GRASS:
            if (!job_grass(job.a[0])) {
                sh_out.errors++;
            }
            break;
        case SPUJOB_PTCL:
            if (!job_ptcl(job.a[0])) {
                sh_out.errors++;
            }
            break;
        case SPUJOB_MTX:
            if (!job_mtx(job.a[0])) {
                sh_out.errors++;
            }
            break;
#endif
        default:
            sh_out.errors++;
            break;
        }
        busy_ticks += t0 - spu_read_decrementer();
        tail++;
        sh_out.tail = tail;
#ifdef CULL_SPU
        sh_out.cull_in = cull_in;
        sh_out.cull_kept = cull_kept;
#endif
        sh_out.busy_us = busy_ticks / TICKS_PER_US;
        // After the job's own transfers: each is complete before the next one starts.
        job_put(&sh_out, shared_ea + 128, 128);
    }
    spu_thread_exit(0);
    return 0;
}
