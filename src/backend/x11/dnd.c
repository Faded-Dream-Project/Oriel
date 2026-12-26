/* XDND — the X drag-and-drop protocol (freedesktop, version 5).
 *
 * Two roles, both over plain Xlib (no new dependency):
 *
 *   TARGET (destination): an Oriel-built DE wants to ACCEPT drops — a
 *     file-manager window, a panel drop target, a desktop icon area.
 *     The window gets the XdndAware property; the backend's event loop
 *     turns XdndEnter/Position/Leave/Drop ClientMessages into
 *     ORIEL_EV_DND_* session events.  The DE answers POSITION with
 *     oriel_x11_dnd_reply(), and after DROP fetches the data with
 *     oriel_x11_dnd_request() — the bytes arrive as ORIEL_EV_DND_DATA
 *     and the final XdndFinished is sent automatically.
 *
 *   SOURCE: an Oriel-built app wants to START a drag.  The source takes
 *     ownership of the XdndSelection on an invisible proxy window,
 *     and Oriel drives the machine from plain pointer events (the WM
 *     loop feeds oriel_x11_dnd_source_motion(); release ends it):
 *     window-under-pointer discovery with XdndAware descent, Enter/
 *     Position/Leave/Drop emission, and selection serving when the
 *     target converts.  The target's XdndStatus/XdndFinished replies
 *     surface as ORIEL_EV_DND_STATUS / ORIEL_EV_DND_FINISHED.
 *
 * Wire reference (all ClientMessages format 32, unused fields zero):
 *   XdndEnter    src->tgt  l[0]=source win, l[1]=flags(version<<24 |
 *                          more-than-3-types bit0), l[2..4]=first 3 types
 *   XdndPosition src->tgt  l[0]=source, l[2]=(x<<16)|y root coords,
 *                          l[3]=timestamp, l[4]=requested action
 *   XdndStatus   tgt->src  l[0]=target win, l[1]=flags(bit0 accept,
 *                          bit1 want-motion), l[2]/l[3]=no-motion rect
 *                          (x<<16|y, w<<16|h), l[4]=accepted action
 *   XdndDrop     src->tgt  l[0]=source, l[2]=timestamp
 *   XdndLeave    src->tgt  l[0]=source
 *   XdndFinished tgt->src  l[0]=target win, l[1]=flags(bit0 success),
 *                          l[2]=completed action (version 5)
 */
#include "x11_int.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "oriel/log.h"
#include "oriel/util.h"

/* Protocol version Oriel speaks; negotiation takes min(source, target)
 * and both sides accept down to version 1. */
#define XDND_VERSION 5

/* Drop-data fetch cap: drops bigger than this are refused (the fetch
 * is a single property; INCR is not part of Oriel's XDND). */
#define XDND_MAX_FETCH (8u << 20)

struct oriel_x11_dnd {
    oriel_object   obj;      /* base: destroy + tombstone          */
    oriel_grave    grave;
    Display       *dpy;
    Window         root;
    oriel_session *session;    /* events dispatched here (may be NULL) */

    /* ---- target role (accepting drops) ---- */
    bool           target_armed;   /* oriel_x11_dnd_target_enable ran  */
    Window         tgt_cur;        /* our window under the drag        */
    Window         tgt_source;     /* the dragging source window       */
    uint32_t       tgt_version;    /* negotiated version               */
    oriel_dnd_action tgt_action;   /* action the source proposed       */
    uint32_t       tgt_time;       /* timestamp for XConvertSelection  */
    char         **tgt_types;      /* offered MIME names (owned)       */
    size_t         tgt_ntypes;
    Atom           tgt_fetch_type; /* in-flight async fetch (None=idle) */

    /* ---- source role (starting drags) ---- */
    bool           src_active;
    Window         src_win;        /* proxy window (selection owner)   */
    Atom           src_types[ORIEL_X11_DND_MAX_TYPES];
    size_t         src_ntypes;
    oriel_dnd_action src_action;   /* action we propose                */
    char          *src_data;       /* the offered bytes (we serve it)  */
    size_t         src_data_len;
    Window         src_target;     /* window we are hovering (None=no) */
    bool           src_accepted;   /* target's last Status said yes    */
    oriel_dnd_action src_tgt_action; /* action the target accepted     */
    int            src_last_x, src_last_y;

    /* interned atoms, shared by both roles */
    Atom aware, enter, position, status, leave, drop, finished,
         selection, type_list, action_copy, action_move, action_link,
         action_ask, action_private, incr, targets;
};

/* ---- internal ctor (x11.c owns the pointer) ------------------------------- */

static void tgt_free_types(oriel_x11_dnd *d);
static void tgt_reset(oriel_x11_dnd *d);
static void src_cleanup(oriel_x11_dnd *d);
static void src_send_leave(oriel_x11_dnd *d);

static void dnd_obj_free(void *p) { free(p); }
static const oriel_object_type dnd_type = { "oriel_x11_dnd", dnd_obj_free };

static oriel_x11_dnd *dnd_ctx_new(oriel_x11 *x)
{
    oriel_x11_dnd *d = oriel_xcalloc(1, sizeof(*d));
    oriel_object_init(&d->obj, &dnd_type, x->obj.owner);
    d->dpy = x->dpy;
    d->root = x->root;
    d->session = x->session;
    d->aware        = XInternAtom(d->dpy, "XdndAware", False);
    d->enter        = XInternAtom(d->dpy, "XdndEnter", False);
    d->position     = XInternAtom(d->dpy, "XdndPosition", False);
    d->status       = XInternAtom(d->dpy, "XdndStatus", False);
    d->leave        = XInternAtom(d->dpy, "XdndLeave", False);
    d->drop         = XInternAtom(d->dpy, "XdndDrop", False);
    d->finished     = XInternAtom(d->dpy, "XdndFinished", False);
    d->selection    = XInternAtom(d->dpy, "XdndSelection", False);
    d->type_list    = XInternAtom(d->dpy, "XdndTypeList", False);
    d->action_copy  = XInternAtom(d->dpy, "XdndActionCopy", False);
    d->action_move  = XInternAtom(d->dpy, "XdndActionMove", False);
    d->action_link  = XInternAtom(d->dpy, "XdndActionLink", False);
    d->action_ask   = XInternAtom(d->dpy, "XdndActionAsk", False);
    d->action_private = XInternAtom(d->dpy, "XdndActionPrivate", False);
    d->incr         = XInternAtom(d->dpy, "INCR", False);
    d->targets      = XInternAtom(d->dpy, "TARGETS", False);
    return d;
}

__attribute__((visibility("hidden"))) oriel_x11_dnd *oriel_x11_dnd_ctx_new(oriel_x11 *x)
{
    return dnd_ctx_new(x);
}

__attribute__((visibility("hidden"))) void oriel_x11_dnd_ctx_destroy(oriel_x11_dnd *d)
{
    if (!d)
        return;
    if (d->obj.tombstoned) return;
    oriel_object_begin_destroy(&d->obj);
    tgt_free_types(d);
    src_cleanup(d);
    oriel_object_release(&d->obj, &d->grave);
}

/* ---- action atom mapping ---------------------------------------------------- */

static oriel_dnd_action atom_to_action(oriel_x11_dnd *d, Atom a)
{
    if (a == d->action_move)    return ORIEL_DND_ACTION_MOVE;
    if (a == d->action_link)    return ORIEL_DND_ACTION_LINK;
    if (a == d->action_ask)     return ORIEL_DND_ACTION_ASK;
    if (a == d->action_private) return ORIEL_DND_ACTION_PRIVATE;
    if (a == d->action_copy)    return ORIEL_DND_ACTION_COPY;
    return ORIEL_DND_ACTION_NONE;
}

static Atom action_to_atom(oriel_x11_dnd *d, oriel_dnd_action a)
{
    switch (a) {
    case ORIEL_DND_ACTION_MOVE:    return d->action_move;
    case ORIEL_DND_ACTION_LINK:    return d->action_link;
    case ORIEL_DND_ACTION_ASK:     return d->action_ask;
    case ORIEL_DND_ACTION_PRIVATE: return d->action_private;
    default:                       return d->action_copy;
    }
}

/* ================================================================== */
/* Target role                                                         */
/* ================================================================== */

bool oriel_x11_dnd_target_enable(oriel_x11 *x, XID window)
{
    if (!x || !window)
        return false;
    if (!x->dnd) {
        x->dnd = dnd_ctx_new(x);
        if (!x->dnd)
            return false;
    }
    /* XdndAware: type XA_ATOM, one long, our version. */
    Atom ver = XDND_VERSION;
    XChangeProperty(x->dpy, window, x->dnd->aware, XA_ATOM, 32,
                    PropModeReplace, (unsigned char *)&ver, 1);
    x->dnd->target_armed = true;
    oriel_debug("dnd: XdndAware set on 0x%lx", (unsigned long)window);
    return true;
}

void oriel_x11_dnd_target_disable(oriel_x11 *x, XID window)
{
    if (!x || !x->dnd || !window)
        return;
    XDeleteProperty(x->dpy, window, x->dnd->aware);
}

static void tgt_free_types(oriel_x11_dnd *d)
{
    for (size_t i = 0; i < d->tgt_ntypes; i++)
        free(d->tgt_types[i]);
    free(d->tgt_types);
    d->tgt_types = NULL;
    d->tgt_ntypes = 0;
}

static void tgt_reset(oriel_x11_dnd *d)
{
    d->tgt_cur = None;
    d->tgt_source = None;
    d->tgt_version = 0;
    d->tgt_action = ORIEL_DND_ACTION_NONE;
    d->tgt_time = 0;
    d->tgt_fetch_type = None;
    tgt_free_types(d);
}

static void tgt_dispatch(oriel_x11_dnd *d, oriel_event_type t,
                         int x, int y)
{
    if (!d->session)
        return;
    oriel_event ev = {
        .type = t,
        .surface = (oriel_surface_id)d->tgt_cur,
        .u.dnd = { .x = x, .y = y, .action = d->tgt_action,
                   .timestamp = d->tgt_time },
    };
    oriel_session_dispatch(d->session, &ev);
}

/* Send XdndFinished to the source (version >= 2 only — older sources
 * do not expect it).  'performed' is the action we actually did.  The
 * event's window field names the RECIPIENT (the source window), per
 * the spec's examples; data.l[0] carries our (target) window. */
static void tgt_send_finished(oriel_x11_dnd *d, bool success,
                              oriel_dnd_action performed)
{
    if (d->tgt_source == None)
        return;
    if (d->tgt_version < 2)
        return;   /* v0/v1: no Finished message */
    XEvent msg = { .type = ClientMessage };
    msg.xclient.window = d->tgt_source;
    msg.xclient.message_type = d->finished;
    msg.xclient.format = 32;
    msg.xclient.data.l[0] = (long)d->tgt_cur;
    msg.xclient.data.l[1] = success ? 1 : 0;
    msg.xclient.data.l[2] = (long)action_to_atom(d, performed);
    XSendEvent(d->dpy, d->tgt_source, False, NoEventMask, &msg);
    XFlush(d->dpy);
}

/* Decode the type list of an XdndEnter (first three inline, the rest
 * from the source's XdndTypeList property when the flag bit says so). */
static void tgt_decode_types(oriel_x11_dnd *d, XClientMessageEvent *e)
{
    tgt_free_types(d);
    Atom inline3[3] = {
        (Atom)e->data.l[2], (Atom)e->data.l[3], (Atom)e->data.l[4],
    };
    if (e->data.l[1] & 1) {   /* more than three types */
        Atom type = None;
        int fmt = 0;
        unsigned long items = 0, bytes = 0;
        unsigned char *prop = NULL;
        if (XGetWindowProperty(d->dpy, d->tgt_source, d->type_list,
                               0, 1024, False, XA_ATOM, &type, &fmt,
                               &items, &bytes, &prop) == Success &&
            prop && fmt == 32) {
            d->tgt_types = oriel_xmalloc(sizeof(char *) *
                                         (size_t)(items ? items : 1));
            for (unsigned long i = 0; i < items; i++) {
                char *name = XGetAtomName(d->dpy, ((Atom *)prop)[i]);
                d->tgt_types[d->tgt_ntypes++] =
                    oriel_xstrdup(name ? name : "?");
                if (name)
                    XFree(name);
            }
        }
        if (prop)
            XFree(prop);
    }
    if (!d->tgt_ntypes) {   /* three (or fewer) inline types */
        d->tgt_types = oriel_xmalloc(sizeof(char *) * 3);
        for (size_t i = 0; i < 3; i++) {
            if (inline3[i] == None)
                continue;
            char *name = XGetAtomName(d->dpy, inline3[i]);
            d->tgt_types[d->tgt_ntypes++] =
                oriel_xstrdup(name ? name : "?");
            if (name)
                XFree(name);
        }
    }
}

/* XdndEnter/Position/Leave/Drop aimed at one of OUR windows. */
static bool tgt_handle_client_message(oriel_x11_dnd *d,
                                      XClientMessageEvent *e)
{
    if (e->message_type == d->enter) {
        tgt_reset(d);
        d->tgt_cur = e->window;
        d->tgt_source = (Window)e->data.l[0];
        d->tgt_version = (uint32_t)((e->data.l[1] >> 24) & 0xFF);
        if (d->tgt_version > XDND_VERSION)
            d->tgt_version = XDND_VERSION;
        tgt_decode_types(d, e);
        if (d->session) {
            const char **types =
                oriel_xmalloc(sizeof(char *) * (d->tgt_ntypes + 1));
            for (size_t i = 0; i < d->tgt_ntypes; i++)
                types[i] = d->tgt_types[i];
            types[d->tgt_ntypes] = NULL;
            oriel_event ev = {
                .type = ORIEL_EV_DND_ENTER,
                .surface = (oriel_surface_id)d->tgt_cur,
                .u.dnd_types = { .types = types, .ntypes = d->tgt_ntypes },
            };
            oriel_session_dispatch(d->session, &ev);
            free(types);
        }
        return true;
    }
    if (e->message_type == d->position) {
        d->tgt_cur = e->window;
        d->tgt_source = (Window)e->data.l[0];
        d->tgt_time = (uint32_t)e->data.l[3];
        d->tgt_action = atom_to_action(d, (Atom)e->data.l[4]);
        /* (x<<16)|y with signed 16-bit halves. */
        int x = (int16_t)((uint32_t)e->data.l[2] >> 16);
        int y = (int16_t)((uint32_t)e->data.l[2] & 0xFFFF);
        tgt_dispatch(d, ORIEL_EV_DND_POSITION, x, y);
        return true;
    }
    if (e->message_type == d->leave) {
        tgt_dispatch(d, ORIEL_EV_DND_LEAVE, 0, 0);
        tgt_reset(d);
        return true;
    }
    if (e->message_type == d->drop) {
        d->tgt_cur = e->window;
        d->tgt_source = (Window)e->data.l[0];
        d->tgt_time = (uint32_t)e->data.l[2];
        tgt_dispatch(d, ORIEL_EV_DND_DROP, 0, 0);
        return true;
    }
    return false;
}

/* The DE's answer to a DND_POSITION: accept/refuse and the action the
 * DE will perform.  The no-motion rectangle is set empty ("send another
 * Position when the mouse moves") — panels and toasts re-evaluate per
 * move; a DE wanting fewer messages can ignore positions itself. */
void oriel_x11_dnd_reply(oriel_x11 *x, bool accept, oriel_dnd_action action)
{
    if (!x || !x->dnd || !x->dnd->tgt_source)
        return;
    oriel_x11_dnd *d = x->dnd;
    XEvent msg = { .type = ClientMessage };
    msg.xclient.window = d->tgt_source;   /* recipient: the source */
    msg.xclient.message_type = d->status;
    msg.xclient.format = 32;
    msg.xclient.data.l[0] = (long)d->tgt_cur;
    msg.xclient.data.l[1] = accept ? 1 : 0;
    msg.xclient.data.l[2] = 0;   /* empty rect: send every move */
    msg.xclient.data.l[3] = 0;
    msg.xclient.data.l[4] =
        (long)(accept ? action_to_atom(d, action) : None);
    XSendEvent(d->dpy, d->tgt_source, False, NoEventMask, &msg);
    XFlush(d->dpy);
}

/* After DND_DROP: asynchronously fetch the data as 'type' (MIME name).
 * The bytes arrive as ORIEL_EV_DND_DATA; the XdndFinished(success) is
 * sent automatically when they do.  Returns false when no drag is in
 * flight or the type atom cannot be interned. */
bool oriel_x11_dnd_request(oriel_x11 *x, const char *type)
{
    if (!x || !x->dnd || !type || x->dnd->tgt_source == None)
        return false;
    oriel_x11_dnd *d = x->dnd;
    if (d->tgt_fetch_type != None)
        return false;   /* a fetch is already running */
    Atom target = XInternAtom(d->dpy, type, False);
    if (target == None)
        return false;
    /* ICCCM transfer: convert on our own window (it is the drop
     * target, we created it); the property lands there, delete=True. */
    XConvertSelection(d->dpy, d->selection, target, d->selection,
                      d->tgt_cur, d->tgt_time ? (Time)d->tgt_time
                                              : CurrentTime);
    d->tgt_fetch_type = target;
    XFlush(d->dpy);
    return true;
}

/* Drop completion without a data fetch (the DE refused or does not
 * need the bytes): tell the source how it went. */
void oriel_x11_dnd_finish(oriel_x11 *x, bool accepted,
                          oriel_dnd_action performed)
{
    if (!x || !x->dnd)
        return;
    tgt_send_finished(x->dnd, accepted, performed);
    tgt_reset(x->dnd);
}

/* SelectionNotify for the async fetch (selection = XdndSelection).
 * The property is read in pages until bytes_after is 0 — one
 * XGetWindowProperty call with a fixed long_length silently truncates
 * anything larger, and the drop would complete with partial data.
 * INCR stays refused (Oriel's XDND does not do incremental drops). */
static void tgt_selection_notify(oriel_x11_dnd *d, XSelectionEvent *e)
{
    if (d->tgt_fetch_type == None)
        return;
    bool ok = false;
    unsigned char *data = NULL;
    size_t len = 0;
    char *name = XGetAtomName(d->dpy, d->tgt_fetch_type);
    if (e->property != None) {
        unsigned char *all = NULL;
        size_t total = 0;
        long offset = 0;
        for (;;) {
            Atom type = None;
            int fmt = 0;
            unsigned long items = 0, after = 0;
            unsigned char *prop = NULL;
            if (XGetWindowProperty(d->dpy, e->requestor, e->property,
                                   offset, 1 << 16, False, AnyPropertyType,
                                   &type, &fmt, &items, &after, &prop) !=
                Success || !prop) {
                free(all);
                all = NULL;
                break;
            }
            if (type == d->incr) {   /* INCR unsupported for XDND */
                XFree(prop);
                free(all);
                all = NULL;
                oriel_debug("dnd: INCR fetch refused");
                break;
            }
            size_t bytes = items * (fmt == 32 ? 4 : (size_t)(fmt / 8));
            if (total + bytes > XDND_MAX_FETCH) {
                XFree(prop);
                free(all);
                all = NULL;
                oriel_warn("dnd: drop data over %u MiB cap, refused",
                           XDND_MAX_FETCH >> 20);
                break;
            }
            unsigned char *grown = realloc(all, total + bytes);
            if (!grown) {
                XFree(prop);
                free(all);
                all = NULL;
                break;
            }
            all = grown;
            memcpy(all + total, prop, bytes);
            total += bytes;
            offset += (long)((bytes + 3) / 4);
            XFree(prop);
            if (after == 0)
                break;
        }
        if (all) {
            data = all;
            len = total;
            ok = true;
            oriel_info("dnd: got %zu bytes of %s", len,
                       name ? name : "?");
        }
        XDeleteProperty(d->dpy, e->requestor, e->property);
    }
    if (d->session) {
        oriel_event ev = {
            .type = ORIEL_EV_DND_DATA,
            .surface = (oriel_surface_id)d->tgt_cur,
            .u.dnd_data = { .type = name ? name : "?", .data = data,
                            .len = len },
        };
        oriel_session_dispatch(d->session, &ev);
    }
    if (name)
        XFree(name);
    free(data);
    tgt_send_finished(d, ok, ok ? d->tgt_action : ORIEL_DND_ACTION_NONE);
    tgt_reset(d);
}

/* ================================================================== */
/* Source role                                                         */
/* ================================================================== */

static void src_cleanup(oriel_x11_dnd *d)
{
    if (!d->src_active)
        return;
    if (d->src_target != None)
        src_send_leave(d);
    if (d->src_win) {
        XSetSelectionOwner(d->dpy, d->selection, None, CurrentTime);
        XDestroyWindow(d->dpy, d->src_win);
        d->src_win = None;
    }
    free(d->src_data);
    d->src_data = NULL;
    d->src_data_len = 0;
    d->src_ntypes = 0;
    d->src_target = None;
    d->src_accepted = false;
    d->src_active = false;
}

static void src_send_enter(oriel_x11_dnd *d, uint32_t tgt_version)
{
    uint32_t ver = ORIEL_MIN(tgt_version, XDND_VERSION);
    XEvent msg = { .type = ClientMessage };
    msg.xclient.window = d->src_target;
    msg.xclient.message_type = d->enter;
    msg.xclient.format = 32;
    msg.xclient.data.l[0] = (long)d->src_win;
    msg.xclient.data.l[1] = (long)((ver << 24) |
                                   (d->src_ntypes > 3 ? 1 : 0));
    for (size_t i = 0; i < 3; i++)
        msg.xclient.data.l[2 + i] = (long)(i < d->src_ntypes
                                           ? d->src_types[i] : None);
    XSendEvent(d->dpy, d->src_target, False, NoEventMask, &msg);
}

static void src_send_position(oriel_x11_dnd *d)
{
    XEvent msg = { .type = ClientMessage };
    msg.xclient.window = d->src_target;
    msg.xclient.message_type = d->position;
    msg.xclient.format = 32;
    msg.xclient.data.l[0] = (long)d->src_win;
    msg.xclient.data.l[2] = (long)((d->src_last_x << 16) |
                                   (d->src_last_y & 0xFFFF));
    msg.xclient.data.l[3] = CurrentTime;
    msg.xclient.data.l[4] = (long)action_to_atom(d, d->src_action);
    XSendEvent(d->dpy, d->src_target, False, NoEventMask, &msg);
}

static void src_send_leave(oriel_x11_dnd *d)
{
    XEvent msg = { .type = ClientMessage };
    msg.xclient.window = d->src_target;
    msg.xclient.message_type = d->leave;
    msg.xclient.format = 32;
    msg.xclient.data.l[0] = (long)d->src_win;
    XSendEvent(d->dpy, d->src_target, False, NoEventMask, &msg);
}

/* Does this window speak XDND, and at which version? */
static bool win_xdnd_aware(oriel_x11_dnd *d, Window w, uint32_t *ver)
{
    Atom type = None;
    int fmt = 0;
    unsigned long items = 0, bytes = 0;
    unsigned char *prop = NULL;
    bool aware = false;
    if (w != None &&
        XGetWindowProperty(d->dpy, w, d->aware, 0, 1, False, XA_ATOM,
                           &type, &fmt, &items, &bytes, &prop) == Success &&
        prop && fmt == 32 && items >= 1) {
        if (ver)
            *ver = (uint32_t)((unsigned long *)prop)[0];
        aware = true;
    }
    if (prop)
        XFree(prop);
    return aware;
}

/* Find the XDND target window under (root_x, root_y): descend from the
 * root's child to the deepest window containing the point (the descent
 * chain, max 32 levels), then walk back up and pick the innermost
 * window carrying XdndAware — correct for both reparenting and plain
 * WMs, exactly like the GTK algorithm. */
static Window src_find_target(oriel_x11_dnd *d, int root_x, int root_y)
{
    Window chain[32];
    int depth = 0;
    int dx = 0, dy = 0;
    Window child = None;
    if (!XTranslateCoordinates(d->dpy, d->root, d->root, root_x, root_y,
                               &dx, &dy, &child) || child == None)
        return None;
    chain[depth++] = child;
    while (depth < 32) {
        Window cur = chain[depth - 1];
        if (!XTranslateCoordinates(d->dpy, d->root, cur, root_x, root_y,
                                   &dx, &dy, &child) || child == None)
            break;
        chain[depth++] = child;
    }
    for (int i = depth - 1; i >= 0; i--)
        if (win_xdnd_aware(d, chain[i], NULL))
            return chain[i];
    return None;
}

bool oriel_x11_dnd_begin(oriel_x11 *x, const char *type,
                         const void *data, size_t len)
{
    const char *types[1] = { type };
    return oriel_x11_dnd_begin_multi(x, types, 1, data, len);
}

bool oriel_x11_dnd_begin_multi(oriel_x11 *x, const char *const *types,
                               size_t ntypes, const void *data, size_t len)
{
    if (!x || !types || !ntypes || !data || !len)
        return false;
    if (x->dnd && x->dnd->src_active)
        return false;   /* a drag is already running */
    if (!x->dnd) {
        x->dnd = dnd_ctx_new(x);
        if (!x->dnd)
            return false;
    }
    oriel_x11_dnd *d = x->dnd;

    /* The proxy window: invisible, lives for the drag, owns the
     * XdndSelection.  Created with override-redirect so no WM (even
     * one built on Oriel) tries to manage it. */
    XSetWindowAttributes attrs = {
        .event_mask = NoEventMask,
        .override_redirect = True,
    };
    d->src_win = XCreateWindow(d->dpy, d->root, -1, -1, 1, 1, 0,
                               CopyFromParent, InputOutput, CopyFromParent,
                               CWEventMask | CWOverrideRedirect, &attrs);
    if (!d->src_win)
        return false;
    XSetSelectionOwner(d->dpy, d->selection, d->src_win, CurrentTime);

    d->src_data = oriel_xmalloc(len + 1);
    memcpy(d->src_data, data, len);
    d->src_data[len] = '\0';
    d->src_data_len = len;
    d->src_ntypes = 0;
    for (size_t i = 0; i < ntypes &&
                      d->src_ntypes < ORIEL_X11_DND_MAX_TYPES; i++) {
        if (!types[i] || !*types[i])
            continue;
        d->src_types[d->src_ntypes] = XInternAtom(d->dpy, types[i], False);
        d->src_ntypes++;
    }
    if (!d->src_ntypes) {
        free(d->src_data);
        d->src_data = NULL;
        return false;
    }
    /* XdndTypeList on the proxy: Enter only carries three types. */
    if (d->src_ntypes > 3)
        XChangeProperty(d->dpy, d->src_win, d->type_list, XA_ATOM, 32,
                        PropModeReplace,
                        (unsigned char *)d->src_types, (int)d->src_ntypes);

    d->src_action = ORIEL_DND_ACTION_COPY;
    d->src_target = None;
    d->src_accepted = false;
    d->src_tgt_action = ORIEL_DND_ACTION_NONE;
    oriel_x11_get_pointer(x, &d->src_last_x, &d->src_last_y);
    d->src_active = true;
    oriel_debug("dnd: source drag started (proxy 0x%lx, %zu type(s))",
                d->src_win, d->src_ntypes);
    return true;
}

bool oriel_x11_dnd_source_active(const oriel_x11 *x)
{
    return x && x->dnd && x->dnd->src_active;
}

void oriel_x11_dnd_source_motion(oriel_x11 *x, int root_x, int root_y)
{
    if (!x || !x->dnd || !x->dnd->src_active)
        return;
    oriel_x11_dnd *d = x->dnd;
    d->src_last_x = root_x;
    d->src_last_y = root_y;

    Window tgt = src_find_target(d, root_x, root_y);
    if (tgt == d->src_target) {
        /* Same window: the target asked for fewer messages via its
         * no-motion rectangle; we re-send Position only when it did not
         * accept yet, so refusals can turn into acceptances as the
         * pointer moves within the same window. */
        if (tgt != None && !d->src_accepted)
            src_send_position(d);
        return;
    }
    if (d->src_target != None)
        src_send_leave(d);
    d->src_target = tgt;
    d->src_accepted = false;
    if (tgt == None)
        return;
    uint32_t tgt_ver = XDND_VERSION;
    win_xdnd_aware(d, tgt, &tgt_ver);
    src_send_enter(d, tgt_ver);
    src_send_position(d);
}

/* Button release ends the drag.  Returns true when a drop was actually
 * delivered (the target had accepted); XdndFinished then arrives
 * asynchronously and is surfaced as ORIEL_EV_DND_FINISHED. */
bool oriel_x11_dnd_source_release(oriel_x11 *x)
{
    if (!x || !x->dnd || !x->dnd->src_active)
        return false;
    oriel_x11_dnd *d = x->dnd;
    bool dropped = false;
    if (d->src_target != None) {
        if (d->src_accepted) {
            XEvent msg = { .type = ClientMessage };
            msg.xclient.window = d->src_target;
            msg.xclient.message_type = d->drop;
            msg.xclient.format = 32;
            msg.xclient.data.l[0] = (long)d->src_win;
            msg.xclient.data.l[2] = CurrentTime;
            XSendEvent(d->dpy, d->src_target, False, NoEventMask, &msg);
            dropped = true;
            /* Keep the proxy + selection alive until XdndFinished (or
             * oriel_x11_dnd_source_abort): the target still converts. */
        } else {
            src_send_leave(d);
            d->src_target = None;
        }
    }
    XFlush(d->dpy);
    return dropped;
}

/* Abort a drag (Escape pressed, window died, target never answered). */
void oriel_x11_dnd_source_abort(oriel_x11 *x)
{
    if (!x || !x->dnd)
        return;
    src_cleanup(x->dnd);
}

/* XdndStatus / XdndFinished from the target, addressed to our proxy. */
static bool src_handle_client_message(oriel_x11_dnd *d,
                                      XClientMessageEvent *e)
{
    if (!d->src_active || e->window != d->src_win)
        return false;
    if (e->message_type == d->status) {
        if ((Window)e->data.l[0] != d->src_target)
            return true;   /* stale reply after a Leave: drop it */
        d->src_accepted = (e->data.l[1] & 1) != 0;
        d->src_tgt_action = atom_to_action(d, (Atom)e->data.l[4]);
        if (d->session) {
            oriel_event ev = {
                .type = ORIEL_EV_DND_STATUS,
                .surface = (oriel_surface_id)d->src_target,
                .u.dnd = { .x = d->src_last_x, .y = d->src_last_y,
                           .action = d->src_tgt_action, .timestamp = 0 },
            };
            oriel_session_dispatch(d->session, &ev);
        }
        return true;
    }
    if (e->message_type == d->finished) {
        bool success = (e->data.l[1] & 1) != 0;
        oriel_dnd_action done = atom_to_action(d, (Atom)e->data.l[2]);
        if (d->session) {
            oriel_event ev = {
                .type = ORIEL_EV_DND_FINISHED,
                .surface = (oriel_surface_id)d->src_target,
                .u.dnd = { .x = d->src_last_x, .y = d->src_last_y,
                           .action = done, .timestamp = 0 },
            };
            oriel_session_dispatch(d->session, &ev);
        }
        oriel_debug("dnd: finished (%s)", success ? "success" : "refused");
        src_cleanup(d);
        return true;
    }
    return false;
}

/* SelectionRequest on our proxy: the target wants the data. */
static void src_selection_request(oriel_x11_dnd *d, XSelectionRequestEvent *e)
{
    if (!d->src_active || e->owner != d->src_win)
        return;

    XEvent notify = { .type = SelectionNotify };
    notify.xselection.requestor = e->requestor;
    notify.xselection.selection = e->selection;
    notify.xselection.target = e->target;
    notify.xselection.time = e->time;
    notify.xselection.property = None;

    if (e->target == d->targets) {   /* TARGETS: the offered types */
        notify.xselection.property = e->property;
        XChangeProperty(d->dpy, e->requestor, e->property, XA_ATOM, 32,
                        PropModeReplace, (unsigned char *)d->src_types,
                        (int)d->src_ntypes);
    } else {
        /* Serve the blob for any of the offered type atoms; anything
         * else (MULTIPLE, TIMESTAMP, ...) is refused politely. */
        for (size_t i = 0; i < d->src_ntypes; i++) {
            if (e->target == d->src_types[i]) {
                notify.xselection.property = e->property;
                XChangeProperty(d->dpy, e->requestor, e->property,
                                e->target, 8, PropModeReplace,
                                (unsigned char *)d->src_data,
                                (int)d->src_data_len);
                break;
            }
        }
    }
    XSendEvent(d->dpy, e->requestor, False, NoEventMask, &notify);
    XFlush(d->dpy);
}

/* ================================================================== */
/* Event routing (called from oriel_x11_handle_event)                   */
/* ================================================================== */

bool oriel_x11_dnd_handle_event(oriel_x11_dnd *d, void *xevent)
{
    return oriel_x11_dnd_handle_event_raw(d, xevent);
}

__attribute__((visibility("hidden"))) bool oriel_x11_dnd_handle_event_raw(oriel_x11_dnd *d, XEvent *ev)
{
    if (!d || !ev)
        return false;
    switch (ev->type) {
    case ClientMessage:
        if (!d->target_armed && !d->src_active)
            return false;
        if (tgt_handle_client_message(d, &ev->xclient))
            return true;
        return src_handle_client_message(d, &ev->xclient);
    case SelectionNotify:
        if (ev->xselection.selection == d->selection) {
            tgt_selection_notify(d, &ev->xselection);
            return true;
        }
        return false;
    case SelectionRequest:
        if (ev->xselectionrequest.selection == d->selection) {
            src_selection_request(d, &ev->xselectionrequest);
            return true;
        }
        return false;
    case SelectionClear:
        if (ev->xselectionclear.selection == d->selection && d->src_active) {
            oriel_warn("dnd: XdndSelection lost mid-drag");
            src_cleanup(d);
            return true;
        }
        return false;
    }
    return false;
}
