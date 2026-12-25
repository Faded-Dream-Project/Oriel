/* xtraywin — E2E helper: a dock app that embeds into a system tray.
 *
 * Follows the XEmbed system tray spec like real status icons do:
 *  1. waits for the MANAGER ClientMessage for _NET_SYSTEM_TRAY_S<n>,
 *  2. creates a small icon window with an _XEMBED_INFO property,
 *  3. sends _NET_SYSTEM_TRAY_OPCODE( SYSTEM_TRAY_REQUEST_DOCK ),
 *  4. verifies it got reparented into the tray host, prints DOCKED.
 * With -w <ms>: after docking, resize the icon (tray must track it).
 * With -x: undock by reparenting back to the root (tray must forget).
 * With -j: no real icon at all — send DOCK for a nonexistent window,
 *   then a BEGIN/CANCEL legacy-message pair, and park.  The tray must
 *   ignore all of it without dying (junk-window robustness).
 */
#define _DEFAULT_SOURCE
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    int wait_resize = 0, undock = 0, junk = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-w") == 0 && i + 1 < argc)
            wait_resize = atoi(argv[++i]);
        else if (strcmp(argv[i], "-x") == 0)
            undock = 1;
        else if (strcmp(argv[i], "-j") == 0)
            junk = 1;
    }

    Display *d = XOpenDisplay(NULL);
    if (!d) return 1;
    int scr = DefaultScreen(d);
    Window root = RootWindow(d, scr);

    /* Select StructureNotify on the root: the tray's MANAGER broadcast
     * is sent with StructureNotifyMask propagation. */
    XSelectInput(d, root, StructureNotifyMask | SubstructureNotifyMask);

    char sel_name[64];
    snprintf(sel_name, sizeof(sel_name), "_NET_SYSTEM_TRAY_S%d", scr);
    Atom sel = XInternAtom(d, sel_name, False);
    Atom manager = XInternAtom(d, "MANAGER", False);
    Atom opcode = XInternAtom(d, "_NET_SYSTEM_TRAY_OPCODE", False);
    Atom xembed_info = XInternAtom(d, "_XEMBED_INFO", False);

    /* Wait up to 10s for the tray to announce itself (or find it
     * already owning the selection). */
    Window host = None;
    for (int i = 0; i < 100 && !host; i++) {
        host = XGetSelectionOwner(d, sel);
        if (host)
            break;
        while (XPending(d)) {
            XEvent ev;
            XNextEvent(d, &ev);
            if (ev.type == ClientMessage &&
                ev.xclient.message_type == manager &&
                (Window)ev.xclient.data.l[1] == sel) {
                host = (Window)ev.xclient.data.l[2];
                break;
            }
        }
        usleep(100000);
    }
    if (!host) {
        fprintf(stderr, "xtraywin: no tray announced\n");
        return 1;
    }
    printf("HOST 0x%lx\n", host);
    fflush(stdout);

    if (junk) {
        /* DOCK for a window that does not exist (a plausible-looking
         * XID that was never created): the tray must ignore it. */
        XEvent msg = { .type = ClientMessage };
        msg.xclient.window = root;
        msg.xclient.message_type = opcode;
        msg.xclient.format = 32;
        msg.xclient.data.l[0] = CurrentTime;
        msg.xclient.data.l[1] = 0;                 /* REQUEST_DOCK    */
        msg.xclient.data.l[2] = 0x4a4e4b31;        /* "JNK1", bogus   */
        XSendEvent(d, root, False, StructureNotifyMask, &msg);
        XFlush(d);
        /* The legacy messaging path: BEGIN then CANCEL.  A tray that
         * shows no message text may ignore both (the spec allows it),
         * but it must not crash or wedge. */
        msg.xclient.data.l[1] = 1;                 /* BEGIN_MESSAGE   */
        msg.xclient.data.l[2] = 4;                 /* 4 bytes, then... */
        msg.xclient.data.l[3] = 2000;              /* ...2 s timeout  */
        XSendEvent(d, root, False, StructureNotifyMask, &msg);
        XFlush(d);
        msg.xclient.data.l[1] = 2;                 /* CANCEL_MESSAGE  */
        XSendEvent(d, root, False, StructureNotifyMask, &msg);
        XFlush(d);
        printf("JUNK-SENT\n");
        fflush(stdout);
        for (;;)
            sleep(3600);
        return 0;
    }

    /* The icon window with an XEMBED_INFO property (version 1, not
     * mapped — the tray maps it into the host). */
    Window icon = XCreateSimpleWindow(d, root, 0, 0, 16, 16, 0, 0, 0x4488cc);
    long info[2] = { 1, 0 };   /* protocol version 1, flags 0 */
    XChangeProperty(d, icon, xembed_info, xembed_info, 32, PropModeReplace,
                    (unsigned char *)info, 2);
    XSelectInput(d, icon, StructureNotifyMask);

    /* SYSTEM_TRAY_REQUEST_DOCK. */
    XEvent msg = { .type = ClientMessage };
    msg.xclient.window = root;
    msg.xclient.message_type = opcode;
    msg.xclient.format = 32;
    msg.xclient.data.l[0] = CurrentTime;
    msg.xclient.data.l[1] = 0;    /* SYSTEM_TRAY_REQUEST_DOCK */
    msg.xclient.data.l[2] = (long)icon;
    XSendEvent(d, root, False, StructureNotifyMask, &msg);
    XFlush(d);

    /* Wait for the reparent into the tray host. */
    int docked = 0;
    for (int i = 0; i < 100; i++) {
        while (XPending(d)) {
            XEvent ev;
            XNextEvent(d, &ev);
            if (ev.type == ReparentNotify && ev.xreparent.window == icon &&
                ev.xreparent.parent == host)
                docked = 1;
        }
        if (docked)
            break;
        usleep(100000);
    }
    if (!docked) {
        fprintf(stderr, "xtraywin: never reparented into the tray host\n");
        return 1;
    }
    printf("DOCKED\n");
    fflush(stdout);

    if (wait_resize > 0) {
        usleep(wait_resize * 1000);
        XResizeWindow(d, icon, 24, 24);
        XFlush(d);
        printf("RESIZED\n");
        fflush(stdout);
    }
    if (undock) {
        usleep(200000);
        XReparentWindow(d, icon, root, 0, 0);
        XFlush(d);
        printf("UNDOCKED\n");
        fflush(stdout);
    }

    /* Park: the suite kills us (or the WM exits and takes us along). */
    for (;;)
        sleep(3600);
    return 0;
}
