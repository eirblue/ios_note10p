/* n10k on the host: buffers are plain memory, jobs end at once and draw nothing. Register values: the census of GPU design 16
 * (as n10gpucap/n10cap.c). v679 (design 58.7): handles and bytes as the kernel counts them: a freed handle comes back only after the next job
 * (or when a create finds no handle or no room), N10_BOS handles, N10_CLIENT_MAX bytes of own buffers and, v688, N10_SURF_BYTES_MAX of surfaces
 * (both given back at the free, as the kernel counts them); one create can be made to fail; surfaces. */
#include <stdlib.h>
#include <string.h>
#include "n10_gpu_abi.h"
#include "n10k.h"

static struct { void *p; uint64_t bytes; int parked, surf; } bo[N10_BOS];
static uint64_t next_va = 0x2000000, held[2];   /* bytes of live own buffers and of live surfaces */
uint32_t mock_status = N10_ST_DONE, mock_fail_map, mock_unmaps, mock_frees, mock_slot;
uint64_t mock_freed;
/* buffers held now and the most at once, for n10gallium_draw */
uint32_t mock_live, mock_peak;
uint64_t mock_bytes, mock_peak_bytes;
uint32_t mock_fail_create, mock_creates, mock_submits, mock_syncs;      /* mock_fail_create: the mock_creates'th create fails */
/* v695 (119.3): a submitted job is unfinished until it is waited for; job ids count up, mock_bad_id gets a job fault */
uint32_t mock_pending, mock_next_id, mock_bad_id, mock_done_us = 7;

static const struct { uint32_t off, v; } regs[] = {
    { 0x0, 0x72110000 }, { 0x4, 0x07120206 }, { 0x8, 0 }, { 0xc, 0x809 }, { 0x10, 0x301 }, { 0x14, 0x2830 }, { 0x18, 0xff },
    { 0x1c, 7 }, { 0xa0, 0x300 }, { 0xa4, 0x180 }, { 0xa8, 0x180 }, { 0xac, 0x0a046000 }, { 0xb0, 0xf7fe007e }, { 0xb4, 0xc3fff7ff },
    { 0xb8, 0xbfe1ff9f }, { 0xbc, 0x10c6 }, { 0xc0, 0x20e }, { 0xc4, 0x4fe }, { 0xc8, 0x7e }, { 0x100, 0x770077 }, { 0x110, 1 },
    { 0x120, 1 }, { 0x300, 0 }, { 0x310, 0 }, { 0xe00, 0x77 },
};

int n10k_open(void)
{
    return 0;
}

int n10k_adopt(uint32_t c)
{
    (void)c;
    return 0;
}

uint32_t n10k_opens(void)
{
    return 0;
}

static void reap(void)
{
    for (unsigned i = 0; i < N10_BOS; i++)
        if (bo[i].parked) {
            free(bo[i].p);
            bo[i].p = NULL;
            bo[i].parked = 0;
        }
}

/* a handle for size bytes, -1 = no handle or no room (parked ones are given back first, as the kernel flushes for them) */
static int take(uint64_t size, int surf)
{
    const uint64_t bytes = (size + 4095) & ~4095ull, max = surf ? N10_SURF_BYTES_MAX : N10_CLIENT_MAX;

    if (++mock_creates == mock_fail_create)
        return -1;
    for (int again = 0; again < 2; again++) {
        for (unsigned i = 0; i < N10_BOS && held[surf] + bytes <= max; i++)
            if (!bo[i].p) {
                if (!(bo[i].p = calloc(1, bytes)))
                    return -1;
                bo[i].bytes = bytes;
                bo[i].surf = surf;
                held[surf] += bytes;
                if (++mock_live > mock_peak)
                    mock_peak = mock_live;
                if ((mock_bytes += bytes) > mock_peak_bytes)
                    mock_peak_bytes = mock_bytes;
                return (int)i;
            }
        reap();
    }
    return -1;
}

int n10k_call(uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t nout)
{
    int h;

    (void)nin;
    switch (sel) {
    case N10_SEL_PARAM:
        for (unsigned i = 0; i < sizeof(regs) / sizeof(regs[0]); i++)
            if (regs[i].off == in[0]) {
                out[0] = regs[i].v;
                return 0;
            }
        return -1;
    case N10_SEL_BO_CREATE:
        if (!in[0] || in[0] > N10_BO_MAX || (h = take(in[0], 0)) < 0)
            return -1;
        out[0] = (uint64_t)h;
        out[1] = next_va;
        next_va += bo[h].bytes;
        return 0;
    case N10_SEL_BO_FREE:
        if (mock_pending || in[0] >= N10_BOS || !bo[in[0]].p || bo[in[0]].parked)
            return -1;
        bo[in[0]].parked = 1;
        held[bo[in[0]].surf] -= bo[in[0]].bytes;
        mock_frees++;
        mock_live--;
        mock_bytes -= bo[in[0]].bytes;
        mock_freed = in[0];
        return 0;
    case N10_SEL_SUBMIT:
        reap();
        mock_slot = (uint32_t)in[1];
        mock_submits++;
        if (mock_pending == N10_QUEUE)
            return -1;
        mock_pending++;
        out[0] = ++mock_next_id;
        return 0;
    case N10_SEL_WAIT:
        if (mock_pending)
            mock_pending--;
        out[0] = in[0] == mock_bad_id ? N10_ST_JOB_FAULT : mock_status;
        out[1] = out[3] = 0;
        out[2] = out[0] == N10_ST_DONE ? mock_done_us : 0;
        return 0;
    case N10_SEL_STATS:
        memset(out, 0, nout * sizeof(out[0]));
        for (unsigned i = 0; i < N10_BOS; i++) {
            out[N10_STAT_LIVE] += bo[i].p && !bo[i].parked;
            out[N10_STAT_PARKED] += bo[i].p && bo[i].parked;
        }
        return 0;
    case N10_SEL_SURF_IMPORT:           /* surface n: 64 x 64, 4 bytes a pixel; only 1 to 99 exist */
        if (!in[0] || in[0] > 99 || in[1] || (h = take(64 * 256, 1)) < 0)
            return -1;
        out[0] = (uint64_t)h;
        out[1] = next_va;
        out[2] = 256;
        out[3] = bo[h].bytes;
        next_va += bo[h].bytes;
        return 0;
    case N10_SEL_SURF_SYNC:
        mock_syncs++;
        return in[0] < N10_BOS && bo[in[0]].p && !bo[in[0]].parked && (in[1] == 1 || in[1] == 2) ? 0 : -1;
    default:
        return -1;
    }
}

void *n10k_map(uint32_t handle, uint64_t bytes)
{
    return mock_fail_map || handle >= N10_BOS || bytes > bo[handle].bytes ? NULL : bo[handle].p;
}

void n10k_unmap(uint32_t handle, void *p)
{
    (void)handle;
    (void)p;
    mock_unmaps++;
}
