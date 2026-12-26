/* Xcursor + XScreenSaver support — runtime-loaded, optional.
 *
 * Cursor themes give a WM its move/resize/default pointers without
 * hand-drawing any cursor bitmaps; XScreenSaver delivers idle events
 * for lock-screen hooks.  Both are dlopen'd: missing libraries degrade
 * to the default cursor and no idle events, never a crash.
 *
 * Types come from the real upstream headers via the devshim / system
 * dev packages; the libraries themselves stay link-optional.
 */
#include "x11_int.h"
#include <X11/Xcursor/Xcursor.h>
#include <X11/extensions/scrnsaver.h>

#include <dlfcn.h>
#include <string.h>
#include <stdio.h>

#include "oriel/log.h"

/* ---- dlopen handles and entry points ------------------------------------ */

static struct {
    bool tried, ok;
    void *lib;

    Cursor (*XcursorLibraryLoadCursor)(Display *, const char *);
    Cursor (*XcursorLibraryLoadImages)(Display *, const char *, int);  /* probe only */
    XcursorImage *(*XcursorLibraryLoadImages_ret)(Display *, const char *, int);
    void (*XcursorImageDestroy)(void *);
    Cursor (*XcursorTryShapeCursor)(Display *, XcursorImage *);
} XC;

static struct {
    bool tried, ok;
    void *lib;
    Bool (*XScreenSaverQueryExtension)(Display *, int *, int *);
    Status (*XScreenSaverQueryVersion)(Display *, int *, int *);
    void (*XScreenSaverSelectInput)(Display *, Window, unsigned long);
    XScreenSaverInfo *(*XScreenSaverAllocInfo)(void);
    Status (*XScreenSaverQueryInfo)(Display *, Window, XScreenSaverInfo *);
    void (*XFree)(void *);
} XSS;

#define ORIEL_DLSYM(var, handle, name) do { \
    void *oriel_sym_ptr_ = dlsym((handle), (name)); \
    memcpy(&(var), &oriel_sym_ptr_, sizeof(var)); \
} while (0)

/* ---- Xcursor --------------------------------------------------------------- */

static bool xc_load(void)
{
    if (XC.tried) return XC.ok;
    XC.tried = true;
    static const char *cands[] = { "libXcursor.so.1", "libXcursor.so", NULL };
    for (int i = 0; cands[i] && !XC.lib; i++)
        XC.lib = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
    if (!XC.lib) {
        oriel_debug("x11: libXcursor not available — default cursors only");
        return false;
    }
    ORIEL_DLSYM(XC.XcursorLibraryLoadCursor, XC.lib, "XcursorLibraryLoadCursor");
    ORIEL_DLSYM(XC.XcursorLibraryLoadImages_ret, XC.lib, "XcursorLibraryLoadImages");
    ORIEL_DLSYM(XC.XcursorImageDestroy, XC.lib, "XcursorImageDestroy");
    ORIEL_DLSYM(XC.XcursorTryShapeCursor, XC.lib, "XcursorTryShapeCursor");
    XC.ok = XC.XcursorLibraryLoadCursor != NULL;
    return XC.ok;
}

/* Load a named cursor from the current theme ("left_ptr", "move",
 * "bottom_right_corner", ...).  Returns None when Xcursor is missing
 * or the name is unknown — callers then use a core cursor or none. */
XID oriel_x11_load_cursor(oriel_x11 *x, const char *name)
{
    if (!x || !name) return 0;
    if (!xc_load()) return 0;
    Cursor c = XC.XcursorLibraryLoadCursor(x->dpy, name);
    if (c == None) {
        oriel_debug("x11: cursor '%s' not found in theme", name);
        return 0;
    }
    return (XID)c;
}

/* ---- XScreenSaver -------------------------------------------------------------- */

static bool xss_load(void)
{
    if (XSS.tried) return XSS.ok;
    XSS.tried = true;
    static const char *cands[] = { "libXss.so.1", "libXss.so", NULL };
    for (int i = 0; cands[i] && !XSS.lib; i++)
        XSS.lib = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
    if (!XSS.lib) {
        oriel_debug("x11: libXss not available — no idle events");
        return false;
    }
    ORIEL_DLSYM(XSS.XScreenSaverQueryExtension, XSS.lib, "XScreenSaverQueryExtension");
    ORIEL_DLSYM(XSS.XScreenSaverQueryVersion, XSS.lib, "XScreenSaverQueryVersion");
    ORIEL_DLSYM(XSS.XScreenSaverSelectInput, XSS.lib, "XScreenSaverSelectInput");
    ORIEL_DLSYM(XSS.XScreenSaverAllocInfo, XSS.lib, "XScreenSaverAllocInfo");
    ORIEL_DLSYM(XSS.XScreenSaverQueryInfo, XSS.lib, "XScreenSaverQueryInfo");
    ORIEL_DLSYM(XSS.XFree, XSS.lib, "XFree");
    XSS.ok = XSS.XScreenSaverQueryExtension && XSS.XScreenSaverSelectInput &&
             XSS.XScreenSaverAllocInfo && XSS.XScreenSaverQueryInfo;
    return XSS.ok;
}

/* Arm idle notifications on the root window: XScreenSaverNotify
 * (state changes) arrives as a normal X event at xss_event_base; the
 * backend translates it to ORIEL_EV_SCREENSAVER.  Returns the event
 * base (0 when unavailable). */
int oriel_x11_watch_idle(oriel_x11 *x)
{
    if (!x) return 0;
    if (!xss_load()) return 0;
    int ev_base = 0, err_base = 0;
    if (!XSS.XScreenSaverQueryExtension(x->dpy, &ev_base, &err_base))
        return 0;
    XSS.XScreenSaverSelectInput(x->dpy, x->root,
                                ScreenSaverNotifyMask |
                                ScreenSaverCycleMask);
    oriel_debug("x11: XScreenSaver events armed (base %d)", ev_base);
    return ev_base;
}

/* Current idle time in milliseconds (0 when the extension is absent). */
uint32_t oriel_x11_idle_ms(oriel_x11 *x)
{
    if (!x || !xss_load()) return 0;
    XScreenSaverInfo *info = XSS.XScreenSaverAllocInfo();
    if (!info) return 0;
    uint32_t idle = 0;
    Status st = XSS.XScreenSaverQueryInfo(x->dpy, x->root, info);
    if (st != 0)
        idle = (uint32_t)info->idle;
    void (*xfree)(void *) = NULL;
    memcpy(&xfree, &XSS.XFree, sizeof(xfree));
    if (xfree)
        xfree(info);
    return idle;
}

/* Handle an XScreenSaverNotify event (routed from x11.c via the base
 * returned by oriel_x11_watch_idle). */
__attribute__((visibility("hidden"))) void oriel_x11_handle_idle_event(oriel_x11 *x, XEvent *ev)
{
    if (!x || !ev || !x->session) return;
    XScreenSaverNotifyEvent *e = (XScreenSaverNotifyEvent *)ev;
    /* Normalize: state On = idle/locked, Off = active again. */
    oriel_event oev = {
        .type = ORIEL_EV_SCREENSAVER,
        .u.state.flags = (e->state == ScreenSaverOn) ? 1u : 0u,
    };
    oriel_session_dispatch(x->session, &oev);
}
