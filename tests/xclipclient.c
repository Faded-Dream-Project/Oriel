/* xclipclient — E2E helper: a well-behaved clipboard *owner*.
 *
 * Phase 1 ("copy"): takes CLIPBOARD ownership, serves TARGETS + the
 *   data to any pasters (verifying the pre-adoption paste works).
 * Phase 2 (on stdin "quit" or after -q ms): the ICCCM-exit dance —
 *   converts CLIPBOARD_MANAGER to SAVE_TARGETS with the target list on
 *   the property, waits for the SelectionNotify (the manager adopted
 *   the data), then exits (the selection survives via the manager).
 * Phase 3 ("paste" mode, separate process): after the owner died,
 *   converts CLIPBOARD to UTF8_STRING and prints what it gets —
 *   proving the manager re-serves the adopted data.
 */
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

static Atom a_clipboard, a_targets, a_save_targets, a_clip_manager,
            a_utf8, a_manager;

static void serve(Display *d, XSelectionRequestEvent *e,
                  Atom type_atom, const unsigned char *data, int len,
                  Atom *types, int ntypes)
{
    XEvent n = { .type = SelectionNotify };
    n.xselection.requestor = e->requestor;
    n.xselection.selection = e->selection;
    n.xselection.target = e->target;
    n.xselection.time = e->time;
    n.xselection.property = e->property;
    if (e->target == a_targets) {
        XChangeProperty(d, e->requestor, e->property, XA_ATOM, 32,
                        PropModeReplace, (unsigned char *)types, ntypes);
    } else if (e->target == type_atom) {
        XChangeProperty(d, e->requestor, e->property, e->target, 8,
                        PropModeReplace, data, len);
    } else {
        n.xselection.property = None;
    }
    XSendEvent(d, e->requestor, False, NoEventMask, &n);
    XFlush(d);
}

int main(int argc, char **argv)
{
    const char *mode = "copy";
    const char *payload = "oriel-clipboard-e2e";
    int quit_ms = 3000;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-m") == 0 && i + 1 < argc) mode = argv[++i];
        else if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) payload = argv[++i];
        else if (strcmp(argv[i], "-q") == 0 && i + 1 < argc) quit_ms = atoi(argv[++i]);
    }
    Display *d = XOpenDisplay(NULL);
    if (!d) return 1;
    int scr = DefaultScreen(d);
    Window root = RootWindow(d, scr);

    a_clipboard    = XInternAtom(d, "CLIPBOARD", False);
    a_targets      = XInternAtom(d, "TARGETS", False);
    a_save_targets = XInternAtom(d, "SAVE_TARGETS", False);
    a_clip_manager = XInternAtom(d, "CLIPBOARD_MANAGER", False);
    a_utf8         = XInternAtom(d, "UTF8_STRING", False);
    a_manager      = XInternAtom(d, "MANAGER", False);

    Window win = XCreateSimpleWindow(d, root, -1, -1, 1, 1, 0, 0, 0);

    if (strcmp(mode, "paste") == 0) {
        /* Paste: convert CLIPBOARD -> UTF8_STRING, print the bytes. */
        XConvertSelection(d, a_clipboard, a_utf8, a_utf8, win, CurrentTime);
        for (int i = 0; i < 50; i++) {
            while (XPending(d)) {
                XEvent ev;
                XNextEvent(d, &ev);
                if (ev.type == SelectionNotify &&
                    ev.xselection.target == a_utf8) {
                    if (ev.xselection.property == None) {
                        printf("PASTE-EMPTY\n");
                        return 3;
                    }
                    Atom type;
                    int fmt;
                    unsigned long items, bytes;
                    unsigned char *prop = NULL;
                    XGetWindowProperty(d, win, a_utf8, 0, 1 << 16, True,
                                       AnyPropertyType, &type, &fmt,
                                       &items, &bytes, &prop);
                    printf("PASTE %.*s\n", (int)items,
                           prop ? (const char *)prop : "");
                    if (prop) XFree(prop);
                    return 0;
                }
            }
            usleep(100000);
        }
        printf("PASTE-TIMEOUT\n");
        return 4;
    }

    /* copy mode: own CLIPBOARD and serve it. */
    XSetSelectionOwner(d, a_clipboard, win, CurrentTime);
    if (XGetSelectionOwner(d, a_clipboard) != win) {
        printf("COPY-FAILED\n");
        return 2;
    }
    printf("COPIED\n");
    fflush(stdout);

    Atom types[2] = { a_utf8, a_targets };
    int len = (int)strlen(payload);
    for (int t = 0; t < quit_ms / 100; t++) {
        while (XPending(d)) {
            XEvent ev;
            XNextEvent(d, &ev);
            if (ev.type == SelectionRequest &&
                ev.xselectionrequest.selection == a_clipboard)
                serve(d, &ev.xselectionrequest, a_utf8,
                      (const unsigned char *)payload, len, types, 2);
        }
        usleep(100000);
    }

    /* The exit dance: ask the manager to save.  Target list property
     * carries UTF8_STRING; convert CLIPBOARD_MANAGER -> SAVE_TARGETS. */
    Window mgr = XGetSelectionOwner(d, a_clip_manager);
    if (!mgr) {
        printf("NO-MANAGER\n");
        return 5;
    }
    Atom savelist[1] = { a_utf8 };
    XChangeProperty(d, win, a_save_targets, XA_ATOM, 32, PropModeReplace,
                    (unsigned char *)savelist, 1);
    XConvertSelection(d, a_clip_manager, a_save_targets, a_save_targets,
                      win, CurrentTime);
    /* Keep serving CLIPBOARD conversions until the manager answers. */
    for (int i = 0; i < 50; i++) {
        while (XPending(d)) {
            XEvent ev;
            XNextEvent(d, &ev);
            if (ev.type == SelectionNotify &&
                ev.xselection.selection == a_clip_manager &&
                ev.xselection.target == a_save_targets) {
                printf("SAVED\n");
                fflush(stdout);
                /* Exit NOW: the manager owns the clipboard's future. */
                XCloseDisplay(d);
                return 0;
            }
            if (ev.type == SelectionRequest &&
                ev.xselectionrequest.selection == a_clipboard)
                serve(d, &ev.xselectionrequest, a_utf8,
                      (const unsigned char *)payload, len, types, 2);
        }
        usleep(100000);
    }
    printf("SAVE-TIMEOUT\n");
    return 6;
}
