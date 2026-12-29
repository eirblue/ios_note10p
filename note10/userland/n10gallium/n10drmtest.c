/* v679 (GPU design 58.7): the libdrm stand-in over the mock kernel: 300 rounds, no handles left, an injected failure (no job after it),
 * imported surfaces. usage: n10gallium_drmtest ; "D1 sum fail=0" is the pass */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include "xf86drm.h"
#include "drm-uapi/panfrost_drm.h"
#include "n10_gpu_abi.h"

extern uint32_t mock_fail_create, mock_creates, mock_submits, mock_syncs;
static unsigned checks, failed;
#define WANT(x) do { checks++; if (!(x)) { failed++; printf("D1 FAIL line %d\n", __LINE__); } } while (0)

static int fd;

static uint32_t create(uint32_t bytes)
{
    struct drm_panfrost_create_bo c = { .size = bytes };

    return drmIoctl(fd, DRM_IOCTL_PANFROST_CREATE_BO, &c) ? 0 : c.handle;
}

static int submit(void)
{
    struct drm_panfrost_submit s = { .jc = 0x2000000, .requirements = PANFROST_JD_REQ_FS };

    return drmIoctl(fd, DRM_IOCTL_PANFROST_SUBMIT, &s);
}

int main(void)
{
    static uint32_t h[N10_BOS];
    uint32_t n, bpr, s, s2;
    uint64_t bytes;
    int sfd;

    fd = n10_drm_open();
    for (n = 0; n < 300; n++) {
        const uint32_t a = create(65536), b = create(65536);
        struct drm_panfrost_mmap_bo m = { .handle = a };
        void *p = MAP_FAILED;

        if (a && !drmIoctl(fd, DRM_IOCTL_PANFROST_MMAP_BO, &m))
            p = n10_drm_mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, m.offset);
        WANT(a && b && p != MAP_FAILED && !submit());
        WANT(!drmCloseBufferHandle(fd, a) && !drmCloseBufferHandle(fd, b));
    }
    WANT(n10_drm_live() == 0 && !n10_drm_nomem);

    /* all handles, then one more */
    for (n = 0; n < N10_BOS; n++)
        h[n] = create(4096);
    WANT(h[N10_BOS - 1] && !create(4096) && !n10_drm_nomem);        /* v691: one failure: Mesa asks again */
    WANT(!create(4096) && n10_drm_nomem && n10_drm_nomem_live == N10_BOS);
    s = mock_submits;
    WANT(submit() && errno == ENOMEM && mock_submits == s);
    for (n = 0; n < N10_BOS; n++)
        WANT(!drmCloseBufferHandle(fd, h[n]));
    n10_drm_nomem = 0;
    WANT(create(4096) != 0);                        /* without a job: the parked ones are given back */

    /* an injected failure */
    mock_fail_create = mock_creates + 3;
    WANT(create(4096) && create(4096) && !create(4096) && !n10_drm_nomem);
    WANT(create(4096) && !submit());                /* v691: it then works: no lasting error */

    /* surfaces */
    WANT(n10_drm_import(0, &s, &bpr, &bytes, &sfd) && n10_drm_import(100, &s, &bpr, &bytes, &sfd));
    n = n10_drm_live();
    WANT(!n10_drm_import(5, &s, &bpr, &bytes, &sfd) && bpr == 256 && bytes == 64 * 256 && sfd == 0x4e310005);
    WANT(drmPrimeFDToHandle(fd, 0x4e310006, &s2) && errno == ENOSYS && drmPrimeFDToHandle(fd, 5, &s2));
    WANT(!drmPrimeFDToHandle(fd, sfd, &s2) && s2 == s && !drmPrimeFDToHandle(fd, sfd, &s2) && n10_drm_lseek(sfd, 0, SEEK_END) == 64 * 256);
    n10_drm_import_end(s);
    WANT(n10_drm_live() == n + 1 && drmPrimeFDToHandle(fd, sfd, &s2));
    WANT(!n10_drm_surf_sync(s, N10_SURF_BEFORE_GPU) && !n10_drm_surf_sync(s, N10_SURF_AFTER_GPU) && mock_syncs == 2);
    struct drm_panfrost_mmap_bo m = { .handle = s };
    WANT(!drmIoctl(fd, DRM_IOCTL_PANFROST_MMAP_BO, &m) &&
         n10_drm_mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, m.offset) == MAP_FAILED);
    WANT(!drmCloseBufferHandle(fd, s) && n10_drm_surf_sync(s, N10_SURF_BEFORE_GPU));
    WANT(!n10_drm_import(7, &s, &bpr, &bytes, &sfd));
    n10_drm_import_end(s);                          /* never taken: closed */
    WANT(n10_drm_live() == n);

    /* v688 (design 93.1): a surface does not count as an own buffer */
    uint64_t own = n10_drm_bytes();
    WANT(!n10_drm_import(8, &s, &bpr, &bytes, &sfd) && n10_drm_live() == n + 1 && n10_drm_bytes() == own);
    WANT(create(65536) && n10_drm_bytes() == own + 65536);
    n10_drm_import_end(s);

    printf("D1 %u checks\nD1 sum fail=%u\n", checks, failed);
    return failed != 0;
}
