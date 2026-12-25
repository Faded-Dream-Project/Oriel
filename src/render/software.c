/* Software rasterizer — see include/oriel/render.h.
 *
 * All routines are clip-safe and free of allocation in steady state.
 * Pixel format: 32bpp, bytes [R,G,B,X] in memory (X default byte order
 * little-endian => native uint32 = 0xXXBBGGRR).  oriel_color packs as
 * 0xAABBGGRR matching that, so a whole-pixel copy is a plain uint32 move.
 */
#include "oriel/render.h"

#include <stdlib.h>
#include <string.h>

#include "oriel/util.h"

/* ---- pixbuf lifecycle ---------------------------------------------------- */

/* ---- damage tracking ---------------------------------------------------- */

void oriel_pixbuf_damage_rect(oriel_pixel_buffer *b, int x, int y, int w, int h)
{
    if (!b || w <= 0 || h <= 0) return;
    int x1 = x < 0 ? 0 : x;
    int y1 = y < 0 ? 0 : y;
    int x2 = x + w > b->width ? b->width : x + w;
    int y2 = y + h > b->height ? b->height : y + h;
    if (x2 <= x1 || y2 <= y1) return;
    if (b->damage_full) return;   /* already fully dirty */
    if (b->damage_x2 > b->damage_x1 || b->damage_y2 > b->damage_y1) {
        /* merge into the existing box */
        if (x1 < b->damage_x1) b->damage_x1 = x1;
        if (y1 < b->damage_y1) b->damage_y1 = y1;
        if (x2 > b->damage_x2) b->damage_x2 = x2;
        if (y2 > b->damage_y2) b->damage_y2 = y2;
    } else {
        b->damage_x1 = x1;
        b->damage_y1 = y1;
        b->damage_x2 = x2;
        b->damage_y2 = y2;
    }
}

bool oriel_pixbuf_get_damage(const oriel_pixel_buffer *b,
                             int *x, int *y, int *w, int *h)
{
    if (!b) return false;
    if (b->damage_full) {
        if (x) *x = 0;
        if (y) *y = 0;
        if (w) *w = b->width;
        if (h) *h = b->height;
        return true;
    }
    if (b->damage_x2 <= b->damage_x1 || b->damage_y2 <= b->damage_y1)
        return false;
    if (x) *x = b->damage_x1;
    if (y) *y = b->damage_y1;
    if (w) *w = b->damage_x2 - b->damage_x1;
    if (h) *h = b->damage_y2 - b->damage_y1;
    return true;
}

void oriel_pixbuf_damage_clear(oriel_pixel_buffer *b)
{
    if (!b) return;
    b->damage_full = false;
    b->damage_x1 = b->damage_y1 = 0;
    b->damage_x2 = b->damage_y2 = 0;
}

void oriel_pixbuf_damage_all(oriel_pixel_buffer *b)
{
    if (!b) return;
    b->damage_full = true;
    b->damage_x1 = b->damage_y1 = 0;
    b->damage_x2 = b->damage_y2 = 0;
}

oriel_pixel_buffer *oriel_pixbuf_new(int w, int h)
{
    /* §1.5 (error returns): the pixel buffer is caller-sized -- the
     * allocation is CHECKED, a too-large (or overflowing) request
     * returns NULL instead of aborting the process. */
    if (w <= 0 || h <= 0)
        return NULL;
    size_t stride = (size_t)w * 4;
    if ((size_t)h > SIZE_MAX / (stride ? stride : 1))
        return NULL;   /* would overflow size_t */
    oriel_pixel_buffer *b = calloc(1, sizeof(*b));
    if (!b) return NULL;
    b->pixels = malloc(stride * (size_t)h);
    if (!b->pixels) {
        free(b);
        return NULL;
    }
    b->width = w;
    b->height = h;
    b->stride = stride;
    b->owns = true;
    oriel_pixbuf_damage_all(b);   /* new buffers render fully first frame */
    return b;
}

oriel_pixel_buffer *oriel_pixbuf_wrap(void *mem, int w, int h, size_t stride)
{
    if (!mem || w <= 0 || h <= 0)
        return NULL;
    oriel_pixel_buffer *b = oriel_xcalloc(1, sizeof(*b));
    b->width = w;
    b->height = h;
    b->stride = stride ? stride : (size_t)w * 4;
    b->pixels = mem;
    b->owns = false;
    return b;
}

void oriel_pixbuf_destroy(oriel_pixel_buffer *b)
{
    if (!b) return;
    if (b->owns)
        free(b->pixels);
    free(b);
}

/* ---- fills ----------------------------------------------------------------- */

void oriel_clear(oriel_pixel_buffer *b, oriel_color c)
{
    oriel_pixbuf_damage_all(b);
    if (!b) return;
    /* Fast path: whole rows are uniform. */
    if (b->stride == (size_t)b->width * 4) {
        uint32_t *p = (uint32_t *)b->pixels;
        size_t n = (size_t)b->width * (size_t)b->height;
        for (size_t i = 0; i < n; i++)
            p[i] = c;
    } else {
        uint32_t *row = (uint32_t *)b->pixels;
        for (int y = 0; y < b->height; y++) {
            for (int x = 0; x < b->width; x++)
                row[x] = c;
            row = (uint32_t *)((char *)row + b->stride);
        }
    }
}

/* Clip (x,y,w,h) to the buffer; returns false when fully outside. */
static bool clip_rect(const oriel_pixel_buffer *b, int *x, int *y,
                      int *w, int *h)
{
    if (!b || *w <= 0 || *h <= 0) return false;
    if (*x < 0) { *w += *x; *x = 0; }
    if (*y < 0) { *h += *y; *y = 0; }
    if (*x + *w > b->width)  *w = b->width - *x;
    if (*y + *h > b->height) *h = b->height - *y;
    return *w > 0 && *h > 0;
}

void oriel_fill_rect(oriel_pixel_buffer *b, oriel_color c, int x, int y, int w, int h)
{
    oriel_pixbuf_damage_rect(b, x, y, w, h);
    if (!clip_rect(b, &x, &y, &w, &h)) return;
    uint32_t *row = (uint32_t *)(b->pixels + (size_t)y * b->stride);
    for (int yy = 0; yy < h; yy++) {
        uint32_t *p = row + x;
        for (int xx = 0; xx < w; xx++)
            p[xx] = c;
        row = (uint32_t *)((char *)row + b->stride);
    }
}

void oriel_fill_rect_inset(oriel_pixel_buffer *b, oriel_color c, int x, int y,
                           int w, int h, int inset)
{
    oriel_fill_rect(b, c, x + inset, y + inset,
                    w - 2 * inset, h - 2 * inset);
}

void oriel_draw_hline(oriel_pixel_buffer *b, oriel_color c, int x1, int x2, int y)
{
    /* every drawing operation records damage (roadmap) */
    if (x1 > x2) { int t = x1; x1 = x2; x2 = t; }
    oriel_pixbuf_damage_rect(b, x1, y, x2 - x1 + 1, 1);
    if (y < 0 || y >= b->height) return;
    if (x1 > x2) { int t = x1; x1 = x2; x2 = t; }
    x1 = ORIEL_MAX(x1, 0);
    x2 = ORIEL_MIN(x2, b->width - 1);
    uint32_t *row = (uint32_t *)(b->pixels + (size_t)y * b->stride);
    for (int x = x1; x <= x2; x++)
        row[x] = c;
}

void oriel_draw_vline(oriel_pixel_buffer *b, oriel_color c, int x, int y1, int y2)
{
    if (y1 > y2) { int t = y1; y1 = y2; y2 = t; }
    oriel_pixbuf_damage_rect(b, x, y1, 1, y2 - y1 + 1);
    if (x < 0 || x >= b->width) return;
    if (y1 > y2) { int t = y1; y1 = y2; y2 = t; }
    y1 = ORIEL_MAX(y1, 0);
    y2 = ORIEL_MIN(y2, b->height - 1);
    uint32_t *p = (uint32_t *)(b->pixels + (size_t)y1 * b->stride + (size_t)x * 4);
    for (int y = y1; y <= y2; y++) {
        *p = c;
        p = (uint32_t *)((char *)p + b->stride);
    }
}

/* ---- gradient ---------------------------------------------------------------- */

void oriel_fill_rect_gradient_v(oriel_pixel_buffer *b, oriel_color top,
                                oriel_color bottom, int x, int y, int w, int h)
{
    if (!clip_rect(b, &x, &y, &w, &h)) return;
    oriel_pixbuf_damage_rect(b, x, y, w, h);
    uint32_t tr = top & 0xff, tg = (top >> 8) & 0xff, tb = (top >> 16) & 0xff;
    /* Signed interpolation: the channel difference may be negative
     * (top brighter than bottom), and the old unsigned arithmetic
     * underflowed there -- descending gradients came out as garbage. */
    int32_t dr = (int32_t)(bottom & 0xff) - (int32_t)tr;
    int32_t dg = (int32_t)((bottom >> 8) & 0xff) - (int32_t)tg;
    int32_t db = (int32_t)((bottom >> 16) & 0xff) - (int32_t)tb;
    for (int yy = 0; yy < h; yy++) {
        int tnum = h > 1 ? yy : 0;
        int tden = h > 1 ? h - 1 : 1;
        uint32_t r = (uint32_t)((int32_t)tr + (dr * tnum) / tden);
        uint32_t g = (uint32_t)((int32_t)tg + (dg * tnum) / tden);
        uint32_t bl = (uint32_t)((int32_t)tb + (db * tnum) / tden);
        oriel_color c = (bl << 16) | (g << 8) | r;
        uint32_t *row = (uint32_t *)(b->pixels + (size_t)(y + yy) * b->stride);
        for (int xx = 0; xx < w; xx++)
            row[x + xx] = c;
    }
}

/* ---- blits -------------------------------------------------------------------- */

/* Destination clip window for a blit. */
static bool blit_clip(oriel_pixel_buffer *dst, const oriel_pixel_buffer *src,
                      int dx, int dy, int *sx0, int *sy0, int *sw, int *sh)
{
    int w = src->width, h = src->height;
    if (dx < 0) { w += dx; *sx0 = -dx; dx = 0; } else *sx0 = 0;
    if (dy < 0) { h += dy; *sy0 = -dy; dy = 0; } else *sy0 = 0;
    if (dx + w > dst->width)  w = dst->width - dx;
    if (dy + h > dst->height) h = dst->height - dy;
    *sw = w;
    *sh = h;
    return w > 0 && h > 0;
}

void oriel_blit(oriel_pixel_buffer *dst, const oriel_pixel_buffer *src,
               int dx, int dy)
{
    if (!dst || !src) return;
    int sx0, sy0, w, h;
    if (!blit_clip(dst, src, dx, dy, &sx0, &sy0, &w, &h)) return;
    oriel_pixbuf_damage_rect(dst, dx, dy, w, h);

    const char *srow = (const char *)src->pixels + (size_t)sy0 * src->stride + (size_t)sx0 * 4;
    char *drow = (char *)dst->pixels + (size_t)dy * dst->stride + (size_t)dx * 4;

    for (int y = 0; y < h; y++) {
        memcpy(drow, srow, (size_t)w * 4);
        srow += src->stride;
        drow += dst->stride;
    }
}

void oriel_blit_alpha(oriel_pixel_buffer *dst, const oriel_pixel_buffer *src,
                      int dx, int dy)
{
    if (!dst || !src) return;
    int sx0, sy0, w, h;
    if (!blit_clip(dst, src, dx, dy, &sx0, &sy0, &w, &h)) return;
    oriel_pixbuf_damage_rect(dst, dx, dy, w, h);

    const uint32_t *srow = (const uint32_t *)((const char *)src->pixels + (size_t)sy0 * src->stride + (size_t)sx0 * 4);
    uint32_t *drow = (uint32_t *)((char *)dst->pixels + (size_t)dy * dst->stride + (size_t)dx * 4);

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint32_t s = srow[x];
            uint32_t sa = (s >> 24) & 0xff;
            if (sa == 0xff) {
                drow[x] = s;
            } else if (sa) {
                uint32_t d = drow[x];
                uint32_t dr = d & 0xff, dg = (d >> 8) & 0xff, db = (d >> 16) & 0xff;
                uint32_t sr = s & 0xff, sg = (s >> 8) & 0xff, sb = (s >> 16) & 0xff;
                /* Source-over with non-premultiplied source; fast integer math. */
                dr = (sr * sa + dr * (255 - sa)) / 255;
                dg = (sg * sa + dg * (255 - sa)) / 255;
                db = (sb * sa + db * (255 - sa)) / 255;
                drow[x] = (db << 16) | (dg << 8) | dr;
            }
        }
        srow = (const uint32_t *)((const char *)srow + src->stride);
        drow = (uint32_t *)((char *)drow + dst->stride);
    }
}

void oriel_blit_scaled(oriel_pixel_buffer *dst, const oriel_pixel_buffer *src,
                       int dx, int dy, int w, int h)
{
    if (!dst || !src || w <= 0 || h <= 0) return;
    /* Clip destination window. */
    int cx = dx, cy = dy, cw = w, ch = h;
    if (!clip_rect(dst, &cx, &cy, &cw, &ch)) return;
    oriel_pixbuf_damage_rect(dst, cx, cy, cw, ch);

    /* Map destination pixels back to source pixels (nearest neighbor). */
    for (int yy = 0; yy < ch; yy++) {
        int syy = (yy + cy - dy) * src->height / h;
        if (syy < 0) syy = 0;
        if (syy >= src->height) syy = src->height - 1;
        const uint32_t *srow = (const uint32_t *)((const char *)src->pixels + (size_t)syy * src->stride);
        uint32_t *drow = (uint32_t *)((char *)dst->pixels + (size_t)(yy + cy) * dst->stride);
        for (int xx = 0; xx < cw; xx++) {
            int sxx = (xx + cx - dx) * src->width / w;
            if (sxx < 0) sxx = 0;
            if (sxx >= src->width) sxx = src->width - 1;
            drow[cx + xx] = srow[sxx];
        }
    }
}
