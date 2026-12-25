/* oriel-bar — a minimal status bar built on Oriel.
 *
 * Demonstrates: X11 backend, software pixel rendering, Xft text, event
 * loop timers (clock refresh), EWMH dock semantics.  It is a template
 * showing how little code a DE component needs with Oriel doing the
 * plumbing.
 *
 * Usage: oriel-bar [-d DISPLAY] [-H HEIGHT]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "oriel/oriel.h"

#ifndef ORIEL_WITHOUT_X11
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#endif

typedef struct bar_state {
#ifndef ORIEL_WITHOUT_X11
    oriel_x11     *x;
    oriel_session *s;
    oriel_x11_font *font;
    Window          win;
    oriel_pixel_buffer *canvas;
    int             height;
    uint32_t        bg, fg;
#endif
    bool            running;
} bar_state;

#ifndef ORIEL_WITHOUT_X11

static void bar_redraw(bar_state *st)
{
    char clock[64];
    time_t t = time(NULL);
    struct tm tmv;
    localtime_r(&t, &tmv);
    strftime(clock, sizeof(clock), "%H:%M:%S", &tmv);

    oriel_clear(st->canvas, st->bg);

    /* Left: Oriel wordmark. */
    oriel_x11_font_draw(st->x, st->font, st->win, "Oriel", 8,
                        st->canvas->height / 2 + 4, st->fg);

    /* Right: clock. */
    int w = oriel_x11_font_width(st->x, st->font, clock);
    oriel_x11_font_draw(st->x, st->font, st->win, clock,
                        (int)st->canvas->width - w - 8,
                        st->canvas->height / 2 + 4, st->fg);

    /* Bottom accent line. */
    oriel_draw_hline(st->canvas, oriel_rgb_hex(0x6633cc), 0,
                     (int)st->canvas->width - 1, st->canvas->height - 1);

    /* Push pixels to X. */
    oriel_x11_draw_buffer(st->x, st->win, NULL, st->canvas, 0, 0);
}

static void bar_tick(void *ud)
{
    bar_state *st = ud;
    bar_redraw(st);
}

static bool bar_on_event(oriel_session *s, const oriel_event *ev, void *ud)
{
    bar_state *st = ud;
    ORIEL_UNUSED(s);
    switch (ev->type) {
    case ORIEL_EV_OUTPUT_ADD:
    case ORIEL_EV_OUTPUT_MODE:
        bar_redraw(st);
        break;
    default:
        break;
    }
    return false;
}

int main(int argc, char **argv)
{
    const char *display = NULL;
    int height = 26;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) display = argv[++i];
        else if (strcmp(argv[i], "-H") == 0 && i + 1 < argc) height = atoi(argv[++i]);
    }

    oriel_init();
    oriel_log_set_level(ORIEL_LOG_WARN);

    bar_state st = { 0 };
    st.height = height > 8 && height < 128 ? height : 26;
    st.bg = oriel_rgb_hex(0x1a1a2e);
    st.fg = oriel_rgb_hex(0xe0e0e0);

    st.x = oriel_x11_open(display);
    if (!st.x) {
        fprintf(stderr, "oriel-bar: cannot open display\n");
        return 1;
    }
    st.s = oriel_session_new(ORIEL_BACKEND_X11);
    oriel_x11_attach(st.x, st.s);

    /* Determine geometry: top strip of the primary output. */
    oriel_output *o = oriel_session_primary_output(st.s);
    if (!o) {
        fprintf(stderr, "oriel-bar: no outputs\n");
        return 1;
    }
    const oriel_output_info *oi = oriel_output_get_info(o);
    int width = oi->width;
    int x = oi->x, y = oi->y;

    Display *dpy = oriel_x11_display(st.x);
    st.win = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy),
                                 x, y, (unsigned)width, (unsigned)st.height,
                                 0, 0, 0);
    XSelectInput(dpy, st.win, ExposureMask | StructureNotifyMask);

    /* EWMH: we are a dock. */
    Atom type_dock = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DOCK", False);
    Atom type_prop = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False);
    XChangeProperty(dpy, st.win, type_prop, XA_ATOM, 32, PropModeReplace,
                    (unsigned char *)&type_dock, 1);
    Atom state_above = XInternAtom(dpy, "_NET_WM_STATE_ABOVE", False);
    Atom state_prop = XInternAtom(dpy, "_NET_WM_STATE", False);
    XChangeProperty(dpy, st.win, state_prop, XA_ATOM, 32, PropModeReplace,
                    (unsigned char *)&state_above, 1);

    st.canvas = oriel_pixbuf_new(width, st.height);
    st.font = oriel_x11_font_open(st.x, "sans-10");

    XMapWindow(dpy, st.win);

    oriel_session_add_listener(st.s, bar_on_event, &st);
    oriel_loop_add_interval(oriel_session_loop(st.s), 1000, 1000, bar_tick, &st);
    bar_redraw(&st);

    oriel_session_run(st.s);

    oriel_pixbuf_destroy(st.canvas);
    oriel_x11_font_close(st.x, st.font);
    oriel_session_destroy(st.s);
    oriel_x11_close(st.x);
    oriel_fini();
    return 0;
}

#else /* !ORIEL_WITHOUT_X11 */

int main(void)
{
    fprintf(stderr, "oriel-bar: built without the X11 backend\n");
    return 1;
}

#endif
