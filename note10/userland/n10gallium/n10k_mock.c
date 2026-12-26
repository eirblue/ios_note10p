/* n10k on the host: buffers are plain memory, jobs end at once and draw nothing. Register values: the census of GPU design 16
 * (as n10gpucap/n10cap.c). */
#include <stdlib.h>
#include "n10_gpu_abi.h"
#include "n10k.h"

static struct { void *p; uint64_t bytes; } bo[N10_BOS];
static uint64_t next_va = 0x2000000;
uint32_t mock_status = N10_ST_DONE, mock_fail_map, mock_unmaps, mock_frees, mock_slot;
uint64_t mock_freed;
/* buffers held now and the most at once, for n10gallium_draw */
uint32_t mock_live, mock_peak;
uint64_t mock_bytes, mock_peak_bytes;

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

int n10k_call(uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t nout)
{
    (void)nin;
    (void)nout;
    switch (sel) {
    case N10_SEL_PARAM:
        for (unsigned i = 0; i < sizeof(regs) / sizeof(regs[0]); i++)
            if (regs[i].off == in[0]) {
                out[0] = regs[i].v;
                return 0;
            }
        return -1;
    case N10_SEL_BO_CREATE:
        if (!in[0] || in[0] > N10_BO_MAX)
            return -1;
        for (unsigned i = 0; i < N10_BOS; i++)
            if (!bo[i].p) {
                bo[i].bytes = (in[0] + 4095) & ~4095ull;
                if (!(bo[i].p = calloc(1, bo[i].bytes)))
                    return -1;
                out[0] = i;
                out[1] = next_va;
                next_va += bo[i].bytes;
                if (++mock_live > mock_peak)
                    mock_peak = mock_live;
                if ((mock_bytes += bo[i].bytes) > mock_peak_bytes)
                    mock_peak_bytes = mock_bytes;
                return 0;
            }
        return -1;
    case N10_SEL_BO_FREE:
        if (in[0] >= N10_BOS || !bo[in[0]].p)
            return -1;
        free(bo[in[0]].p);
        bo[in[0]].p = NULL;
        mock_frees++;
        mock_live--;
        mock_bytes -= bo[in[0]].bytes;
        mock_freed = in[0];
        return 0;
    case N10_SEL_SUBMIT:
        mock_slot = (uint32_t)in[1];
        out[0] = 1;
        return 0;
    case N10_SEL_WAIT:
        out[0] = mock_status;
        out[1] = out[2] = out[3] = 0;
        return 0;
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
