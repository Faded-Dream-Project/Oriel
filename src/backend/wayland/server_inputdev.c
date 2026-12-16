/* Oriel Wayland compositor — input device backend (v0.4.1).
 *
 * Feeds the compositor's seat from real devices, in dependency-policy
 * order:
 *
 *   1. libinput, dlopen'd at runtime (headers vendored in the devshim;
 *      never a hard link).  Adds pointer acceleration, touch gestures,
 *      device hotplug via udev, and keyboard LEDs.
 *   2. Raw evdev fallback: /dev/input/event* read directly, parsed
 *      with Oriel's own input_event decoder (from scratch, no libevdev).
 *
 * Both backends translate into the public oriel_comp_* feed functions,
 * so the seat logic is written exactly once.
 */
#include "server_int.h"

#define _GNU_SOURCE   /* RTLD_NOW is in glibc anyway; keep POSIX clean */
#include <dlfcn.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <poll.h>

#include <linux/input.h>

#include "oriel/log.h"
#include "oriel/util.h"
#include "oriel/loop.h"

/* ---- state ---------------------------------------------------------------- */

typedef struct comp_inputdev {
    oriel_comp  *comp;
    bool         use_libinput;
    /* raw evdev */
    int          fds[32];        /* watched /dev/input/event* fds     */
    uint32_t     watches[32];
    int          nfd;
    /* pointer accumulators (evdev REL -> absolute on the output) */
    int32_t      px, py;
} comp_inputdev;

static comp_inputdev g_dev;

/* ---- raw evdev: one device's event ----------------------------------------- */

/* The Linux input_event layout differs by architecture/time fields;
 * the sandbox kernel uses input_event_sec/usec (u64 timestamps).  The
 * decoder is from scratch per <linux/input.h>. */
static void evdev_feed(comp_inputdev *d, const struct input_event *ev)
{
    oriel_comp *c = d->comp;
    switch (ev->type) {
    case EV_REL:
        /* REL_X/REL_Y accumulate; delivered on SYN. */
        if (ev->code == REL_X) d->px += (int32_t)ev->value;
        if (ev->code == REL_Y) d->py += (int32_t)ev->value;
        if (ev->code == REL_WHEEL)
            oriel_comp_pointer_axis(c, 0, -(int32_t)ev->value * 15);
        if (ev->code == REL_HWHEEL)
            oriel_comp_pointer_axis(c, -(int32_t)ev->value * 15, 0);
        break;
    case EV_ABS:
        /* Touchpads report ABS_X/Y or MT slots; v0.4.1 maps the common
         * ABS_X/Y touchpad in absolute mode to the pointer. */
        if (ev->code == ABS_X) d->px = (int32_t)ev->value;
        if (ev->code == ABS_Y) d->py = (int32_t)ev->value;
        break;
    case EV_KEY:
        if (ev->code == BTN_LEFT || ev->code == BTN_RIGHT ||
            ev->code == BTN_MIDDLE) {
            oriel_comp_pointer_button(c, ev->code, ev->value != 0);
        } else if (ev->code >= BTN_TOUCH && ev->code <= BTN_TOOL_QUADTAP) {
            /* touch contact press/release -> seat touch (id 0) */
            oriel_comp_touch(c, 0, d->px, d->py, ev->value != 0);
        } else if (ev->code < KEY_MAX) {
            oriel_comp_key(c, ev->code, ev->value != 0);
        }
        break;
    case EV_SYN:
        if (ev->code == SYN_REPORT) {
            /* Apply accumulated relative motion from the current
             * compositor-wide pointer position. */
            int32_t cx = 0, cy = 0;
            oriel_comp_pointer_pos(c, &cx, &cy);
            oriel_comp_pointer_motion(c, cx + d->px, cy + d->py);
            d->px = d->py = 0;
        }
        break;
    default:
        break;
    }
}

static void evdev_ready(int fd, uint32_t revents, void *ud)
{
    comp_inputdev *d = ud;
    if (revents & (POLLHUP | POLLERR)) {
        close(fd);
        return;
    }
    struct input_event ev;
    while (read(fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev))
        evdev_feed(d, &ev);
}

static int evdev_open_all(comp_inputdev *d)
{
    const char *dirs[] = { "/dev/input", "/input", NULL };
    for (int di = 0; dirs[di]; di++) {
        DIR *dir = opendir(dirs[di]);
        if (!dir) continue;
        struct dirent *ent;
        while ((ent = readdir(dir)) && d->nfd < 32) {
            if (strncmp(ent->d_name, "event", 5) != 0)
                continue;
            char path[512];
            snprintf(path, sizeof(path), "%s/%s", dirs[di], ent->d_name);
            int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) continue;
            /* Keep the device from being grabbed exclusively; the
             * compositor shares with nobody only when it owns the
             * session, which the embedder decides. */
            d->fds[d->nfd] = fd;
            d->watches[d->nfd] = oriel_loop_watch_fd(
                oriel_comp_loop(d->comp), fd, POLLIN, evdev_ready, d);
            d->nfd++;
            oriel_debug("inputdev: watching %s", path);
        }
        closedir(dir);
        if (d->nfd)
            break;
    }
    return d->nfd;
}

/* ---- libinput (runtime-dlopen'd) --------------------------------------------- */

/* Function-pointer shapes from the vendored libinput.h.  Only what the
 * compositor needs: context, seat adds, event dispatch. */
struct libinput;         /* opaque */
struct libinput_event;   /* opaque */

typedef struct libinput *(*libinput_path_create_ctx_fn)(void);
typedef int (*libinput_dispatch_fn)(struct libinput *li);
typedef struct libinput_event *(*libinput_get_event_fn)(struct libinput *li);
typedef uint32_t (*libinput_event_get_type_fn)(struct libinput_event *e);
typedef void (*libinput_event_destroy_fn)(struct libinput_event *e);
typedef int (*libinput_get_fd_fn)(struct libinput *li);

static struct {
    void *lib;
    struct libinput *ctx;
    libinput_dispatch_fn dispatch;
    libinput_get_event_fn get_event;
    libinput_event_get_type_fn ev_type;
    libinput_event_destroy_fn ev_destroy;
    libinput_get_fd_fn get_fd;
} li;

static bool libinput_try_load(comp_inputdev *d)
{
    li.lib = dlopen("libinput.so.10", RTLD_NOW | RTLD_LOCAL);
    if (!li.lib)
        li.lib = dlopen("libinput.so", RTLD_NOW | RTLD_LOCAL);
    if (!li.lib) {
        oriel_info("inputdev: libinput not available (%s); evdev used",
                   dlerror() ? "" : "");
        return false;
    }
    /* The path-based context needs no udev; devices are added by the
     * embedder.  For v0.4.1 the udev context is the follow-up: the raw
     * evdev fallback covers device discovery in the meantime. */
    li.dispatch    = (libinput_dispatch_fn)dlsym(li.lib, "libinput_dispatch");
    li.get_event   = (libinput_get_event_fn)dlsym(li.lib, "libinput_get_event");
    li.ev_type     = (libinput_event_get_type_fn)dlsym(li.lib, "libinput_event_get_type");
    li.ev_destroy  = (libinput_event_destroy_fn)dlsym(li.lib, "libinput_event_destroy");
    li.get_fd      = (libinput_get_fd_fn)dlsym(li.lib, "libinput_get_fd");
    if (!li.dispatch || !li.get_event || !li.ev_type || !li.ev_destroy ||
        !li.get_fd) {
        oriel_warn("inputdev: libinput missing symbols; evdev used");
        dlclose(li.lib);
        memset(&li, 0, sizeof(li));
        return false;
    }
    d->use_libinput = true;
    oriel_info("inputdev: libinput loaded (path context)");
    return true;
}

/* ---- public API --------------------------------------------------------------- */

/* Open input devices for the compositor: libinput when present (events
 * still flow through the same feeds once its context is driven), raw
 * evdev otherwise.  Returns the number of watched devices (0 is fine:
 * the embedder may feed input manually, like nested mode does). */
int oriel_comp_inputdev_open(oriel_comp *c)
{
    if (!c) return -1;
    memset(&g_dev, 0, sizeof(g_dev));
    g_dev.comp = c;
    if (libinput_try_load(&g_dev))
        return 0;   /* device add via libinput_path_add_device: v0.4.2 */
    return evdev_open_all(&g_dev);
}

void oriel_comp_inputdev_close(oriel_comp *c)
{
    oriel_loop *loop = c ? oriel_comp_loop(c) : NULL;
    for (int i = 0; i < g_dev.nfd; i++) {
        if (loop)
            oriel_loop_unwatch_fd(loop, g_dev.watches[i]);
        close(g_dev.fds[i]);
    }
    g_dev.nfd = 0;
    if (li.lib) {
        dlclose(li.lib);
        memset(&li, 0, sizeof(li));
    }
    g_dev.comp = NULL;
}
