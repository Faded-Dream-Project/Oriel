/* xtestwin — a tiny X client used only by the E2E suite.
 *
 * Maps a 300x200 window titled "xtestwin".  After the WM configures it,
 * prints the REAL server-side geometry (from ConfigureNotify — proof
 * the WM's tiles were applied, not just computed):
 *     GEOM <x> <y> <width> <height> SCREEN <sw> <sh>
 *   (the SCREEN suffix carries the root size, so the expected tiled
 *   geometry follows the actual screen -- Xvfb versions differ in
 *   what '-screen 0 1024x768x24' gives you.)
 * Modes:
 *   default   print GEOM once, then park (the script kills us).
 *   -s        print nothing; stay mapped forever (workspace test).
 */
#include <X11/Xlib.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    int stay_only = 0;
    for (int i = 1; i < argc; i++)
        if (strcmp(argv[i], "-s") == 0)
            stay_only = 1;

    Display *d = XOpenDisplay(NULL);
    if (!d) return 1;
    Window w = XCreateSimpleWindow(d, DefaultRootWindow(d),
                                   100, 100, 300, 200, 1, 0, 0x3366aa);
    XStoreName(d, w, "xtestwin");
    /* Select StructureNotify so the WM's ConfigureNotify reaches us. */
    XSelectInput(d, w, StructureNotifyMask);
    XMapWindow(d, w);
    XFlush(d);

    if (stay_only) {
        for (;;)
            sleep(3600);
        return 0;
    }

    /* Wait for the WM's configuration, print the real geometry. */
    for (int i = 0; i < 200; i++) {   /* ~20s max */
        while (XPending(d)) {
            XEvent ev;
            XNextEvent(d, &ev);
            if (ev.type == ConfigureNotify) {
                XConfigureEvent *c = &ev.xconfigure;
                printf("GEOM %d %d %d %d SCREEN %d %d\n",
                       c->x, c->y, c->width, c->height,
                       DisplayWidth(d, 0), DisplayHeight(d, 0));
                fflush(stdout);
                /* Stay mapped: the suite keeps probing the WM state. */
                for (;;)
                    sleep(3600);
            }
        }
        usleep(100000);   /* 100ms */
    }
    fprintf(stderr, "xtestwin: no ConfigureNotify in 20s\n");
    XCloseDisplay(d);
    return 1;
}
