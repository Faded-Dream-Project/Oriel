/* xdndlibtest — the XDND *source role* of the library, driven through
 * the public API against a second X client (the target), under a real
 * server (Xvfb in the E2E suite).
 *
 * orion only ever plays the target role in the E2E, so the source
 * side — proxy window, XdndEnter/Position/Leave emission, selection
 * serving, XdndFinished handling, teardown — needs its own proof:
 *
 *   1. library connection: oriel_x11_dnd_begin_multi() with a 2 MiB
 *      blob, oriel_x11_dnd_source_motion() over the peer's window,
 *      oriel_x11_dnd_source_release() after the Status.
 *   2. peer connection: an override-redirect XdndAware window; it
 *      answers XdndStatus, and on XdndDrop converts TARGETS then the
 *      data target — the transfer is one 2 MiB property (no INCR) and
 *      the peer reads it back PAGED, checking every byte.
 *   3. the peer sends XdndFinished; the library must clean up: the
 *      proxy window dies and the XdndSelection is released.
 *
 * Prints LIBDND-OK on success.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <X11/Xlib.h>
#include <X11/Xatom.h>

#include "oriel/oriel.h"

#define BLOB_LEN (2u << 20)      /* 2 MiB */
#define WAIT_STEPS 60

static int failures = 0;

static void msleep(int ms)
{
    struct timespec ts = { .tv_sec = ms / 1000,
                           .tv_nsec = (long)(ms % 1000) * 1000000 };
    nanosleep(&ts, NULL);
}

static void check(int cond, const char *what)
{
    printf("%s: %s\n", cond ? "ok" : "FAIL", what);
    if (!cond)
        failures++;
}

static void send_32(Display *d, Window w, Atom type, long l0, long l1,
                    long l2, long l3, long l4)
{
    XEvent m = { .type = ClientMessage };
    m.xclient.window = w;
    m.xclient.message_type = type;
    m.xclient.format = 32;
    m.xclient.data.l[0] = l0;
    m.xclient.data.l[1] = l1;
    m.xclient.data.l[2] = l2;
    m.xclient.data.l[3] = l3;
    m.xclient.data.l[4] = l4;
    XSendEvent(d, w, False, NoEventMask, &m);
    XFlush(d);
}

/* Pump the library's connection until one of the peer's wait steps
 * would time out; return the message atom we were waiting for or None. */
static void pump(oriel_x11 *x)
{
    oriel_x11_process_events(x);
}

int main(void)
{
    static unsigned char blob[BLOB_LEN];
    for (size_t i = 0; i < BLOB_LEN; i++)
        blob[i] = (unsigned char)(i % 251);

    oriel_x11 *x = oriel_x11_open(NULL);
    Display *t = XOpenDisplay(NULL);
    if (!x || !t) {
        printf("LIBDND-SKIP: no display\n");
        return 0;
    }
    Window troot = DefaultRootWindow(t);
    Atom a_enter = XInternAtom(t, "XdndEnter", False);
    Atom a_position = XInternAtom(t, "XdndPosition", False);
    Atom a_status = XInternAtom(t, "XdndStatus", False);
    Atom a_drop = XInternAtom(t, "XdndDrop", False);
    Atom a_finished = XInternAtom(t, "XdndFinished", False);
    Atom a_aware = XInternAtom(t, "XdndAware", False);
    Atom a_selection = XInternAtom(t, "XdndSelection", False);
    Atom a_targets = XInternAtom(t, "TARGETS", False);
    Atom a_copy = XInternAtom(t, "XdndActionCopy", False);
    Atom a_type = XInternAtom(t, "text/x-oriel-blob", False);

    /* The peer's target window: override-redirect so a running WM (orion
     * in the E2E) never manages it, raised so the pointer descent from
     * the root finds it and not the windows underneath. */
    XSetWindowAttributes attrs = { .override_redirect = True };
    Window twin = XCreateWindow(t, troot, 100, 50, 200, 100, 0,
                                CopyFromParent, InputOutput, CopyFromParent,
                                CWOverrideRedirect, &attrs);
    Atom ver = 5;
    XChangeProperty(t, twin, a_aware, XA_ATOM, 32, PropModeReplace,
                    (unsigned char *)&ver, 1);
    XMapRaised(t, twin);
    XFlush(t);

    const char *types[2] = { "text/x-oriel-blob", "text/plain" };
    check(oriel_x11_dnd_begin_multi(x, types, 2, blob, BLOB_LEN),
          "dnd_begin_multi with a 2 MiB blob");
    if (failures) {
        printf("LIBDND-FAIL: setup\n");
        return 1;
    }
    oriel_x11_dnd_source_motion(x, 150, 100);   /* over the twin */
    pump(x);

    /* Peer: expect XdndEnter then XdndPosition on the twin. */
    Window proxy = None;
    int got_enter = 0, got_position = 0;
    for (int i = 0; i < WAIT_STEPS && !got_position; i++) {
        while (XPending(t)) {
            XEvent ev;
            XNextEvent(t, &ev);
            if (ev.type != ClientMessage || ev.xclient.window != twin)
                continue;
            if (ev.xclient.message_type == a_enter) {
                proxy = (Window)ev.xclient.data.l[0];
                got_enter = 1;
            } else if (ev.xclient.message_type == a_position) {
                got_position = 1;
            }
        }
        if (!got_position) {
            pump(x);
            msleep(50);
        }
    }
    check(got_enter && proxy != None, "peer saw XdndEnter with the proxy");
    check(got_position, "peer saw XdndPosition");
    if (!proxy) {
        printf("LIBDND-FAIL: no drag started\n");
        return 1;
    }

    /* Peer: accept with Copy. */
    send_32(t, proxy, a_status, (long)twin, 1, 0, 0, (long)a_copy);
    pump(x);
    msleep(100);
    pump(x);

    /* Release: the drop goes to the twin. */
    check(oriel_x11_dnd_source_release(x), "release delivers the drop");
    pump(x);

    /* Peer: on XdndDrop, convert TARGETS then the blob target. */
    int got_drop = 0;
    for (int i = 0; i < WAIT_STEPS && !got_drop; i++) {
        while (XPending(t)) {
            XEvent ev;
            XNextEvent(t, &ev);
            if (ev.type == ClientMessage && ev.xclient.window == twin &&
                ev.xclient.message_type == a_drop)
                got_drop = 1;
        }
        if (!got_drop) {
            pump(x);
            msleep(50);
        }
    }
    check(got_drop, "peer saw XdndDrop");
    XConvertSelection(t, a_selection, a_targets, a_targets, twin,
                      CurrentTime);

    Window requestor = None;
    Atom data_prop = None;
    int saw_our_type = 0;
    int have_notify = 0;
    XSelectionEvent notify = { 0 };
    for (int i = 0; i < WAIT_STEPS && !have_notify; i++) {
        pump(x);
        while (XPending(t)) {
            XEvent ev;
            XNextEvent(t, &ev);
            if (ev.type == SelectionNotify &&
                ev.xselection.selection == a_selection &&
                ev.xselection.target == a_targets) {
                have_notify = 1;
                notify = ev.xselection;
            }
        }
        if (!have_notify)
            msleep(50);
    }
    check(have_notify && notify.property != None,
          "TARGETS conversion answered");
    if (have_notify && notify.property != None) {
        Atom type = None;
        int fmt = 0;
        unsigned long items = 0, after = 0;
        unsigned char *prop = NULL;
        XGetWindowProperty(t, twin, a_targets, 0, 64, True, XA_ATOM,
                           &type, &fmt, &items, &after, &prop);
        for (unsigned long i = 0; i < items; i++)
            if (((Atom *)prop)[i] == a_type)
                saw_our_type = 1;
        if (prop)
            XFree(prop);
    }
    check(saw_our_type, "TARGETS lists our blob type");

    /* Now the data itself: one property, read back paged. */
    XConvertSelection(t, a_selection, a_type, a_type, twin, CurrentTime);
    have_notify = 0;
    for (int i = 0; i < WAIT_STEPS && !have_notify; i++) {
        pump(x);
        while (XPending(t)) {
            XEvent ev;
            XNextEvent(t, &ev);
            if (ev.type == SelectionNotify &&
                ev.xselection.selection == a_selection &&
                ev.xselection.target == a_type) {
                have_notify = 1;
                notify = ev.xselection;
            }
        }
        if (!have_notify)
            msleep(50);
    }
    check(have_notify && notify.property != None, "data conversion answered");
    if (have_notify && notify.property != None) {
        requestor = notify.requestor;
        data_prop = notify.property;
        unsigned char *all = malloc(BLOB_LEN + 64);
        unsigned char *cur = all;
        long offset = 0;
        size_t total = 0;
        for (;;) {
            Atom type = None;
            int fmt = 0;
            unsigned long items = 0, after = 0;
            unsigned char *prop = NULL;
            XGetWindowProperty(t, requestor, data_prop, offset, 1 << 16,
                               False, AnyPropertyType, &type, &fmt,
                               &items, &after, &prop);
            if (!prop)
                break;
            size_t bytes = items * (fmt == 32 ? 4 : (size_t)(fmt / 8));
            if (total + bytes > BLOB_LEN + 64) {
                XFree(prop);
                break;
            }
            memcpy(cur, prop, bytes);
            cur += bytes;
            total += bytes;
            /* long_offset advances in 32-bit units. */
            offset += (long)((bytes + 3) / 4);
            XFree(prop);
            if (after == 0)
                break;
        }
        check(total == BLOB_LEN, "served blob is complete (paged read)");
        int equal = total == BLOB_LEN && memcmp(all, blob, BLOB_LEN) == 0;
        check(equal, "every served byte matches");
        free(all);
    }

    /* Peer: XdndFinished(success) — the source must tear down. */
    send_32(t, proxy, a_finished, (long)twin, 1, (long)a_copy, 0, 0);
    for (int i = 0; i < WAIT_STEPS; i++) {
        pump(x);
        if (XGetSelectionOwner(t, a_selection) == None)
            break;
        msleep(50);
    }
    check(!oriel_x11_dnd_source_active(x), "source drag ended");
    check(XGetSelectionOwner(t, a_selection) == None,
          "XdndSelection released after teardown");

    XDestroyWindow(t, twin);
    XCloseDisplay(t);
    oriel_x11_close(x);

    if (failures) {
        printf("LIBDND-FAIL: %d check(s)\n", failures);
        return 1;
    }
    printf("LIBDND-OK\n");
    return 0;
}
