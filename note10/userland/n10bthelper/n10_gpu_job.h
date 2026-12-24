/*
 * v668 (0330): the job descriptor writers of the GB1 chain (64 bytes at p, 32 byte header, payload at +32), shared by the kernel chain and the user tool.
 * note10/userland/n10bthelper/n10_gpu_job.h is a byte copy. Include n10_gpu_regs.h or define N10_G_JOB_SIZE / _TYPE_NULL / _TYPE_WRITE first.
 */
#ifndef N10_GPU_JOB_H
#define N10_GPU_JOB_H

#include <stdint.h>

#ifndef N10_G_JOB_SIZE
#define N10_G_JOB_SIZE          0x40u
#define N10_G_JOB_TYPE_NULL     0x1u
#define N10_G_JOB_TYPE_WRITE    0x2u
#endif

static inline void
n10_job_header(uint32_t *p, uint32_t type, uint32_t index, uint64_t next)
{
	for (uint32_t i = 0; i < N10_G_JOB_SIZE / 4u; i++) {
		p[i] = 0;
	}
	p[4] = index << 16 | type << 1 | 1u;            /* 64 bit descriptor */
	p[6] = (uint32_t)next;
	p[7] = (uint32_t)(next >> 32);
}

static inline void
n10_job_null(uint32_t *p, uint32_t index, uint64_t next)
{
	n10_job_header(p, N10_G_JOB_TYPE_NULL, index, next);
}

static inline void
n10_job_write(uint32_t *p, uint32_t index, uint64_t next, uint64_t addr, uint32_t type, uint64_t imm)
{
	n10_job_header(p, N10_G_JOB_TYPE_WRITE, index, next);
	p[8] = (uint32_t)addr;
	p[9] = (uint32_t)(addr >> 32);
	p[10] = type;
	p[12] = (uint32_t)imm;
	p[13] = (uint32_t)(imm >> 32);
}

#endif /* N10_GPU_JOB_H */
