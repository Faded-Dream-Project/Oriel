/* Text rendering on X11 via Xft — the ONLY text path in the library,
 * loaded at runtime (libXft is present wherever X is).
 *
 * Font rendering is intentionally NOT part of oriel/render.h: it is an
 * X11-backend service so WM authors get working bars out of the box.
 * (A pixbuf-based embedded font is on the roadmap for Wayland.)
 */
#include "x11_font.h"
#include "x11_int.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include <X11/Xlib.h>

#include "oriel/log.h"
#include "oriel/util.h"

/* ---- Runtime Xft loading --------------------------------------------------- */

static struct {
    bool tried;
    void *handle;   /* libXft.so.2 */
} XFT;

static void *sym(const char *name)
{
    return XFT.handle ? dlsym(XFT.handle, name) : NULL;
}

static bool xft_load(void)
{
    if (XFT.tried) return XFT.handle != NULL;
    XFT.tried = true;
    static const char *cands[] = { "libXft.so.2", "libXft.so", NULL };
    for (int i = 0; cands[i] && !XFT.handle; i++)
        XFT.handle = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
    if (!XFT.handle) {
        oriel_debug("font: libXft not available: text rendering disabled");
        return false;
    }
    return true;
}

/* Xft types (ABI subset). */
typedef struct _XftFont XftFont;
typedef struct _XftDraw XftDraw;

/* XftColor: { unsigned long pixel; unsigned short red, green, blue, alpha; } */
typedef struct {
    unsigned long  pixel;
    unsigned short red, green, blue, alpha;
} XftColor;

/* Resolved Xft functions. */
static XftFont *(*pXftFontOpenName)(Display *, int, const char *);
static void (*pXftFontClose)(Display *, XftFont *);
static XftDraw *(*pXftDrawCreate)(Display *, Drawable, Visual *, Colormap);
static void (*pXftDrawDestroy)(XftDraw *);
static void (*pXftDrawStringUtf8)(XftDraw *, const XftColor *, XftFont *,
                                  int, int, const unsigned char *, int);
static int (*pXftTextExtentsUtf8)(Display *, XftFont *,
                                  const unsigned char *, int, void *extents);
static void (*pXftColorAllocName)(Display *, Visual *, Colormap, const char *, XftColor *);

/* C99-pedantic dlsym helper. */
#define ORIEL_DLSYM(fp, name) do { \
    void *oriel_sym_ptr_ = sym(name); \
    if (oriel_sym_ptr_) \
        memcpy(&(fp), &oriel_sym_ptr_, sizeof((fp))); \
    else \
        (fp) = NULL; \
} while (0)

/* Draw state per window. */
struct oriel_x11_font {
    XftFont  *xft_font;
    XftDraw  *draw;   /* cached per drawable */
    Drawable  drawable;
    int       screen;
};

bool oriel_x11_font_init(void)
{
    if (!xft_load()) return false;
    static bool resolved = false;
    if (resolved) return true;
    resolved = true;

    ORIEL_DLSYM(pXftFontOpenName, "XftFontOpenName");
    ORIEL_DLSYM(pXftFontClose, "XftFontClose");
    ORIEL_DLSYM(pXftDrawCreate, "XftDrawCreate");
    ORIEL_DLSYM(pXftDrawDestroy, "XftDrawDestroy");
    ORIEL_DLSYM(pXftDrawStringUtf8, "XftDrawStringUtf8");
    ORIEL_DLSYM(pXftTextExtentsUtf8, "XftTextExtentsUtf8");
    ORIEL_DLSYM(pXftColorAllocName, "XftColorAllocName");
    return pXftFontOpenName && pXftDrawCreate && pXftDrawStringUtf8 &&
           pXftTextExtentsUtf8 && pXftColorAllocName;
}

/* ---- Public API ------------------------------------------------------------- */

oriel_x11_font *oriel_x11_font_open(oriel_x11 *x, const char *pattern)
{
    if (!x || !oriel_x11_font_init()) return NULL;
    XftFont *f = pXftFontOpenName(x->dpy, x->screen, pattern);
    if (!f) {
        oriel_warn("font: cannot open pattern '%s'", pattern);
        return NULL;
    }
    oriel_x11_font *of = oriel_xcalloc(1, sizeof(*of));
    of->xft_font = f;
    of->screen = x->screen;
    return of;
}

void oriel_x11_font_close(oriel_x11 *x, oriel_x11_font *f)
{
    if (!x || !f) return;
    if (f->draw)
        pXftDrawDestroy(f->draw);
    pXftFontClose(x->dpy, f->xft_font);
    free(f);
}

bool oriel_x11_font_draw(oriel_x11 *x, oriel_x11_font *f, Drawable d,
                         const char *utf8, int px, int py,
                         uint32_t color /* 0xRRGGBBAA */)
{
    if (!x || !f || !utf8) return false;

    /* Cache the XftDraw per drawable. */
    if (!f->draw || f->drawable != d) {
        if (f->draw)
            pXftDrawDestroy(f->draw);
        f->draw = pXftDrawCreate(x->dpy, d, DefaultVisual(x->dpy, x->screen),
                                 DefaultColormap(x->dpy, x->screen));
        f->drawable = d;
    }
    if (!f->draw) return false;

    /* "#rrggbb" color string per Xft convention. */
    char colorspec[16];
    snprintf(colorspec, sizeof(colorspec), "#%02x%02x%02x",
             (color >> 24) & 0xff, (color >> 16) & 0xff, (color >> 8) & 0xff);
    XftColor xc;
    pXftColorAllocName(x->dpy, DefaultVisual(x->dpy, x->screen),
                       DefaultColormap(x->dpy, x->screen), colorspec, &xc);

    pXftDrawStringUtf8(f->draw, &xc, f->xft_font, px, py,
                       (const unsigned char *)utf8, (int)strlen(utf8));
    return true;
}

int oriel_x11_font_width(oriel_x11 *x, oriel_x11_font *f, const char *utf8)
{
    if (!x || !f || !utf8 || !pXftTextExtentsUtf8) return 0;
    /* XGlyphInfo { width, height, x, y, xOff, yOff } (shorts). */
    short extents[6];
    pXftTextExtentsUtf8(x->dpy, f->xft_font,
                        (const unsigned char *)utf8, (int)strlen(utf8), extents);
    return extents[5];   /* xOff = advance width */
}
