// PPU side of the job SPU: one SPU thread that runs the jobs of ps3/spujob.h in order.
#include "spujob.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include <lv2/spu.h>
#include <sys/spu.h>
#include <sys/systime.h>
#include <sys/thread.h>

// bin2s names the embedded SPU ELF after its file.
extern const unsigned char job_spu_bin[], cull_spu_bin[], twin_spu_bin[], audio_spu_bin[];

static SpuJobShared shared_q[SPUQ_COUNT];
static SpuJob ring_q[SPUQ_COUNT][SPUJOB_RING];
static int state_q[SPUQ_COUNT]; // 0 not started, 1 running, -1 failed

static sysSpuImage image, cull_image, twin_image, audio_image;

// Every SPU thread group the game starts (ours, the vertex program's, the audio program's): the way out to the XMB
// stops them all, as a process that exits with SPU groups still running never gets back to the XMB.
static sys_spu_group_t all_groups[16];
static int all_count;

void ps3_spu_group_add(sys_spu_group_t group)
{
    if (all_count < 16) {
        all_groups[all_count++] = group;
    }
}

void ps3_spu_stop_all(void)
{
    int i;

    for (i = 0; i < all_count; i++) {
        const s32 r = sysSpuThreadGroupTerminate(all_groups[i], 0);
        const s32 d = sysSpuThreadGroupDestroy(all_groups[i]);

        printf("spujob: SPU group %d of %d stopped (%08x, %08x)\n", i + 1, all_count, (unsigned) r, (unsigned) d);
    }
    all_count = 0;
}

static bool start(int q)
{
    static sys_spu_group_t groups[SPUQ_COUNT];
    static sys_spu_thread_t threads[SPUQ_COUNT];
    sysSpuThreadGroupAttribute gattr;
    sysSpuThreadAttribute tattr;
    sysSpuThreadArgument arg;
    s32 r;

    shared_q[q].ring_ea = (uint32_t) (uintptr_t) ring_q[q];
    sysSpuThreadGroupAttributeInitialize(gattr);
    sysSpuThreadGroupAttributeName(gattr, "job_spu");
    r = sysSpuThreadGroupCreate(&groups[q], 1, 100, &gattr);
    sysSpuThreadAttributeInitialize(tattr);
    sysSpuThreadAttributeName(tattr, "job_spu");
    sysSpuThreadArgumentInitialize(arg);
    arg.arg0 = (u64) (uintptr_t) &shared_q[q];
    r = r != 0 ? r : sysSpuThreadInitialize(&threads[q], groups[q], 0, q == SPUQ_TWIN ? &twin_image : q == SPUQ_GP ? &cull_image : q == SPUQ_AUDIO ? &audio_image : &image, &tattr, &arg);
    r = r != 0 ? r : sysSpuThreadGroupStart(groups[q]);
    if (r != 0) {
        printf("spujob: SPU setup failed (%08x)\n", (unsigned) r);
        return false;
    }
    ps3_spu_group_add(groups[q]);
    printf("spujob: SPU thread %d started\n", q);
    return true;
}

void ps3_spujob_init(void)
{
    s32 r;
    int q;

    // Several SPU users share one process; an error here only means it is set up already.
    sysSpuInitialize(6, 0);
    r = sysSpuImageImport(&image, job_spu_bin, SPU_IMAGE_PROTECT);
    if (r != 0) {
        printf("spujob: sysSpuImageImport failed (%08x)\n", (unsigned) r);
    }
    for (q = 0; q < SPUQ_COUNT; q++) {
        s32 e = q == SPUQ_TWIN    ? sysSpuImageImport(&twin_image, twin_spu_bin, SPU_IMAGE_PROTECT)
                : q == SPUQ_GP    ? sysSpuImageImport(&cull_image, cull_spu_bin, SPU_IMAGE_PROTECT)
                : q == SPUQ_AUDIO ? sysSpuImageImport(&audio_image, audio_spu_bin, SPU_IMAGE_PROTECT)
                                  : r;

        state_q[q] = e == 0 && start(q) ? 1 : -1;
    }
}

uint32_t ps3_spujob_submit(int q, const SpuJob* job)
{
    uint32_t head;

    if (state_q[q] != 1) {
        return 0;
    }
    head = shared_q[q].head;
    // The ring holds jobs the SPU has not finished.
    while (head - __atomic_load_n(&shared_q[q].tail, __ATOMIC_ACQUIRE) >= SPUJOB_RING) {
        sysUsleep(20);
    }
    ring_q[q][head % SPUJOB_RING] = *job;
    __atomic_store_n(&shared_q[q].head, head + 1, __ATOMIC_RELEASE);
    return head + 1;
}

int ps3_spujob_done(int q, uint32_t seq)
{
    return state_q[q] == 1 && (int32_t) (__atomic_load_n(&shared_q[q].tail, __ATOMIC_ACQUIRE) - seq) >= 0;
}

void ps3_spujob_wait(int q, uint32_t seq)
{
    // The audio thread gives its hardware thread away at once; the main thread expects short waits.
    unsigned spins = q == SPUQ_AUDIO ? 2000 : 0;

    if (state_q[q] != 1) {
        return;
    }
    while ((int32_t) (__atomic_load_n(&shared_q[q].tail, __ATOMIC_ACQUIRE) - seq) < 0) {
        if (++spins < 2000) {
            // Low SMT priority while spinning: the other hardware thread gets the core.
            __asm__ volatile("or 1,1,1");
        } else {
            sysUsleep(30);
        }
    }
    __asm__ volatile("or 2,2,2");
}

void ps3_spujob_sleep(int q, uint32_t seq)
{
    static uint32_t last_us[SPUQ_COUNT];
    const uint32_t before = shared_q[q].busy_us;

    if (state_q[q] != 1) {
        return;
    }
    if (last_us[q] > 20 && last_us[q] < 2000 && !ps3_spujob_done(q, seq)) {
        sysUsleep(last_us[q]);
    }
    while (!ps3_spujob_done(q, seq)) {
        sysUsleep(30);
    }
    last_us[q] = shared_q[q].busy_us - before;
}

void ps3_spujob_cull_stats(uint32_t* in, uint32_t* kept)
{
    static uint32_t last_in, last_kept;
    uint32_t i = shared_q[SPUQ_GP].cull_in, k = shared_q[SPUQ_GP].cull_kept;

    *in = i - last_in;
    *kept = k - last_kept;
    last_in = i;
    last_kept = k;
}

void ps3_spujob_stats(int q, uint32_t* busy_us, uint32_t* jobs, uint32_t* errors)
{
    static uint32_t last_busy[SPUQ_COUNT], last_tail[SPUQ_COUNT];
    uint32_t busy = shared_q[q].busy_us, tail = shared_q[q].tail;

    *busy_us = busy - last_busy[q];
    *jobs = tail - last_tail[q];
    *errors = shared_q[q].errors;
    last_busy[q] = busy;
    last_tail[q] = tail;
}
