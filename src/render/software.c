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

oriel_pixel_buffer *oriel_pixbuf_new(int w, int h)
{
    if (w <= 0 || h <= 0)
        return NULL;
    oriel_pixel_buffer *b = oriel_xcalloc(1, sizeof(*b));
    b->width = w;
    b->height = h;
    b->stride = (size_t)w * 4;
    b->pixels = oriel_xmalloc(b->stride * (size_t)h);
    b->owns = true;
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
    uint32_t tr = top & 0xff, tg = (top >> 8) & 0xff, tb = (top >> 16) & 0xff;
    for (int yy = 0; yy < h; yy++) {
        int tnum = h > 1 ? yy : 0;
        int tden = h > 1 ? h - 1 : 1;
        uint32_t r = tr + (((bottom & 0xff) - tr) * tnum) / tden;
        uint32_t g = tg + ((((bottom >> 8) & 0xff) - tg) * tnum) / tden;
        uint32_t bl = tb + ((((bottom >> 16) & 0xff) - tb) * tnum) / tden;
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
