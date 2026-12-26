/* xsendstate — E2E helper: a REAL X client speaking ICCCM/EWMH.
 *
 * Sends one root-directed ClientMessage, exactly as the specs
 * define them:
 *   WM_CHANGE_STATE (ICCCM 4.1.4): "If the transition is from the
 *     Normal to the Iconic state, the client should send a
 *     ClientMessage event to the root with: Type == the atom
 *     WM_CHANGE_STATE, Data[0] == IconicState" -- the minimize
 *     button of every real toolkit.
 *   _NET_ACTIVE_WINDOW (EWMH 1.3, "Root Window Properties"):
 *     data.l[0] = 1 (source: application) -- the de-iconify /
 *     activate request.
 *   _NET_CLOSE_WINDOW (EWMH): the polite close request; the WM sends
 *     WM_DELETE_WINDOW to the client, which exits gracefully -- the
 *     withdraw path (ICCCM 4.1.4, the client unmaps itself and is
 *     no longer managed).
 * Usage: xsendstate <window> <iconic|activate|close>
 */
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: %s WINDOW {iconic|activate}\n", argv[0]);
        return 2;
    }
    Display *d = XOpenDisplay(NULL);
    if (!d) {
        printf("xsendstate: no display\n");
        return 1;
    }
    Window w = (Window)strtoul(argv[1], NULL, 0);
    XClientMessageEvent cm = {0};
    cm.type = ClientMessage;
    cm.window = w;
    cm.format = 32;
    if (strcmp(argv[2], "iconic") == 0) {
        cm.message_type = XInternAtom(d, "WM_CHANGE_STATE", False);
        cm.data.l[0] = IconicState;
    } else if (strcmp(argv[2], "activate") == 0) {
        cm.message_type = XInternAtom(d, "_NET_ACTIVE_WINDOW", False);
        cm.data.l[0] = 1;   /* source: application */
        cm.data.l[1] = 1;   /* timestamp: CurrentTime-ish */
    } else if (strcmp(argv[2], "close") == 0) {
        cm.message_type = XInternAtom(d, "_NET_CLOSE_WINDOW", False);
        cm.data.l[0] = 1;
        cm.data.l[1] = 1;
    } else {
        fprintf(stderr, "xsendstate: unknown request '%s'\n", argv[2]);
        return 2;
    }
    XSendEvent(d, RootWindow(d, DefaultScreen(d)), False,
               SubstructureRedirectMask | SubstructureNotifyMask,
               (XEvent *)&cm);
    XFlush(d);
    printf("SENT %s\n", argv[2]);
    XCloseDisplay(d);
    return 0;
}
