// Shared by the job SPU's sources.
#ifndef PS3_JOB_SPU_H
#define PS3_JOB_SPU_H

#include <stdint.h>

// Blocking transfers between local store and main memory; 16-byte aligned addresses, sizes multiples of 16.
void job_get(void* ls, uint32_t ea, uint32_t size);
void job_put(const void* ls, uint32_t ea, uint32_t size);
// Words, at the same place within 16 bytes on both sides.
void job_put_words(const void* ls, uint32_t ea, uint32_t count);

// 1 when the job ran.
int job_grass(uint32_t job_ea);
int job_ptcl(uint32_t job_ea);
int job_audio(uint32_t job_ea);
int job_cull(uint32_t job_ea);
int job_mtx(uint32_t job_ea);
int job_twin(uint32_t job_ea, uint32_t res_ea);
extern uint32_t cull_in, cull_kept;

#endif
