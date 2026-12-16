/* Wayland screen capture — wlr-screencopy client side.
 *
 * The DE-as-Wayland-client captures what a compositor shows: bind
 * zwlr_screencopy_manager_v1, ask for a frame (whole output or a
 * region), create a wl_shm buffer in the format the compositor asked
 * for, copy, and read the bytes back — a screenshot/screencast source
 * in ~300 lines, no pipeWire, no external capture stack.
 *
 * Protocol shape (manager v3): the frame object first streams one or
 * more 'buffer' events (v3 negotiates formats; v1 sends exactly one),
 * ends with 'buffer_done' (v3 only), then after our 'copy' request
 * either 'ready' (bytes are in the shm pool) or 'failed'.  Oriel
 * supports the xrgb8888/argb8888 formats every compositor must offer
 * for shm and reports others as unsupported (a DE needing fancy
 * formats can extend the table below).
 *
 * The buffer lives in its own memfd; the returned pixbuf WRAPS that
 * memory (owns=false semantics reversed: the pool object owns it), so
 * oriel_wl_capture_destroy() must run before the pixbuf is used after
 * destruction — the pixbuf outlives the capture only as a dangling
 * view, same discipline as wl_buffer.release.
 */
#include "wl_int.h"
#include "screencopy_protocol.h"

#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <sys/mman.h>

#include "oriel/log.h"
#include "oriel/util.h"

/* One in-flight capture. */
struct oriel_wl_capture {
    oriel_wl_conn *conn;
    struct zwlr_screencopy_manager_v1 *mgr;
    struct zwlr_screencopy_frame_v1 *frame;

    /* Format negotiation state (buffer events). */
    uint32_t fmt_wl;        /* chosen wl_shm format                  */
    int      width, height, stride;
    bool     have_buffer;   /* saw >= 1 buffer event                 */
    bool     buffer_done;   /* v3 end-of-list (or v1 single event)   */
    bool     y_invert;      /* flags event: flip rows on read        */

    /* The shm pool + result. */
    int      fd;
    void    *map;
    size_t   map_len;
    struct wl_shm_pool *pool;
    struct wl_buffer   *buffer;
    oriel_pixel_buffer *pix;    /* wraps 'map'                        */

    /* Completion state. */
    bool     ready;
    bool     failed;
};

/* ---- format table ---------------------------------------------------------- */

/* wl_shm format -> bytes-per-pixel we can convert on read. */
static int fmt_bpp(uint32_t fmt)
{
    switch (fmt) {
    case WL_SHM_FORMAT_ARGB8888:
    case WL_SHM_FORMAT_XRGB8888:
        return 4;
    default:
        return 0;   /* unsupported (YUV etc.) */
    }
}

/* ---- frame listener -------------------------------------------------------- */

static void frame_buffer(void *data, struct zwlr_screencopy_frame_v1 *f,
                         uint32_t format, uint32_t width, uint32_t height,
                         uint32_t stride)
{
    oriel_wl_capture *c = data;
    (void)f;
    /* Keep the FIRST supported format: compositors send their
     * preferred order, and among 4-byte formats any is fine. */
    if (!c->have_buffer && fmt_bpp(format)) {
        c->fmt_wl = format;
        c->width = (int)width;
        c->height = (int)height;
        c->stride = (int)stride;
        c->have_buffer = true;
    }
}

static void frame_flags(void *data, struct zwlr_screencopy_frame_v1 *f,
                        uint32_t flags)
{
    oriel_wl_capture *c = data;
    (void)f;
    c->y_invert = (flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT) != 0;
}

static void frame_ready(void *data, struct zwlr_screencopy_frame_v1 *f,
                        uint32_t hi, uint32_t lo, uint32_t nsec)
{
    oriel_wl_capture *c = data;
    (void)f; (void)hi; (void)lo; (void)nsec;
    c->ready = true;
}

static void frame_failed(void *data, struct zwlr_screencopy_frame_v1 *f)
{
    oriel_wl_capture *c = data;
    (void)f;
    c->failed = true;
}

static void frame_damage(void *data, struct zwlr_screencopy_frame_v1 *f,
                         uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    (void)data; (void)f; (void)x; (void)y; (void)w; (void)h;
    /* One-shot capture wants the full frame; damage is screencast
     * business (copy_with_damage). */
}

static void frame_linux_dmabuf(void *data, struct zwlr_screencopy_frame_v1 *f,
                               uint32_t format, uint32_t width,
                               uint32_t height)
{
    (void)data; (void)f; (void)format; (void)width; (void)height;
    /* dmabuf offers need EGL; shm is the portable path. */
}

static void frame_buffer_done(void *data, struct zwlr_screencopy_frame_v1 *f)
{
    oriel_wl_capture *c = data;
    (void)f;
    c->buffer_done = true;
}

static const zwlr_screencopy_frame_v1_listener frame_listener = {
    .buffer = frame_buffer,
    .flags = frame_flags,
    .ready = frame_ready,
    .failed = frame_failed,
    .damage = frame_damage,
    .linux_dmabuf = frame_linux_dmabuf,
    .buffer_done = frame_buffer_done,
};

/* ---- public API ------------------------------------------------------------ */

bool oriel_wl_capture_supported(oriel_wl_conn *c)
{
    if (!c)
        return false;
    for (size_t i = 0; i < oriel_wl_global_count(c); i++)
        if (strcmp(oriel_wl_global_at(c, i)->iface,
                   "zwlr_screencopy_manager_v1") == 0)
            return true;
    return false;
}

oriel_wl_capture *oriel_wl_capture_begin(oriel_wl_conn *c, int x, int y,
                                         int w, int h)
{
    if (!c || !oriel_wl_capture_supported(c)) {
        oriel_debug("wl-capture: compositor has no zwlr_screencopy_manager_v1");
        return NULL;
    }
    struct zwlr_screencopy_manager_v1 *mgr =
        oriel_wl_bind_versioned(c, "zwlr_screencopy_manager_v1", 3);
    if (!mgr)
        return NULL;

    oriel_wl_capture *cap = oriel_xcalloc(1, sizeof(*cap));
    cap->conn = c;
    cap->mgr = mgr;
    cap->fd = -1;

    /* Bind the first wl_output for a full-output capture; a region
     * capture also targets an output (screencopy has no global coords). */
    void *out = oriel_wl_bind_versioned(c, "wl_output", 1);
    if (!out) {
        oriel_error("wl-capture: no wl_output to capture from");
        zwlr_screencopy_manager_v1_destroy(mgr);
        free(cap);
        return NULL;
    }

    if (w > 0 && h > 0) {
        cap->frame = zwlr_screencopy_manager_v1_capture_output_region(
            mgr, 0, (struct wl_output *)out, x, y, (uint32_t)w,
            (uint32_t)h);
    } else {
        cap->frame = zwlr_screencopy_manager_v1_capture_output(mgr, 0,
                                                        (struct wl_output *)out);
    }
    if (!cap->frame || zwlr_screencopy_frame_v1_add_listener(cap->frame,
                                                     &frame_listener, cap)) {
        oriel_error("wl-capture: frame creation failed");
        zwlr_screencopy_manager_v1_destroy(mgr);
        free(cap);
        return NULL;
    }

    /* Round-trip: collect the buffer events (v3: list + buffer_done). */
    oriel_wl_roundtrip(c);
    if (!cap->have_buffer) {
        oriel_error("wl-capture: compositor sent no buffer event");
        oriel_wl_capture_destroy(cap);
        return NULL;
    }
    return cap;
}

/* The negotiated geometry (valid after begin). */
void oriel_wl_capture_size(const oriel_wl_capture *c, int *w, int *h)
{
    if (w) *w = c ? c->width : 0;
    if (h) *h = c ? c->height : 0;
}

/* The negotiated stride in bytes (valid after begin). */
int oriel_wl_capture_stride(const oriel_wl_capture *c)
{
    return c ? c->stride : 0;
}

/* Complete the capture: create the pool in the negotiated format,
 * request the copy, wait for ready/failed (up to 'timeout_ms'), then
 * convert into the returned pixbuf (BGRA byte order, alpha 0xFF).
 * Y-inverted frames are flipped here.  NULL on failure/timeout. */
oriel_pixel_buffer *oriel_wl_capture_finish(oriel_wl_capture *c,
                                            int timeout_ms)
{
    if (!c || !c->have_buffer)
        return NULL;

    /* Bind wl_shm and create the pool the compositor will write into. */
    struct wl_shm *shm = oriel_wl_bind_versioned(c->conn, "wl_shm", 1);
    if (!shm) {
        oriel_error("wl-capture: compositor has no wl_shm");
        return NULL;
    }
    c->map_len = (size_t)c->stride * (size_t)c->height;
    c->fd = oriel_wl__memfd(c->map_len);
    if (c->fd < 0)
        return NULL;
    c->map = mmap(NULL, c->map_len, PROT_READ | PROT_WRITE, MAP_SHARED,
                  c->fd, 0);
    if (c->map == MAP_FAILED) {
        c->map = NULL;
        oriel_error("wl-capture: mmap failed (%s)", strerror(errno));
        return NULL;
    }
    c->pool = wl_shm_create_pool(shm, c->fd, (int32_t)c->map_len);
    if (!c->pool)
        return NULL;
    c->buffer = wl_shm_pool_create_buffer(c->pool, 0, c->width, c->height,
                                          c->stride, c->fmt_wl);
    if (!c->buffer)
        return NULL;

    /* Copy request + event wait (single poll loop, no nested loops).
     * Flush first: the request sits in the client's outbound buffer
     * until something flushes, and a plain dispatch never does. */
    zwlr_screencopy_frame_v1_copy(c->frame, c->buffer);
    wl_display_flush(c->conn->display);
    int waited = 0;
    while (!c->ready && !c->failed) {
        struct pollfd pfd = { .fd = oriel_wl_fd(c->conn),
                              .events = POLLIN };
        int n = poll(&pfd, 1, 50);
        if (n < 0 && errno != EINTR)
            break;
        waited += 50;
        if (timeout_ms > 0 && waited >= timeout_ms)
            break;
        if (n > 0 && oriel_wl_dispatch(c->conn) < 0)
            break;
    }
    if (!c->ready || c->failed) {
        oriel_error("wl-capture: frame %s",
                    c->failed ? "failed" : "timed out");
        return NULL;
    }

    /* Convert into a fresh pixbuf (the pool memory stays mapped until
     * capture_destroy; the pixbuf is an independent copy, so the DE
     * can hold it forever). */
    oriel_pixel_buffer *out = oriel_pixbuf_new(c->width, c->height);
    if (!out)
        return NULL;
    uint32_t *src_row, *dst_row;
    for (int y = 0; y < c->height; y++) {
        int sy = c->y_invert ? c->height - 1 - y : y;
        src_row = (uint32_t *)((uint8_t *)c->map + (size_t)sy * c->stride);
        dst_row = (uint32_t *)(out->pixels + (size_t)y * out->stride);
        for (int x = 0; x < c->width; x++) {
            uint32_t px = src_row[x];
            /* wl ARGB8888/XRGB8888 are little-endian 0xAARRGGBB in
             * memory; Oriel pixbufs are [R,G,B,X] bytes -> swap. */
            dst_row[x] = ((px & 0x00FF0000) >> 16)   /* R into byte 0 */
                       |  (px & 0x0000FF00)          /* G stays       */
                       | ((px & 0x000000FF) << 16)   /* B into byte 2 */
                       | 0xFF000000;                 /* alpha         */
        }
    }
    oriel_pixbuf_damage_all(out);
    return out;
}

void oriel_wl_capture_destroy(oriel_wl_capture *c)
{
    if (!c)
        return;
    if (c->frame)
        zwlr_screencopy_frame_v1_destroy(c->frame);
    if (c->buffer)
        wl_buffer_destroy(c->buffer);
    if (c->pool)
        wl_shm_pool_destroy(c->pool);
    if (c->map)
        munmap(c->map, c->map_len);
    if (c->fd >= 0)
        close(c->fd);
    if (c->mgr)
        zwlr_screencopy_manager_v1_destroy(c->mgr);
    free(c);
}
