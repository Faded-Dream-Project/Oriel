/* xtestwin — a 20-line X client used only by the E2E smoke test.
 * Maps a window with a title and stays alive until killed. */
#include <X11/Xlib.h>
#include <string.h>
#include <unistd.h>

int main(void)
{
    Display *d = XOpenDisplay(NULL);
    if (!d) return 1;
    Window w = XCreateSimpleWindow(d, DefaultRootWindow(d),
                                   100, 100, 300, 200, 1, 0, 0x3366aa);
    XStoreName(d, w, "xtestwin");
    XMapWindow(d, w);
    XFlush(d);
    /* Wait for the WM to tile us, then park forever (E2E kills us). */
    for (;;)
        sleep(3600);
    return 0;
}
