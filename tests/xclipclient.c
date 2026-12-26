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
 *
 * Extra modes for the transfer-behaviour tests:
 *   copy-incr: UTF8_STRING served normally PLUS an
 *     application/x-oriel-big target served via INCR (512 KiB in
 *     64 KiB chunks).  A clipboard manager that does not do INCR must
 *     skip it, adopt UTF8_STRING and still answer SAVED.
 *   copy-die-mid-save: two targets; the SAVE_TARGETS dance runs, the
 *     first CLIPBOARD conversion is served, then the client exits
 *     hard mid-save — the manager must adopt what it already has and
 *     survive the reply to a dead requestor window.
 *   copy-big: a single >8 MiB UTF8_STRING payload in ONE property
 *     (no INCR).  The manager documents a cap; it must not store a
 *     silently truncated copy.
 *   copy-many: owns CLIPBOARD with SEVENTY formats (UTF8_STRING plus
 *     69 invented ones) and hands all 70 to the manager in the exit
 *     dance -- fixed-limit regression: the manager's TARGETS reply
 *     used to cap at 64 entries and hid formats from negotiation.
 *   targets mode (separate process): converts CLIPBOARD -> TARGETS
 *     and prints the answer size ("NTARGETS n") plus TARGETS-OK /
 *     TARGETS-MISSING for the 70-format case.
 */
#define _DEFAULT_SOURCE
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

static Atom a_clipboard, a_targets, a_save_targets, a_clip_manager,
            a_utf8, a_manager, a_incr, a_big;

static unsigned char bigbuf[9u << 20];   /* the >8 MiB payload */
static unsigned char chunkbuf[64 * 1024];/* one INCR chunk        */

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

/* Serve the application/x-oriel-big target as an INCR transfer on the
 * requestor's window: property type INCR carries the total size, then
 * each PropertyNotify(delete) we write the next 64 KiB chunk, ending
 * with a zero-length write. */
static void serve_incr_first(Display *d, XSelectionRequestEvent *e)
{
    const long total = (long)sizeof(bigbuf);
    XSelectInput(d, e->requestor, PropertyChangeMask);
    XChangeProperty(d, e->requestor, e->property, a_incr, 32, PropModeReplace,
                    (unsigned char *)&total, 1);
    XEvent n = { .type = SelectionNotify };
    n.xselection.requestor = e->requestor;
    n.xselection.selection = e->selection;
    n.xselection.target = e->target;
    n.xselection.time = e->time;
    n.xselection.property = e->property;
    XSendEvent(d, e->requestor, False, NoEventMask, &n);
    XFlush(d);
}

static void serve_incr_next(Display *d, Window requestor)
{
    static long sent = 0;
    if (sent >= (long)sizeof(bigbuf)) {
        XChangeProperty(d, requestor, a_big, a_big, 8, PropModeReplace,
                        (unsigned char *)"", 0);   /* terminator */
        return;
    }
    long n = (long)sizeof(chunkbuf);
    if (sent + n > (long)sizeof(bigbuf))
        n = (long)sizeof(bigbuf) - sent;
    memcpy(chunkbuf, bigbuf + sent, (size_t)n);
    sent += n;
    XChangeProperty(d, requestor, a_big, a_big, 8, PropModeReplace,
                    chunkbuf, (int)n);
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
    a_incr         = XInternAtom(d, "INCR", False);
    a_big          = XInternAtom(d, "application/x-oriel-big", False);

    Window win = XCreateSimpleWindow(d, root, -1, -1, 1, 1, 0, 0, 0);

    if (strcmp(mode, "targets") == 0) {
        /* Read the manager's TARGETS answer: every adopted format
         * must be listed -- a truncated list lies to negotiators. */
        XConvertSelection(d, a_clipboard, a_targets, a_targets, win,
                          CurrentTime);
        for (int i = 0; i < 50; i++) {
            while (XPending(d)) {
                XEvent ev;
                XNextEvent(d, &ev);
                if (ev.type == SelectionNotify &&
                    ev.xselection.target == a_targets) {
                    if (ev.xselection.property == None) {
                        printf("NTARGETS 0\nTARGETS-MISSING\n");
                        return 3;
                    }
                    Atom type;
                    int fmt;
                    unsigned long items, bytes;
                    unsigned char *prop = NULL;
                    XGetWindowProperty(d, win, a_targets, 0, 1 << 16,
                                       True, XA_ATOM, &type, &fmt,
                                       &items, &bytes, &prop);
                    printf("NTARGETS %lu\n", items);
                    /* the 70 copy-many formats must all be there */
                    int missing = 0;
                    Atom want[70];
                    want[0] = a_utf8;
                    char nm[64];
                    for (int k = 1; k < 70; k++) {
                        snprintf(nm, sizeof(nm),
                                 "application/x-oriel-t%d", k);
                        want[k] = XInternAtom(d, nm, False);
                    }
                    for (int k = 0; k < 70; k++) {
                        int found = 0;
                        for (unsigned long j = 0; j < items && !found; j++)
                            if (((Atom *)prop)[j] == want[k]) found = 1;
                        if (!found) missing = 1;
                    }
                    if (prop) XFree(prop);
                    printf(missing ? "TARGETS-MISSING\n"
                                   : "TARGETS-OK\n");
                    return missing ? 8 : 0;
                }
            }
            usleep(100000);
        }
        printf("TARGETS-TIMEOUT\n");
        return 4;
    }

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

    const int die_mid_save = strcmp(mode, "copy-die-mid-save") == 0;
    const int with_incr = strcmp(mode, "copy-incr") == 0;
    const int with_big = strcmp(mode, "copy-big") == 0;
    const int with_many = strcmp(mode, "copy-many") == 0;
    /* copy-many: UTF8_STRING + 69 invented formats = 70 in all. */
    Atom many[70];
    int nmany = 0;
    if (with_many) {
        many[nmany++] = a_utf8;
        char nm[64];
        for (int k = 1; k < 70; k++) {
            snprintf(nm, sizeof(nm), "application/x-oriel-t%d", k);
            many[nmany++] = XInternAtom(d, nm, False);
        }
    }

    /* The payload buffers for the special modes. */
    if (with_big) {
        for (size_t i = 0; i < sizeof(bigbuf); i++)
            bigbuf[i] = (unsigned char)('A' + i % 26);
    } else {
        for (size_t i = 0; i < sizeof(bigbuf); i++)
            bigbuf[i] = (unsigned char)('a' + i % 26);
    }

    Atom types[70];
    int ntypes = 2;
    types[0] = a_utf8; types[1] = a_big;
    if (with_many) {
        memcpy(types, many, sizeof(many));
        ntypes = nmany;
    } else if (!with_incr && !with_big && !die_mid_save) {
        types[1] = a_targets;   /* plain copy: UTF8 + TARGETS like before */
        ntypes = 2;
    }
    int len = (int)strlen(payload);
    int served_first = 0;
    for (int t = 0; t < quit_ms / 100; t++) {
        while (XPending(d)) {
            XEvent ev;
            XNextEvent(d, &ev);
            if (ev.type == SelectionRequest &&
                ev.xselectionrequest.selection == a_clipboard) {
                XSelectionRequestEvent *e = &ev.xselectionrequest;
                if (e->target == a_big && (with_incr || with_big || die_mid_save)) {
                    if (with_incr) {
                        serve_incr_first(d, e);
                        continue;
                    }
                    /* with_big: one >8 MiB property, no INCR. */
                    XEvent n = { .type = SelectionNotify };
                    n.xselection.requestor = e->requestor;
                    n.xselection.selection = e->selection;
                    n.xselection.target = e->target;
                    n.xselection.time = e->time;
                    n.xselection.property = e->property;
                    XChangeProperty(d, e->requestor, e->property, e->target,
                                    8, PropModeReplace, bigbuf,
                                    (int)sizeof(bigbuf));
                    XSendEvent(d, e->requestor, False, NoEventMask, &n);
                    XFlush(d);
                    continue;
                }
                if (with_many) {
                    /* serve ANY of our formats with the same payload */
                    serve(d, e, e->target, (const unsigned char *)payload,
                          len, types, ntypes);
                } else {
                    serve(d, e, a_utf8, (const unsigned char *)payload, len,
                          types, ntypes);
                }
            }
            if (with_incr && ev.type == PropertyNotify &&
                ev.xproperty.state == PropertyDelete)
                serve_incr_next(d, ev.xproperty.window);
        }
        usleep(100000);
    }

    /* The exit dance: ask the manager to save.  Target list property
     * carries the save list; convert CLIPBOARD_MANAGER -> SAVE_TARGETS. */
    Window mgr = XGetSelectionOwner(d, a_clip_manager);
    if (!mgr) {
        printf("NO-MANAGER\n");
        return 5;
    }
    Atom savelist[70];
    int nsavelist = 1;
    savelist[0] = a_utf8;
    if (with_many) {
        memcpy(savelist, many, sizeof(many));
        nsavelist = nmany;
    }
    if (with_incr || die_mid_save)
        nsavelist = 2;
    if (with_big) {
        /* Only the oversize target: whether the manager stores it (or
         * refuses over its cap) is the whole point of this mode. */
        savelist[0] = a_big;
        nsavelist = 1;
    }
    XChangeProperty(d, win, a_save_targets, XA_ATOM, 32, PropModeReplace,
                    (unsigned char *)savelist, nsavelist);
    XConvertSelection(d, a_clip_manager, a_save_targets, a_save_targets,
                      win, CurrentTime);
    /* Keep serving CLIPBOARD conversions until the manager answers.
     * with_many: 70 round trips at a 5 ms poll need ~1 s, not the
     * 50 x 100 ms default window. */
    for (int i = 0; i < (with_many ? 400 : 50); i++) {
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
                ev.xselectionrequest.selection == a_clipboard) {
                XSelectionRequestEvent *e = &ev.xselectionrequest;
                if (e->target == a_big && with_incr) {
                    serve_incr_first(d, e);
                    continue;
                }
                if (e->target == a_big && with_big) {
                    XEvent n = { .type = SelectionNotify };
                    n.xselection.requestor = e->requestor;
                    n.xselection.selection = e->selection;
                    n.xselection.target = e->target;
                    n.xselection.time = e->time;
                    n.xselection.property = e->property;
                    XChangeProperty(d, e->requestor, e->property, e->target,
                                    8, PropModeReplace, bigbuf,
                                    (int)sizeof(bigbuf));
                    XSendEvent(d, e->requestor, False, NoEventMask, &n);
                    XFlush(d);
                    continue;
                }
                if (with_many) {
                    /* serve ANY of our formats with the same payload */
                    serve(d, e, e->target, (const unsigned char *)payload,
                          len, types, ntypes);
                } else {
                    serve(d, e, a_utf8, (const unsigned char *)payload, len,
                          types, ntypes);
                }
                if (die_mid_save && !served_first) {
                    served_first = 1;
                    /* Mid-save exit: the manager has more targets to
                     * fetch (a_big is next); die NOW, before it asks.
                     * It must adopt what it already has, and survive
                     * replying to our dead window. */
                    printf("SERVED-FIRST\n");
                    fflush(stdout);
                    XFlush(d);
                    _exit(7);
                }
            }
            if (with_incr && ev.type == PropertyNotify &&
                ev.xproperty.state == PropertyDelete)
                serve_incr_next(d, ev.xproperty.window);
        }
        /* with_many: 70 round trips must beat the manager's 3-second
         * save watchdog -- poll tightly, not at 100 ms. */
        usleep(with_many ? 5000 : 100000);
    }
    printf("SAVE-TIMEOUT\n");
    return 6;
}
