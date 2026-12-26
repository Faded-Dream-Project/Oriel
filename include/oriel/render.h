/* Rendering — backend-neutral pixel pipeline with two paths:
 *
 *   1. SOFTWARE: CPU rasterizer (memfill, blit, rects, alpha blend,
 *      stretching) writing to X pixmaps/shm images — no GPU required.
 *      Sufficient for bars, panels, overlays, simple decorations and even
 *      whole compositors on modest hardware.
 *
 *   2. GPU: OpenGL (GLX on X11) loaded at runtime via dlopen.  If the
 *      driver stack is missing, Oriel silently falls back to software.
 *
 * Both paths share the same pixel formats and drawing API so WM code is
 * written once.  Part of the "fast" promise: the software path is plain
 * memset/memcpy loops with no abstraction tax.
 */
#ifndef ORIEL_RENDER_H
#define ORIEL_RENDER_H

#include <stdint.h>
#include "oriel/signal.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 0xAABBGGRR in memory on little-endian (X default). */
typedef uint32_t oriel_color;

typedef struct oriel_pixel_buffer {
    uint8_t *pixels;    /* width*height*4 bytes (ARGB order in bytes R,G,B,A? no: X RGB32) */
    int      width, height;
    size_t   stride;   /* bytes per row */
    bool     owns;      /* free() on destroy */
    /* Damage tracking (v0.2): the dirty region a renderer should push.
     * Marks accumulate as a bounding box; "full" = whole buffer. */
    bool     damage_full;
    int      damage_x1, damage_y1, damage_x2, damage_y2;   /* inclusive/exclusive */
} oriel_pixel_buffer;

/* Damage API: mark a region dirty (clipped to bounds); read the current
 * dirty bounding box (false = nothing dirty); clear after pushing. */
void oriel_pixbuf_damage_rect(oriel_pixel_buffer *b, int x, int y, int w, int h);
/* Read the damage rectangle accumulated since the last clear; false when clean. */
bool oriel_pixbuf_get_damage(const oriel_pixel_buffer *b,
                             int *x, int *y, int *w, int *h);
/* Reset the damage rectangle to 'nothing dirty'. */
void oriel_pixbuf_damage_clear(oriel_pixel_buffer *b);
/* Mark everything dirty (new buffer default). */
void oriel_pixbuf_damage_all(oriel_pixel_buffer *b);

/* Software rasterizer (src/render/software.c). */
oriel_pixel_buffer *oriel_pixbuf_new(int w, int h);
oriel_pixel_buffer *oriel_pixbuf_wrap(void *mem, int w, int h, size_t stride);
/* Free a pixel buffer and its data when owned. */
void  oriel_pixbuf_destroy(oriel_pixel_buffer *b);

/* Fills and lines. */
void oriel_fill_rect(oriel_pixel_buffer *b, oriel_color c, int x, int y, int w, int h);
/* Fill a rectangle inset on every side (borders). */
void oriel_fill_rect_inset(oriel_pixel_buffer *b, oriel_color c, int x, int y,
                           int w, int h, int inset);
/* Draw a horizontal 1px line into the pixel buffer. */
void oriel_draw_hline(oriel_pixel_buffer *b, oriel_color c, int x1, int x2, int y);
/* Draw a vertical 1px line into the pixel buffer. */
void oriel_draw_vline(oriel_pixel_buffer *b, oriel_color c, int x, int y1, int y2);

/* Clipped blit: copy src into dst at (dx,dy), clipped to dst bounds. */
void oriel_blit(oriel_pixel_buffer *dst, const oriel_pixel_buffer *src,
                int dx, int dy);
/* Blit with per-pixel source alpha blending (src alpha-weighted). */
void oriel_blit_alpha(oriel_pixel_buffer *dst, const oriel_pixel_buffer *src,
                      int dx, int dy);
/* Scale src to (w,h) and blit (nearest-neighbor, fast). */
void oriel_blit_scaled(oriel_pixel_buffer *dst, const oriel_pixel_buffer *src,
                       int dx, int dy, int w, int h);

/* Gradient fill (vertical, two-stop). Cheap enough for bars. */
void oriel_fill_rect_gradient_v(oriel_pixel_buffer *b, oriel_color top,
                                oriel_color bottom, int x, int y, int w, int h);

/* Clear whole buffer to a color. */
void oriel_clear(oriel_pixel_buffer *b, oriel_color c);

/* --- Embedded bitmap font (src/render/font.c) ----------------------------
 *
 * The classic public-domain 5x7 ASCII table compiled into the library:
 * text on any backend (headless pixbufs, wl_shm, X) with no Xft, no
 * fontconfig, no font files.  Integer nearest-neighbor scaling keeps
 * the pixel look.  A DE wanting fancy fonts layers Xft (X11) or its
 * own stack on top; this is the always-there baseline.
 */

/* String width / glyph height in pixels (5x7 font, 6 px advance). */
int oriel_text_width(const char *s);
/* Height of the builtin font's line, in pixels. */
int oriel_text_height(void);
/* Scaled variants: each font pixel becomes a scale x scale block. */
int oriel_text_width_scaled(const char *s, int scale);
/* Draw at (x, y) = top-left of the first glyph.  Returns the new x
 * cursor (pen advance), so successive calls compose a line. */
int oriel_draw_text(oriel_pixel_buffer *b, oriel_color c, int x, int y,
                    const char *s);
/* Draw text at an integer font scale (2 = double size). */
int oriel_draw_text_scaled(oriel_pixel_buffer *b, oriel_color c, int x,
                           int y, const char *s, int scale);

/* Color helpers: 0xRRGGBBAA -> oriel_color in X BGRA-ish byte order. */
static inline oriel_color oriel_rgb(uint32_t r, uint32_t g, uint32_t b)
{
    /* format in memory: [R,G,B,X] little-endian -> 0xXXBBGGRR */
    return (oriel_color)((b << 16) | (g << 8) | r);
}

static inline oriel_color oriel_rgba(uint32_t r, uint32_t g, uint32_t b, uint32_t a)
{
    return (oriel_color)((a << 24) | (b << 16) | (g << 8) | r);
}

static inline oriel_color oriel_rgb_hex(uint32_t hex)  /* 0xRRGGBB */
{
    return oriel_rgb((hex >> 16) & 0xff, (hex >> 8) & 0xff, hex & 0xff);
}

static inline oriel_color oriel_rgba_hex(uint32_t hex) /* 0xRRGGBBAA */
{
    return oriel_rgba((hex >> 24) & 0xff, (hex >> 16) & 0xff, (hex >> 8) & 0xff, hex & 0xff);
}

/* Precomputed darkness/lightness for hover/press states. */
static inline oriel_color oriel_shade(oriel_color c, float amt) /* amt<1 darker */
{
    uint32_t r = c & 0xff, g = (c >> 8) & 0xff, bl = (c >> 16) & 0xff;
    r = (uint32_t)(r * amt); g = (uint32_t)(g * amt); bl = (uint32_t)(bl * amt);
    return (bl << 16) | (g << 8) | r;
}

/* --- GPU path (src/render/gl_dynapi.c) ---------------------------------- */
/* Runtime OpenGL (GLX on X11) loaded via dlopen against the real GL
 * headers.  When oriel_gpu_available() is false the WM must use the
 * software path.  Context creation is X11-specific: see
 * oriel_x11_gpu_init() in oriel/x11.h. */

/* The GL object (§2.1): per-instance texture cache keyed by surface
 * id (§3.1 — was a file-scope table).  Obtain it from the backend:
 * oriel_x11_gpu(x).  The GL context itself remains process-global
 * (§3.2: GL tables and handles) until the multi-GPU work. */
typedef struct oriel_gpu oriel_gpu;

oriel_signal *oriel_gpu_destroy_signal(oriel_gpu *g);
/* True when the GL backend loaded (headless/Xvfb software GL still counts). */
bool oriel_gpu_available(oriel_gpu *g);

/* Draw into the currently bound GPU target; call between begin/end. */
bool oriel_gpu_begin(oriel_gpu *g, oriel_pixel_buffer *target_hint);
/* End the GPU frame: flush pending work and swap. */
void oriel_gpu_end(oriel_gpu *g);

/* GPU texture cache entry: upload/replace a pixbuf as a texture. */
typedef uint32_t oriel_gpu_tex;
#define ORIEL_GPU_TEX_NONE 0
/* Upload a pixel buffer as a texture; NULL on failure. */
oriel_gpu_tex oriel_gpu_tex_upload(oriel_gpu *g, const oriel_pixel_buffer *b);
/* Free an uploaded texture. */
void oriel_gpu_tex_destroy(oriel_gpu *g, oriel_gpu_tex t);

/* Per-surface texture cache (v0.2.1): one texture per surface id.
 * First call uploads; later calls refresh (TexSubImage2D for the
 * pixbuf's dirty region when possible).  drop() frees the entry —
 * the X11 backend calls it when a window is unmanaged. */
oriel_gpu_tex oriel_gpu_tex_cache_put(oriel_gpu *g, uint64_t surface_id,
                                      const oriel_pixel_buffer *b);
/* Look up or upload a texture into the per-xid cache; returns NULL on failure. */
oriel_gpu_tex oriel_gpu_tex_cache_get(oriel_gpu *g, uint64_t surface_id);
/* Drop one cached texture by its owner key (a window dying). */
void oriel_gpu_tex_cache_drop(oriel_gpu *g, uint64_t surface_id);
/* Draw texture filling (x,y,w,h) in pixel coords of the current target. */
void oriel_gpu_draw_tex(oriel_gpu *g, oriel_gpu_tex t, int x, int y, int w, int h);

#ifdef __cplusplus
}
#endif

#endif
