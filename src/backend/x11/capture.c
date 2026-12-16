/* X11 screen capture — the library API behind screenshot tools.
 *
 * oriel_x11_capture() grabs a region of the root (or any drawable)
 * into an oriel_pixel_buffer via XGetImage.  The MIT-SHM fast path is
 * deliberately NOT used: XShmGetImage cannot read from the root of a
 * server we did not create the segment for in the general case, and
 * one-shot captures are not hot paths — correctness and portability
 * (Xvfb, Xephyr, remote displays) win.  Big captures are split into
 * horizontal bands so a slow reader cannot wedge the server's grab of
 * one giant request (also keeps allocations bounded on 32-bit builds).
 *
 * Pixel conversion follows the image's own masks (red/green/blue_mask
 * + shifts), not assumptions about the visual — works on 24/32-bit
 * depths, direct and TrueColor visuals alike.
 */
#include "x11_int.h"

#include <string.h>

#include "oriel/log.h"
#include "oriel/util.h"

/* Rows per XGetImage band.  128 rows of a 4K-wide 32-bit screen is a
 * 2 MiB request — well inside the big-request limit, small enough to
 * allocate and free cheaply. */
#define CAPTURE_BAND_ROWS 128

/* Extract 'mask' shifts so (px & mask) >> shift is the 8-bit channel. */
static void mask_shift(unsigned long mask, unsigned long *shift,
                       unsigned long *bits)
{
    *shift = 0;
    *bits = 0;
    if (!mask)
        return;
    while (!(mask & 1)) {
        mask >>= 1;
        (*shift)++;
    }
    while (mask & 1) {
        mask >>= 1;
        (*bits)++;
    }
}

oriel_pixel_buffer *oriel_x11_capture(oriel_x11 *x, XID drawable,
                                      int sx, int sy, int w, int h)
{
    if (!x || !x->dpy || w <= 0 || h <= 0)
        return NULL;

    oriel_pixel_buffer *out = oriel_pixbuf_new(w, h);
    if (!out)
        return NULL;

    /* Whole-image metadata probe first: one 1x1 image tells us the
     * masks, the byte order and the depth of the drawable. */
    XImage *probe = XGetImage(x->dpy, drawable, sx, sy, 1, 1, AllPlanes,
                              ZPixmap);
    if (!probe) {
        oriel_error("capture: cannot read drawable 0x%lx",
                    (unsigned long)drawable);
        oriel_pixbuf_destroy(out);
        return NULL;
    }
    int depth = probe->depth;
    unsigned long rm = probe->red_mask, gm = probe->green_mask,
                  bm = probe->blue_mask;
    int bitmap_unit = probe->bitmap_unit;
    XDestroyImage(probe);
    if (bitmap_unit != 32 || (depth != 24 && depth != 32)) {
        oriel_error("capture: unsupported depth %d / unit %d "
                    "(need 24/32-bit TrueColor)", depth, bitmap_unit);
        oriel_pixbuf_destroy(out);
        return NULL;
    }
    unsigned long rs, rbits, gs, gbits, bs, bbits;
    mask_shift(rm, &rs, &rbits);
    mask_shift(gm, &gs, &gbits);
    mask_shift(bm, &bs, &bbits);
    /* Scale channel to 8 bits when the visual gives fewer (15/16bpp
     * TrueColor): replicate the high bits into the low ones. */
    unsigned long rrep = rbits < 8 ? (8 - rbits) : 0;
    unsigned long grep = gbits < 8 ? (8 - gbits) : 0;
    unsigned long brep = bbits < 8 ? (8 - bbits) : 0;

    for (int y0 = 0; y0 < h; y0 += CAPTURE_BAND_ROWS) {
        int bh = ORIEL_MIN(CAPTURE_BAND_ROWS, h - y0);
        XImage *img = XGetImage(x->dpy, drawable, sx, sy + y0,
                                (unsigned)w, (unsigned)bh, AllPlanes,
                                ZPixmap);
        if (!img) {
            oriel_error("capture: band read failed at y=%d", y0);
            oriel_pixbuf_destroy(out);
            return NULL;
        }
        for (int ry = 0; ry < bh; ry++) {
            uint32_t *line =
                (uint32_t *)(img->data +
                             (size_t)ry * img->bytes_per_line);
            uint8_t *dst = out->pixels +
                           (size_t)(y0 + ry) * out->stride;
            for (int rx = 0; rx < w; rx++) {
                uint32_t px = line[rx];
                uint32_t r = (px & rm) >> rs;
                uint32_t g = (px & gm) >> gs;
                uint32_t b = (px & bm) >> bs;
                if (rrep) r = (r << rrep) | (r >> (2 * rbits - 8));
                if (grep) g = (g << grep) | (g >> (2 * gbits - 8));
                if (brep) b = (b << brep) | (b >> (2 * bbits - 8));
                /* pixbuf layout: [R,G,B,X] little-endian byte order. */
                dst[rx * 4 + 0] = (uint8_t)r;
                dst[rx * 4 + 1] = (uint8_t)g;
                dst[rx * 4 + 2] = (uint8_t)b;
                dst[rx * 4 + 3] = 0xFF;
            }
        }
        XDestroyImage(img);
    }
    oriel_pixbuf_damage_all(out);
    return out;
}

/* Convenience: the whole root of the backend's screen. */
oriel_pixel_buffer *oriel_x11_capture_screen(oriel_x11 *x)
{
    if (!x || !x->dpy)
        return NULL;
    return oriel_x11_capture(x, x->root, 0, 0,
                             DisplayWidth(x->dpy, x->screen),
                             DisplayHeight(x->dpy, x->screen));
}

/* Convenience: a window's extents (its geometry via XGetGeometry). */
oriel_pixel_buffer *oriel_x11_capture_window(oriel_x11 *x, XID window,
                                             bool with_frame)
{
    if (!x || !x->dpy || !window)
        return NULL;
    Window root_ret;
    int wx, wy;
    unsigned ww, wh, bw, depth;
    if (!XGetGeometry(x->dpy, window, &root_ret, &wx, &wy, &ww, &wh,
                      &bw, &depth))
        return NULL;
    Window child;
    int rx, ry;
    /* Geometry is parent-relative; translate to root coordinates unless
     * the caller wants the frame origin (== window's own coordinates
     * when 'window' IS the frame). */
    if (!XTranslateCoordinates(x->dpy, window, x->root, 0, 0,
                               &rx, &ry, &child))
        return NULL;
    if (with_frame) {
        /* Include the border width on each side. */
        rx -= (int)bw;
        ry -= (int)bw;
        ww += 2 * bw;
        wh += 2 * bw;
    }
    return oriel_x11_capture(x, x->root, rx, ry, (int)ww, (int)wh);
}

/* --- per-output gamma (RandR) ---------------------------------------------- */

/* The gamma symbols are runtime-resolved like every other RandR entry
 * point (see dyn.c); when RandR is missing the API degrades to
 * "size 0, get/set = false".  The server owns the ramp length
 * (XRRGetCrtcGammaSize, typically 256); Oriel's API takes the ramps as
 * plain uint16_t arrays and converts length on the fly, so a DE never
 * cares whether the server wants 256 or 1024 entries. */

/* Find the RRCrtc driving 'output_id' (0 = not found). */
static RRCrtc crtc_of_output(const oriel_x11 *x, uint32_t output_id,
                             XRRScreenResources **res_out)
{
    if (!g_oriel_dyn.XRRGetScreenResources || !g_oriel_dyn.XRRGetOutputInfo)
        return 0;
    XRRScreenResources *res =
        g_oriel_dyn.XRRGetScreenResources(x->dpy, x->root);
    if (!res)
        return 0;
    RRCrtc crtc = 0;
    for (int i = 0; i < res->noutput && !crtc; i++) {
        XRROutputInfo *out = g_oriel_dyn.XRRGetOutputInfo(x->dpy, res,
                                                          res->outputs[i]);
        if (!out)
            continue;
        if ((uint32_t)res->outputs[i] == output_id && out->crtc)
            crtc = out->crtc;
        g_oriel_dyn.XRRFreeOutputInfo(out);
    }
    if (!crtc) {
        g_oriel_dyn.XRRFreeScreenResources(res);
        return 0;
    }
    *res_out = res;
    return crtc;
}

int oriel_x11_output_gamma_size(const oriel_x11 *x, uint32_t output_id)
{
    if (!x || !x->dpy || !g_oriel_dyn.XRRGetCrtcGammaSize)
        return 0;
    XRRScreenResources *res = NULL;
    RRCrtc crtc = crtc_of_output(x, output_id, &res);
    if (!crtc)
        return 0;
    int size = g_oriel_dyn.XRRGetCrtcGammaSize(x->dpy, crtc);
    g_oriel_dyn.XRRFreeScreenResources(res);
    return size;
}

/* Linear resample: src (n_in values) -> dst (n_out values).  Either
 * length may be anything >= 1; nearest-index keeps it simple and
 * monotonic (gamma ramps are smooth, the error is sub-LSB). */
static void ramp_resample(const uint16_t *src, int n_in,
                          uint16_t *dst, int n_out)
{
    for (int i = 0; i < n_out; i++) {
        int j = (int)((int64_t)i * n_in / n_out);
        if (j >= n_in)
            j = n_in - 1;
        dst[i] = src[j];
    }
}

bool oriel_x11_output_get_gamma(const oriel_x11 *x, uint32_t output_id,
                                uint16_t *red, uint16_t *green,
                                uint16_t *blue, int n)
{
    if (!x || !x->dpy || !red || !green || !blue || n <= 0)
        return false;
    if (!g_oriel_dyn.XRRGetCrtcGamma)
        return false;
    XRRScreenResources *res = NULL;
    RRCrtc crtc = crtc_of_output(x, output_id, &res);
    if (!crtc)
        return false;
    bool ok = false;
    XRRCrtcGamma *g = g_oriel_dyn.XRRGetCrtcGamma(x->dpy, crtc);
    if (g) {
        int srv = g_oriel_dyn.XRRGetCrtcGammaSize
                  ? g_oriel_dyn.XRRGetCrtcGammaSize(x->dpy, crtc) : n;
        if (srv <= 0)
            srv = n;
        ramp_resample(g->red, srv, red, n);
        ramp_resample(g->green, srv, green, n);
        ramp_resample(g->blue, srv, blue, n);
        g_oriel_dyn.XRRFreeGamma(g);
        ok = true;
    }
    g_oriel_dyn.XRRFreeScreenResources(res);
    return ok;
}

bool oriel_x11_output_set_gamma(const oriel_x11 *x, uint32_t output_id,
                                const uint16_t *red, const uint16_t *green,
                                const uint16_t *blue, int n)
{
    if (!x || !x->dpy || !red || !green || !blue || n <= 0)
        return false;
    if (!g_oriel_dyn.XRRSetCrtcGamma || !g_oriel_dyn.XRRAllocGamma)
        return false;
    XRRScreenResources *res = NULL;
    RRCrtc crtc = crtc_of_output(x, output_id, &res);
    if (!crtc)
        return false;
    bool ok = false;
    int srv = g_oriel_dyn.XRRGetCrtcGammaSize
              ? g_oriel_dyn.XRRGetCrtcGammaSize(x->dpy, crtc) : n;
    if (srv <= 0)
        srv = n;
    XRRCrtcGamma *g = g_oriel_dyn.XRRAllocGamma(srv);
    if (g) {
        ramp_resample(red, n, g->red, srv);
        ramp_resample(green, n, g->green, srv);
        ramp_resample(blue, n, g->blue, srv);
        g_oriel_dyn.XRRSetCrtcGamma(x->dpy, crtc, g);
        g_oriel_dyn.XRRFreeGamma(g);
        ok = true;
    }
    g_oriel_dyn.XRRFreeScreenResources(res);
    return ok;
}

/* --- temperature/gamma helpers ---------------------------------------------- */

/* Build a gamma ramp warmed/cooled by 'temp_k' relative to 6500K
 * (neutral).  The same shape sct uses: a smooth quadratic blend of
 * red/blue tints; brightness 1.0 = full scale, 0 = black. */
void oriel_gamma_temperature(uint16_t *red, uint16_t *green,
                             uint16_t *blue, int n, int temp_k,
                             float brightness)
{
    if (!red || !green || !blue || n <= 0)
        return;
    if (temp_k <= 0)
        temp_k = 6500;
    temp_k = ORIEL_CLAMP(temp_k, 1000, 10000);
    if (brightness < 0.0f)
        brightness = 0.0f;
    if (brightness > 1.0f)
        brightness = 1.0f;

    float r = 1.0f, b = 1.0f;
    if (temp_k < 6500) {
        float t = (6500.0f - (float)temp_k) / 5500.0f;   /* 0..1 */
        b = 1.0f - 0.60f * t * t;
    } else {
        float t = ((float)temp_k - 6500.0f) / 3500.0f;   /* 0..1 */
        r = 1.0f - 0.12f * t * t;
        b = 1.0f + 0.08f * t * t;
        if (b > 1.0f)
            b = 1.0f;
    }
    for (int i = 0; i < n; i++) {
        float v = (float)i / (float)(n - 1);
        float rr = v * r * brightness;
        float gg = v * brightness;
        float bb = v * b * brightness;
        if (rr > 1.0f) rr = 1.0f;
        if (gg > 1.0f) gg = 1.0f;
        if (bb > 1.0f) bb = 1.0f;
        red[i]   = (uint16_t)(rr * 65535.0f + 0.5f);
        green[i] = (uint16_t)(gg * 65535.0f + 0.5f);
        blue[i]  = (uint16_t)(bb * 65535.0f + 0.5f);
    }
}

/* --- ICC profile hooks ------------------------------------------------------- */

/* The _ICC_PROFILE property dance: the root window carries the profile
 * blob (per the ICC-in-X convention, CARDINAL/8) and DEs watch it via
 * PropertyNotify.  Oriel reads/writes the blob and bumps the version
 * marker on writes; no lcms2 dependency — the DE parses the profile,
 * Oriel moves it. */

size_t oriel_x11_icc_get(const oriel_x11 *x, uint8_t *buf, size_t cap)
{
    if (!x || !x->dpy)
        return 0;
    Atom prop = XInternAtom(x->dpy, "_ICC_PROFILE", False);
    Atom type;
    int fmt;
    unsigned long items, bytes;
    unsigned char *data = NULL;
    if (XGetWindowProperty(x->dpy, x->root, prop, 0, 1 << 20, False,
                           XA_CARDINAL, &type, &fmt, &items, &bytes,
                           &data) != Success || !data) {
        if (data)
            XFree(data);
        return 0;
    }
    size_t n = items;   /* format 8: one item per byte */
    if (buf && cap) {
        size_t copy = n < cap ? n : cap;
        memcpy(buf, data, copy);
    }
    XFree(data);
    return n;
}

bool oriel_x11_icc_set(const oriel_x11 *x, const uint8_t *buf, size_t len)
{
    if (!x || !x->dpy || !buf || !len)
        return false;
    Atom prop = XInternAtom(x->dpy, "_ICC_PROFILE", False);
    XChangeProperty(x->dpy, x->root, prop, XA_CARDINAL, 8,
                    PropModeReplace, buf, (int)len);
    /* Bump the version marker so watchers see a change. */
    Atom ver = XInternAtom(x->dpy, "_ICC_PROFILE_IN_X_VERSION", False);
    unsigned char one = 1;
    XChangeProperty(x->dpy, x->root, ver, XA_CARDINAL, 8, PropModeReplace,
                    &one, 1);
    XFlush(x->dpy);
    return true;
}
