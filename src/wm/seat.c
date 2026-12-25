/* Seat/session — see include/oriel/seat.h.
 *
 * Two paths, tried in order:
 *
 *   logind (cooperative): dlopen libsystemd.so.0, resolve the four
 *   sd_session_* / sd_bus_* entry points we need, TakeControl(false)
 *   on the XDG_SESSION_ID session.  Oriel mirrors only the FUNCTION
 *   SIGNATURES (opaque pointers, no struct layouts) — the same
 *   discipline as the X11 dyn layer; when the library is missing or
 *   any symbol is absent, the path is skipped silently.
 *
 *   VT (direct): VT_OPENQR... actually the classic sequence: the
 *   caller's controlling tty (or /dev/tty0) is put in VT_PROCESS
 *   mode; the kernel then asks permission for switches via SIGUSR1
 *   (release) / SIGUSR2 (acquire), which Oriel blocks and receives on
 *   the loop via signalfd.  VT_RELDISP answers the release request.
 *
 * Mode NONE covers everything else (nested, headless tests, Xephyr):
 * the seat object exists but does nothing — a DE must not crash
 * because it is not on a VT.
 */
#define _GNU_SOURCE
#include "oriel/seat.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>

#include <linux/vt.h>
#include <linux/kd.h>

#include "oriel/log.h"
#include "oriel/util.h"
#include "oriel/event.h"
#include "oriel/loop.h"

/* ---- logind via dlopen ----------------------------------------------------- */

/* The minimal ABI surface (opaque types; signatures from the public
 * systemd API, stable since 2014). */
struct sd_bus;
struct sd_bus_message;

typedef struct sd_bus sd_bus;
typedef struct sd_bus_message sd_bus_message;

typedef struct oriel_logind {
    void *lib;                                   /* libsystemd.so.0  */
    sd_bus *bus;
    char  *session_id;                           /* XDG_SESSION_ID   */
    int (*sd_bus_open_system)(sd_bus **);
    void (*sd_bus_unref)(sd_bus *);
    /* The real signature is
     *   (bus, destination, path, interface, member, ret_error, reply,
     *    types, ...)
     * This hand declaration used to omit 'ret_error', shifting every
     * argument after 'member' one slot: libsystemd would write the
     * reply message pointer into the "b" format string (read-only
     * memory) and parse the type string from 'false'/NULL.  The error
     * struct stays opaque: NULL ret_error is valid API (the -errno
     * return carries the failure), so no struct mirror is needed. */
    int (*sd_bus_call_method)(sd_bus *, const char *, const char *,
                              const char *, const char *, void *,
                              sd_bus_message **, const char *, ...);
    void (*sd_bus_message_unref)(sd_bus_message *);
    int (*sd_session_get_vt)(const char *, unsigned *);
} oriel_logind;

#include "wm/session_priv.h"   /* oriel_object base + §2.4 ctx */

struct oriel_seat {
    oriel_object  obj;       /* base: destroy + tombstone           */
    oriel_grave   grave;
    oriel_session *session;
    oriel_seat_mode mode;
    int   vt;              /* our VT number, -1 = unknown         */
    int   tty_fd;          /* VT mode: the tty we own             */
    int   sfd;             /* VT mode: signalfd for SIGUSR1/2     */
    uint32_t sig_watch;    /* loop watch id for sfd               */
    bool  release_pending; /* kernel asked, we owe a VT_RELDISP   */
    uint32_t auto_ack_timer; /* loop timer: auto-ack when the DE
                              * answers nothing (production DEs never
                              * call oriel_seat_poll) */
    bool  ack;             /* answer for the pending release      */
    oriel_logind logind;
};

/* Resolve the logind entry points; NULL-safe (missing lib = NULL). */
static bool logind_load(oriel_logind *lg)
{
    memset(lg, 0, sizeof(*lg));
    const char *sid = getenv("XDG_SESSION_ID");
    if (!sid || !*sid)
        return false;
    lg->lib = dlopen("libsystemd.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!lg->lib)
        lg->lib = dlopen("libsystemd.so", RTLD_LAZY | RTLD_LOCAL);
    if (!lg->lib) {
        oriel_debug("seat: no libsystemd; VT/logind path unavailable");
        return false;
    }
    /* C99-pedantic dlsym: object pointer -> function pointer. */
#define LOAD_SYM(field, name)                                          \
    do {                                                               \
        void *sym_ = dlsym(lg->lib, name);                             \
        memcpy(&lg->field, &sym_, sizeof(sym_));                       \
        if (!lg->field) {                                              \
            oriel_debug("seat: libsystemd lacks %s", name);            \
            dlclose(lg->lib);                                          \
            lg->lib = NULL;                                            \
            return false;                                              \
        }                                                              \
    } while (0)
    LOAD_SYM(sd_bus_open_system, "sd_bus_open_system");
    LOAD_SYM(sd_bus_unref, "sd_bus_unref");
    LOAD_SYM(sd_bus_call_method, "sd_bus_call_method");
    LOAD_SYM(sd_bus_message_unref, "sd_bus_message_unref");
    LOAD_SYM(sd_session_get_vt, "sd_session_get_vt");
#undef LOAD_SYM
    lg->session_id = oriel_xstrdup(sid);
    return true;
}

static void logind_unload(oriel_logind *lg)
{
    if (lg->bus)
        lg->sd_bus_unref(lg->bus);
    if (lg->lib)
        dlclose(lg->lib);
    free(lg->session_id);
    memset(lg, 0, sizeof(*lg));
}

/* The one DBus call Oriel makes: TakeControl(false) — ask logind to
 * hand the session's VT to us without forcing (co-exists with the
 * session manager).  Returns false when the call fails. */
static bool logind_take_control(oriel_logind *lg)
{
    if (lg->sd_bus_open_system(&lg->bus) < 0)
        return false;
    sd_bus_message *reply = NULL;
    int rc = lg->sd_bus_call_method(
        lg->bus,
        "org.freedesktop.login1",              /* destination     */
        "/org/freedesktop/login1/session/auto",/* object path     */
        "org.freedesktop.login1.Session",      /* interface       */
        "TakeControl",                         /* method          */
        NULL,                                  /* ret_error: the
                                                 * -errno return is
                                                 * enough; NULL is
                                                 * valid API        */
        &reply,
        "b", false);                           /* force = false   */
    if (reply)
        lg->sd_bus_message_unref(reply);
    if (rc < 0) {
        oriel_warn("seat: logind TakeControl refused (%d)", rc);
        return false;
    }
    return true;
}

/* ---- session events -------------------------------------------------------- */

static void seat_emit(oriel_seat *seat, uint32_t what, bool active, int vt)
{
    if (!seat->session)
        return;
    oriel_event ev = {
        .type = ORIEL_EV_SESSION,
        .u.session = { .what = what, .active = active, .vt = vt },
    };
    oriel_session_dispatch(seat->session, &ev);
}

/* ---- VT mode --------------------------------------------------------------- */

/* The auto-ack fires from the LOOP, not from oriel_seat_poll: no
 * production DE ever calls poll(), and the signalfd handler runs from
 * the loop -- the kernel must get its VT_RELDISP either way (roadmap:
 * 'VT switching cannot hang when the app ignores it'). */
static void vt_auto_ack_cb(void *ud)
{
    oriel_seat *seat = ud;
    seat->auto_ack_timer = 0;
    if (seat->release_pending && seat->ack) {
        ioctl(seat->tty_fd, VT_RELDISP, 1);
        seat->release_pending = false;
        oriel_debug("seat: VT release auto-acked (DE did not answer)");
    }
}

static void vt_sig_handler(int fd, uint32_t revents, void *ud)
{
    oriel_seat *seat = ud;
    (void)revents;
    struct signalfd_siginfo si;
    while (read(fd, &si, sizeof(si)) == (ssize_t)sizeof(si)) {
        if (si.ssi_signo == SIGUSR1) {
            /* Kernel wants to switch away: ask the DE; oriel_seat_ack_
             * vt_switch() answers it.  A DE that ignores VT events must
             * not wedge switching: after a grace window the auto-ack
             * timer answers for it (audit C2 -- the auto-ack used to
             * live in oriel_seat_poll, which production code never
             * calls). */
            seat->release_pending = true;
            seat->ack = true;
            seat_emit(seat, ORIEL_SESSION_VT_LEAVE, false, seat->vt);
            {
                oriel_loop *loop =
                    seat->session ? oriel_session_loop(seat->session) : NULL;
                if (loop) {
                    if (seat->auto_ack_timer)
                        oriel_loop_del_timer(loop, seat->auto_ack_timer);
                    seat->auto_ack_timer =
                        oriel_loop_add_timer(loop, 200, vt_auto_ack_cb,
                                             seat);
                } else {
                    ioctl(seat->tty_fd, VT_RELDISP, 1);
                    seat->release_pending = false;
                }
            }
        } else if (si.ssi_signo == SIGUSR2) {
            /* We are back. */
            seat_emit(seat, ORIEL_SESSION_VT_ENTER, true, seat->vt);
        }
    }
}

static bool vt_setup(oriel_seat *seat)
{
    /* Prefer the controlling tty; fall back to /dev/tty0. */
    int fd = open("/dev/tty", O_RDWR | O_CLOEXEC);
    if (fd < 0)
        fd = open("/dev/tty0", O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return false;

    struct vt_stat st;
    if (ioctl(fd, VT_GETSTATE, &st) < 0) {
        close(fd);
        return false;   /* not a VT console (X, nested, headless) */
    }
    seat->tty_fd = fd;
    seat->vt = st.v_active;

    /* VT_PROCESS: we negotiate switches. */
    if (ioctl(fd, VT_SETMODE, &(struct vt_mode){
            .mode = VT_PROCESS,
            .relsig = SIGUSR1,
            .acqsig = SIGUSR2,
        }) < 0) {
        oriel_warn("seat: VT_SETMODE failed; passive VT mode");
        /* Passive still works for observation; keep the fd. */
    }

    /* Block the signals and route through signalfd on the loop. */
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    sigaddset(&mask, SIGUSR2);
    sigprocmask(SIG_BLOCK, &mask, NULL);
    seat->sfd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
    if (seat->sfd < 0) {
        close(seat->tty_fd);
        seat->tty_fd = -1;
        return false;
    }
    if (seat->session) {
        oriel_loop *loop = oriel_session_loop(seat->session);
        if (loop)
            seat->sig_watch = oriel_loop_watch_fd(loop, seat->sfd,
                                                  POLLIN, vt_sig_handler,
                                                  seat);
    }
    return true;
}

/* ---- public API ------------------------------------------------------------ */

static void seat_obj_free(void *p) { free(p); }
static const oriel_object_type seat_type = { "oriel_seat", seat_obj_free };

oriel_seat *oriel_seat_open(oriel_session *s)
{
    oriel_seat *seat = oriel_xcalloc(1, sizeof(*seat));
    oriel_object_init(&seat->obj, &seat_type, s ? &s->ctx : NULL);
    seat->session = s;
    seat->mode = ORIEL_SEAT_NONE;
    seat->vt = -1;
    seat->tty_fd = -1;
    seat->sfd = -1;

    /* 1. logind when the process lives in a systemd user session. */
    if (logind_load(&seat->logind)) {
        unsigned vt = 0;
        if (logind_take_control(&seat->logind)) {
            if (seat->logind.sd_session_get_vt(seat->logind.session_id,
                                               &vt) >= 0)
                seat->vt = (int)vt;
            seat->mode = ORIEL_SEAT_LOGIND;
            oriel_info("seat: logind session %s (vt %d)",
                       seat->logind.session_id, seat->vt);
            seat_emit(seat, ORIEL_SESSION_ACTIVATE, true, seat->vt);
            return seat;
        }
        logind_unload(&seat->logind);
    }

    /* 2. Direct VT ownership.  ORIEL_SEAT_NO_VT is the test/headless
     * opt-out: a unit test running on a real console (or as root, where
     * /dev/tty0 is always openable) must not install VT_PROCESS and
     * steal VT switching from the session around it. */
    if (!getenv("ORIEL_SEAT_NO_VT") && vt_setup(seat)) {
        seat->mode = ORIEL_SEAT_VT;
        oriel_info("seat: direct VT %d", seat->vt);
        return seat;
    }

    /* 3. None: nested / headless / testing. */
    oriel_debug("seat: no VT and no logind; passive mode");
    return seat;
}

oriel_signal *oriel_seat_destroy_signal(oriel_seat *seat)
{
    return seat ? &seat->obj.destroy : NULL;
}

void oriel_seat_close(oriel_seat *seat)
{
    if (!seat)
        return;
    if (seat->obj.tombstoned)
        return;
    oriel_object_begin_destroy(&seat->obj);
    if (seat->mode == ORIEL_SEAT_VT) {
        if (seat->auto_ack_timer && seat->session) {
            oriel_loop *loop = oriel_session_loop(seat->session);
            if (loop)
                oriel_loop_del_timer(loop, seat->auto_ack_timer);
        }
        seat->auto_ack_timer = 0;
        if (seat->release_pending)
            ioctl(seat->tty_fd, VT_RELDISP, 1);
        ioctl(seat->tty_fd, VT_SETMODE, &(struct vt_mode){ .mode = VT_AUTO });
        if (seat->sig_watch && seat->session) {
            oriel_loop *loop = oriel_session_loop(seat->session);
            if (loop)
                oriel_loop_unwatch_fd(loop, seat->sig_watch);
        }
        if (seat->sfd >= 0)
            close(seat->sfd);
        if (seat->tty_fd >= 0)
            close(seat->tty_fd);
    } else if (seat->mode == ORIEL_SEAT_LOGIND) {
        /* ReleaseControl: the polite goodbye. */
        if (seat->logind.bus) {
            sd_bus_message *reply = NULL;
            seat->logind.sd_bus_call_method(
                seat->logind.bus,
                "org.freedesktop.login1",
                "/org/freedesktop/login1/session/auto",
                "org.freedesktop.login1.Session",
                "ReleaseControl", NULL, &reply, "");
            if (reply)
                seat->logind.sd_bus_message_unref(reply);
        }
        logind_unload(&seat->logind);
    }
    oriel_object_release(&seat->obj, &seat->grave);
}

oriel_seat_mode oriel_seat_get_mode(const oriel_seat *seat)
{
    return seat ? seat->mode : ORIEL_SEAT_NONE;
}

int oriel_seat_vt(const oriel_seat *seat)
{
    return seat ? seat->vt : -1;
}

const char *oriel_seat_mode_name(const oriel_seat *seat)
{
    if (!seat)
        return "none";
    switch (seat->mode) {
    case ORIEL_SEAT_VT:     return "vt";
    case ORIEL_SEAT_LOGIND: return "logind";
    default:                return "none";
    }
}

int oriel_seat_fd(const oriel_seat *seat)
{
    return seat ? seat->sfd : -1;
}

bool oriel_seat_switch_vt(oriel_seat *seat, int vt)
{
    if (!seat || vt <= 0)
        return false;
    if (seat->mode == ORIEL_SEAT_VT)
        return ioctl(seat->tty_fd, VT_ACTIVATE, vt) == 0;
    if (seat->mode == ORIEL_SEAT_LOGIND && seat->logind.bus) {
        char path[128];
        snprintf(path, sizeof(path),
                 "/org/freedesktop/login1/session/%s",
                 seat->logind.session_id);
        sd_bus_message *reply = NULL;
        int rc = seat->logind.sd_bus_call_method(
            seat->logind.bus, "org.freedesktop.login1", path,
            "org.freedesktop.login1.Session", "Activate", NULL, &reply, "");
        if (reply)
            seat->logind.sd_bus_message_unref(reply);
        return rc >= 0;
    }
    return false;
}

void oriel_seat_ack_vt_switch(oriel_seat *seat, bool allow)
{
    if (!seat || seat->mode != ORIEL_SEAT_VT || !seat->release_pending)
        return;
    if (seat->auto_ack_timer && seat->session) {
        oriel_loop *loop = oriel_session_loop(seat->session);
        if (loop)
            oriel_loop_del_timer(loop, seat->auto_ack_timer);
    }
    seat->auto_ack_timer = 0;
    seat->ack = allow;
    ioctl(seat->tty_fd, VT_RELDISP, allow ? 1 : 0);
    seat->release_pending = false;
}

void oriel_seat_poll(oriel_seat *seat)
{
    if (!seat || seat->sfd < 0)
        return;
    vt_sig_handler(seat->sfd, POLLIN, seat);
    /* A pending release nobody acknowledged: auto-ack so the user is
     * never stuck on a VT the DE refused to leave (only when the DE
     * did not answer at all — ack_vt_switch cleared the flag). */
    if (seat->release_pending && seat->ack) {
        ioctl(seat->tty_fd, VT_RELDISP, 1);
        seat->release_pending = false;
    }
}
