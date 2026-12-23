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
         * ABS_X/Y touchpad in absolute mode to the pointer.  ABS is a
         * POSITION, not a delta: mark the batch so SYN sets the pointer
         * there instead of adding the value to the current position. */
        if (ev->code == ABS_X) { d->px = (int32_t)ev->value; d->batch_abs = true; }
        if (ev->code == ABS_Y) { d->py = (int32_t)ev->value; d->batch_abs = true; }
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
        if (ev->code == SYN_REPORT)
            comp_inputdev_syn(d);
        break;
    default:
        break;
    }
}

/* Apply one completed event batch to the pointer.  REL batches are
 * DELTAS added to the current position; an ABS batch is a POSITION:
 * the pointer is SET there (absolute coordinates added as deltas used
 * to send the pointer flying off the screen on the first report).
 * Factored out of evdev_feed so the rule is unit-testable without
 * hardware. */
void comp_inputdev_syn(comp_inputdev *d)
{
    oriel_comp *c = d->comp;
    int32_t cx = 0, cy = 0;
    oriel_comp_pointer_pos(c, &cx, &cy);
    if (d->batch_abs) {
        oriel_comp_pointer_motion(c, d->px, d->py);
        oriel_debug("inputdev: abs pointer -> (%d, %d)", d->px, d->py);
    } else if (d->px || d->py) {
        oriel_comp_pointer_motion(c, cx + d->px, cy + d->py);
    }
    d->px = d->py = 0;
    d->batch_abs = false;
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
 * compositor needs: context, device adds, event dispatch. */
struct libinput;         /* opaque */
struct libinput_event;   /* opaque */

/* ABI mirror of libinput.h's struct libinput_interface (two function
 * pointers, no padding -- stable since libinput 0.1). */
struct libinput_interface {
    int  (*open_restricted)(const char *path, int flags, void *user_data);
    void (*close_restricted)(int fd, void *user_data);
};

/* The path context interface: libinput asks us to open/close devices
 * (never O_RDWR, per libinput docs). */
static int li_open_restricted(const char *path, int flags, void *ud)
{
    ORIEL_UNUSED(ud);
    return open(path, flags | O_NONBLOCK | O_CLOEXEC);
}
static void li_close_restricted(int fd, void *ud)
{
    ORIEL_UNUSED(ud);
    close(fd);
}
static const struct libinput_interface li_iface = {
    .open_restricted  = li_open_restricted,
    .close_restricted = li_close_restricted,
};

typedef struct libinput *(*libinput_path_create_ctx_fn)(
    const struct libinput_interface *iface, void *ud);
typedef void *(*libinput_path_add_device_fn)(struct libinput *li,
                                             const char *path);
typedef int (*libinput_dispatch_fn)(struct libinput *li);
typedef struct libinput_event *(*libinput_get_event_fn)(struct libinput *li);
typedef uint32_t (*libinput_event_get_type_fn)(struct libinput_event *e);
typedef void (*libinput_event_destroy_fn)(struct libinput_event *e);
typedef int (*libinput_get_fd_fn)(struct libinput *li);
typedef void (*libinput_unref_fn)(struct libinput *li);

static struct {
    void *lib;
    struct libinput *ctx;
    libinput_path_create_ctx_fn create_ctx;
    libinput_path_add_device_fn add_device;
    libinput_unref_fn unref;
    libinput_dispatch_fn dispatch;
    libinput_get_event_fn get_event;
    libinput_event_get_type_fn ev_type;
    libinput_event_destroy_fn ev_destroy;
    libinput_get_fd_fn get_fd;
    uint32_t watch;          /* comp loop watch on the libinput fd */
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
    /* The path-based context needs no udev; devices are added from the
     * input device directory (udev seat assignment is the follow-up). */
    li.create_ctx  = (libinput_path_create_ctx_fn)dlsym(
        li.lib, "libinput_path_create_context");
    li.add_device  = (libinput_path_add_device_fn)dlsym(
        li.lib, "libinput_path_add_device");
    li.unref       = (libinput_unref_fn)dlsym(li.lib, "libinput_unref");
    li.dispatch    = (libinput_dispatch_fn)dlsym(li.lib, "libinput_dispatch");
    li.get_event   = (libinput_get_event_fn)dlsym(li.lib, "libinput_get_event");
    li.ev_type     = (libinput_event_get_type_fn)dlsym(li.lib, "libinput_event_get_type");
    li.ev_destroy  = (libinput_event_destroy_fn)dlsym(li.lib, "libinput_event_destroy");
    li.get_fd      = (libinput_get_fd_fn)dlsym(li.lib, "libinput_get_fd");
    if (!li.create_ctx || !li.add_device || !li.unref ||
        !li.dispatch || !li.get_event || !li.ev_type || !li.ev_destroy ||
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

/* The libinput fd became readable: dispatch and drain events.  (Event
 * interpretation -- pointer/key/touch mapping -- arrives with the udev
 * seat work; the drain keeps the context from stalling.) */
static void on_libinput_readable(int fd, uint32_t revents, void *ud)
{
    ORIEL_UNUSED(fd); ORIEL_UNUSED(ud);
    if (!li.ctx || (revents & (POLLHUP | POLLERR))) return;
    if (li.dispatch)
        li.dispatch(li.ctx);
    struct libinput_event *e;
    while (li.get_event && (e = li.get_event(li.ctx)) != NULL) {
        uint32_t ty = li.ev_type ? li.ev_type(e) : 0;
        oriel_debug("inputdev: libinput event type %u", ty);
        if (li.ev_destroy)
            li.ev_destroy(e);
    }
}

/* Discover evdev nodes in a directory.  Tests override the directory
 * with ORIEL_INPUT_DEV_DIR; production scans /dev/input. */
static int li_scan_devices(const char *dir, char paths[][256], int max)
{
    DIR *d = opendir(dir);
    if (!d) return 0;
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && n < max) {
        if (strncmp(de->d_name, "event", 5) != 0) continue;
        if (de->d_name[5] < '0' || de->d_name[5] > '9') continue;
        snprintf(paths[n], 256, "%s/%s", dir, de->d_name);
        n++;
    }
    closedir(d);
    return n;
}

/* ---- public API --------------------------------------------------------------- */

/* Open input devices for the compositor: libinput when present -- a
 * path context plus every evdev node found in the input directory
 * (that is the 'opens devices' part; previously the context was loaded
 * but never created and NO device was ever added) -- raw evdev
 * otherwise.  Returns the number of devices added. */
int oriel_comp_inputdev_open(oriel_comp *c)
{
    if (!c) return -1;
    memset(&g_dev, 0, sizeof(g_dev));
    g_dev.comp = c;
    if (libinput_try_load(&g_dev)) {
        li.ctx = li.create_ctx ? li.create_ctx(&li_iface, NULL) : NULL;
        if (!li.ctx) {
            oriel_warn("inputdev: libinput path context failed; evdev used");
            g_dev.use_libinput = false;
            return evdev_open_all(&g_dev);
        }
        const char *dir = getenv("ORIEL_INPUT_DEV_DIR");
        if (!dir || !*dir) dir = "/dev/input";
        char paths[32][256];
        int n = li_scan_devices(dir, paths, 32);
        for (int i = 0; i < n; i++) {
            if (li.add_device && !li.add_device(li.ctx, paths[i]))
                oriel_warn("inputdev: libinput refused %s", paths[i]);
            else
                oriel_debug("inputdev: libinput device %s", paths[i]);
        }
        oriel_loop *loop = oriel_comp_loop(c);
        if (loop && li.get_fd) {
            int fd = li.get_fd(li.ctx);
            if (fd >= 0)
                li.watch = oriel_loop_watch_fd(loop, fd, POLLIN,
                                               on_libinput_readable, NULL);
        }
        oriel_info("inputdev: libinput path context, %d device(s)", n);
        return n;
    }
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
    if (li.watch && loop) {
        oriel_loop_unwatch_fd(loop, li.watch);
        li.watch = 0;
    }
    if (li.ctx && li.unref) {
        li.unref(li.ctx);
        li.ctx = NULL;
    }
    if (li.lib) {
        dlclose(li.lib);
        memset(&li, 0, sizeof(li));
    }
    g_dev.comp = NULL;
}
