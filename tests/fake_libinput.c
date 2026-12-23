/* Fake libinput for the inputdev tests: records the calls the
 * compositor makes (context created, devices added, fd watched,
 * unref) into $ORIEL_LIBINPUT_LOG.  The compositor dlopens
 * "libinput.so" (LD_LIBRARY_PATH=tests/fakeli, set before exec). */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct libinput;
struct libinput_event;
struct libinput_device;

struct libinput_interface {
    int  (*open_restricted)(const char *path, int flags, void *ud);
    void (*close_restricted)(int fd, void *ud);
};

static int g_pipe[2] = { -1, -1 };
static int g_alive = 1;   /* a non-NULL pointer marker */

static void log_call(const char *fmt, const char *arg)
{
    const char *out = getenv("ORIEL_LIBINPUT_LOG");
    if (!out) return;
    FILE *f = fopen(out, "a");
    if (f) {
        fprintf(f, fmt, arg);
        fclose(f);
    }
}

struct libinput *libinput_path_create_context(
    const struct libinput_interface *iface, void *ud)
{
    if (!iface || !iface->open_restricted || !iface->close_restricted) {
        log_call("create:BADIFACE\n", "");
        return NULL;
    }
    (void)ud;
    if (g_pipe[0] < 0)
        pipe(g_pipe);
    log_call("create\n", "");
    return (struct libinput *)&g_alive;
}

void *libinput_path_add_device(struct libinput *li, const char *path)
{
    if (li != (struct libinput *)&g_alive) return NULL;
    log_call("add:%s\n", path);
    return (void *)&g_alive;
}

int libinput_get_fd(struct libinput *li)
{
    if (li != (struct libinput *)&g_alive) return -1;
    log_call("getfd\n", "");
    return g_pipe[0];
}

int libinput_dispatch(struct libinput *li)
{
    if (li != (struct libinput *)&g_alive) return -1;
    log_call("dispatch\n", "");
    return 0;
}

struct libinput_event *libinput_get_event(struct libinput *li)
{
    (void)li;
    return NULL;   /* no events in the fake */
}

uint32_t libinput_event_get_type(struct libinput_event *e)
{
    (void)e;
    return 0;
}

void libinput_event_destroy(struct libinput_event *e)
{
    (void)e;
}

void libinput_unref(struct libinput *li)
{
    if (li == (struct libinput *)&g_alive)
        log_call("unref\n", "");
}
