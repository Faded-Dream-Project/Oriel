/* mapstate: print a window's map state read from the X server.
 * Usage: mapstate <window-id>
 * Prints "mapstate: IsViewable" / "IsUnmapped" / "IsUnviewable",
 * and exits 0 only for IsViewable.  Used by the e2e save-set check:
 * after a WM crash the server must have REMAPPED the save-set
 * windows (ICCCM 4.1.9).
 */
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Xlib's default handler EXITS on BadWindow before our own message
 * can print -- an empty output is worse than a clear one. */
static int eat_x_errors(Display *d, XErrorEvent *ev)
{
    (void)d; (void)ev;
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <window-id>\n", argv[0]);
        return 2;
    }
    Display *d = XOpenDisplay(NULL);
    if (!d) {
        printf("mapstate: no display\n");
        return 3;
    }
    XSetErrorHandler(eat_x_errors);
    Window w = (Window)strtoul(argv[1], NULL, 0);
    XWindowAttributes wa;
    if (!XGetWindowAttributes(d, w, &wa)) {
        printf("mapstate: BadWindow 0x%lx\n", w);
        return 4;
    }
    const char *s = wa.map_state == IsViewable ? "IsViewable"
                   : wa.map_state == IsUnviewable ? "IsUnviewable"
                   : "IsUnmapped";
    printf("mapstate: %s\n", s);
    XCloseDisplay(d);
    return wa.map_state == IsViewable ? 0 : 1;
}
