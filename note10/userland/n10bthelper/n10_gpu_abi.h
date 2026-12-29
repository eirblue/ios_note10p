/*
 * v668 (0330, ios16_wifi7a_0330), GPU design 25.6: selectors, parameter ids, status codes and limits of the GPU user client. The only definition for both sides:
 * note10/userland/n10bthelper/n10_gpu_abi.h is a byte copy.
 */
#ifndef N10_GPU_ABI_H
#define N10_GPU_ABI_H

#define N10_GPU_SERVICE         "IOAcceleratorES"
#define N10_GPU_ABI_VERSION     4u      /* v688, GPU design 93.1: separate surface limit, 512 handles, 9 values of selector 13 */

#define N10_SEL_PARAM           0u      /* in id; out value */
#define N10_SEL_BO_CREATE       1u      /* in bytes, flags, address hint or 0; out handle, GPU address */
#define N10_SEL_BO_FREE         2u      /* in handle */
#define N10_SEL_SUBMIT          3u      /* in job chain address, slot; out job id */
#define N10_SEL_WAIT            4u      /* in job id, ms; out status, slot status or FAULTSTATUS, fault address low, high */
#define N10_SEL_MADVISE         5u      /* in handle, wanted; out retained */
#define N10_SEL_LOG             6u      /* struct in: up to N10_LOG_MAX bytes */
#define N10_SEL_MODE            7u      /* in mode bits; out effective mode */
#define N10_SEL_STATS           8u      /* out N10_STATS values */
#define N10_SEL_TUNE            9u      /* v671 (0333), GPU design 34.3: in tune word; out the tune word in force */
#define N10_SEL_PERF            10u     /* v671, GPU design 34.4: in GPU address of 8192 bytes, or 0 = off; out 1 = on */
#define N10_SEL_SURF_IMPORT     11u     /* v679, design 58.5: in surface id, flags 0; out handle, GPU address, bytes per row, bytes */
#define N10_SEL_SURF_SYNC       12u     /* in handle, N10_SURF_*: CPU cache clean and invalidate over the surface range */
#define N10_SEL_SWITCH          13u     /* v681: in op, arg; out state, reason, held, shown, bytes, high, requests, v688: (backboardd's why | refused n << 8 | caller's why << 32 | caller's own KB << 40), own KB | surf KB << 32, v689: slow count | longest ms << 16 | refused display-size surfaces << 32 */
#define N10_SEL_CLOCK           14u     /* v690, design 101.4: in op, kHz; out confirmed level kHz, measured kHz, failed, temperature, top kHz */
#define N10_SEL_COUNT           15u
#define N10_CLK_QUERY           0u
#define N10_CLK_SET             1u      /* 156000, 260000, 325000, 377000 or 433000; applied between two jobs */
#define N10_CLK_TOP             2u      /* remember the highest passed level for "gpu clk top" */
#define N10_SURF_BEFORE_GPU     1u
#define N10_SURF_AFTER_GPU      2u

/* the tune word (0 = boot default: replaced by N10_TUNE_DEFAULT when the service starts, v673) */
#define N10_TUNE_DEFAULT        0x00000003u     /* v673: share 3 for client buffers */
#define N10_TUNE_SH             0x00000003u     /* page entry bits 9:8 */
#define N10_TUNE_ATTR           0x0000001cu     /* page entry bits 4:2: MEMATTR entry 0..5 */
#define N10_TUNE_ONECORE        0x00000100u     /* slot 1 jobs on the lowest ready core */
#define N10_TUNE_CLEAN          0x00000200u     /* GPU cache clean and invalidate after every finished job */
#define N10_TUNE_GROUP_SET      0x00008000u     /* JM_CONFIG bits 21:16 from N10_TUNE_GROUP, at the next power-on */
#define N10_TUNE_GROUP          0x003f0000u
#define N10_TUNE_MASK           0x003f831fu
#define N10_PERF_BYTES          8192u

/* PARAM: an id below 0x1000 is the GPU register read at power-on of the self test */
#define N10_PARAM_ABI           0x10000u
#define N10_PARAM_CLOCK_KHZ     0x10001u
#define N10_PARAM_MODE          0x10002u
#define N10_PARAM_POST1         0x10003u
#define N10_PARAM_POST3         0x10004u
#define N10_PARAM_NCAPS         0x10005u
#define N10_PARAM_TOKEN         0x10006u        /* 1 for the first caller of this boot, then 0 */
#define N10_PARAM_TUNE          0x10007u        /* v671: the tune word in force */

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
#define N10_BOS                 512u            /* per client */
#define N10_QUEUE               16u             /* unfinished jobs per client */
#define N10_BO_MAX              0x1000000u      /* 16 MiB */
#define N10_CLIENT_MAX          0xa000000u      /* v689: 160 MiB of own buffers */
#define N10_TOTAL_MAX           0xc000000u      /* v689: 192 MiB of own buffers, all clients */
#define N10_SURF_BYTES_MAX      0xa000000u      /* v689: 160 MiB of imported surfaces per client, not in the two limits above */
#define N10_LOG_MAX             120u
#define N10_STATS               15u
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
#define N10_STAT_LIVE           12u             /* v679: handles of the calling client that are live, parked; its table pages */
#define N10_STAT_PARKED         13u
#define N10_STAT_TABLES         14u

#endif /* N10_GPU_ABI_H */
