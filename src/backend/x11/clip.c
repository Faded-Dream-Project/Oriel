/* Clipboard manager — ICCCM 2.6.3 / the freedesktop extension.
 *
 * The X11 clipboard dies with its owner: when you copy in an app and
 * quit it, the selection is gone.  A clipboard manager fixes that:
 *
 *   1. It owns the CLIPBOARD_MANAGER selection (manager-selection
 *      conventions, same dance as the system tray: MANAGER broadcast).
 *   2. A well-behaved client that owns CLIPBOARD and is about to exit
 *      converts CLIPBOARD_MANAGER to SAVE_TARGETS; the property on
 *      that request carries the target list (ATOM list) to save.
 *   3. The manager converts CLIPBOARD to each of those targets (one
 *      ICCCM transfer each), stores the bytes, takes ownership of
 *      CLIPBOARD itself, and only THEN answers the SAVE_TARGETS
 *      conversion — the timing rule from the spec (the owner quits
 *      once it sees the reply; INCR must never straddle it).
 *   4. From then on the manager serves the stored data to whoever
 *      pastes (TARGETS + the saved targets), until a new owner takes
 *      CLIPBOARD (SelectionClear: the manager stands down, the new
 *      content is the live clipboard again).
 *
 * Plain core Xlib — no new dependency, like every X feature here.
 */
#include "x11_int.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "oriel/log.h"
#include "oriel/util.h"

/* We refuse INCR (huge) transfers: a clipboard manager for a WM/DE
 * library should keep what fits; gigabyte clipboard blobs stay with
 * their owner (and the spec allows refusing via TARGET_SIZES). */
#define CLIP_MAX_PROPLEN (8u << 20)   /* 8 MiB per target */

/* One adopted (target, bytes) pair. */
struct clip_item {
    Atom             target;
    unsigned char   *data;
    unsigned long    len;
    oriel_list_link  link;
};

struct oriel_x11_clip {
    oriel_object      obj;      /* base: destroy + tombstone        */
    oriel_grave       grave;
    Display          *dpy;
    Window            root;
    oriel_session    *session;     /* events dispatched (may be NULL) */
    Window            win;         /* manager window (selection owner) */
    Atom              manager_sel; /* CLIPBOARD_MANAGER          */
    Atom              clipboard;   /* CLIPBOARD                  */
    Atom              targets, save_targets, multiple, incr, utf8_string;
    Atom              manager_atom;/* MANAGER (from the backend)  */

    oriel_list       item_list;    /* of struct clip_item            */
    size_t           nitems;
    bool             owning;       /* we own CLIPBOARD now           */

    /* In-flight SAVE_TARGETS (a conversion on manager_sel): collect
     * the requested targets, then answer. */
    bool             save_active;
    Window           save_requestor;
    Atom             save_property;
    Atom            *save_targets_list;
    size_t           save_n, save_i;
    uint32_t         save_timer;  /* loop watchdog, 0 = none       */
};

static void clip_finish_save(struct oriel_x11_clip *c);

/* Watchdog for a save whose owner died mid-transfer: the X server
 * never answers a conversion that was pending when the owner window
 * was destroyed, so without a timeout the save loop would wedge
 * forever with the adoption reply unsent.  Fire once per save; if it
 * is still in flight, adopt what was collected and answer. */
#define CLIP_SAVE_WATCHDOG_MS 3000

static void clip_save_timeout(void *ud)
{
    oriel_x11_clip *c = ud;
    c->save_timer = 0;
    if (!c->save_active)
        return;   /* finished before the timer fired */
    oriel_warn("clip: owner stopped answering mid-save; "
               "adopting what was collected");
    clip_finish_save(c);
}

static void clip_arm_save_watchdog(struct oriel_x11_clip *c)
{
    oriel_loop *l = c->session ? oriel_session_loop(c->session) : NULL;
    if (!l)
        return;   /* no session: no watchdog, only event-driven saves */
    if (c->save_timer)
        oriel_loop_del_timer(l, c->save_timer);
    c->save_timer = oriel_loop_add_timer(l, CLIP_SAVE_WATCHDOG_MS,
                                          clip_save_timeout, c);
}

/* ---- manager selection (ICCCM manager conventions) ------------------------ */

static bool clip_take_manager_selection(struct oriel_x11_clip *c)
{
    XSetSelectionOwner(c->dpy, c->manager_sel, c->win, CurrentTime);
    if (XGetSelectionOwner(c->dpy, c->manager_sel) != c->win) {
        oriel_error("clip: another clipboard manager already runs");
        return false;
    }
    /* MANAGER broadcast (data.l: timestamp, selection, owner window). */
    XEvent msg = { .type = ClientMessage };
    msg.xclient.window = c->root;
    msg.xclient.message_type = c->manager_atom;
    msg.xclient.format = 32;
    msg.xclient.data.l[0] = CurrentTime;
    msg.xclient.data.l[1] = (long)c->manager_sel;
    msg.xclient.data.l[2] = (long)c->win;
    XSendEvent(c->dpy, c->root, False, StructureNotifyMask, &msg);
    return true;
}

/* ---- adopted-data storage --------------------------------------------------- */

static void clip_clear_items(struct oriel_x11_clip *c)
{
    oriel_list_link *p, *tmp;
    oriel_list_foreach_safe(&c->item_list, p, tmp) {
        struct clip_item *it = oriel_list_entry(p, struct clip_item, link);
        oriel_list_unlink(&it->link);
        free(it->data);
        free(it);
    }
    c->nitems = 0;
}

static struct clip_item *clip_find(struct oriel_x11_clip *c, Atom target)
{
    oriel_list_link *p;
    oriel_list_foreach(&c->item_list, p) {
        struct clip_item *it = oriel_list_entry(p, struct clip_item, link);
        if (it->target == target)
            return it;
    }
    return NULL;
}

/* ---- public API -------------------------------------------------------------- */

static void clip_obj_free(void *p) { free(p); }
static const oriel_object_type clip_type = { "oriel_x11_clip", clip_obj_free };

__attribute__((visibility("hidden"))) oriel_signal *oriel_x11_clip_destroy_signal(oriel_x11_clip *c)
{
    return c ? &c->obj.destroy : NULL;
}

oriel_x11_clip *oriel_x11_clip_new(oriel_x11 *x, oriel_session *s)
{
    if (!x || !x->dpy)
        return NULL;
    struct oriel_x11_clip *c = oriel_xcalloc(1, sizeof(*c));
    oriel_object_init(&c->obj, &clip_type, x->obj.owner);
    c->dpy = x->dpy;
    c->root = x->root;
    c->session = s;
    c->manager_sel = XInternAtom(c->dpy, "CLIPBOARD_MANAGER", False);
    c->clipboard   = XInternAtom(c->dpy, "CLIPBOARD", False);
    c->targets     = XInternAtom(c->dpy, "TARGETS", False);
    c->save_targets = XInternAtom(c->dpy, "SAVE_TARGETS", False);
    c->multiple    = XInternAtom(c->dpy, "MULTIPLE", False);
    c->incr        = XInternAtom(c->dpy, "INCR", False);
    c->utf8_string = XInternAtom(c->dpy, "UTF8_STRING", False);
    c->manager_atom = x->atoms.manager_atom;

    XSetWindowAttributes attrs = {
        .event_mask = PropertyChangeMask,
        .override_redirect = True,
    };
    c->win = XCreateWindow(c->dpy, c->root, -1, -1, 1, 1, 0,
                           CopyFromParent, InputOutput, CopyFromParent,
                           CWEventMask | CWOverrideRedirect, &attrs);
    if (!clip_take_manager_selection(c)) {
        XDestroyWindow(c->dpy, c->win);
        free(c);
        return NULL;
    }
    oriel_list_init(&c->item_list);
    oriel_info("clip: clipboard manager ready (win 0x%lx)", c->win);
    return c;
}

void oriel_x11_clip_destroy(oriel_x11_clip *c)
{
    if (!c)
        return;
    if (c->obj.tombstoned) return;
    oriel_object_begin_destroy(&c->obj);
    if (c->save_timer && c->session) {
        oriel_loop *l = oriel_session_loop(c->session);
        if (l)
            oriel_loop_del_timer(l, c->save_timer);
    }
    clip_clear_items(c);
    free(c->save_targets_list);
    if (c->owning)
        XSetSelectionOwner(c->dpy, c->clipboard, None, CurrentTime);
    if (c->win) {
        XSetSelectionOwner(c->dpy, c->manager_sel, None, CurrentTime);
        XDestroyWindow(c->dpy, c->win);
    }
    oriel_object_release(&c->obj, &c->grave);
}

bool oriel_x11_clip_is_owning(const oriel_x11_clip *c)
{
    return c && c->owning;
}

bool oriel_x11_attach_clip(oriel_x11 *x, oriel_x11_clip *c)
{
    if (!x || !c)
        return false;
    if (x->clip) {
        oriel_warn("clip: backend already has a clipboard manager");
        return false;
    }
    if (c->dpy != x->dpy) {
        oriel_warn("clip: display mismatch; create it with this backend");
        return false;
    }
    x->clip = c;
    return true;
}

size_t oriel_x11_clip_count(const oriel_x11_clip *c)
{
    return c ? c->nitems : 0;
}

/* ---- SAVE_TARGETS adoption -------------------------------------------------- */

/* Convert CLIPBOARD to one target on our window; the SelectionNotify
 * handler (clip_handle_event) stores the property bytes and advances
 * the save loop.  Returns false when the transfer cannot start. */
static bool clip_convert_one(struct oriel_x11_clip *c)
{
    while (c->save_i < c->save_n) {
        Atom tgt = c->save_targets_list[c->save_i];
        c->save_i++;
        if (tgt == c->save_targets || tgt == c->targets ||
            tgt == c->multiple || tgt == c->incr)
            continue;   /* side-effect/meta targets: nothing to save */
        XConvertSelection(c->dpy, c->clipboard, tgt, tgt, c->win,
                          CurrentTime);
        return true;   /* wait for SelectionNotify */
    }
    /* All targets done: adopt CLIPBOARD, then answer SAVE_TARGETS. */
    clip_finish_save(c);
    return false;
}

static void clip_finish_save(struct oriel_x11_clip *c)
{
    if (!c->save_active)
        return;
    /* Take ownership of CLIPBOARD and serve the adopted data.  Only
     * after ownership is settled do we reply to the requestor — the
     * timing rule (the client may exit the moment it sees the reply). */
    if (c->nitems > 0) {
        XSetSelectionOwner(c->dpy, c->clipboard, c->win, CurrentTime);
        c->owning = true;
        oriel_info("clip: adopted CLIPBOARD (%zu target(s))", c->nitems);
    }
    XEvent notify = { .type = SelectionNotify };
    notify.xselection.requestor = c->save_requestor;
    notify.xselection.selection = c->manager_sel;
    notify.xselection.target = c->save_targets;
    notify.xselection.property = c->save_property;
    notify.xselection.time = CurrentTime;
    XSendEvent(c->dpy, c->save_requestor, False, NoEventMask, &notify);
    XFlush(c->dpy);
    c->save_active = false;
    if (c->save_timer) {
        oriel_loop *l = c->session ? oriel_session_loop(c->session) : NULL;
        if (l)
            oriel_loop_del_timer(l, c->save_timer);
        c->save_timer = 0;
    }
    free(c->save_targets_list);
    c->save_targets_list = NULL;
    c->save_n = c->save_i = 0;
}

/* A SelectionRequest on CLIPBOARD_MANAGER: the only legal request is
 * the SAVE_TARGETS conversion that starts an adoption. */
static void clip_manager_selection_request(oriel_x11_clip *c,
                                           XSelectionRequestEvent *e)
{
    if (e->target != c->save_targets) {
        /* Managers only implement SAVE_TARGETS; refuse the rest. */
        XEvent notify = { .type = SelectionNotify };
        notify.xselection.requestor = e->requestor;
        notify.xselection.selection = e->selection;
        notify.xselection.target = e->target;
        notify.xselection.property = None;
        notify.xselection.time = e->time;
        XSendEvent(c->dpy, e->requestor, False, NoEventMask, &notify);
        return;
    }
    /* Target list: the request property (ATOM list), or TARGETS of the
     * live CLIPBOARD when absent (the spec's fallback). */
    free(c->save_targets_list);
    c->save_targets_list = NULL;
    c->save_n = c->save_i = 0;
    Atom type = None;
    int fmt = 0;
    unsigned long items = 0, bytes = 0;
    unsigned char *prop = NULL;
    if (e->property != None &&
        XGetWindowProperty(c->dpy, e->requestor, e->property, 0, 1024,
                           True, XA_ATOM, &type, &fmt, &items, &bytes,
                           &prop) == Success && prop && fmt == 32) {
        c->save_targets_list = oriel_xmalloc(sizeof(Atom) *
                                             (size_t)(items ? items : 1));
        memcpy(c->save_targets_list, prop, sizeof(Atom) * items);
        c->save_n = items;
    }
    if (prop)
        XFree(prop);
    if (!c->save_n) {
        /* Ask the live owner for TARGETS instead; the answer arrives
         * as a SelectionNotify on our own conversion (property=tgt). */
        c->save_requestor = e->requestor;
        c->save_property = e->property;
        c->save_active = true;
        clip_arm_save_watchdog(c);
        XConvertSelection(c->dpy, c->clipboard, c->targets, c->targets,
                          c->win, CurrentTime);
        return;
    }
    c->save_requestor = e->requestor;
    c->save_property = e->property;
    c->save_active = true;
    clip_arm_save_watchdog(c);
    clip_convert_one(c);
}

/* The SelectionNotify of our CLIPBOARD conversions (both the TARGETS
 * probe and the per-target saves). */

/* Result of reading one conversion's property. */
enum clip_fetch {
    CLIP_FETCH_OK,        /* complete; out/out_len are valid          */
    CLIP_FETCH_INCR,      /* owner answered INCR: we keep what fits  */
    CLIP_FETCH_OVERSIZE,  /* bigger than the adoption cap: skip it   */
    CLIP_FETCH_ERROR      /* unreadable / empty                      */
};

/* Read the answer property in pages until bytes_after hits 0.  A
 * single XGetWindowProperty with a big long_length silently
 * truncates when the data exceeds it; a manager must never adopt a
 * truncated copy as if it were the whole content. */
static enum clip_fetch clip_fetch_property(struct oriel_x11_clip *c,
                                           Atom prop,
                                           unsigned char **out,
                                           size_t *out_len)
{
    unsigned char *all = NULL;
    size_t total = 0;
    long offset = 0;
    *out = NULL;
    *out_len = 0;
    for (;;) {
        Atom type = None;
        int fmt = 0;
        unsigned long items = 0, after = 0;
        unsigned char *data = NULL;
        if (XGetWindowProperty(c->dpy, c->win, prop, offset, 1 << 16,
                               False, AnyPropertyType, &type, &fmt,
                               &items, &after, &data) != Success || !data) {
            free(all);
            XDeleteProperty(c->dpy, c->win, prop);
            return CLIP_FETCH_ERROR;
        }
        if (type == c->incr) {
            XFree(data);
            free(all);
            /* We refuse INCR, so drop the property outright rather
             * than leaving the owner waiting for per-chunk deletes. */
            XDeleteProperty(c->dpy, c->win, prop);
            return CLIP_FETCH_INCR;
        }
        size_t bytes = items * (fmt == 32 ? 4 : (size_t)(fmt / 8));
        if (total + bytes > CLIP_MAX_PROPLEN) {
            XFree(data);
            free(all);
            XDeleteProperty(c->dpy, c->win, prop);
            return CLIP_FETCH_OVERSIZE;
        }
        unsigned char *grown = realloc(all, total + bytes);
        if (!grown) {
            free(data);
            free(all);
            XDeleteProperty(c->dpy, c->win, prop);
            return CLIP_FETCH_ERROR;
        }
        all = grown;
        memcpy(all + total, data, bytes);
        total += bytes;
        offset += (long)((bytes + 3) / 4);
        XFree(data);
        if (after == 0) {
            XDeleteProperty(c->dpy, c->win, prop);   /* polite delete */
            *out = all;
            *out_len = total;
            return CLIP_FETCH_OK;
        }
    }
}

static void clip_selection_notify(struct oriel_x11_clip *c, XSelectionEvent *e)
{
    if (e->selection != c->clipboard || e->requestor != c->win)
        return;
    if (!c->save_active)
        return;

    if (e->target == c->targets && c->save_n == 0) {
        /* TARGETS probe answered: that list is the save list. */
        if (e->property == None) {
            clip_finish_save(c);   /* no live owner: nothing to save */
            return;
        }
        Atom type = None;
        int fmt = 0;
        unsigned long items = 0, bytes = 0;
        unsigned char *prop = NULL;
        if (XGetWindowProperty(c->dpy, c->win, e->property, 0, 1024,
                               True, XA_ATOM, &type, &fmt, &items, &bytes,
                               &prop) != Success || !prop || fmt != 32) {
            if (prop) XFree(prop);
            clip_finish_save(c);
            return;
        }
        c->save_targets_list = oriel_xmalloc(sizeof(Atom) *
                                             (size_t)(items ? items : 1));
        for (unsigned long i = 0; i < items; i++)
            c->save_targets_list[i] = ((Atom *)prop)[i];
        c->save_n = items;
        XFree(prop);
        clip_convert_one(c);
        return;
    }

    /* One save conversion answered: store the bytes, next target. */
    if (e->property != None && !clip_find(c, e->target)) {
        unsigned char *data = NULL;
        size_t len = 0;
        switch (clip_fetch_property(c, e->property, &data, &len)) {
        case CLIP_FETCH_OK:
            if (len) {
                struct clip_item *it = oriel_xcalloc(1, sizeof(*it));
                it->target = e->target;
                it->len = len;
                it->data = data;
                oriel_list_append(&c->item_list, &it->link);
                c->nitems++;
                data = NULL;   /* owned by the item now */
            }
            break;
        case CLIP_FETCH_INCR:
            oriel_debug("clip: INCR target 0x%lx skipped", e->target);
            break;
        case CLIP_FETCH_OVERSIZE:
            oriel_warn("clip: target 0x%lx over %u MiB cap, skipped",
                       e->target, CLIP_MAX_PROPLEN >> 20);
            break;
        case CLIP_FETCH_ERROR:
            break;
        }
        free(data);
    }
    clip_convert_one(c);
}

/* Someone pastes while we own CLIPBOARD: serve the adopted data. */
static void clip_clipboard_selection_request(oriel_x11_clip *c,
                                             XSelectionRequestEvent *e)
{
    XEvent notify = { .type = SelectionNotify };
    notify.xselection.requestor = e->requestor;
    notify.xselection.selection = e->selection;
    notify.xselection.target = e->target;
    notify.xselection.time = e->time;
    notify.xselection.property = None;

    if (e->target == c->targets) {
        /* TARGETS: our saved targets + SAVE_TARGETS marker + MULTIPLE.
         * Fixed-limit removal (the old Atom list[64] silently hid
         * every offered format after the 64th from the TARGETS
         * reply, so clients could not negotiate them): count,
         * allocate, list them all.  Allocation failure answers
         * with no property set -- the standard "no targets" answer,
         * never a truncated lie. */
        size_t n = 2;   /* save_targets + multiple */
        oriel_list_link *p;
        oriel_list_foreach(&c->item_list, p) n++;
        Atom *list = calloc(n, sizeof(*list));
        if (!list) {
            oriel_warn("clip: out of memory listing %zu targets", n);
        } else {
            size_t k = 0;
            list[k++] = c->save_targets;
            list[k++] = c->multiple;
            oriel_list_foreach(&c->item_list, p) {
                struct clip_item *it =
                    oriel_list_entry(p, struct clip_item, link);
                list[k++] = it->target;
            }
            notify.xselection.property = e->property;
            XChangeProperty(c->dpy, e->requestor, e->property, XA_ATOM, 32,
                            PropModeReplace, (unsigned char *)list, (int)k);
            free(list);
        }
    } else if (e->target == c->multiple) {
        /* MULTIPLE: (target, property) pairs; serve each, answer once.
         * Implement it directly: for each pair convert from our store. */
        notify.xselection.property = e->property;
        Atom type = None;
        int fmt = 0;
        unsigned long items = 0, bytes = 0;
        unsigned char *prop = NULL;
        if (XGetWindowProperty(c->dpy, e->requestor, e->property, 0, 1024,
                               True, XA_ATOM, &type, &fmt, &items, &bytes,
                               &prop) == Success && prop && fmt == 32) {
            Atom *pairs = (Atom *)prop;
            for (unsigned long i = 0; i + 1 < items; i += 2) {
                struct clip_item *it = clip_find(c, pairs[i]);
                if (it)
                    XChangeProperty(c->dpy, e->requestor, pairs[i + 1],
                                    it->target, 8, PropModeReplace,
                                    it->data, (int)it->len);
            }
        }
        if (prop)
            XFree(prop);
    } else {
        struct clip_item *it = clip_find(c, e->target);
        if (it) {
            notify.xselection.property = e->property;
            XChangeProperty(c->dpy, e->requestor, e->property,
                            it->target, 8, PropModeReplace,
                            it->data, (int)it->len);
        }
    }
    XSendEvent(c->dpy, e->requestor, False, NoEventMask, &notify);
    XFlush(c->dpy);
}

/* A new owner took CLIPBOARD: we stand down and clear our copy. */
static void clip_selection_clear(struct oriel_x11_clip *c,
                                 XSelectionClearEvent *e)
{
    if (e->selection != c->clipboard || !c->owning)
        return;
    c->owning = false;
    clip_clear_items(c);
    oriel_info("clip: new CLIPBOARD owner, adopted data dropped");
}

/* ---- event routing ----------------------------------------------------------- */

bool oriel_x11_clip_handle_event(oriel_x11_clip *c, void *xevent)
{
    return oriel_x11_clip_handle_event_raw(c, xevent);
}

__attribute__((visibility("hidden"))) bool oriel_x11_clip_handle_event_raw(oriel_x11_clip *c, XEvent *ev)
{
    if (!c || !ev)
        return false;
    switch (ev->type) {
    case SelectionRequest: {
        XSelectionRequestEvent *e = &ev->xselectionrequest;
        if (e->selection == c->manager_sel && e->owner == c->win) {
            clip_manager_selection_request(c, e);
            return true;
        }
        if (e->selection == c->clipboard && e->owner == c->win) {
            clip_clipboard_selection_request(c, e);
            return true;
        }
        return false;
    }
    case SelectionNotify:
        clip_selection_notify(c, &ev->xselection);
        return ev->xselection.selection == c->clipboard;
    case SelectionClear:
        if (ev->xselectionclear.selection == c->clipboard) {
            clip_selection_clear(c, &ev->xselectionclear);
            return true;
        }
        if (ev->xselectionclear.selection == c->manager_sel) {
            oriel_warn("clip: replaced by another clipboard manager");
            return true;
        }
        return false;
    }
    return false;
}
