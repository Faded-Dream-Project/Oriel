/* Runtime dlopen shims for optional X extensions.
 *
 * Oriel links ONLY against libX11 at build time.  RandR / Xinerama / SHM
 * are resolved at runtime via dlsym; when a library is missing the
 * corresponding capability bit stays false and the backend degrades
 * gracefully (e.g. single-screen outputs without RandR).
 *
 * All types and prototypes come from the REAL system headers
 * (<X11/extensions/Xrandr.h>, <X11/extensions/Xinerama.h>, ...) — no
 * hand-mirrored ABI declarations.
 */
#ifndef ORIEL_X11_DYN_H
#define ORIEL_X11_DYN_H

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xrandr.h>
#include <X11/extensions/Xinerama.h>
#include <X11/extensions/XShm.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

/* Resolved-at-runtime entry points (real prototypes from the headers). */
typedef struct oriel_dyn {
    /* libXrandr.so.2 */
    void *xrandr;
    XRRScreenResources *(*XRRGetScreenResources)(Display *, Window);
    void (*XRRFreeScreenResources)(XRRScreenResources *);
    XRROutputInfo *(*XRRGetOutputInfo)(Display *, XRRScreenResources *, RROutput);
    void (*XRRFreeOutputInfo)(XRROutputInfo *);
    XRRCrtcInfo *(*XRRGetCrtcInfo)(Display *, XRRScreenResources *, RRCrtc);
    void (*XRRFreeCrtcInfo)(XRRCrtcInfo *);
    Bool (*XRRQueryExtension)(Display *, int *, int *);
    Status (*XRRQueryVersion)(Display *, int *, int *);
    void (*XRRSelectInput)(Display *, Window, int);
    RROutput (*XRRGetOutputPrimary)(Display *, Window);
    /* v0.5 gamma (per-output color): ramp query/set on the CRTC. */
    int (*XRRGetCrtcGammaSize)(Display *, RRCrtc);
    XRRCrtcGamma *(*XRRGetCrtcGamma)(Display *, RRCrtc);
    void (*XRRSetCrtcGamma)(Display *, RRCrtc, XRRCrtcGamma *);
    XRRCrtcGamma *(*XRRAllocGamma)(int);
    void (*XRRFreeGamma)(XRRCrtcGamma *);

    /* libXinerama.so.1 */
    void *xinerama;
    XineramaScreenInfo *(*XineramaQueryScreens)(Display *, int *);
    Bool (*XineramaIsActive)(Display *);

    /* libXext.so.6 (MIT-SHM) */
    void *xext;
    Bool (*XShmQueryExtension)(Display *);
    Bool (*XShmQueryVersion)(Display *, int *, int *, Bool *);
    int (*XShmAttach)(Display *, XShmSegmentInfo *);
    int (*XShmDetach)(Display *, XShmSegmentInfo *);
    XImage *(*XShmCreateImage)(Display *, Visual *, unsigned int, int,
                               char *, XShmSegmentInfo *, unsigned int, unsigned int);
    int (*XShmPutImage)(Display *, Drawable, GC, XImage *,
                        int, int, int, int, unsigned int, unsigned int, Bool);
} oriel_dyn;

/* Global singleton resolved once at backend startup. */
extern oriel_dyn g_oriel_dyn;

/* Resolve all optional libraries; missing ones stay NULL. */
void oriel_dyn_init(void);

#endif
