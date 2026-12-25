/* n10cap.so (GPU design 31.3): preload in front of Mesa's panfrost no-op drm-shim. Answers GET_PARAM with the feature words of
 * this GPU model and, at every SUBMIT, appends the buffers' non-zero pages to $N10CAP_OUT. Uses only the kernel interface. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "drm.h"
#include "panfrost_drm.h"

#define PAGE 4096u
#define BO_CAP 4096u

struct bo { uint32_t handle, flags; uint64_t bytes, va; };
static struct bo bos[BO_CAP];
static unsigned nbo;
static pthread_mutex_t lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;   /* recursive: the shim may reach ioctl again */
static int (*next_ioctl)(int, unsigned long, ...);
static int started;
static uint64_t low_next = 0x2000000;   /* 32 MiB; N10CAP_LOW (31.3 / 34.5): addresses allocated upwards as Linux does, never reused; under the lock */

static const struct { uint32_t param; uint64_t value; } params[] = {
#define P(n, v) { DRM_PANFROST_PARAM_##n, v }
    P(GPU_PROD_ID, 0x7211), P(GPU_REVISION, 0), P(SHADER_PRESENT, 0x770077), P(TILER_PRESENT, 1), P(L2_PRESENT, 1),
    P(AS_PRESENT, 0xFF), P(JS_PRESENT, 7), P(L2_FEATURES, 0x07120206), P(CORE_FEATURES, 0), P(TILER_FEATURES, 0x809),
    P(MEM_FEATURES, 0x301), P(MMU_FEATURES, 0x2830), P(THREAD_FEATURES, 0x0A046000), P(MAX_THREADS, 0x300),
    P(THREAD_MAX_WORKGROUP_SZ, 0x180), P(THREAD_MAX_BARRIER_SZ, 0x180), P(THREAD_TLS_ALLOC, 0), P(STACK_PRESENT, 0x77),
    P(COHERENCY_FEATURES, 0), P(TEXTURE_FEATURES0, 0xF7FE007E), P(TEXTURE_FEATURES1, 0xC3FFF7FF),
    P(TEXTURE_FEATURES2, 0xBFE1FF9F), P(TEXTURE_FEATURES3, 0x10C6), P(JS_FEATURES0, 0x20E), P(JS_FEATURES1, 0x4FE),
    P(JS_FEATURES2, 0x7E), P(JS_FEATURES3, 0), P(JS_FEATURES4, 0), P(JS_FEATURES5, 0), P(JS_FEATURES6, 0), P(JS_FEATURES7, 0),
    P(JS_FEATURES8, 0), P(JS_FEATURES9, 0), P(JS_FEATURES10, 0), P(JS_FEATURES11, 0), P(JS_FEATURES12, 0), P(JS_FEATURES13, 0),
    P(JS_FEATURES14, 0), P(JS_FEATURES15, 0), P(NR_CORE_GROUPS, 1),
#undef P
};

static void die(const char *what)
{
    fprintf(stderr, "n10cap: %s failed (errno %d)\n", what, errno);
    exit(70);
}

static void put(FILE *f, const void *p, size_t n)
{
    if (fwrite(p, 1, n, f) != n)
        die("write");
}

static void put32(FILE *f, uint32_t v) { put(f, &v, 4); }
static void put64(FILE *f, uint64_t v) { put(f, &v, 8); }

static int nonzero(const uint8_t *p)
{
    static const uint8_t zero[PAGE];
    return memcmp(p, zero, PAGE) != 0;
}

/* one record: the state of every remembered buffer just before this submit (little-endian host) */
static void capture(int fd, const struct drm_panfrost_submit *s, const char *path)
{
    FILE *f = fopen(path, started ? "ab" : "wb");
    if (!f)
        die("open N10CAP_OUT");
    if (!started)
        put(f, "N10CAP1", 8);
    started = 1;
    put32(f, 0x53);
    put32(f, s->requirements);
    put64(f, s->jc);
    put32(f, nbo);
    put32(f, 0);
    for (unsigned i = 0; i < nbo; i++) {
        const struct bo *b = &bos[i];
        uint8_t *m = NULL;
        uint32_t pages = 0;
        if (!(b->flags & PANFROST_BO_HEAP)) {
            struct drm_panfrost_mmap_bo mm = { .handle = b->handle };
            if (next_ioctl(fd, DRM_IOCTL_PANFROST_MMAP_BO, &mm))
                die("MMAP_BO");
            m = mmap(NULL, b->bytes, PROT_READ, MAP_SHARED, fd, (off_t)mm.offset);
            if (m == MAP_FAILED)
                die("mmap");
            for (uint64_t at = 0; at < b->bytes; at += PAGE)
                pages += nonzero(m + at);
        }
        put64(f, b->va);
        put64(f, b->bytes);
        put32(f, b->flags);
        put32(f, pages);
        if (m) {
            for (uint64_t at = 0; at < b->bytes; at += PAGE) {
                if (!nonzero(m + at))
                    continue;
                put32(f, (uint32_t)(at / PAGE));
                put32(f, 0);
                put(f, m + at, PAGE);
            }
            munmap(m, b->bytes);
        }
    }
    if (fclose(f))
        die("close");
    fprintf(stderr, "n10cap: submit jc=%llx req=%x bos=%u\n", (unsigned long long)s->jc, s->requirements, nbo);
}

static void forget(uint32_t handle)
{
    for (unsigned i = 0; i < nbo; i++)
        if (bos[i].handle == handle) {
            bos[i] = bos[--nbo];
            return;
        }
}

int ioctl(int fd, unsigned long request, ...)
{
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);

    pthread_mutex_lock(&lock);
    if (!next_ioctl) {
        next_ioctl = (int (*)(int, unsigned long, ...))dlsym(RTLD_NEXT, "ioctl");
        if (!next_ioctl)
            die("dlsym");
    }

    if (request == DRM_IOCTL_PANFROST_GET_PARAM) {
        struct drm_panfrost_get_param *g = arg;
        for (unsigned i = 0; i < sizeof(params) / sizeof(params[0]); i++)
            if (params[i].param == g->param) {
                g->value = params[i].value;
                pthread_mutex_unlock(&lock);
                return 0;
            }
    }
    if (request == DRM_IOCTL_PANFROST_SUBMIT) {
        const char *path = getenv("N10CAP_OUT");
        if (path)
            capture(fd, arg, path);
    }

    int rc = next_ioctl(fd, request, arg);
    int err = errno;
    if (!rc && request == DRM_IOCTL_PANFROST_CREATE_BO) {
        struct drm_panfrost_create_bo *c = arg;
        forget(c->handle);
        if (nbo == BO_CAP)
            die("buffer table");
        if (getenv("N10CAP_LOW")) {             /* the address Mesa is given for the new buffer is ours */
            uint64_t align = c->size >= 0x200000 ? 0x200000 : PAGE;
            uint64_t va = (low_next + align - 1) & ~(align - 1);
            low_next = va + ((c->size + PAGE - 1) & ~(uint64_t)(PAGE - 1));
            c->offset = va;
        }
        bos[nbo++] = (struct bo){ .handle = c->handle, .flags = c->flags, .bytes = c->size, .va = c->offset };
    } else if (!rc && request == DRM_IOCTL_GEM_CLOSE) {
        forget(((const struct drm_gem_close *)arg)->handle);
    }
    pthread_mutex_unlock(&lock);
    errno = err;
    return rc;
}
