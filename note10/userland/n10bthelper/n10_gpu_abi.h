/*
 * v668 (0330, ios16_wifi7a_0330), GPU design 25.6: selectors, parameter ids, status codes and limits of the GPU user client. The only definition for both sides:
 * note10/userland/n10bthelper/n10_gpu_abi.h is a byte copy.
 */
#ifndef N10_GPU_ABI_H
#define N10_GPU_ABI_H

#define N10_GPU_SERVICE         "IOAcceleratorES"
#define N10_GPU_ABI_VERSION     1u

#define N10_SEL_PARAM           0u      /* in id; out value */
#define N10_SEL_BO_CREATE       1u      /* in bytes, flags, address hint or 0; out handle, GPU address */
#define N10_SEL_BO_FREE         2u      /* in handle */
#define N10_SEL_SUBMIT          3u      /* in job chain address, slot; out job id */
#define N10_SEL_WAIT            4u      /* in job id, ms; out status, slot status or FAULTSTATUS, fault address low, high */
#define N10_SEL_MADVISE         5u      /* in handle, wanted; out retained */
#define N10_SEL_LOG             6u      /* struct in: up to N10_LOG_MAX bytes */
#define N10_SEL_MODE            7u      /* in mode bits; out effective mode */
#define N10_SEL_STATS           8u      /* out N10_STATS values */
#define N10_SEL_COUNT           9u

/* PARAM: an id below 0x1000 is the GPU register read at power-on of the self test */
#define N10_PARAM_ABI           0x10000u
#define N10_PARAM_CLOCK_KHZ     0x10001u
#define N10_PARAM_MODE          0x10002u
#define N10_PARAM_POST1         0x10003u
#define N10_PARAM_POST3         0x10004u
#define N10_PARAM_NCAPS         0x10005u
#define N10_PARAM_TOKEN         0x10006u        /* 1 for the first caller of this boot, then 0 */

#define N10_MODE_IRQ            1u
#define N10_MODE_CLOCK          2u

#define N10_ST_DONE             0u
#define N10_ST_PENDING          1u
#define N10_ST_JOB_FAULT        2u
#define N10_ST_MMU_FAULT        3u
#define N10_ST_DROPPED          4u
#define N10_ST_TIMEOUT          5u

#define N10_BO_NOEXEC           1u

#define N10_CLIENTS             4u
#define N10_BOS                 128u            /* per client */
#define N10_QUEUE               16u             /* unfinished jobs per client */
#define N10_BO_MAX              0x1000000u      /* 16 MiB */
#define N10_CLIENT_MAX          0x2000000u      /* 32 MiB */
#define N10_TOTAL_MAX           0x4000000u      /* 64 MiB */
#define N10_LOG_MAX             120u
#define N10_STATS               12u
/* STATS order */
#define N10_STAT_DONE           0u
#define N10_STAT_JOBFAULT       1u
#define N10_STAT_MMUFAULT       2u
#define N10_STAT_RESETS         3u
#define N10_STAT_IRQ_JOB        4u
#define N10_STAT_IRQ_MMU        5u
#define N10_STAT_IRQ_GPU        6u
#define N10_STAT_SPURIOUS       7u
#define N10_STAT_POLLED         8u
#define N10_STAT_LATE           9u
#define N10_STAT_POWER          10u             /* power cycles (power-offs) */
#define N10_STAT_STORM          11u

#endif /* N10_GPU_ABI_H */
