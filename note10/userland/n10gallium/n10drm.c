/* n10drm (GPU design 35.2 / 42, R2b): the part of libdrm that Mesa's panfrost driver calls, on our GPU service
 * (n10_gpu_abi.h). Handles given to Mesa are the kernel's + 1 (GEM's 0 means "none"). Jobs are synchronous: SUBMIT waits,
 * so every fence and buffer wait is already done. */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "xf86drm.h"
#include "drm-uapi/panfrost_drm.h"
#include "n10_gpu_abi.h"
#include "n10k.h"

#define WAIT_MS 5000u

/* one entry per kernel handle. No lock: entries are written only by the owner of the handle the kernel gave out. */
static struct { uint64_t va, bytes; void *map; int live; } bos[N10_BOS];
uint32_t n10_drm_jobs, n10_drm_last_status;

static int err(int e)
{
    errno = e;
    return -1;
}

int n10_drm_open(void)
{
    if (n10k_open())
        return -1;
    return open("/dev/null", O_RDWR | O_CLOEXEC);       /* only a number to own and close */
}

/* Mesa's handle -> table index, or -1 */
static int idx(uint32_t handle)
{
    return handle >= 1 && handle <= N10_BOS && bos[handle - 1].live ? (int)handle - 1 : -1;
}

static int reg(uint32_t offset, uint64_t *v)
{
    uint64_t id = offset;

    return n10k_call(N10_SEL_PARAM, &id, 1, v, 1);
}

/* GET_PARAM from the GPU's own registers, which the kernel read at its self test */
static int get_param(struct drm_panfrost_get_param *g)
{
    static const struct { uint32_t param, offset; } map[] = {
#define R(n, o) { DRM_PANFROST_PARAM_##n, o }
        R(SHADER_PRESENT, 0x100), R(TILER_PRESENT, 0x110), R(L2_PRESENT, 0x120), R(STACK_PRESENT, 0xe00), R(AS_PRESENT, 0x18),
        R(JS_PRESENT, 0x1c), R(L2_FEATURES, 0x4), R(CORE_FEATURES, 0x8), R(TILER_FEATURES, 0xc), R(MEM_FEATURES, 0x10),
        R(MMU_FEATURES, 0x14), R(THREAD_FEATURES, 0xac), R(MAX_THREADS, 0xa0), R(THREAD_MAX_WORKGROUP_SZ, 0xa4),
        R(THREAD_MAX_BARRIER_SZ, 0xa8), R(THREAD_TLS_ALLOC, 0x310), R(COHERENCY_FEATURES, 0x300), R(TEXTURE_FEATURES0, 0xb0),
        R(TEXTURE_FEATURES1, 0xb4), R(TEXTURE_FEATURES2, 0xb8), R(TEXTURE_FEATURES3, 0xbc), R(JS_FEATURES0, 0xc0),
        R(JS_FEATURES1, 0xc4), R(JS_FEATURES2, 0xc8),
#undef R
    };
    uint64_t v = 0;

    if (g->param == DRM_PANFROST_PARAM_GPU_PROD_ID || g->param == DRM_PANFROST_PARAM_GPU_REVISION) {
        if (reg(0, &v))
            return err(EIO);
        g->value = g->param == DRM_PANFROST_PARAM_GPU_PROD_ID ? v >> 16 : v & 0xffff;
        return 0;
    }
    for (unsigned i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (map[i].param == g->param) {
            if (reg(map[i].offset, &v))
                return err(EIO);
            g->value = v;
            return 0;
        }
    if (g->param >= DRM_PANFROST_PARAM_JS_FEATURES3 && g->param <= DRM_PANFROST_PARAM_JS_FEATURES15)
        g->value = 0;
    else if (g->param == DRM_PANFROST_PARAM_NR_CORE_GROUPS)
        g->value = 1;
    else if (g->param == DRM_PANFROST_PARAM_AFBC_FEATURES)
        g->value = 0;
    else
        return err(EINVAL);
    return 0;
}

static int create_bo(struct drm_panfrost_create_bo *c)
{
    /* the heap flag has no meaning here: our buffers are backed in full */
    uint64_t in[3] = { c->size, c->flags & PANFROST_BO_NOEXEC ? N10_BO_NOEXEC : 0, 0 }, out[2] = { 0, 0 };

    if (n10k_call(N10_SEL_BO_CREATE, in, 3, out, 2) || out[0] >= N10_BOS)
        return err(ENOMEM);
    bos[out[0]].va = out[1];
    bos[out[0]].bytes = c->size;
    bos[out[0]].map = NULL;
    bos[out[0]].live = 1;
    c->handle = (uint32_t)out[0] + 1;
    c->offset = out[1];
    return 0;
}

static int submit(const struct drm_panfrost_submit *s)
{
    uint64_t in[2] = { s->jc, s->requirements & PANFROST_JD_REQ_FS ? 0 : 1 }, id = 0, wait[2], r[4] = { N10_ST_PENDING, 0, 0, 0 };

    if (n10k_call(N10_SEL_SUBMIT, in, 2, &id, 1))
        return err(EIO);
    n10_drm_jobs++;
    wait[0] = id;
    wait[1] = WAIT_MS;
    if (n10k_call(N10_SEL_WAIT, wait, 2, r, 4))
        return err(EIO);
    n10_drm_last_status = (uint32_t)r[0];
    return r[0] == N10_ST_DONE ? 0 : err(EIO);
}

uint32_t n10_drm_live(void)
{
    uint32_t n = 0;

    for (unsigned i = 0; i < N10_BOS; i++)
        n += bos[i].live != 0;
    return n;
}

uint64_t n10_drm_bytes(void)
{
    uint64_t n = 0;

    for (unsigned i = 0; i < N10_BOS; i++)
        n += bos[i].live ? bos[i].bytes : 0;
    return n;
}

int drmCloseBufferHandle(int fd, uint32_t handle)
{
    int i = idx(handle);
    uint64_t in = (uint64_t)i;

    (void)fd;
    if (i < 0)
        return err(EINVAL);
    if (bos[i].map)
        n10k_unmap((uint32_t)i, bos[i].map);
    bos[i].map = NULL;
    bos[i].live = 0;        /* before the kernel call: after it the handle may be given out again */
    return n10k_call(N10_SEL_BO_FREE, &in, 1, NULL, 0) ? err(EIO) : 0;
}

int drmIoctl(int fd, unsigned long request, void *arg)
{
    int i;

    switch (request) {
    case DRM_IOCTL_PANFROST_GET_PARAM:
        return get_param(arg);
    case DRM_IOCTL_PANFROST_CREATE_BO:
        return create_bo(arg);
    case DRM_IOCTL_PANFROST_SUBMIT:
        return submit(arg);
    case DRM_IOCTL_PANFROST_MMAP_BO: {
        struct drm_panfrost_mmap_bo *m = arg;

        if (idx(m->handle) < 0)
            return err(EINVAL);
        m->offset = (uint64_t)m->handle << 32;          /* not a file offset: n10_drm_mmap reads the handle back */
        return 0;
    }
    case DRM_IOCTL_PANFROST_GET_BO_OFFSET: {
        struct drm_panfrost_get_bo_offset *g = arg;

        if ((i = idx(g->handle)) < 0)
            return err(EINVAL);
        g->offset = bos[i].va;
        return 0;
    }
    case DRM_IOCTL_PANFROST_WAIT_BO:
        return idx(((struct drm_panfrost_wait_bo *)arg)->handle) < 0 ? err(EINVAL) : 0;
    case DRM_IOCTL_PANFROST_MADVISE: {
        struct drm_panfrost_madvise *m = arg;

        if (idx(m->handle) < 0)
            return err(EINVAL);
        m->retained = 1;                                /* buffers are never purged */
        return 0;
    }
    case DRM_IOCTL_GEM_CLOSE:
        return drmCloseBufferHandle(fd, ((struct drm_gem_close *)arg)->handle);
    default:
        return err(ENOSYS);
    }
}

void *n10_drm_mmap(void *addr, size_t length, int prot, int flags, int fd, uint64_t offset)
{
    int i = idx((uint32_t)(offset >> 32));

    (void)addr;
    (void)prot;
    (void)flags;
    (void)fd;
    /* Mesa maps whole buffers, once */
    if (i < 0 || (uint32_t)offset || length > bos[i].bytes || bos[i].map) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    bos[i].map = n10k_map((uint32_t)i, bos[i].bytes);
    if (!bos[i].map) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    return bos[i].map;
}

int n10_drm_unmap(void *addr, size_t length)
{
    (void)length;
    for (uint32_t i = 0; i < N10_BOS; i++)
        if (bos[i].live && bos[i].map == addr && addr) {
            n10k_unmap(i, addr);
            bos[i].map = NULL;
            return 0;
        }
    return err(EINVAL);
}

drmVersionPtr drmGetVersion(int fd)
{
    static char name[] = "panfrost";
    drmVersionPtr v = calloc(1, sizeof(*v));

    (void)fd;
    if (v) {
        v->version_major = 1;
        v->version_minor = 1;           /* from 1.3 on Mesa asks for a timestamp frequency */
        v->name = name;
        v->name_len = 8;
    }
    return v;
}

void drmFreeVersion(drmVersionPtr v)
{
    free(v);
}

int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd)
{
    (void)fd;
    (void)handle;
    (void)flags;
    (void)prime_fd;
    return err(ENOSYS);                 /* until surfaces (U5) */
}

int drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle)
{
    (void)fd;
    (void)prime_fd;
    (void)handle;
    return err(ENOSYS);
}

/* syncobjs: always signalled, because SUBMIT waits */
static uint32_t next_syncobj;

int drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
    (void)fd;
    (void)flags;
    *handle = ++next_syncobj;
    return 0;
}

int drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle)
{
    (void)obj_fd;
    return drmSyncobjCreate(fd, 0, handle);
}

static int export_fd(int fd, int *out)
{
    *out = dup(fd);
    return *out < 0 ? -1 : 0;
}

int drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd)
{
    (void)handle;
    return export_fd(fd, obj_fd);
}

int drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd)
{
    (void)handle;
    return export_fd(fd, sync_file_fd);
}

int drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd)
{
    (void)fd;
    (void)handle;
    (void)sync_file_fd;
    return 0;
}

int drmSyncobjDestroy(int fd, uint32_t handle)
{
    (void)fd;
    (void)handle;
    return 0;
}

int drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles, int64_t timeout_nsec, unsigned flags, uint32_t *first_signaled)
{
    (void)fd;
    (void)handles;
    (void)num_handles;
    (void)timeout_nsec;
    (void)flags;
    if (first_signaled)
        *first_signaled = 0;
    return 0;
}

int drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned num_handles, int64_t timeout_nsec, unsigned flags,
                           uint32_t *first_signaled)
{
    (void)points;
    return drmSyncobjWait(fd, handles, num_handles, timeout_nsec, flags, first_signaled);
}

int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t handle_count)
{
    (void)fd;
    (void)handles;
    (void)handle_count;
    return 0;
}

int drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t handle_count)
{
    return drmSyncobjReset(fd, handles, handle_count);
}

int drmSyncobjTransfer(int fd, uint32_t dst_handle, uint64_t dst_point, uint32_t src_handle, uint64_t src_point, uint32_t flags)
{
    (void)fd;
    (void)dst_handle;
    (void)dst_point;
    (void)src_handle;
    (void)src_point;
    (void)flags;
    return 0;
}

/* Mesa builds renderonly.c (display-only devices) only with a real libdrm, but pan_resource.c refers to two of its
 * functions. Our screen is created without a renderonly device, so neither is ever called. */
struct renderonly_scanout *renderonly_create_gpu_import_for_resource(void *resource, void *ro, void *handle);
void renderonly_scanout_destroy(void *scanout, void *ro);

struct renderonly_scanout *renderonly_create_gpu_import_for_resource(void *resource, void *ro, void *handle)
{
    (void)resource;
    (void)ro;
    (void)handle;
    return NULL;
}

void renderonly_scanout_destroy(void *scanout, void *ro)
{
    (void)scanout;
    (void)ro;
}
