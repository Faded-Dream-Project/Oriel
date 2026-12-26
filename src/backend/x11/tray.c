/* System tray — the XEmbed-based _NET_SYSTEM_TRAY protocol.
 *
 * A tray is a selection owner: the tray announces itself by acquiring
 * the manager selection "_NET_SYSTEM_TRAY_S<screen>" and broadcasting a
 * MANAGER ClientMessage on the root window.  Legacy dockapps that still
 * use the KDE protocol are told to upgrade via _NET_SYSTEM_TRAY_OPCODE.
 *
 * Once the tray exists, dock apps embed themselves: they reparent their
 * icon window INTO the tray's host window (XEmbed) and the tray is
 * expected to serve the XEmbed messages.  Oriel implements the tray
 * side: it creates the (1x1, unmapped) host window, takes the
 * selection, answers _NET_SYSTEM_TRAY_OPCODE requests (BEGIN_MESSAGE /
 * CANCEL_MESSAGE for the old messaging path), tracks embedded icons and
 * surfaces them through the session as ORIEL_EV_TRAY_* events so the
 * WM can lay them out in a bar.  No new dependency: plain core Xlib,
 * exactly like the WM path.
 *
 * See: https://specifications.freedesktop.org/systemtray-spec/latest/
 */
#include "x11_int.h"

#include <string.h>
#include <stdio.h>
#include <unistd.h>

#include "oriel/log.h"
#include "oriel/util.h"

/* The tray: selection owner + host window + embedded icons.  Public
 * API keeps this opaque (include/oriel/x11.h). */
struct oriel_x11_tray {
    oriel_object      obj;      /* base: destroy + tombstone        */
    oriel_grave       grave;
    Display          *dpy;
    Window            root;
    int               screen;
    oriel_x11        *owner;      /* backend we are attached to (NULL ok) */
    oriel_session    *session;    /* events dispatched here (may be NULL) */
    Window            host;       /* icon container window */
    Atom              selection;  /* _NET_SYSTEM_TRAY_S<n> */
    Atom              opcode;     /* _NET_SYSTEM_TRAY_OPCODE */
    Atom              xembed;     /* _XEMBED */
    Atom              xembed_info;/* _XEMBED_INFO */
    Atom              manager;    /* MANAGER */
    oriel_list        icons;      /* oriel_tray_icon.link */
    int               nicons;
};

/* _NET_SYSTEM_TRAY_OPCODE atoms (client -> tray requests). */
enum {
    TRAY_REQUEST_DOCK     = 0,
    TRAY_BEGIN_MESSAGE    = 1,
    TRAY_CANCEL_MESSAGE   = 2,
};

/* XEmbed message opcodes (client -> embedder). */
enum {
    XEMBED_EMBEDDED_NOTIFY = 0,
    XEMBED_WINDOW_ACTIVATE = 1,
    XEMBED_WINDOW_DEACTIVATE = 2,
    XEMBED_REQUEST_FOCUS = 3,
    XEMBED_FOCUS_IN = 4,
    XEMBED_FOCUS_OUT = 5,
    XEMBED_MODALITY_ON = 10,
};

/* ---- tray icon bookkeeping -------------------------------------------- */

static oriel_tray_icon *tray_find(oriel_x11_tray *t, Window w)
{
    oriel_list_link *p;
    oriel_list_foreach(&t->icons, p) {
        oriel_tray_icon *ic = oriel_list_entry(p, oriel_tray_icon, link);
        if (ic->xid == w)
            return ic;
    }
    return NULL;
}

/* Dock one icon window into the host.  The spec lets the tray either
 * accept the XEmbed reparent (our choice: icons stay real windows the
 * WM never manages) or refuse it. */
static const oriel_object_type tray_icon_type = {
    .name = "oriel_tray_icon",
    .free_ = NULL,   /* freed inline at undock */
};

static void tray_dock(oriel_x11_tray *t, Window w, uint32_t id)
{
    if (!w || w == t->host)
        return;
    if (tray_find(t, w))
        return;   /* already docked */

    XWindowAttributes wa;
    if (!XGetWindowAttributes(t->dpy, w, &wa))
        return;
    if (wa.override_redirect)
        return;   /* dock apps never set this on the icon; junk would */

    oriel_tray_icon *ic = oriel_xcalloc(1, sizeof(*ic));
    oriel_object_init(&ic->obj, &tray_icon_type, NULL);
    ic->xid = w;
    ic->id = id;
    ic->w = wa.width > 0 ? wa.width : 16;
    ic->h = wa.height > 0 ? wa.height : 16;

    /* XEmbed: reparent the icon into the tray host, then confirm with
     * an EMBEDDED_NOTIFY carrying our XEmbed version (0.0 semantics:
     * version 1) and the icon's own id. */
    XSelectInput(t->dpy, w, StructureNotifyMask | PropertyChangeMask);
    XReparentWindow(t->dpy, w, t->host, 0, 0);
    XMapRaised(t->dpy, w);

    XEvent msg = { .type = ClientMessage };
    msg.xclient.window = w;
    msg.xclient.message_type = t->xembed;
    msg.xclient.format = 32;
    msg.xclient.data.l[0] = CurrentTime;
    msg.xclient.data.l[1] = XEMBED_EMBEDDED_NOTIFY;
    msg.xclient.data.l[2] = t->host;
    msg.xclient.data.l[3] = 1;   /* XEmbed protocol version */
    msg.xclient.data.l[4] = (long)id;
    XSendEvent(t->dpy, w, False, NoEventMask, &msg);

    oriel_list_append(&t->icons, &ic->link);
    t->nicons++;

    /* The session surface: a TRAY_ADD event lets the WM put the icon
     * into its bar; the session surface id is the icon window XID so
     * geometry requests from the icon can be traced back. */
    if (t->session) {
        oriel_event e = {
            .type = ORIEL_EV_TRAY_ADD,
            .surface = (oriel_surface_id)w,
            .u.geom = { .x = 0, .y = 0, .w = ic->w, .h = ic->h },
        };
        oriel_session_dispatch(t->session, &e);
    }
    oriel_debug("tray: docked icon 0x%lx (%ux%u)", w, ic->w, ic->h);
}

oriel_signal *oriel_tray_icon_destroy_signal(oriel_tray_icon *ic)
{
    return ic ? &ic->obj.destroy : NULL;
}

static void tray_undock(oriel_x11_tray *t, Window w)
{
    oriel_tray_icon *ic = tray_find(t, w);
    if (!ic)
        return;
    oriel_list_unlink(&ic->link);
    t->nicons--;
    if (t->session) {
        oriel_event e = {
            .type = ORIEL_EV_TRAY_REMOVE,
            .surface = (oriel_surface_id)w,
        };
        oriel_session_dispatch(t->session, &e);
    }
    if (!ic->obj.tombstoned) {   /* §2.1: signal while intact */
        ic->obj.tombstoned = true;
        oriel_signal_emit(&ic->obj.destroy, ic);
    }
    free(ic);
    oriel_debug("tray: icon 0x%lx removed", w);
}

/* The icon resized itself; tell the WM so the bar can reflow. */
static void tray_icon_configure(oriel_x11_tray *t, oriel_tray_icon *ic)
{
    XWindowAttributes wa;
    if (!XGetWindowAttributes(t->dpy, ic->xid, &wa))
        return;
    ic->w = wa.width;
    ic->h = wa.height;
    if (t->session) {
        oriel_event e = {
            .type = ORIEL_EV_TRAY_UPDATE,
            .surface = (oriel_surface_id)ic->xid,
            .u.geom = { .x = 0, .y = 0, .w = ic->w, .h = ic->h },
        };
        oriel_session_dispatch(t->session, &e);
    }
}

/* ---- public API ---------------------------------------------------------- */

static void tray_obj_free(void *p) { free(p); }
static const oriel_object_type tray_type = { "oriel_x11_tray", tray_obj_free };

oriel_signal *oriel_x11_tray_destroy_signal(oriel_x11_tray *t)
{
    return t ? &t->obj.destroy : NULL;
}

oriel_x11_tray *oriel_x11_tray_new(oriel_x11 *x, oriel_session *s)
{
    if (!x || !x->dpy)
        return NULL;

    oriel_x11_tray *t = oriel_xcalloc(1, sizeof(*t));
    oriel_object_init(&t->obj, &tray_type, x->obj.owner);
    t->dpy = x->dpy;
    t->root = x->root;
    t->screen = x->screen;
    t->session = s;

    /* Tray-specific atoms (interned per tray: cheap, atomic). */
    char sel_name[64];
    snprintf(sel_name, sizeof(sel_name), "_NET_SYSTEM_TRAY_S%d", x->screen);
    t->selection = XInternAtom(x->dpy, sel_name, False);
    t->opcode = XInternAtom(x->dpy, "_NET_SYSTEM_TRAY_OPCODE", False);
    t->xembed = XInternAtom(x->dpy, "_XEMBED", False);
    t->xembed_info = XInternAtom(x->dpy, "_XEMBED_INFO", False);
    t->manager = x->atoms.manager_atom;

    /* The host window: the icon container.  1x1 and never mapped by
     * itself — the WM's bar maps/positions it (it is the surface the
     * icons are reparented into, so the WM only has to place ONE
     * window). */
    XSetWindowAttributes attrs = {
        .event_mask = SubstructureNotifyMask | StructureNotifyMask,
        .override_redirect = True,   /* the tray host is WM-owned geometry */
    };
    t->host = XCreateWindow(x->dpy, x->root, -1, -1, 1, 1, 0, CopyFromParent,
                            InputOutput, CopyFromParent,
                            CWEventMask | CWOverrideRedirect, &attrs);

    /* Take the selection.  A tray that already exists loses only if it
     * answers the challenge within the timeout; XSetSelectionOwner is
     * immediate, so the previous owner (if any, and alive) sees a
     * SelectionClear and should stand down. */
    XSetSelectionOwner(x->dpy, t->selection, t->host, CurrentTime);
    Window owner = XGetSelectionOwner(x->dpy, t->selection);
    if (owner != t->host) {
        oriel_error("tray: another tray already owns %s", sel_name);
        XDestroyWindow(x->dpy, t->host);
        free(t);
        return NULL;
    }

    /* Announce: MANAGER ClientMessage on the root.
     * data.l[0] = timestamp, [1] = manager atom, [2] = owner window. */
    XEvent msg = { .type = ClientMessage };
    msg.xclient.window = x->root;
    msg.xclient.message_type = t->manager;
    msg.xclient.format = 32;
    msg.xclient.data.l[0] = CurrentTime;
    msg.xclient.data.l[1] = (long)t->selection;
    msg.xclient.data.l[2] = (long)t->host;
    XSendEvent(x->dpy, x->root, False, StructureNotifyMask, &msg);

    oriel_list_init(&t->icons);
    oriel_info("tray: managing %s (host 0x%lx)", sel_name, t->host);
    return t;
}

void oriel_x11_tray_destroy(oriel_x11_tray *t)
{
    if (!t) return;
    if (t->obj.tombstoned) return;
    oriel_object_begin_destroy(&t->obj);
    /* Detach from the backend first: oriel_x11_close() also destroys
     * its tray, so a dangling x->tray here would double-free.  (Bug
     * found by the Eos DE teardown, v0.6 — exactly the job of the
     * test DE.) */
    if (t->owner && t->owner->tray == t)
        t->owner->tray = NULL;
    /* Give every icon back to the root before the host dies, so dock
     * apps see a ReparentNotify and can re-dock elsewhere instead of
     * their window being destroyed with the host. */
    oriel_list_link *p, *tmp;
    oriel_list_foreach_safe(&t->icons, p, tmp) {
        oriel_tray_icon *ic = oriel_list_entry(p, oriel_tray_icon, link);
        XReparentWindow(t->dpy, ic->xid, t->root, 0, 0);
        oriel_list_unlink(&ic->link);
        if (!ic->obj.tombstoned) {   /* §2.1: signal while intact */
            ic->obj.tombstoned = true;
            oriel_signal_emit(&ic->obj.destroy, ic);
        }
        free(ic);
    }
    if (t->host) {
        XSetSelectionOwner(t->dpy, t->selection, None, CurrentTime);
        XDestroyWindow(t->dpy, t->host);
    }
    oriel_object_release(&t->obj, &t->grave);
}

size_t oriel_x11_tray_count(const oriel_x11_tray *t)
{
    return t ? (size_t)t->nicons : 0;
}

oriel_tray_icon *oriel_x11_tray_first(oriel_x11_tray *t)
{
    if (!t || oriel_list_empty(&t->icons))
        return NULL;
    return oriel_list_entry(t->icons.next, oriel_tray_icon, link);
}

oriel_tray_icon *oriel_x11_tray_next(oriel_x11_tray *t, oriel_tray_icon *ic)
{
    if (!t || !ic || ic->link.next == &t->icons)
        return NULL;
    return oriel_list_entry(ic->link.next, oriel_tray_icon, link);
}

Window oriel_x11_tray_host(const oriel_x11_tray *t)
{
    return t ? t->host : None;
}

/* Position the host window (the WM's bar calls this with its tray area
 * geometry); icons are stacked left-to-right inside. */
void oriel_x11_tray_place(oriel_x11_tray *t, int x, int y, int w, int h)
{
    if (!t) return;
    XMoveResizeWindow(t->dpy, t->host, x, y, (unsigned)w, (unsigned)h);
    /* Reflow icons: 16px slots left-to-right, vertically centered. */
    int cx = 0;
    int slot = h > 0 ? h : 16;
    oriel_list_link *p;
    oriel_list_foreach(&t->icons, p) {
        oriel_tray_icon *ic = oriel_list_entry(p, oriel_tray_icon, link);
        int iw = ic->w > 0 ? ic->w : 16;
        int ih = ic->h > 0 ? ic->h : 16;
        int iy = (slot - ih) / 2;
        XMoveResizeWindow(t->dpy, ic->xid, cx, iy < 0 ? 0 : iy,
                          (unsigned)iw, (unsigned)ih);
        cx += iw + 2;
    }
    XRaiseWindow(t->dpy, t->host);
    XMapWindow(t->dpy, t->host);
    XFlush(t->dpy);
}

/* Route an X event to the tray.  Returns true when the event was
 * consumed (the WM loop should not process it further). */
bool oriel_x11_tray_handle_event(oriel_x11_tray *t, void *xevent)
{
    return oriel_x11_tray_handle_event_raw(t, xevent);
}

__attribute__((visibility("hidden"))) bool oriel_x11_tray_handle_event_raw(oriel_x11_tray *t, XEvent *ev)
{
    if (!t || !ev)
        return false;

    switch (ev->type) {
    case ClientMessage: {
        XClientMessageEvent *e = &ev->xclient;
        if (e->message_type == t->opcode && e->format == 32) {
            long op = e->data.l[1];
            Window w = (Window)e->data.l[2];
            switch (op) {
            case TRAY_REQUEST_DOCK:
                tray_dock(t, w, (uint32_t)e->data.l[3]);
                return true;
            case TRAY_BEGIN_MESSAGE:
            case TRAY_CANCEL_MESSAGE:
                /* Legacy messaging path: dock apps multiplex status
                 * text through tray messages.  Trays that don't show
                 * text may ignore it (the spec allows exactly that). */
                oriel_debug("tray: %s message from 0x%lx (ignored)",
                            op == TRAY_BEGIN_MESSAGE ? "begin" : "cancel",
                            e->window);
                return true;
            }
        }
        break;
    }
    case ConfigureNotify: {
        /* An embedded icon resized itself. */
        XConfigureEvent *e = &ev->xconfigure;
        oriel_tray_icon *ic = tray_find(t, e->window);
        if (ic) {
            tray_icon_configure(t, ic);
            return true;
        }
        break;
    }
    case DestroyNotify: {
        XDestroyWindowEvent *e = &ev->xdestroywindow;
        if (e->window == t->host) {
            oriel_warn("tray: host window destroyed");
            return false;
        }
        if (tray_find(t, e->window)) {
            tray_undock(t, e->window);
            return true;
        }
        break;
    }
    case ReparentNotify: {
        /* An icon leaving the host without dying = undock. */
        XReparentEvent *e = &ev->xreparent;
        if (e->parent != t->host && tray_find(t, e->window)) {
            tray_undock(t, e->window);
            return true;
        }
        break;
    }
    }
    return false;
}

bool oriel_x11_attach_tray(oriel_x11 *x, oriel_x11_tray *t)
{
    if (!x || !t)
        return false;
    if (x->tray) {
        oriel_warn("tray: backend already has a tray attached");
        return false;
    }
    /* The tray must live on this backend's display. */
    if (t->dpy != x->dpy) {
        oriel_warn("tray: display mismatch; create the tray with this backend");
        return false;
    }
    x->tray = t;
    t->owner = x;   /* destroy() must clear the backend's pointer */
    return true;
}
