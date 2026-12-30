/* H20 (GPU design 43.8): the libdrm stand-in against the mock kernel. */
#include <errno.h>
#include <stdio.h>
#include <sys/mman.h>
#include "xf86drm.h"
#include "drm-uapi/panfrost_drm.h"
#include "n10_gpu_abi.h"

extern uint32_t mock_status, mock_fail_map, mock_unmaps, mock_frees, mock_slot;
extern uint64_t mock_freed;
extern uint32_t mock_pending, mock_next_id, mock_bad_id;

#define CHECK(x) do { if (!(x)) { printf("H20 FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void)
{
    int fd = n10_drm_open();
    CHECK(fd >= 0);

    struct drm_panfrost_get_param g = { .param = DRM_PANFROST_PARAM_GPU_PROD_ID };
    CHECK(!drmIoctl(fd, DRM_IOCTL_PANFROST_GET_PARAM, &g) && g.value == 0x7211);
    g.param = DRM_PANFROST_PARAM_SHADER_PRESENT;
    CHECK(!drmIoctl(fd, DRM_IOCTL_PANFROST_GET_PARAM, &g) && g.value == 0x770077);

    /* the kernel's handle 0 is Mesa's 1, and back */
    struct drm_panfrost_create_bo c = { .size = 8192, .flags = PANFROST_BO_NOEXEC };
    CHECK(!drmIoctl(fd, DRM_IOCTL_PANFROST_CREATE_BO, &c) && c.handle == 1 && c.offset);
    struct drm_panfrost_mmap_bo m = { .handle = c.handle };
    CHECK(!drmIoctl(fd, DRM_IOCTL_PANFROST_MMAP_BO, &m));
    mock_fail_map = 1;
    CHECK(n10_drm_mmap(NULL, 8192, 3, 1, fd, m.offset) == MAP_FAILED);
    mock_fail_map = 0;
    void *p = n10_drm_mmap(NULL, 8192, 3, 1, fd, m.offset);
    CHECK(p != MAP_FAILED);
    CHECK(!n10_drm_unmap(p, 8192) && mock_unmaps == 1);
    CHECK(n10_drm_unmap(p, 8192) && mock_unmaps == 1);
    CHECK(!drmCloseBufferHandle(fd, c.handle) && mock_frees == 1 && mock_freed == 0 && mock_unmaps == 1);
    CHECK(drmCloseBufferHandle(fd, c.handle) && mock_frees == 1);
    /* a buffer still mapped is unmapped before it is freed */
    CHECK(!drmIoctl(fd, DRM_IOCTL_PANFROST_CREATE_BO, &c));
    m.handle = c.handle;
    CHECK(!drmIoctl(fd, DRM_IOCTL_PANFROST_MMAP_BO, &m) && n10_drm_mmap(NULL, 8192, 3, 1, fd, m.offset) != MAP_FAILED);
    CHECK(!drmCloseBufferHandle(fd, c.handle) && mock_unmaps == 2 && mock_frees == 2);

    struct drm_panfrost_submit s = { .jc = 0x2000000 };
    CHECK(!drmIoctl(fd, DRM_IOCTL_PANFROST_SUBMIT, &s) && mock_slot == 1);
    s.requirements = PANFROST_JD_REQ_FS;
    CHECK(!drmIoctl(fd, DRM_IOCTL_PANFROST_SUBMIT, &s) && mock_slot == 0);
    mock_status = N10_ST_JOB_FAULT;
    CHECK(!drmIoctl(fd, DRM_IOCTL_PANFROST_SUBMIT, &s) && mock_pending == 3);
    CHECK(!drmSyncobjWait(fd, NULL, 0, 0, 0, NULL) && mock_pending == 0 && n10_drm_last_status == N10_ST_JOB_FAULT && n10_drm_jobs == 3);
    CHECK(n10_drm_take() == N10_ST_JOB_FAULT && !n10_drm_take());
    mock_status = N10_ST_DONE;

    /* v695 (119.3): a wait for a buffer, a free while jobs are queued, a fault in the middle */
    struct drm_panfrost_create_bo b = { .size = 4096 };
    CHECK(!drmIoctl(fd, DRM_IOCTL_PANFROST_CREATE_BO, &c) && !drmIoctl(fd, DRM_IOCTL_PANFROST_CREATE_BO, &b));
    uint32_t used[1] = { c.handle };
    s.bo_handles = (uintptr_t)used;
    s.bo_handle_count = 1;
    mock_bad_id = mock_next_id + 2;
    const uint64_t hw = n10_drm_hw_us;
    for (int k = 0; k < 3; k++)
        CHECK(!drmIoctl(fd, DRM_IOCTL_PANFROST_SUBMIT, &s));
    struct drm_panfrost_wait_bo w = { .handle = b.handle };
    CHECK(!drmIoctl(fd, DRM_IOCTL_PANFROST_WAIT_BO, &w) && mock_pending == 3);      /* not used by a job */
    w.handle = c.handle;
    CHECK(drmIoctl(fd, DRM_IOCTL_PANFROST_WAIT_BO, &w) && errno == ETIMEDOUT && mock_pending == 3);
    const uint32_t frees = mock_frees;
    CHECK(!drmCloseBufferHandle(fd, b.handle) && mock_frees == frees);
    w.timeout_ns = 1;
    CHECK(!drmIoctl(fd, DRM_IOCTL_PANFROST_WAIT_BO, &w) && !mock_pending && mock_frees == frees + 1);
    CHECK(n10_drm_take() == N10_ST_JOB_FAULT && n10_drm_hw_us == hw + 14);
    /* the queue holds N10_QUEUE jobs */
    for (int k = 0; k < 100; k++)
        CHECK(!drmIoctl(fd, DRM_IOCTL_PANFROST_SUBMIT, &s) && mock_pending <= N10_QUEUE);
    CHECK(mock_pending == N10_QUEUE && n10_drm_qf_n == 100 - N10_QUEUE);             /* v697 (129.1): one job waited for each time */
    CHECK(!drmSyncobjWait(fd, NULL, 0, 0, 0, NULL) && !n10_drm_take() && !mock_pending);
    /* a buffer waits only up to its last job; handles freed meanwhile come back at the full drain */
    CHECK(!drmIoctl(fd, DRM_IOCTL_PANFROST_CREATE_BO, &b));
    for (int k = 0; k < 3; k++)
        CHECK(!drmIoctl(fd, DRM_IOCTL_PANFROST_SUBMIT, &s));
    used[0] = b.handle;
    for (int k = 0; k < 2; k++)
        CHECK(!drmIoctl(fd, DRM_IOCTL_PANFROST_SUBMIT, &s));
    const uint32_t freed = mock_frees;
    CHECK(!drmCloseBufferHandle(fd, b.handle) && mock_frees == freed);
    w.handle = c.handle;
    CHECK(!drmIoctl(fd, DRM_IOCTL_PANFROST_WAIT_BO, &w) && mock_pending == 2 && mock_frees == freed);
    CHECK(!drmIoctl(fd, DRM_IOCTL_PANFROST_WAIT_BO, &w) && mock_pending == 2);
    CHECK(!drmSyncobjWait(fd, NULL, 0, 0, 0, NULL) && !mock_pending && mock_frees == freed + 1);
    CHECK(!n10_drm_take() && !drmCloseBufferHandle(fd, c.handle));

    printf("H20 PASS\n");
    return 0;
}
