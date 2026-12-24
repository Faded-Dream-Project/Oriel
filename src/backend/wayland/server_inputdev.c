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

/* The REAL header (vendored for the sandbox, system package in CI):
 * per the roadmap rules there are no hand-declared external ABIs --
 * event types, state enums and accessor prototypes all come from
 * <libinput.h>.  The library itself is dlopen'd at runtime. */
#include <libinput.h>

/* C99-pedantic dlsym, the same idiom as src/backend/x11/dyn.c: object
 * pointer -> function pointer via memcpy (ISO C forbids the direct
 * assignment). */
#define ORIEL_DLSYM(fp, h, name) do { \
    void *oriel_sym_ptr_ = (h) ? dlsym((h), (name)) : NULL; \
    if (oriel_sym_ptr_) \
        memcpy(&(fp), &oriel_sym_ptr_, sizeof((fp))); \
    else \
        (fp) = NULL; \
} while (0)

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

static struct {
    void *lib;
    struct libinput *ctx;
    struct libinput *(*create_ctx)(const struct libinput_interface *, void *);
    struct libinput_device *(*add_device)(struct libinput *, const char *);
    struct libinput *(*unref)(struct libinput *);
    int (*dispatch)(struct libinput *);
    struct libinput_event *(*get_event)(struct libinput *);
    enum libinput_event_type (*ev_type)(struct libinput_event *);
    void (*ev_destroy)(struct libinput_event *);
    int (*get_fd)(struct libinput *);
    struct libinput_event_keyboard *(*ev_kb)(struct libinput_event *);
    struct libinput_event_pointer *(*ev_ptr)(struct libinput_event *);
    uint32_t (*kb_get_key)(struct libinput_event_keyboard *);
    enum libinput_key_state (*kb_get_state)(struct libinput_event_keyboard *);
    double (*ptr_get_dx)(struct libinput_event_pointer *);
    double (*ptr_get_dy)(struct libinput_event_pointer *);
    uint32_t (*ptr_get_button)(struct libinput_event_pointer *);
    enum libinput_button_state (*ptr_get_btn_state)(
        struct libinput_event_pointer *);
    int (*ptr_has_axis)(struct libinput_event_pointer *,
                        enum libinput_pointer_axis);
    double (*ptr_get_abs_x_t)(struct libinput_event_pointer *, uint32_t);
    double (*ptr_get_abs_y_t)(struct libinput_event_pointer *, uint32_t);
    struct libinput_event_touch *(*ev_touch)(struct libinput_event *);
    uint32_t (*touch_get_slot)(struct libinput_event_touch *);
    double (*touch_get_x_t)(struct libinput_event_touch *, uint32_t);
    double (*touch_get_y_t)(struct libinput_event_touch *, uint32_t);
    double (*ptr_get_axis)(struct libinput_event_pointer *,
                           enum libinput_pointer_axis);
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
    ORIEL_DLSYM(li.create_ctx, li.lib, "libinput_path_create_context");
    ORIEL_DLSYM(li.add_device, li.lib, "libinput_path_add_device");
    ORIEL_DLSYM(li.unref, li.lib, "libinput_unref");
    ORIEL_DLSYM(li.dispatch, li.lib, "libinput_dispatch");
    ORIEL_DLSYM(li.get_event, li.lib, "libinput_get_event");
    ORIEL_DLSYM(li.ev_type, li.lib, "libinput_event_get_type");
    ORIEL_DLSYM(li.ev_destroy, li.lib, "libinput_event_destroy");
    ORIEL_DLSYM(li.get_fd, li.lib, "libinput_get_fd");
    ORIEL_DLSYM(li.ev_kb, li.lib, "libinput_event_get_keyboard_event");
    ORIEL_DLSYM(li.ev_ptr, li.lib, "libinput_event_get_pointer_event");
    ORIEL_DLSYM(li.kb_get_key, li.lib, "libinput_event_keyboard_get_key");
    ORIEL_DLSYM(li.kb_get_state, li.lib, "libinput_event_keyboard_get_key_state");
    ORIEL_DLSYM(li.ptr_get_dx, li.lib, "libinput_event_pointer_get_dx");
    ORIEL_DLSYM(li.ptr_get_dy, li.lib, "libinput_event_pointer_get_dy");
    ORIEL_DLSYM(li.ptr_get_button, li.lib, "libinput_event_pointer_get_button");
    ORIEL_DLSYM(li.ptr_get_btn_state, li.lib, "libinput_event_pointer_get_button_state");
    ORIEL_DLSYM(li.ptr_has_axis, li.lib, "libinput_event_pointer_has_axis");
    ORIEL_DLSYM(li.ptr_get_axis, li.lib, "libinput_event_pointer_get_axis_value");
    ORIEL_DLSYM(li.ptr_get_abs_x_t, li.lib, "libinput_event_pointer_get_absolute_x_transformed");
    ORIEL_DLSYM(li.ptr_get_abs_y_t, li.lib, "libinput_event_pointer_get_absolute_y_transformed");
    ORIEL_DLSYM(li.ev_touch, li.lib, "libinput_event_get_touch_event");
    ORIEL_DLSYM(li.touch_get_slot, li.lib, "libinput_event_touch_get_slot");
    ORIEL_DLSYM(li.touch_get_x_t, li.lib, "libinput_event_touch_get_x_transformed");
    ORIEL_DLSYM(li.touch_get_y_t, li.lib, "libinput_event_touch_get_y_transformed");
    if (!li.create_ctx || !li.add_device || !li.unref ||
        !li.dispatch || !li.get_event || !li.ev_type || !li.ev_destroy ||
        !li.get_fd || !li.ev_kb || !li.ev_ptr || !li.kb_get_key ||
        !li.kb_get_state || !li.ptr_get_dx || !li.ptr_get_dy ||
        !li.ptr_get_button || !li.ptr_get_btn_state ||
        !li.ptr_has_axis || !li.ptr_get_axis ||
        !li.ptr_get_abs_x_t || !li.ptr_get_abs_y_t ||
        !li.ev_touch || !li.touch_get_slot ||
        !li.touch_get_x_t || !li.touch_get_y_t) {
        oriel_warn("inputdev: libinput missing symbols; evdev used");
        dlclose(li.lib);
        memset(&li, 0, sizeof(li));
        return false;
    }
    d->use_libinput = true;
    oriel_info("inputdev: libinput loaded (path context)");
    return true;
}

/* The libinput fd became readable: dispatch, then turn every event
 * into compositor input -- keys, pointer motion (deltas), buttons and
 * scroll -- exactly like the raw evdev fallback does. */
static void on_libinput_readable(int fd, uint32_t revents, void *ud)
{
    ORIEL_UNUSED(fd); ORIEL_UNUSED(ud);
    if (!li.ctx || (revents & (POLLHUP | POLLERR))) return;
    if (li.dispatch)
        li.dispatch(li.ctx);
    struct libinput_event *e;
    while (li.get_event && (e = li.get_event(li.ctx)) != NULL) {
        oriel_comp *c = g_dev.comp;
        if (c) {
            switch (li.ev_type(e)) {
            case LIBINPUT_EVENT_KEYBOARD_KEY: {
                struct libinput_event_keyboard *ke = li.ev_kb(e);
                oriel_comp_key(c, li.kb_get_key(ke),
                               li.kb_get_state(ke) == LIBINPUT_KEY_STATE_PRESSED);
                break;
            }
            case LIBINPUT_EVENT_POINTER_MOTION: {
                struct libinput_event_pointer *pe = li.ev_ptr(e);
                int32_t cx = 0, cy = 0;
                oriel_comp_pointer_pos(c, &cx, &cy);
                oriel_comp_pointer_motion(
                    c, cx + (int32_t)li.ptr_get_dx(pe),
                    cy + (int32_t)li.ptr_get_dy(pe));
                break;
            }
            case LIBINPUT_EVENT_POINTER_MOTION_ABSOLUTE: {
                /* mm from the device's top-left corner -> screen
                 * pixels (libinput's _transformed accessors).  An
                 * absolute event is a POSITION, not a delta -- like
                 * the evdev fallback's ABS batches. */
                struct libinput_event_pointer *pe = li.ev_ptr(e);
                oriel_comp_pointer_motion(
                    c,
                    (int32_t)li.ptr_get_abs_x_t(pe, (uint32_t)c->out_w),
                    (int32_t)li.ptr_get_abs_y_t(pe, (uint32_t)c->out_h));
                break;
            }
            case LIBINPUT_EVENT_TOUCH_DOWN: {
                struct libinput_event_touch *te = li.ev_touch(e);
                oriel_comp_touch(
                    c, (int32_t)li.touch_get_slot(te),
                    (int32_t)li.touch_get_x_t(te, (uint32_t)c->out_w),
                    (int32_t)li.touch_get_y_t(te, (uint32_t)c->out_h),
                    true);
                break;
            }
            case LIBINPUT_EVENT_TOUCH_MOTION: {
                struct libinput_event_touch *te = li.ev_touch(e);
                oriel_comp_touch_motion(
                    c, (int32_t)li.touch_get_slot(te),
                    (int32_t)li.touch_get_x_t(te, (uint32_t)c->out_w),
                    (int32_t)li.touch_get_y_t(te, (uint32_t)c->out_h));
                break;
            }
            case LIBINPUT_EVENT_TOUCH_UP: {
                /* coordinates are meaningless on up; only the slot
                 * matters */
                struct libinput_event_touch *te = li.ev_touch(e);
                oriel_comp_touch(
                    c, (int32_t)li.touch_get_slot(te), 0, 0, false);
                break;
            }
            case LIBINPUT_EVENT_POINTER_BUTTON: {
                struct libinput_event_pointer *pe = li.ev_ptr(e);
                /* button codes ARE evdev BTN_* in libinput */
                oriel_comp_pointer_button(
                    c, li.ptr_get_button(pe),
                    li.ptr_get_btn_state(pe) ==
                        LIBINPUT_BUTTON_STATE_PRESSED);
                break;
            }
            case LIBINPUT_EVENT_POINTER_AXIS: {
                /* Scroll: wheel units to pixels, 15/notch, same scale
                 * and sign as the evdev REL_WHEEL path. */
                struct libinput_event_pointer *pe = li.ev_ptr(e);
                if (li.ptr_has_axis(pe,
                                    LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL)) {
                    double v = li.ptr_get_axis(
                        pe, LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL);
                    oriel_comp_pointer_axis(c, 0, -(int32_t)(v * 15.0));
                }
                if (li.ptr_has_axis(
                        pe, LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL)) {
                    double v = li.ptr_get_axis(
                        pe, LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL);
                    oriel_comp_pointer_axis(c, -(int32_t)(v * 15.0), 0);
                }
                break;
            }
            default:
                oriel_debug("inputdev: libinput event type %d ignored",
                            (int)li.ev_type(e));
                break;
            }
        }
        li.ev_destroy(e);
    }
}

/* Discover evdev nodes in a directory.  Tests override the directory
 * with ORIEL_INPUT_DEV_DIR; production scans /dev/input. */
static int li_scan_devices(const char *dir, char paths[][512], int max)
{
    DIR *d = opendir(dir);
    if (!d) return 0;
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && n < max) {
        if (strncmp(de->d_name, "event", 5) != 0) continue;
        if (de->d_name[5] < '0' || de->d_name[5] > '9') continue;
        snprintf(paths[n], 512, "%s/%s", dir, de->d_name);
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
        char paths[32][512];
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
