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
#include <X11/Xft/Xft.h>

#include "oriel/log.h"
#include "oriel/util.h"

/* Real Xft via dlopen: the types come from the system <X11/Xft/Xft.h>,
 * only the entry points are resolved at runtime so libXft stays an
 * optional dependency at link time. */

static struct {
    bool tried;
    bool ok;
    void *handle;   /* libXft.so.2 */
    XftFont *(*XftFontOpenName)(Display *, int, const char *);
    void (*XftFontClose)(Display *, XftFont *);
    XftDraw *(*XftDrawCreate)(Display *, Drawable, Visual *, Colormap);
    void (*XftDrawDestroy)(XftDraw *);
    void (*XftDrawStringUtf8)(XftDraw *, const XftColor *, XftFont *,
                              int, int, const FcChar8 *, int);
    void (*XftTextExtentsUtf8)(Display *, const XftFont *,
                              const FcChar8 *, int, XGlyphInfo *);
    Bool (*XftColorAllocName)(Display *, Visual *, Colormap, const char *, XftColor *);
} XFT;

/* C99-pedantic dlsym helper. */
#define ORIEL_DLSYM(fp, name) do { \
    void *oriel_sym_ptr_ = dlsym(XFT.handle, (name)); \
    if (oriel_sym_ptr_) \
        memcpy(&(XFT.fp), &oriel_sym_ptr_, sizeof((XFT.fp))); \
    else \
        (XFT.fp) = NULL; \
} while (0)

static bool xft_load(void)
{
    if (XFT.tried) return XFT.ok;
    XFT.tried = true;
    static const char *cands[] = { "libXft.so.2", "libXft.so", NULL };
    for (int i = 0; cands[i] && !XFT.handle; i++)
        XFT.handle = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
    if (!XFT.handle) {
        oriel_debug("font: libXft not available: text rendering disabled");
        return false;
    }
    ORIEL_DLSYM(XftFontOpenName, "XftFontOpenName");
    ORIEL_DLSYM(XftFontClose, "XftFontClose");
    ORIEL_DLSYM(XftDrawCreate, "XftDrawCreate");
    ORIEL_DLSYM(XftDrawDestroy, "XftDrawDestroy");
    ORIEL_DLSYM(XftDrawStringUtf8, "XftDrawStringUtf8");
    ORIEL_DLSYM(XftTextExtentsUtf8, "XftTextExtentsUtf8");
    ORIEL_DLSYM(XftColorAllocName, "XftColorAllocName");
    XFT.ok = XFT.XftFontOpenName && XFT.XftDrawCreate &&
             XFT.XftDrawStringUtf8 && XFT.XftTextExtentsUtf8 &&
             XFT.XftColorAllocName;
    return XFT.ok;
}

/* Draw state per window. */
struct oriel_x11_font {
    XftFont  *xft_font;
    XftDraw  *draw;   /* cached per drawable */
    Drawable  drawable;
    int       screen;
};

bool oriel_x11_font_init(void)
{
    return xft_load();
}

/* ---- Public API ------------------------------------------------------------- */

oriel_x11_font *oriel_x11_font_open(oriel_x11 *x, const char *pattern)
{
    if (!x || !pattern || !oriel_x11_font_init())
        return NULL;   /* NULL pattern would crash fontconfig */
    XftFont *f = XFT.XftFontOpenName(x->dpy, x->screen, pattern);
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
        XFT.XftDrawDestroy(f->draw);
    XFT.XftFontClose(x->dpy, f->xft_font);
    free(f);
}

bool oriel_x11_font_draw(oriel_x11 *x, oriel_x11_font *f, Drawable d,
                         const char *utf8, int px, int py,
                         uint32_t color /* 0xRRGGBBAA */)
{
    if (!x || !f || !utf8) return false;

    if (!XFT.ok) return false;

    /* Cache the XftDraw per drawable. */
    if (!f->draw || f->drawable != d) {
        if (f->draw)
            XFT.XftDrawDestroy(f->draw);
        f->draw = XFT.XftDrawCreate(x->dpy, d, DefaultVisual(x->dpy, x->screen),
                                    DefaultColormap(x->dpy, x->screen));
        f->drawable = d;
    }
    if (!f->draw) return false;

    /* "#rrggbb" color string per Xft convention. */
    char colorspec[16];
    snprintf(colorspec, sizeof(colorspec), "#%02x%02x%02x",
             (color >> 24) & 0xff, (color >> 16) & 0xff, (color >> 8) & 0xff);
    XftColor xc;
    if (!XFT.XftColorAllocName(x->dpy, DefaultVisual(x->dpy, x->screen),
                                DefaultColormap(x->dpy, x->screen),
                                colorspec, &xc))
        return false;

    XFT.XftDrawStringUtf8(f->draw, &xc, f->xft_font, px, py,
                          (const FcChar8 *)utf8, (int)strlen(utf8));
    return true;
}

int oriel_x11_font_width(oriel_x11 *x, oriel_x11_font *f, const char *utf8)
{
    if (!x || !f || !utf8 || !XFT.ok) return 0;
    XGlyphInfo extents;
    XFT.XftTextExtentsUtf8(x->dpy, f->xft_font,
                           (const FcChar8 *)utf8, (int)strlen(utf8), &extents);
    return extents.xOff;   /* advance width */
}
