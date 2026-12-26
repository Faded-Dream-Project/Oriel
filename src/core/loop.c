/* poll(2) event loop — see include/oriel/loop.h.
 *
 * One flat poll set for every event source in the process: X11 socket,
 * Wayland wire, IPC clients, timerfd timers, idle callbacks, signalfd.
 * Single-threaded by design — the same discipline wlroots-style
 * compositors use: no locks, no cross-thread invalidation, teardown
 * patterns stay re-entrant.
 *
 * Timers are timerfd-based so poll() itself does the scheduling: no
 * timer wheel to maintain, kernel-accurate deadlines, and a repeating
 * timer is just a timerfd with nonzero it_interval.
 */
#include "oriel/loop.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <errno.h>
#include <signal.h>
#include <sys/timerfd.h>
#include <sys/signalfd.h>

#include "oriel/util.h"
#include "oriel/log.h"

/* watch ids and timer ids share one counter so both are unique tokens;
 * id 0 is reserved as "no watch". */
/* §3.1: ids are per-loop — a global counter leaked ids across
 * unrelated loops and made ids collide-adjacent across instances. */

typedef struct fd_watch {
    uint32_t      id;
    int           fd;
    uint32_t      events;
    oriel_fd_cb   cb;
    void         *ud;
    bool          dead;   /* removed during a callback this iteration */
} fd_watch;

typedef struct timer {
    uint32_t        id;
    int             tfd;     /* -1: already closed */
    uint32_t        interval_ms;   /* 0: one-shot */
    oriel_timer_cb  cb;
    void           *ud;
    bool            dead;
    /* This timer's slot in the CURRENT pollfd snapshot, assigned by
     * poll_set_rebuild (SIZE_MAX: not in the set).  The dispatch walk
     * maps timers to pollfds through it: a running index cannot, because
     * a timer deleted during the pass still owns its snapshot slot. */
    size_t          poll_idx;
} timer;

typedef struct idle_cb_ent {
    uint32_t        id;
    oriel_idle_cb   cb;
    void           *ud;
    bool            dead;
} idle_cb_ent;

typedef struct signal_watch {
    int             signo;
    int             sfd;    /* shared per-loop signalfd, one fd for all */
    uint32_t        id;
    oriel_signal_cb cb;
    void           *ud;
    bool            dead;
} signal_watch;

struct oriel_loop {
    uint32_t next_id;   /* watch/timer ids (§3.1: per-loop) */
    fd_watch      *fds;      /* dynamic array; fds[i].fd == -1: free slot */
    size_t         nfds, capfds;       /* fd watch table + capacity   */
    size_t         sfd_poll_idx;       /* signalfd slot in the snapshot
                                        * (SIZE_MAX: not polled) */
    size_t         npollset;           /* ACTIVE poll entries per pass
                                        * (fds + live timers + sfd);
                                        * distinct from capfds: the poll
                                        * count used to clobber the fd
                                        * table capacity, so adding a
                                        * watch while timers existed
                                        * wrote past the fd array. */
    struct pollfd *pollfds;  /* rebuilt before each poll() */
    size_t         npollfds;

    timer        **timers;   /* dynamic array of pointers, NULL holes */
    size_t         ntimers, captimers;

    idle_cb_ent   *idles;
    size_t         nidles, capidles;

    signal_watch  *sigs;
    size_t         nsigs, capsigs;
    int            sfd;      /* -1 until the first watched signal */
    sigset_t       blocked;  /* signals WE blocked (restored at destroy) */

    bool           running;
    bool           in_dispatch;
};

/* ---- fd watches ---------------------------------------------------------- */

static size_t fd_slot(oriel_loop *l, uint32_t id)
{
    for (size_t i = 0; i < l->nfds; i++)
        if (l->fds[i].id == id && !l->fds[i].dead)
            return i;
    return SIZE_MAX;
}

uint32_t oriel_loop_watch_fd(oriel_loop *loop, int fd, uint32_t events,
                             oriel_fd_cb cb, void *ud)
{
    if (!loop || fd < 0 || !cb) return 0;

    if (loop->nfds == loop->capfds) {
        size_t nc = loop->capfds ? loop->capfds * 2 : 8;
        fd_watch *nw = realloc(loop->fds, nc * sizeof(*nw));
        if (!nw) return 0;
        loop->fds = nw;
        loop->capfds = nc;
    }
    fd_watch *w = &loop->fds[loop->nfds++];
    w->id     = loop->next_id++;
    w->fd     = fd;
    w->events = events;
    w->cb     = cb;
    w->ud     = ud;
    w->dead   = false;
    return w->id;
}

void oriel_loop_unwatch_fd(oriel_loop *loop, uint32_t id)
{
    if (!loop || !id) return;
    size_t i = fd_slot(loop, id);
    if (i == SIZE_MAX) return;

    if (loop->in_dispatch) {
        /* A callback may be iterating the table; mark instead of free. */
        loop->fds[i].dead = true;
        return;
    }
    memmove(&loop->fds[i], &loop->fds[i + 1],
            (loop->nfds - i - 1) * sizeof(fd_watch));
    loop->nfds--;
}

void oriel_loop_set_fd_events(oriel_loop *loop, uint32_t id, uint32_t events)
{
    size_t i = loop ? fd_slot(loop, id) : SIZE_MAX;
    if (i != SIZE_MAX)
        loop->fds[i].events = events;
    /* takes effect on the next poll(): the set is rebuilt every pass */
}

size_t oriel_loop_fd_count(oriel_loop *loop)
{
    return loop ? loop->nfds : 0;
}

/* ---- timers ---------------------------------------------------------------- */

static size_t timer_slot(oriel_loop *l, uint32_t id)
{
    for (size_t i = 0; i < l->ntimers; i++)
        if (l->timers[i] && l->timers[i]->id == id && !l->timers[i]->dead)
            return i;
    return SIZE_MAX;
}

static uint32_t timer_arm(oriel_loop *l, uint32_t delay_ms,
                          uint32_t interval_ms, oriel_timer_cb cb, void *ud)
{
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (tfd < 0)
        return 0;

    struct itimerspec its = { 0 };
    if (delay_ms) {
        its.it_value.tv_sec  = delay_ms / 1000;
        its.it_value.tv_nsec = (long)(delay_ms % 1000) * 1000000L;
    } else {
        its.it_value.tv_nsec = 1;   /* 0 means "disarmed" to timerfd */
    }
    if (interval_ms) {
        its.it_interval.tv_sec  = interval_ms / 1000;
        its.it_interval.tv_nsec = (long)(interval_ms % 1000) * 1000000L;
    }
    if (timerfd_settime(tfd, 0, &its, NULL) < 0) {
        close(tfd);
        return 0;
    }

    timer *t = oriel_xcalloc(1, sizeof(*t));
    t->id          = l->next_id++;
    t->tfd         = tfd;
    t->interval_ms = interval_ms;
    t->cb          = cb;
    t->ud          = ud;
    t->dead        = false;

    if (l->ntimers == l->captimers) {
        size_t nc = l->captimers ? l->captimers * 2 : 8;
        timer **nt = realloc(l->timers, nc * sizeof(*nt));
        if (!nt) {
            close(tfd);
            free(t);
            return 0;
        }
        l->timers = nt;
        l->captimers = nc;
    }
    l->timers[l->ntimers++] = t;
    return t->id;
}

uint32_t oriel_loop_add_timer(oriel_loop *loop, uint32_t delay_ms,
                              oriel_timer_cb cb, void *ud)
{
    if (!loop) return 0;
    return timer_arm(loop, delay_ms, 0, cb, ud);   /* one-shot */
}

uint32_t oriel_loop_add_interval(oriel_loop *loop, uint32_t delay_ms,
                                 uint32_t interval_ms, oriel_timer_cb cb, void *ud)
{
    if (!loop || !interval_ms) return 0;
    return timer_arm(loop, delay_ms, interval_ms, cb, ud);
}

void oriel_loop_del_timer(oriel_loop *loop, uint32_t id)
{
    if (!loop || !id) return;
    size_t i = timer_slot(loop, id);
    if (i == SIZE_MAX) return;
    timer *t = loop->timers[i];
    loop->timers[i] = NULL;
    if (t->tfd >= 0) close(t->tfd);
    free(t);
}

size_t oriel_loop_timer_count(oriel_loop *loop)
{
    return loop ? loop->ntimers : 0;
}

/* ---- idle callbacks --------------------------------------------------------- */

uint32_t oriel_loop_add_idle(oriel_loop *loop, oriel_idle_cb cb, void *ud)
{
    if (!loop || !cb) return 0;
    if (loop->nidles == loop->capidles) {
        size_t nc = loop->capidles ? loop->capidles * 2 : 8;
        idle_cb_ent *ni = realloc(loop->idles, nc * sizeof(*ni));
        if (!ni) return 0;
        loop->idles = ni;
        loop->capidles = nc;
    }
    idle_cb_ent *e = &loop->idles[loop->nidles++];
    e->id   = loop->next_id++;
    e->cb   = cb;
    e->ud   = ud;
    e->dead = false;
    return e->id;
}

void oriel_loop_del_idle(oriel_loop *loop, uint32_t id)
{
    if (!loop || !id) return;
    for (size_t i = 0; i < loop->nidles; i++) {
        if (loop->idles[i].id == id && !loop->idles[i].dead) {
            loop->idles[i].dead = true;   /* swept after the idle pass */
            return;
        }
    }
}

/* ---- signals (signalfd: no async handlers, no threads) ---------------------- */

bool oriel_loop_watch_signal(oriel_loop *loop, int signo,
                             oriel_signal_cb cb, void *ud)
{
    if (!loop || signo <= 0 || !cb) return false;
    if (signo == SIGKILL || signo == SIGSTOP) return false;   /* unblockable */
    /* glibc hides NSIG behind __USE_MISC; SIGRTMAX (POSIX) bounds it.
     * An out-of-range signo must be rejected: sigaddset ignores it
     * silently and the empty mask is a VALID signalfd mask, so the
     * "watch" would install and never fire. */
    if (signo > SIGRTMAX) return false;

    /* duplicate watch: just replace the callback */
    for (size_t i = 0; i < loop->nsigs; i++) {
        if (loop->sigs[i].signo == signo) {
            loop->sigs[i].cb = cb;
            loop->sigs[i].ud = ud;
            return true;
        }
    }

    sigset_t want, oldmask;
    sigemptyset(&want);
    sigaddset(&want, signo);

    /* Block it process-wide BEFORE creating/contributing to the signalfd;
     * otherwise a signal arriving in between is delivered the normal way
     * (and would kill us) instead of landing in the fd. */
    bool newly_blocked = !sigismember(&loop->blocked, signo);
    if (sigprocmask(SIG_BLOCK, &want, &oldmask) != 0)
        return false;
    if (newly_blocked)
        sigaddset(&loop->blocked, signo);

    if (loop->sfd < 0) {
        int nfd = signalfd(-1, &want, SFD_NONBLOCK | SFD_CLOEXEC);
        if (nfd < 0)
            goto fail_revert;
        loop->sfd = nfd;
    } else {
        /* Widen the existing fd's mask with the new signal.  Only LIVE
         * watches contribute: a dead entry unwatched this pass would
         * otherwise re-enter the mask. */
        sigset_t cur;
        sigemptyset(&cur);
        for (size_t i = 0; i < loop->nsigs; i++) {
            if (loop->sigs[i].dead) continue;
            sigaddset(&cur, loop->sigs[i].signo);
        }
        sigaddset(&cur, signo);
        int nfd = signalfd(loop->sfd, &cur, SFD_NONBLOCK | SFD_CLOEXEC);
        if (nfd < 0)
            /* the old fd is still valid: keep it, do not clobber */
            goto fail_revert;
        loop->sfd = nfd;
    }

    if (loop->nsigs == loop->capsigs) {
        size_t nc = loop->capsigs ? loop->capsigs * 2 : 4;
        signal_watch *ns = realloc(loop->sigs, nc * sizeof(*ns));
        if (!ns) goto fail_revert;   /* the signal is blocked with no
                                      * watch: swallow it.  Unwind. */
        loop->sigs = ns;
        loop->capsigs = nc;
    }
    signal_watch *w = &loop->sigs[loop->nsigs++];
    w->signo = signo;
    w->sfd   = loop->sfd;
    w->id    = loop->next_id++;
    w->cb    = cb;
    w->ud    = ud;
    w->dead  = false;
    return true;

fail_revert:
    if (newly_blocked) {
        sigdelset(&loop->blocked, signo);
        sigprocmask(SIG_SETMASK, &oldmask, NULL);
    }
    return false;
}

void oriel_loop_unwatch_signal(oriel_loop *loop, int signo)
{
    if (!loop) return;
    bool removed = false;
    for (size_t i = 0; i < loop->nsigs; i++) {
        if (loop->sigs[i].signo == signo && !loop->sigs[i].dead) {
            loop->sigs[i].dead = true;
            removed = true;
        }
    }
    if (!removed) return;

    /* Rebuild the signalfd mask from the surviving watches; if none
     * remain, close the fd.  The signal stays blocked (unblocking could
     * re-deliver a pending one the old-fashioned way). */
    sigset_t cur;
    sigemptyset(&cur);
    size_t live = 0;
    for (size_t i = 0; i < loop->nsigs; i++) {
        if (loop->sigs[i].dead) continue;
        sigaddset(&cur, loop->sigs[i].signo);
        live++;
    }
    if (live == 0) {
        if (loop->sfd >= 0) close(loop->sfd);
        loop->sfd = -1;
    } else {
        int nfd = signalfd(loop->sfd, &cur, SFD_NONBLOCK | SFD_CLOEXEC);
        if (nfd < 0)
            return;   /* old fd still valid: keep draining through it */
        loop->sfd = nfd;
    }
}

static void dispatch_signal(oriel_loop *l)
{
    struct signalfd_siginfo si;
    while (read(l->sfd, &si, sizeof(si)) == (ssize_t)sizeof(si)) {
        for (size_t i = 0; i < l->nsigs; i++) {
            if (l->sigs[i].dead) continue;
            if ((int)si.ssi_signo == l->sigs[i].signo)
                l->sigs[i].cb((int)si.ssi_signo, l->sigs[i].ud);
        }
    }
}

/* ---- core cycle -------------------------------------------------------------- */

static void sweep_dead(oriel_loop *l)
{
    /* Compact fd, idle and signal tables after a dispatch pass; timer
     * holes are already NULLed by del_timer. */
    size_t out = 0;
    for (size_t i = 0; i < l->nfds; i++)
        if (!l->fds[i].dead)
            l->fds[out++] = l->fds[i];
    l->nfds = out;

    out = 0;
    for (size_t i = 0; i < l->nidles; i++)
        if (!l->idles[i].dead)
            l->idles[out++] = l->idles[i];
    l->nidles = out;

    out = 0;
    for (size_t i = 0; i < l->nsigs; i++)
        if (!l->sigs[i].dead)
            l->sigs[out++] = l->sigs[i];
    l->nsigs = out;
}

static void poll_set_rebuild(oriel_loop *l)
{
    /* fds + live timerfds + signalfd, in one poll() call */
    size_t need = l->nfds + l->ntimers + (l->sfd >= 0 ? 1 : 0);
    if (l->npollfds < need) {
        size_t nc = l->npollfds ? l->npollfds * 2 : 8;
        while (nc < need) nc *= 2;
        /* abort-on-OOM, like every other allocation here: a silent
         * return would poll() a stale (possibly empty) set forever. */
        l->pollfds = oriel_xrealloc(l->pollfds, nc * sizeof(*l->pollfds));
        l->npollfds = nc;
    }
    /* -fanalyzer: xrealloc aborts on OOM so pollfds is non-NULL once
     * need > 0; when need == 0 there is nothing to poll and the write
     * loops below never run -- an explicit guard states both. */
    if (!l->pollfds) {
        l->npollfds = 0;
        return;
    }
    size_t n = 0;
    for (size_t i = 0; i < l->nfds; i++) {
        l->pollfds[n].fd = l->fds[i].fd;
        l->pollfds[n].events = (short)l->fds[i].events;
        l->pollfds[n].revents = 0;
        n++;
    }
    for (size_t i = 0; i < l->ntimers; i++) {
        if (!l->timers[i] || l->timers[i]->tfd < 0) {
            if (l->timers[i])
                l->timers[i]->poll_idx = SIZE_MAX;
            continue;
        }
        l->pollfds[n].fd = l->timers[i]->tfd;
        l->pollfds[n].events = POLLIN;
        l->pollfds[n].revents = 0;
        l->timers[i]->poll_idx = n;
        n++;
    }
    if (l->sfd >= 0) {
        l->pollfds[n].fd = l->sfd;
        l->pollfds[n].events = POLLIN;
        l->pollfds[n].revents = 0;
        l->sfd_poll_idx = n;
        n++;
    } else {
        l->sfd_poll_idx = SIZE_MAX;
    }
    l->npollset = n;   /* active poll entries for this pass */
}

static void dispatch_ready(oriel_loop *l, int nready)
{
    l->in_dispatch = true;

    /* The pollfds array parallels [fds][timers][sfd]; walk it and map
     * each ready entry back to its watch.  Callbacks may unwatch fds
     * or delete timers mid-pass; dead entries are skipped.
     *
     * The table bounds are SNAPSHOT here: a callback that adds a watch
     * or timer must not extend this walk -- the new entry has no
     * pollfd in this pass's snapshot, and walking it would index past
     * it (reading a stale slot and dispatching the new callback with
     * bogus revents).  The next poll_set_rebuild picks new entries
     * up properly. */
    size_t const nfds_snap = l->nfds;
    size_t const ntimers_snap = l->ntimers;
    size_t idx = 0;
    for (size_t i = 0; i < nfds_snap && nready > 0; i++, idx++) {
        if (!l->pollfds[idx].revents) continue;
        nready--;
        if (l->fds[i].dead) continue;
        l->fds[i].cb(l->fds[i].fd, (uint32_t)l->pollfds[idx].revents, l->fds[i].ud);
    }
    /* Timers map to pollfds through the slot poll_set_rebuild gave
     * them, NOT a running index: a timer deleted DURING the pass
     * still owns its snapshot slot, and idx-- compensation shifted
     * every later timer onto the wrong entry -- an expired, deleted
     * timer made a later 300 ms one fire immediately (its readiness
     * was misattributed).  NULL slots (deleted mid-pass) are skipped;
     * their revents belong to a timer that no longer exists. */
    for (size_t i = 0; i < ntimers_snap && nready > 0; i++) {
        timer *t = l->timers[i];
        if (!t) continue;                 /* deleted during this pass */
        if (t->tfd < 0 || t->poll_idx == SIZE_MAX) continue;
        if (!l->pollfds[t->poll_idx].revents) continue;
        nready--;
        if (t->dead) continue;
        uint64_t exp;
        while (read(t->tfd, &exp, sizeof(exp)) == sizeof(exp))
            ;   /* drain: repeated expiries collapse into one callback */
        oriel_timer_cb cb = t->cb;
        void *ud = t->ud;
        uint32_t id = t->id;
        cb(ud);
        /* One-shots self-destruct after firing (unless the callback
         * deleted or re-armed them).  t may be freed by now: re-read
         * the slot, never the pointer. */
        if (l->timers[i] && l->timers[i]->id == id &&
            !l->timers[i]->dead && l->timers[i]->interval_ms == 0)
            oriel_loop_del_timer(l, id);
    }
    if (l->sfd >= 0 && nready > 0 && l->sfd_poll_idx != SIZE_MAX) {
        if (l->pollfds[l->sfd_poll_idx].revents)
            dispatch_signal(l);
    }

    l->in_dispatch = false;
    sweep_dead(l);
}

void oriel_loop_poll_once(oriel_loop *loop)
{
    if (!loop) return;
    /* Re-entrant from inside a callback: a nested pass would rebuild
     * the poll snapshot the outer dispatch is walking (revents zeroed,
     * tables compacted under it) and re-dispatch live sources.  The
     * outer pass completes first; refuse here. */
    if (loop->in_dispatch) return;
    poll_set_rebuild(loop);
    int rc = poll(loop->pollfds, (nfds_t)loop->npollset, 0);   /* non-blocking */
    if (rc <= 0) return;
    dispatch_ready(loop, rc);
}

void oriel_loop_run(oriel_loop *loop)
{
    if (!loop) return;
    if (loop->in_dispatch) return;   /* no nested run from a callback */
    loop->running = true;
    while (loop->running) {
        /* Idles run BEFORE the loop sleeps (roadmap: 'idle callbacks
         * run before the loop sleeps').  They used to run only after a
         * dispatched pass, so a loop with idles registered but no fd
         * activity blocked in poll() forever and never ran them.  The
         * bound is snapshotted: idles added by an idle run next pass;
         * del_idle() from inside a callback is honored by the dead
         * flag. */
        /* The pass REPEATS while pending idles remain: an idle that
         * chains work via add_idle from inside its callback must finish
         * before the loop sleeps (a self-rescheduling idle spins hot,
         * same as glib's -- that is what it asked for). */
        while (loop->nidles) {
            size_t const nidles_snap = loop->nidles;
            for (size_t i = 0; i < nidles_snap; i++) {
                if (loop->idles[i].dead) continue;
                loop->idles[i].cb(loop->idles[i].ud);
            }
            sweep_dead(loop);
            if (!loop->running) break;
        }
        if (!loop->running)
            break;   /* an idle may stop the loop: do not sleep after */
        poll_set_rebuild(loop);
        int rc = poll(loop->pollfds, (nfds_t)loop->npollset, -1);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;   /* EFAULT/ENOMEM: cannot be handled here */
        }
        if (rc == 0) continue;
        dispatch_ready(loop, rc);
    }
    loop->running = false;
}

void oriel_loop_stop(oriel_loop *loop)
{
    if (loop) loop->running = false;
}

/* ---- lifecycle ---------------------------------------------------------------- */

oriel_loop *oriel_loop_new(void)
{
    oriel_loop *l = oriel_xcalloc(1, sizeof(*l));
    l->next_id = 1;
    l->sfd = -1;
    sigemptyset(&l->blocked);
    return l;
}

void oriel_loop_destroy(oriel_loop *loop)
{
    if (!loop) return;
    for (size_t i = 0; i < loop->ntimers; i++) {
        if (loop->timers[i]) {
            if (loop->timers[i]->tfd >= 0) close(loop->timers[i]->tfd);
            free(loop->timers[i]);
        }
    }
    free(loop->timers);
    free(loop->fds);
    free(loop->pollfds);
    free(loop->idles);
    free(loop->sigs);
    if (loop->sfd >= 0) close(loop->sfd);
    /* Restore the signal mask we changed: a library must not leave the
     * process with SIGINT blocked after its loop is gone.  UNBLOCK
     * with exactly the set we blocked is a no-op when nothing was
     * ever watched. */
    sigprocmask(SIG_UNBLOCK, &loop->blocked, NULL);
    free(loop);
}
