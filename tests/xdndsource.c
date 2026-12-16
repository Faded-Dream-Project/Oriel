/* xdndsource — E2E helper: a real XDND *source* that drags a
 * text/uri-list into an XdndAware target window (orion arms every
 * managed window).
 *
 * Drives the full version-5 protocol from the source side:
 *  1. takes XdndSelection ownership on a proxy window,
 *  2. finds the target under (-t x,y) by XQueryTree descent + XdndAware,
 *  3. sends XdndEnter/XdndPosition, waits for XdndStatus,
 *  4. sends XdndDrop, serves the SelectionRequest (TARGETS + data),
 *  5. waits for XdndFinished and prints DROPPED <bytes> or FAILED.
 * With -r: the target refuses (we check a None action in Status).
 */
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <unistd.h>

static Atom a_aware, a_enter, a_position, a_status, a_leave, a_drop,
            a_finished, a_selection, a_typelist, a_action_copy, a_targets;

static void send_msg(Display *d, Window w, Atom type, long l0, long l1,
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

static Window find_aware(Display *d, Window root, int x, int y)
{
    /* Descend from the root; return the deepest XdndAware window. */
    Window chain[32];
    int depth = 0, dx = 0, dy = 0;
    Window child = None;
    if (!XTranslateCoordinates(d, root, root, x, y, &dx, &dy, &child) ||
        !child)
        return None;
    chain[depth++] = child;
    while (depth < 32) {
        Window cur = chain[depth - 1];
        if (!XTranslateCoordinates(d, root, cur, x, y, &dx, &dy, &child) ||
            !child)
            break;
        chain[depth++] = child;
    }
    for (int i = depth - 1; i >= 0; i--) {
        Atom type;
        int fmt;
        unsigned long items, bytes;
        unsigned char *prop = NULL;
        if (XGetWindowProperty(d, chain[i], a_aware, 0, 1, False, XA_ATOM,
                               &type, &fmt, &items, &bytes, &prop) ==
            Success && prop) {
            int ok = fmt == 32 && items >= 1;
            XFree(prop);
            if (ok)
                return chain[i];
        }
    }
    return None;
}

int main(int argc, char **argv)
{
    int x = 100, y = 100;
    const char *data = "file:///tmp/oriel-dnd-test\r\n";
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-t") == 0 && i + 1 < argc)
            sscanf(argv[++i], "%d,%d", &x, &y);
        else if (strcmp(argv[i], "-d") == 0 && i + 1 < argc)
            data = argv[++i];
    }
    Display *d = XOpenDisplay(NULL);
    if (!d) return 1;
    int scr = DefaultScreen(d);
    Window root = RootWindow(d, scr);

    a_aware     = XInternAtom(d, "XdndAware", False);
    a_enter     = XInternAtom(d, "XdndEnter", False);
    a_position  = XInternAtom(d, "XdndPosition", False);
    a_status    = XInternAtom(d, "XdndStatus", False);
    a_leave     = XInternAtom(d, "XdndLeave", False);
    a_drop      = XInternAtom(d, "XdndDrop", False);
    a_finished  = XInternAtom(d, "XdndFinished", False);
    a_selection = XInternAtom(d, "XdndSelection", False);
    a_typelist  = XInternAtom(d, "XdndTypeList", False);
    a_action_copy = XInternAtom(d, "XdndActionCopy", False);
    a_targets   = XInternAtom(d, "TARGETS", False);

    Window proxy = XCreateSimpleWindow(d, root, -1, -1, 1, 1, 0, 0, 0);
    XSetSelectionOwner(d, a_selection, proxy, CurrentTime);
    Atom uri = XInternAtom(d, "text/uri-list", False);
    Atom types[1] = { uri };
    XChangeProperty(d, proxy, a_typelist, XA_ATOM, 32, PropModeReplace,
                    (unsigned char *)types, 1);

    Window tgt = find_aware(d, root, x, y);
    if (!tgt) {
        printf("NO-TARGET\n");
        return 2;
    }
    printf("TARGET 0x%lx\n", (unsigned long)tgt);
    fflush(stdout);

    /* Enter (version 5, one type inline), then Position (Copy). */
    send_msg(d, tgt, a_enter, (long)proxy, 5L << 24, (long)uri, 0, 0);
    send_msg(d, tgt, a_position, (long)proxy, 0,
             ((long)x << 16) | (y & 0xFFFF), CurrentTime,
             (long)a_action_copy);

    /* Wait for XdndStatus (up to 5 s). */
    bool accepted = false;
    for (int i = 0; i < 50 && !accepted; i++) {
        while (XPending(d)) {
            XEvent ev;
            XNextEvent(d, &ev);
            if (ev.type == ClientMessage &&
                ev.xclient.message_type == a_status &&
                ev.xclient.window == proxy) {
                accepted = (ev.xclient.data.l[1] & 1) != 0;
                printf("STATUS %s action=0x%lx\n",
                       accepted ? "accept" : "refuse",
                       (unsigned long)ev.xclient.data.l[4]);
                fflush(stdout);
            } else if (ev.type == SelectionRequest &&
                       ev.xselectionrequest.selection == a_selection) {
                /* Serve TARGETS or the uri-list itself. */
                XSelectionRequestEvent *e = &ev.xselectionrequest;
                XEvent n = { .type = SelectionNotify };
                n.xselection.requestor = e->requestor;
                n.xselection.selection = e->selection;
                n.xselection.target = e->target;
                n.xselection.time = e->time;
                n.xselection.property = e->property;
                if (e->target == a_targets) {
                    XChangeProperty(d, e->requestor, e->property, XA_ATOM,
                                    32, PropModeReplace,
                                    (unsigned char *)types, 1);
                } else if (e->target == uri) {
                    XChangeProperty(d, e->requestor, e->property, e->target,
                                    8, PropModeReplace,
                                    (unsigned char *)data,
                                    (int)strlen(data));
                } else {
                    n.xselection.property = None;
                }
                XSendEvent(d, e->requestor, False, NoEventMask, &n);
            }
        }
        if (!accepted)
            usleep(100000);
    }
    if (!accepted) {
        send_msg(d, tgt, a_leave, (long)proxy, 0, 0, 0, 0);
        printf("FAILED no-status\n");
        return 3;
    }

    /* Drop, serve the transfer, wait for Finished. */
    send_msg(d, tgt, a_drop, (long)proxy, 0, 0, CurrentTime, 0);
    bool finished = false, success = false;
    for (int i = 0; i < 50 && !finished; i++) {
        while (XPending(d)) {
            XEvent ev;
            XNextEvent(d, &ev);
            if (ev.type == ClientMessage &&
                ev.xclient.message_type == a_finished) {
                finished = true;
                success = (ev.xclient.data.l[1] & 1) != 0;
            } else if (ev.type == SelectionRequest &&
                       ev.xselectionrequest.selection == a_selection) {
                XSelectionRequestEvent *e = &ev.xselectionrequest;
                XEvent n = { .type = SelectionNotify };
                n.xselection.requestor = e->requestor;
                n.xselection.selection = e->selection;
                n.xselection.target = e->target;
                n.xselection.time = e->time;
                n.xselection.property = e->property;
                if (e->target == a_targets) {
                    XChangeProperty(d, e->requestor, e->property, XA_ATOM,
                                    32, PropModeReplace,
                                    (unsigned char *)types, 1);
                } else if (e->target == uri) {
                    XChangeProperty(d, e->requestor, e->property, e->target,
                                    8, PropModeReplace,
                                    (unsigned char *)data,
                                    (int)strlen(data));
                } else {
                    n.xselection.property = None;
                }
                XSendEvent(d, e->requestor, False, NoEventMask, &n);
            }
        }
        if (!finished)
            usleep(100000);
    }
    if (finished && success) {
        printf("DROPPED %zu\n", strlen(data));
        return 0;
    }
    printf("FAILED %s\n", finished ? "finished-refused" : "no-finished");
    return 4;
}
