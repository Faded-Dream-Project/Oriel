/* Runtime loader for optional X extension libraries — see dyn.h. */
#include "dyn.h"

#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

#include "oriel/log.h"

oriel_dyn g_oriel_dyn;

static void *try_dlopen(const char **cands, const char *what)
{
    for (int i = 0; cands[i]; i++) {
        void *h = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
        if (h) {
            oriel_debug("dyn: %s from %s", what, cands[i]);
            return h;
        }
    }
    oriel_debug("dyn: %s not available", what);
    return NULL;
}

/* C99-pedantic dlsym: object pointer -> function pointer via memcpy. */
#define ORIEL_DLSYM(fp, h, name) do { \
    void *oriel_sym_ptr_ = (h) ? dlsym((h), (name)) : NULL; \
    if (oriel_sym_ptr_) \
        memcpy(&(fp), &oriel_sym_ptr_, sizeof((fp))); \
    else \
        (fp) = NULL; \
} while (0)

__attribute__((visibility("hidden"))) void oriel_dyn_init(void)
{
    static bool dynapi_booted = false;
    if (dynapi_booted) return;
    dynapi_booted = true;

    /* libXrandr */
    static const char *xrr_cands[] = { "libXrandr.so.2", "libXrandr.so", NULL };
    g_oriel_dyn.xrandr = try_dlopen(xrr_cands, "libXrandr");
    ORIEL_DLSYM(g_oriel_dyn.XRRGetScreenResources,  g_oriel_dyn.xrandr, "XRRGetScreenResources");
    ORIEL_DLSYM(g_oriel_dyn.XRRFreeScreenResources, g_oriel_dyn.xrandr, "XRRFreeScreenResources");
    ORIEL_DLSYM(g_oriel_dyn.XRRGetOutputInfo,       g_oriel_dyn.xrandr, "XRRGetOutputInfo");
    ORIEL_DLSYM(g_oriel_dyn.XRRFreeOutputInfo,      g_oriel_dyn.xrandr, "XRRFreeOutputInfo");
    ORIEL_DLSYM(g_oriel_dyn.XRRGetCrtcInfo,          g_oriel_dyn.xrandr, "XRRGetCrtcInfo");
    ORIEL_DLSYM(g_oriel_dyn.XRRFreeCrtcInfo,        g_oriel_dyn.xrandr, "XRRFreeCrtcInfo");
    ORIEL_DLSYM(g_oriel_dyn.XRRQueryExtension,      g_oriel_dyn.xrandr, "XRRQueryExtension");
    ORIEL_DLSYM(g_oriel_dyn.XRRQueryVersion,        g_oriel_dyn.xrandr, "XRRQueryVersion");
    ORIEL_DLSYM(g_oriel_dyn.XRRSelectInput,         g_oriel_dyn.xrandr, "XRRSelectInput");
    ORIEL_DLSYM(g_oriel_dyn.XRRGetOutputPrimary,   g_oriel_dyn.xrandr, "XRRGetOutputPrimary");
    /* v0.5 gamma (per-output color). */
    ORIEL_DLSYM(g_oriel_dyn.XRRGetCrtcGammaSize,   g_oriel_dyn.xrandr, "XRRGetCrtcGammaSize");
    ORIEL_DLSYM(g_oriel_dyn.XRRGetCrtcGamma,       g_oriel_dyn.xrandr, "XRRGetCrtcGamma");
    ORIEL_DLSYM(g_oriel_dyn.XRRSetCrtcGamma,       g_oriel_dyn.xrandr, "XRRSetCrtcGamma");
    ORIEL_DLSYM(g_oriel_dyn.XRRAllocGamma,         g_oriel_dyn.xrandr, "XRRAllocGamma");
    ORIEL_DLSYM(g_oriel_dyn.XRRFreeGamma,          g_oriel_dyn.xrandr, "XRRFreeGamma");

    /* libXinerama */
    static const char *xinerama_cands[] = { "libXinerama.so.1", "libXinerama.so", NULL };
    g_oriel_dyn.xinerama = try_dlopen(xinerama_cands, "libXinerama");
    ORIEL_DLSYM(g_oriel_dyn.XineramaQueryScreens, g_oriel_dyn.xinerama, "XineramaQueryScreens");
    ORIEL_DLSYM(g_oriel_dyn.XineramaIsActive,     g_oriel_dyn.xinerama, "XineramaIsActive");

    /* libXext (MIT-SHM) */
    static const char *xext_cands[] = { "libXext.so.6", "libXext.so", NULL };
    g_oriel_dyn.xext = try_dlopen(xext_cands, "libXext");
    ORIEL_DLSYM(g_oriel_dyn.XShmQueryExtension, g_oriel_dyn.xext, "XShmQueryExtension");
    ORIEL_DLSYM(g_oriel_dyn.XShmQueryVersion,   g_oriel_dyn.xext, "XShmQueryVersion");
    ORIEL_DLSYM(g_oriel_dyn.XShmAttach,         g_oriel_dyn.xext, "XShmAttach");
    ORIEL_DLSYM(g_oriel_dyn.XShmDetach,         g_oriel_dyn.xext, "XShmDetach");
    ORIEL_DLSYM(g_oriel_dyn.XShmCreateImage,    g_oriel_dyn.xext, "XShmCreateImage");
    ORIEL_DLSYM(g_oriel_dyn.XShmPutImage,       g_oriel_dyn.xext, "XShmPutImage");
}
