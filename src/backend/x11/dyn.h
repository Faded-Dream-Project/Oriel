/* Runtime dlopen shims for optional X extensions.
 *
 * Oriel links ONLY against libX11.  RandR/Xinerama/SHM are resolved at
 * runtime; when a library is missing the corresponding capability bit
 * stays false and the backend degrades gracefully (e.g. single-screen
 * outputs without RandR).
 *
 * Struct layouts below mirror the public, ABI-stable definitions of the
 * respective libraries (randrproto / Xinerama) so no headers are needed.
 */
#ifndef ORIEL_X11_DYN_H
#define ORIEL_X11_DYN_H

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

/* ---- libXrandr (runtime) -------------------------------------------------- */

typedef XID RRMode;
typedef XID RROutput;
typedef XID RRCrtc;
typedef unsigned long XRRModeFlags;

typedef struct { unsigned short red, green, blue; } ORR_XRGB;   /* unused */

typedef struct {
    Time        timestamp;
    Time        configTimestamp;
    int         ncrtc;
    RRCrtc     *crtcs;
    int         noutput;
    RROutput   *outputs;
    int         nmode;
    void       *modes;   /* XRRModeInfo[] — opaque to us, freed by lib */
} OXRRScreenResources;

typedef struct {
    Time        timestamp;
    RRCrtc      crtc;
    char       *name;
    int         nameLen;
    unsigned long mm_width;
    unsigned long mm_height;
    int         connection;      /* 0 = connected, 1 = disconnected */
    int         subpixel_order;
    int         ncrtc;
    RRCrtc     *crtcs;
    int         nclone;
    RROutput   *clones;
    int         nmode;
    int         npreferred;
    RRMode     *modes;
} OXRROutputInfo;

typedef struct {
    Time        timestamp;
    int         x, y;
    unsigned int width, height;
    RRMode      mode;
    int         rotation;
    int         noutput;
    RROutput   *outputs;
    int         rotations;
    int         npossible;
    RROutput   *possible;
} OXRRCrtcInfo;

typedef struct {
    int         x, y;
    unsigned int width, height;
    int         mwidth, mheight;
} OXineramaScreenInfo;

/* Resolved function pointers. */
typedef OXRRScreenResources *(*pXRRGetScreenResources_t)(Display *, Window);
typedef void (*pXRRFreeScreenResources_t)(OXRRScreenResources *);
typedef OXRROutputInfo *(*pXRRGetOutputInfo_t)(Display *, OXRRScreenResources *, RROutput);
typedef void (*pXRRFreeOutputInfo_t)(OXRROutputInfo *);
typedef OXRRCrtcInfo *(*pXRRGetCrtcInfo_t)(Display *, OXRRScreenResources *, RRCrtc);
typedef void (*pXRRFreeCrtcInfo_t)(OXRRCrtcInfo *);
typedef Bool (*pXRRQueryExtension_t)(Display *, int *, int *);
typedef Status (*pXRRQueryVersion_t)(Display *, int *, int *);
typedef void (*pXRRSelectInput_t)(Display *, Window, int);

typedef struct oriel_dyn {
    /* libXrandr.so.2 */
    void *xrandr;
    pXRRGetScreenResources_t  XRRGetScreenResources;
    pXRRFreeScreenResources_t XRRFreeScreenResources;
    pXRRGetOutputInfo_t      XRRGetOutputInfo;
    pXRRFreeOutputInfo_t     XRRFreeOutputInfo;
    pXRRGetCrtcInfo_t        XRRGetCrtcInfo;
    pXRRFreeCrtcInfo_t       XRRFreeCrtcInfo;
    pXRRQueryExtension_t     XRRQueryExtension;
    pXRRQueryVersion_t       XRRQueryVersion;
    pXRRSelectInput_t        XRRSelectInput;

    /* libXinerama.so.1 */
    void *xinerama;
    OXineramaScreenInfo *(*XineramaQueryScreens)(Display *, int *);
    Bool (*XineramaIsActive)(Display *);

    /* libXext SHM (via libXext.so.6 + XShm wrappers in libX11? no:
     * XShm lives in libXext; resolved here). */
    void *xext;
    int (*XShmQueryExtension)(Display *);
    int (*XShmQueryVersion)(Display *, int *, int *, Bool *);

    /* libXcursor (for loading named cursor themes). */
    void *xcursor;
    /* (cursor loading lands with the interactive path in v0.2) */
} oriel_dyn;

/* Global singleton resolved once at backend startup. */
extern oriel_dyn g_oriel_dyn;

/* Resolve all optional libraries; missing ones stay NULL. */
void oriel_dyn_init(void);

#endif
