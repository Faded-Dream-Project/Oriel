/* Fake libinput for the inputdev tests (built as libinput.so.10, the
 * first soname the compositor probes; loaded via LD_LIBRARY_PATH after
 * a re-exec, so a real system libinput can never win).
 *
 * Records context/device/fd/unref calls in $ORIEL_LIBINPUT_LOG, and
 * implements the event API: the test (in the same process, after
 * dlopen'ing this very DSO -- dlopen caches by path, so the globals
 * are shared) drives input with fake_libinput_inject():
 *     "key <code> <0|1>"     LIBINPUT_EVENT_KEYBOARD_KEY
 *     "motion <dx> <dy>"     POINTER_MOTION
 *     "button <btn> <0|1>"   POINTER_BUTTON (evdev button code)
 *     "scroll <v> <h>"       POINTER_AXIS (wheel units)
 * Injection writes one byte to the context fd so the compositor's
 * watch fires, and queues the event for get_event. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <libinput.h>

static int g_pipe[2] = { -1, -1 };
static int g_alive = 1;   /* a non-NULL marker */

struct libinput_event {
    enum libinput_event_type type;
    uint32_t key;      /* KEY: keycode; BUTTON: evdev button */
    int      down;
    double   dx, dy;   /* MOTION; AXIS: dy=vertical, dx=horizontal */
};

#define QMAX 32
static struct libinput_event g_queue[QMAX];
static int g_qhead, g_qcount;

static void log_call(const char *fmt, const char *arg)
{
    const char *out = getenv("ORIEL_LIBINPUT_LOG");
    if (!out)
        return;
    FILE *f = fopen(out, "a");
    if (f) {
        fprintf(f, fmt, arg);
        fclose(f);
    }
}

/* ---- injection (exported for the test driver) --------------------------- */
int fake_libinput_inject(const char *cmd)
{
    if (!cmd || g_pipe[0] < 0)
        return -1;
    if (g_qcount >= QMAX)
        return -1;
    struct libinput_event e;
    memset(&e, 0, sizeof(e));
    char kind[16] = { 0 };
    double a = 0, b = 0;
    if (sscanf(cmd, "%15s %lf %lf", kind, &a, &b) < 2)
        return -1;
    if (strcmp(kind, "key") == 0) {
        e.type = LIBINPUT_EVENT_KEYBOARD_KEY;
        e.key = (uint32_t)a;
        e.down = (int)b != 0;
    } else if (strcmp(kind, "motion") == 0) {
        e.type = LIBINPUT_EVENT_POINTER_MOTION;
        e.dx = a;
        e.dy = b;
    } else if (strcmp(kind, "button") == 0) {
        e.type = LIBINPUT_EVENT_POINTER_BUTTON;
        e.key = (uint32_t)a;
        e.down = (int)b != 0;
    } else if (strcmp(kind, "scroll") == 0) {
        e.type = LIBINPUT_EVENT_POINTER_AXIS;
        e.dy = a;   /* vertical */
        e.dx = b;   /* horizontal */
    } else {
        return -1;
    }
    g_queue[(g_qhead + g_qcount) % QMAX] = e;
    g_qcount++;
    char c = 'x';
    return (int)write(g_pipe[1], &c, 1);
}

/* ---- context / device lifecycle ------------------------------------------ */
struct libinput *libinput_path_create_context(
    const struct libinput_interface *iface, void *ud)
{
    if (!iface || !iface->open_restricted || !iface->close_restricted) {
        log_call("create:BADIFACE\n", "");
        return NULL;
    }
    (void)ud;
    if (g_pipe[0] < 0) {
        if (pipe(g_pipe) != 0)
            return NULL;
        fcntl(g_pipe[0], F_SETFD, FD_CLOEXEC);
        fcntl(g_pipe[1], F_SETFD, FD_CLOEXEC);
    }
    log_call("create\n", "");
    return (struct libinput *)&g_alive;
}

struct libinput_device *libinput_path_add_device(struct libinput *li,
                                                const char *path)
{
    if (li != (struct libinput *)&g_alive)
        return NULL;
    log_call("add:%s\n", path);
    return (struct libinput_device *)&g_alive;
}

int libinput_get_fd(struct libinput *li)
{
    if (li != (struct libinput *)&g_alive)
        return -1;
    log_call("getfd\n", "");
    return g_pipe[0];
}

int libinput_dispatch(struct libinput *li)
{
    if (li != (struct libinput *)&g_alive)
        return -1;
    /* consume the wakeup bytes */
    char buf[64];
    while (read(g_pipe[0], buf, sizeof(buf)) == (ssize_t)sizeof(buf))
        ;
    return 0;
}

/* ---- events ---------------------------------------------------------------- */
struct libinput_event *libinput_get_event(struct libinput *li)
{
    if (li != (struct libinput *)&g_alive || g_qcount == 0)
        return NULL;
    static struct libinput_event out;   /* owned until destroy */
    out = g_queue[g_qhead];
    g_qhead = (g_qhead + 1) % QMAX;
    g_qcount--;
    return &out;
}

enum libinput_event_type libinput_event_get_type(struct libinput_event *e)
{
    return e ? e->type : LIBINPUT_EVENT_NONE;
}

void libinput_event_destroy(struct libinput_event *e)
{
    (void)e;
}

struct libinput_event_keyboard *
libinput_event_get_keyboard_event(struct libinput_event *e)
{
    return (struct libinput_event_keyboard *)e;
}

struct libinput_event_pointer *
libinput_event_get_pointer_event(struct libinput_event *e)
{
    return (struct libinput_event_pointer *)e;
}

uint32_t libinput_event_keyboard_get_key(struct libinput_event_keyboard *e)
{
    return e ? ((struct libinput_event *)e)->key : 0;
}

enum libinput_key_state
libinput_event_keyboard_get_key_state(struct libinput_event_keyboard *e)
{
    return (e && ((struct libinput_event *)e)->down)
               ? LIBINPUT_KEY_STATE_PRESSED
               : LIBINPUT_KEY_STATE_RELEASED;
}

double libinput_event_pointer_get_dx(struct libinput_event_pointer *e)
{
    return e ? ((struct libinput_event *)e)->dx : 0.0;
}

double libinput_event_pointer_get_dy(struct libinput_event_pointer *e)
{
    return e ? ((struct libinput_event *)e)->dy : 0.0;
}

uint32_t libinput_event_pointer_get_button(struct libinput_event_pointer *e)
{
    return e ? ((struct libinput_event *)e)->key : 0;
}

enum libinput_button_state
libinput_event_pointer_get_button_state(struct libinput_event_pointer *e)
{
    return (e && ((struct libinput_event *)e)->down)
               ? LIBINPUT_BUTTON_STATE_PRESSED
               : LIBINPUT_BUTTON_STATE_RELEASED;
}

int libinput_event_pointer_has_axis(struct libinput_event_pointer *e,
                                    enum libinput_pointer_axis axis)
{
    if (!e)
        return 0;
    struct libinput_event *ev = (struct libinput_event *)e;
    if (ev->type != LIBINPUT_EVENT_POINTER_AXIS)
        return 0;
    if (axis == LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL)
        return ev->dy != 0.0;
    if (axis == LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL)
        return ev->dx != 0.0;
    return 0;
}

double libinput_event_pointer_get_axis_value(struct libinput_event_pointer *e,
                                             enum libinput_pointer_axis axis)
{
    if (!e)
        return 0.0;
    struct libinput_event *ev = (struct libinput_event *)e;
    if (axis == LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL)
        return ev->dy;
    if (axis == LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL)
        return ev->dx;
    return 0.0;
}

struct libinput *libinput_unref(struct libinput *li)
{
    if (li == (struct libinput *)&g_alive)
        log_call("unref\n", "");
    return NULL;
}
