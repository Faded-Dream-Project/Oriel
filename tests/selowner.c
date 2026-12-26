/* query a selection owner: usage: selowner <SELECTION-NAME> */
#include <X11/Xlib.h>
#include <stdio.h>

int main(int argc, char **argv)
{
    Display *d = XOpenDisplay(NULL);
    if (!d) return 1;
    if (argc < 2) return 2;
    Atom a = XInternAtom(d, argv[1], False);
    Window w = XGetSelectionOwner(d, a);
    printf("%s owner: 0x%lx\n", argv[1], w);
    return (w == None) ? 3 : 0;
}
