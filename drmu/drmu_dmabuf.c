#define _GNU_SOURCE
#include "drmu_dmabuf.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <linux/mman.h>
#include <linux/dma-heap.h>
#include <linux/udmabuf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include "drmu.h"
#include "drmu_fmts.h"
#include "drmu_log.h"
#include "drmu_pool.h"

// This is owned by its benv (it is the benv's fn_v and is freed by env_free)
// so all ref counting is done on the benv
struct drmu_dmabuf_env_s {
    drmu_benv_t * benv;  // Back pointer - not a ref
    drmu_env_t * du;
    int fd;
    size_t page_size;
};

// Returns dmabuf fd or -errno on failure
static int buf_udma_alloc(drmu_dmabuf_env_t * const dde, const size_t len)
{
    int err;
    int fd;
    int fd2;
    struct udmabuf_create udc = {
        .memfd = -1,
        .flags = UDMABUF_FLAGS_CLOEXEC,
        .offset = 0,
        .size = len
    };

    if ((fd = memfd_create("drmu-dmabuf", MFD_CLOEXEC | MFD_ALLOW_SEALING)) == -1) {
        err = -errno;
        drmu_debug(dde->du, "%s: Failed to alloc memfd\n", __func__);
        goto fail0;
    }

    if (ftruncate(fd, len) == -1) {
        err = -errno;
        drmu_debug(dde->du, "%s: Failed to resize memfd to %zd\n", __func__, len);
        goto fail_mfd;
    }

    if (fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK) < 0) {
        err = -errno;
        drmu_debug(dde->du, "%s: Failed to seal memfd\n", __func__);
        goto fail_mfd;
    }

    udc.memfd = fd;
    while ((fd2 = ioctl(dde->fd, UDMABUF_CREATE, &udc)) == -1) {
        err = -errno;
        if (err != -EINTR) {
            drmu_debug(dde->du, "%s: Failed udambuf create\n", __func__);
            goto fail_mfd;
        }
    }

    close(fd);
    return fd2;

fail_mfd:
    close(fd);
fail0:
    return err;

}

typedef struct dmabuf_buf_s {
    drmu_env_t * du;
    int fd;
} dmabuf_buf_t;

static inline size_t
dmabuf_pitch(const unsigned int width, const unsigned int bpp)
{
    return (size_t)width * ((bpp + 7) / 8);
}

// Buffer length rounded up to a page
static inline size_t
dmabuf_len(const drmu_dmabuf_env_t * const dde, const size_t pitch, const unsigned int height)
{
    return (pitch * height + dde->page_size - 1) & ~(dde->page_size - 1);
}

// Wrap a newly allocated dmabuf fd
// Takes ownership of fd - closes it on failure
static void *
dmabuf_buf_new(drmu_dmabuf_env_t * const dde, const int fd, const size_t pitch, const size_t len,
               unsigned int * const pPitch, size_t * const pSize)
{
    dmabuf_buf_t * const abuf = calloc(1, sizeof(*abuf));

    if (abuf == NULL) {
        close(fd);
        return NULL;
    }

    abuf->du = dde->du;
    abuf->fd = fd;

    *pPitch = (unsigned int)pitch;
    *pSize  = len;
    return abuf;
}

static void *
dma_heap_alloc_buf(void * env, unsigned int bpp, unsigned int * pWidth, unsigned int * pHeight,
                   unsigned int * pPitch, size_t * pSize)
{
    drmu_dmabuf_env_t * const dde = env;
    const size_t pitch = dmabuf_pitch(*pWidth, bpp);
    struct dma_heap_allocation_data data = {
        .len = dmabuf_len(dde, pitch, *pHeight),
        .fd = 0,
        .fd_flags = O_RDWR | O_CLOEXEC,
        .heap_flags = 0
    };

    while (ioctl(dde->fd, DMA_HEAP_IOCTL_ALLOC, &data)) {
        const int err = errno;
        if (err == EINTR)
            continue;
        drmu_err(dde->du, "Failed to alloc %" PRIu64 " from dma-heap(fd=%d): %d (%s)",
                (uint64_t)data.len, dde->fd, err, strerror(err));
        return NULL;
    }

    return dmabuf_buf_new(dde, data.fd, pitch, (size_t)data.len, pPitch, pSize);
}

static void *
udmabuf_alloc_buf(void * env, unsigned int bpp, unsigned int * pWidth, unsigned int * pHeight,
                  unsigned int * pPitch, size_t * pSize)
{
    drmu_dmabuf_env_t * const dde = env;
    const size_t pitch = dmabuf_pitch(*pWidth, bpp);
    const size_t len = dmabuf_len(dde, pitch, *pHeight);
    const int fd = buf_udma_alloc(dde, len);

    if (fd < 0) {
        drmu_err(dde->du, "Failed to alloc %zd from udmabuf(fd=%d): %d (%s)",
                 len, dde->fd, -fd, strerror(-fd));
        return NULL;
    }

    return dmabuf_buf_new(dde, fd, pitch, len, pPitch, pSize);
}

static void *
dmabuf_buf_mmap(void * v, size_t size)
{
    dmabuf_buf_t * const abuf = v;
    void * const map_ptr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
                                abuf->fd, 0);

    if (map_ptr == MAP_FAILED) {
        drmu_err(abuf->du, "%s: mmap failed (size=%zd, fd=%d): %s", __func__,
                 size, abuf->fd, strerror(errno));
        return NULL;
    }
    return map_ptr;
}

static drmu_bo_t *
dmabuf_buf_bo(void * v)
{
    dmabuf_buf_t * const abuf = v;
    drmu_bo_t * const bo = drmu_bo_new_fd(abuf->du, abuf->fd);

    if (bo == NULL)
        drmu_err(abuf->du, "%s: Failed to allocate BO", __func__);
    return bo;
}

static int
dmabuf_buf_fd(void * v)
{
    dmabuf_buf_t * const abuf = v;
    return abuf->fd;
}

// The fd passed in is only valid if someone has asked for it so use the one
// we own
static int
dmabuf_buf_sync(void * v, int fd, void * map, size_t size, unsigned int flags)
{
    dmabuf_buf_t * const abuf = v;
    (void)fd;
    return drmu_benv_sync_fd(v, abuf->fd, map, size, flags);
}

static void
dmabuf_buf_free(void * v)
{
    dmabuf_buf_t * const abuf = v;
    close(abuf->fd);
    free(abuf);
}

static void
dmabuf_env_free(void * v)
{
    drmu_dmabuf_env_t * const dde = v;

    drmu_env_unref(&dde->du);
    if (dde->fd != -1)
        close(dde->fd);
    free(dde);
}

static const drmu_fb_alloc_fns_t dma_heap_alloc_fns = {
    .alloc_buf = dma_heap_alloc_buf,
    .buf_mmap  = dmabuf_buf_mmap,
    .buf_bo    = dmabuf_buf_bo,
    .buf_fd    = dmabuf_buf_fd,
    .sync      = dmabuf_buf_sync,
    .rel_mmap  = drmu_benv_rel_mmap_unmap,
    .rel_bo    = drmu_benv_rel_bo_unref,
    .rel_fd    = drmu_benv_rel_fd_nop,  // fd owned by the buf, closed in buf_free
    .buf_free  = dmabuf_buf_free,
    .env_free  = dmabuf_env_free,
};

static const drmu_fb_alloc_fns_t udmabuf_alloc_fns = {
    .alloc_buf = udmabuf_alloc_buf,
    .buf_mmap  = dmabuf_buf_mmap,
    .buf_bo    = dmabuf_buf_bo,
    .buf_fd    = dmabuf_buf_fd,
    .sync      = dmabuf_buf_sync,
    .rel_mmap  = drmu_benv_rel_mmap_unmap,
    .rel_bo    = drmu_benv_rel_bo_unref,
    .rel_fd    = drmu_benv_rel_fd_nop,  // fd owned by the buf, closed in buf_free
    .buf_free  = dmabuf_buf_free,
    .env_free  = dmabuf_env_free,
};

drmu_fb_t *
drmu_fb_new_dmabuf_mod(drmu_dmabuf_env_t * const dde, const uint32_t w, const uint32_t h, const uint32_t format, const uint64_t mod)
{
    return drmu_fb_new_alloc_multi(dde->du, dde->benv, w, h, format, mod, 0);
}

drmu_dmabuf_env_t *
drmu_dmabuf_env_ref(drmu_dmabuf_env_t * const dde)
{
    drmu_benv_ref(dde->benv);
    return dde;
}

void drmu_dmabuf_env_unref(drmu_dmabuf_env_t ** const ppdde)
{
    drmu_dmabuf_env_t * const dde = *ppdde;
    if (dde == NULL)
        return;
    *ppdde = NULL;

    // Use a local copy as benv_unref NULLs its arg and dde->benv must stay
    // valid for other ref holders. dde is freed by env_free on last unref.
    {
        drmu_benv_t * benv = dde->benv;
        drmu_benv_unref(&benv);
    }
}

// Takes ownership of fd - closes it on failure
static drmu_dmabuf_env_t *
dmabuf_env_new(struct drmu_env_s * const du, const int fd, const drmu_fb_alloc_fns_t * const fns)
{
    drmu_dmabuf_env_t * dde;

    if (fd == -1)
        return NULL;

    if ((dde = calloc(1, sizeof(*dde))) == NULL) {
        close(fd);
        return NULL;
    }
    dde->du = drmu_env_ref(du);
    dde->fd = fd;
    dde->page_size = (size_t)sysconf(_SC_PAGE_SIZE);

    if ((dde->benv = drmu_benv_new(du, fns, dde)) == NULL) {
        dmabuf_env_free(dde);
        return NULL;
    }

    return dde;
}

drmu_dmabuf_env_t *
drmu_dmabuf_env_new_fd(struct drmu_env_s * const du, const int fd)
{
    return dmabuf_env_new(du, fd, &dma_heap_alloc_fns);
}

drmu_dmabuf_env_t *
drmu_dmabuf_env_new_udmabuf(struct drmu_env_s * const du)
{
    int fd;

    while ((fd = open("/dev/udmabuf", O_RDWR | __O_CLOEXEC)) == -1 &&
           errno == EINTR)
        /* Loop */;

    if (fd == -1) {
        drmu_err(du, "Failed to open udmabuf: %s", strerror(errno));
        return NULL;
    }

    return dmabuf_env_new(du, fd, &udmabuf_alloc_fns);
}

drmu_dmabuf_env_t *
drmu_dmabuf_env_new_video(struct drmu_env_s * const du)
{
    static const char * const names[] = {
        "/dev/dma_heap/vidbuf_cached",
        "/dev/dma_heap/linux,cma",
        "/dev/dma_heap/reserved",
        NULL
    };
    const char * const * pfname;

    for (pfname = names; *pfname != NULL; ++pfname) {
        const int fd = open(*pfname, O_RDWR | O_CLOEXEC);
        drmu_dmabuf_env_t * const dde = drmu_dmabuf_env_new_fd(du, fd);
        if (dde != NULL)
            return dde;
    }
    return NULL;
}

static drmu_fb_t *
pool_dmabuf_alloc_cb(void * const v, const uint32_t w, const uint32_t h, const uint32_t format, const uint64_t mod)
{
    return drmu_fb_new_dmabuf_mod(v, w, h, format, mod);
}

static void
pool_dmabuf_on_delete_cb(void * const v)
{
    drmu_dmabuf_env_t * dde = v;
    drmu_dmabuf_env_unref(&dde);
}

drmu_pool_t *
drmu_pool_new_dmabuf(drmu_dmabuf_env_t * dde, unsigned int total_fbs_max)
{
    static const drmu_pool_callback_fns_t fns = {
        .alloc_fn = pool_dmabuf_alloc_cb,
        .on_delete_fn = pool_dmabuf_on_delete_cb,
        .try_reuse_fn = drmu_fb_try_reuse,
    };
    if (dde == NULL)
        return NULL;
    return drmu_pool_new_alloc(dde->du, total_fbs_max,
                               &fns, drmu_dmabuf_env_ref(dde));
}

