/* wl_shm client buffers + oriel_pixel_buffer interop (v0.3).
 *
 * Each buffer owns its memfd + wl_shm_pool + wl_buffer + mmap.  That is
 * deliberately simpler than a shared growable pool: remapping a shared
 * pool on growth would invalidate every pixbuf the caller still holds,
 * and the handful of windows a bar/panel/lock-screen has do not need
 * the extra bookkeeping.  The pixbuf points straight at the mapping, so
 * the software renderer draws with zero copies and commit sends only
 * the dirty bounding box as wl_surface.damage.
 */
#define _GNU_SOURCE   /* memfd_create */
#include "wl_int.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "oriel/log.h"
#include "oriel/render.h"

struct oriel_wl_shm_buffer {
    oriel_wl_conn      *conn;
    struct wl_shm_pool *shm_pool;
    struct wl_buffer   *wl_buffer;
    oriel_pixel_buffer  pixbuf;
    int   fd;
    int   w, h;
    bool  busy;   /* compositor still reading the last commit */
};

/* wl_buffer.release: safe to draw again. */
static void buffer_release(void *data, struct wl_buffer *b)
{
    oriel_wl_shm_buffer *sb = data;
    ORIEL_UNUSED(b);
    sb->busy = false;
}

/* Shared anonymous-RAM fd of 'len' bytes (memfd, /dev/shm fallback).
 * Used by the window buffers here and by the screencopy capture path
 * (screencopy.c); the fd is CLOEXEC and unlinked.  -1 on failure. */
__attribute__((visibility("hidden"))) int oriel_wl__memfd(size_t len)
{
    int fd = -1;
#ifdef __linux__
    fd = memfd_create("oriel-wl-shm", MFD_CLOEXEC);
#endif
    if (fd < 0) {
        char path[] = "/dev/shm/oriel-wl-XXXXXX";
        fd = mkstemp(path);
        if (fd >= 0)
            unlink(path);
    }
    if (fd < 0)
        return -1;
    /* 0600: memfd defaults to 0777 and the mode is visible through
     * /proc and to other local users -- buffer contents are not their
     * business (roadmap: 'SHM segment mode 0600'). */
    fchmod(fd, 0600);
    if (ftruncate(fd, (off_t)len) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static const struct wl_buffer_listener buffer_listener = {
    .release = buffer_release,
};

oriel_wl_shm_buffer *oriel_wl_shm_buffer_new(oriel_wl_conn *c, int w, int h)
{
    if (!c || w <= 0 || h <= 0) return NULL;
    struct wl_shm *shm = oriel_wl_bind_versioned(c, "wl_shm", 1);
    if (!shm) {
        oriel_warn("wl-shm: compositor has no wl_shm global");
        return NULL;
    }

    oriel_wl_shm_buffer *sb = oriel_xcalloc(1, sizeof(*sb));
    if (!sb) return NULL;
    sb->conn = c;
    sb->w = w;
    sb->h = h;
    sb->fd = -1;
    size_t len = (size_t)w * h * 4;

    /* Same creation path as the screencopy capture: memfd -> mkstemp
     * fallback, mode 0600, unlinked.  This used to hand-roll the
     * fallback with a LITERAL "XXXXXX" filename (O_EXCL can only ever
     * succeed once per machine) and unlink that exact name even when
     * memfd had succeeded -- deleting a concurrent instance's fallback
     * file (audit B2).  It also skipped the fchmod, leaving the shm
     * segment mode 0777 (audit B1: the 0600 fix was only ever applied
     * to the screencopy path). */
    sb->fd = oriel_wl__memfd(len);
    if (sb->fd < 0) {
        oriel_warn("wl-shm: cannot create shm segment");
        free(sb);
        return NULL;
    }
    uint8_t *mem = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED,
                        sb->fd, 0);
    if (mem == MAP_FAILED) {
        oriel_warn("wl-shm: mmap failed (%s)", strerror(errno));
        close(sb->fd);
        free(sb);
        return NULL;
    }

    sb->shm_pool = wl_shm_create_pool(shm, sb->fd, (int32_t)len);
    if (!sb->shm_pool) goto fail;
    sb->wl_buffer = wl_shm_pool_create_buffer(
        sb->shm_pool, 0, w, h, (int32_t)(w * 4), WL_SHM_FORMAT_ARGB8888);
    if (!sb->wl_buffer) goto fail;
    wl_buffer_add_listener(sb->wl_buffer, &buffer_listener, sb);

    sb->pixbuf.width = w;
    sb->pixbuf.height = h;
    sb->pixbuf.stride = (size_t)w * 4;
    sb->pixbuf.pixels = mem;
    oriel_pixbuf_damage_all(&sb->pixbuf);
    return sb;

fail:
    oriel_wl_shm_buffer_destroy(sb);
    return NULL;
}

oriel_pixel_buffer *oriel_wl_shm_pixbuf(oriel_wl_shm_buffer *b)
{
    return b ? &b->pixbuf : NULL;
}

bool oriel_wl_shm_commit(oriel_wl_shm_buffer *b, void *wl_surface)
{
    if (!b || !wl_surface || !b->wl_buffer) return false;
    if (b->pixbuf.width != b->w || b->pixbuf.height != b->h) {
        oriel_warn("wl-shm: commit size mismatch");
        return false;
    }
    struct wl_surface *s = wl_surface;

    wl_surface_attach(s, b->wl_buffer, 0, 0);
    int dx, dy, dw, dh;
    if (oriel_pixbuf_get_damage(&b->pixbuf, &dx, &dy, &dw, &dh))
        wl_surface_damage(s, dx, dy, dw, dh);
    else
        wl_surface_damage(s, 0, 0, b->w, b->h);
    wl_surface_commit(s);
    oriel_pixbuf_damage_clear(&b->pixbuf);
    b->busy = true;
    return true;
}

void oriel_wl_shm_buffer_destroy(oriel_wl_shm_buffer *b)
{
    if (!b) return;
    if (b->wl_buffer)
        wl_buffer_destroy(b->wl_buffer);
    if (b->shm_pool)
        wl_shm_pool_destroy(b->shm_pool);
    if (b->pixbuf.pixels)
        munmap(b->pixbuf.pixels, (size_t)b->w * b->h * 4);
    if (b->fd >= 0)
        close(b->fd);
    free(b);
}
