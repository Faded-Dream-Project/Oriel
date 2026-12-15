/* oriel-info — introspection tool: prints outputs, windows, capabilities.
 *
 * Usage: oriel-info [-d DISPLAY]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "oriel/oriel.h"

int main(int argc, char **argv)
{
    const char *display = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc)
            display = argv[++i];
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("usage: oriel-info [-d DISPLAY]\n");
            return 0;
        }
    }

    oriel_init();
    oriel_log_set_level(ORIEL_LOG_INFO);

    printf("Oriel %s (X11 %s, Wayland foundation %s)\n",
           ORIEL_VERSION,
#ifdef ORIEL_WITHOUT_X11
           "disabled",
#else
           "enabled",
#endif
           "enabled");

#ifndef ORIEL_WITHOUT_X11
    oriel_x11 *x = oriel_x11_open(display);
    if (!x) {
        fprintf(stderr, "oriel-info: cannot open display\n");
        return 1;
    }
    const oriel_x11_caps *caps = oriel_x11_get_caps(x);
    printf("X11 backend:\n");
    printf("  display:      %s\n", display ? display : "(default)");
    printf("  RandR:        %s", caps->randr ? "yes" : "no");
    if (caps->randr)
        printf(" (%d.%d)", caps->randr_major, caps->randr_minor);
    printf("\n  Xinerama:     %s\n", caps->xinerama ? "yes" : "no");
    printf("  MIT-SHM:      %s\n", caps->shm ? "yes" : "no");
    printf("  GLX (GPU):    %s\n", caps->glx ? "yes" : "no");
    printf("  XRender:      %s\n", caps->render ? "yes" : "no");
    printf("  XKB:          %s\n", caps->xkb ? "yes" : "no");

    oriel_session *s = oriel_session_new(ORIEL_BACKEND_X11);
    oriel_x11_attach(x, s);

    printf("\nOutputs (%zu):\n", oriel_session_output_count(s));
    for (oriel_output *o = oriel_session_first_output(s); o;
         o = oriel_session_next_output(s, o)) {
        const oriel_output_info *i = oriel_output_get_info(o);
        printf("  %-16s %dx%d+%d+%d  %ldx%ldmm  %s\n",
               i->name, i->width, i->height, i->x, i->y,
               (long)i->mm_width, (long)i->mm_height,
               i->primary ? "primary" : "secondary");
    }

    printf("\nWindows (%zu):\n", oriel_session_surface_count(s));
    for (oriel_surface *sf = oriel_session_first_surface(s); sf;
         sf = oriel_session_next_surface(s, sf)) {
        const oriel_surface_info *i = oriel_surface_get_info(sf);
        printf("  0x%llx  %-30s %-20s %dx%d+%d+%d %s%s\n",
               (unsigned long long)oriel_surface_get_id(sf),
               i->title, i->appid,
               i->w, i->h, i->x, i->y,
               i->fullscreen ? "[fullscreen] " : "",
               i->hidden ? "[hidden]" : "");
    }

    oriel_session_destroy(s);
    oriel_x11_close(x);
#else
    printf("(built without the X11 backend)\n");
#endif
    oriel_fini();
    return 0;
}
