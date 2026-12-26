/* Oriel seat/session — VT and logind integration, degrades gracefully.
 *
 * A full-featured DE on the Linux console needs three things from the
 * session layer: (1) know which VT it runs on, (2) get VT enter/leave
 * notifications (so it can pause rendering / drop grabs while switched
 * away), and (3) release the VT cleanly at exit.  Oriel does all three
 * with plain ioctls (VT_GETSTATE / VT_PROCESS / VT_RELDISP) — no
 * dependency, works everywhere, including this sandbox.
 *
 * logind (the systemd session manager) is the alternative door: when
 * the process runs under a systemd user session, Oriel dlopen()s
 * libsystemd.so.0 and takes the session over the TakeControl DBus API
 * instead of owning the VT itself — the polite, co-existing way inside
 * a desktop session.  When libsystemd is absent or no session is
 * registered, Oriel says so and falls back to direct VT ioctls.  The
 * dependency policy holds: zero build-time deps, zero hard runtime
 * deps, one small runtime-optional one.
 *
 * All state changes surface as ORIEL_EV_SESSION events
 * (u.session.what / .active / .vt) on the attached session's loop.
 */
#ifndef ORIEL_SEAT_H
#define ORIEL_SEAT_H

#include <stdbool.h>
#include <stdint.h>

#include "oriel/session.h"

#ifdef __cplusplus
extern "C" {
#endif

/* What changed in an ORIEL_EV_SESSION event. */
enum {
    ORIEL_SESSION_VT_ENTER = 1 << 0,  /* our VT became active       */
    ORIEL_SESSION_VT_LEAVE = 1 << 1,  /* another VT became active   */
    ORIEL_SESSION_ACTIVATE  = 1 << 2, /* session became active      */
    ORIEL_SESSION_LOCK      = 1 << 3, /* session locked (logind)    */
    ORIEL_SESSION_UNLOCK    = 1 << 4, /* session unlocked           */
};

typedef struct oriel_seat oriel_seat;

/* Which session-management mode the seat ended up in. */
typedef enum {
    ORIEL_SEAT_NONE = 0,    /* no VT, no logind (e.g. nested/Xephyr)  */
    ORIEL_SEAT_VT,          /* direct VT ioctls (the classic path)    */
    ORIEL_SEAT_LOGIND,      /* logind TakeControl (the systemd path)  */
} oriel_seat_mode;

/* Open the seat for this process:
 *   1. If $XDG_SESSION_ID is set and libsystemd is loadable, try the
 *      logind path (TakeControl(false) — no force, we cooperate).
 *   2. Else if stdin is a VT (or /dev/tty0 is usable), take direct
 *      VT_PROCESS ownership of it.
 *   3. Else NONE (nested WMs, testing): everything is a no-op, the
 *      seat reports mode NONE and never blocks the caller.
 * 's' (optional) receives ORIEL_EV_SESSION events.  Never returns
 * NULL unless out of memory — degradation, not failure. */
oriel_seat *oriel_seat_open(oriel_session *s);

/* Close: release the VT (VT_RELDISP) or drop logind control. */
void oriel_seat_close(oriel_seat *seat);
oriel_signal *oriel_seat_destroy_signal(oriel_seat *seat);

/* Introspection. */
oriel_seat_mode oriel_seat_get_mode(const oriel_seat *seat);
/* The VT the seat operates on (-1 when not on a VT). */
int oriel_seat_vt(const oriel_seat *seat);       /* VT number, -1 = none */
const char *oriel_seat_mode_name(const oriel_seat *seat);

/* The fd to watch for VT signals (VT_RELDISP is driven by SIGUSR1/2;
 * Oriel blocks them and routes through signalfd on the loop).  -1 =
 * none (mode NONE / logind).  The seat is already attached: callers
 * only need this for custom loops. */
int oriel_seat_fd(const oriel_seat *seat);

/* Switch to a VT (logind: ActivateSession; VT mode: VT_ACTIVATE).
 * Returns false when the seat cannot switch. */
bool oriel_seat_switch_vt(oriel_seat *seat, int vt);

/* Must be called while handling ORIEL_SESSION_VT_LEAVE when the
 * caller wants the switch to proceed (acknowledge), or with false to
 * refuse it (the switch is bounced back).  No-op outside VT mode. */
void oriel_seat_ack_vt_switch(oriel_seat *seat, bool allow);

/* Pump any pending seat state once (used by tests; the loop watch
 * does this automatically in a real WM). */
void oriel_seat_poll(oriel_seat *seat);

#ifdef __cplusplus
}
#endif

#endif
