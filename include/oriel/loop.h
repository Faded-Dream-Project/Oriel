/* Oriel event loop — poll(2)-based, timer wheel with ms resolution.
 *
 * Every event source (X11 connection fd, Wayland wire socket, IPC socket,
 * timers, signalfd) is a single flat poll(2) set.  Oriel is single-threaded
 * by design (like wlroots/smithay-csr style compositors); the loop is
 * re-entrant safe for teardown patterns.
 */
#ifndef ORIEL_LOOP_H
#define ORIEL_LOOP_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct oriel_loop oriel_loop;

/* Create the loop (the compositor's main loop). */
oriel_loop *oriel_loop_new(void);
/* Free the loop; outstanding timers, idles and watches die with it. */
void oriel_loop_destroy(oriel_loop *loop);

/* Run until oriel_loop_stop() is called from inside a callback.
 * Re-entrant calls from inside a loop callback are refused (return
 * immediately): the outer pass completes first. */
void oriel_loop_run(oriel_loop *loop);

/* Request that a running loop stops after the current iteration. */
void oriel_loop_stop(oriel_loop *loop);

/* --- file descriptors ---------------------------------------------------- */

typedef void (*oriel_fd_cb)(int fd, uint32_t revents, void *ud);

/* Watch fd for POLLIN (and optionally more events).  Returns a watch id
 * (> 0) or 0 on failure. */
uint32_t oriel_loop_watch_fd(oriel_loop *loop, int fd, uint32_t events,
                             oriel_fd_cb cb, void *ud);
/* Remove a file-descriptor watch. */
void oriel_loop_unwatch_fd(oriel_loop *loop, uint32_t id);
/* Change the events mask of an existing watch (e.g. flow control). */
void oriel_loop_set_fd_events(oriel_loop *loop, uint32_t id, uint32_t events);

/* --- timers --------------------------------------------------------------- */
/* One-shot and repeating timers with millisecond granularity. */

typedef void (*oriel_timer_cb)(void *ud);

/* One-shot timer firing after delay_ms. */
uint32_t oriel_loop_add_timer(oriel_loop *loop, uint32_t delay_ms,
                              oriel_timer_cb cb, void *ud);
/* Repeating timer: first fire after delay_ms, then every interval_ms. */
uint32_t oriel_loop_add_interval(oriel_loop *loop, uint32_t delay_ms,
                                 uint32_t interval_ms, oriel_timer_cb cb, void *ud);
/* Remove a timer by handle (periodic or one-shot). */
void oriel_loop_del_timer(oriel_loop *loop, uint32_t id);

/* --- idle callbacks ------------------------------------------------------- */
/* Run on the next iteration when no fds are ready (for deferred work).
 * Idle callbacks that add more idles keep the loop from sleeping until
 * the whole chain has run (a self-rescheduling idle spins, by design). */

typedef void (*oriel_idle_cb)(void *ud);

/* Run a callback once when the loop is next idle; the handle removes itself after firing. */
uint32_t oriel_loop_add_idle(oriel_loop *loop, oriel_idle_cb cb, void *ud);
/* Remove a pending idle callback by handle. */
void oriel_loop_del_idle(oriel_loop *loop, uint32_t id);

/* --- UNIX signals ---------------------------------------------------------- */
/* signalfd-based: no async-signal-safety concerns, threads not required. */

typedef void (*oriel_signal_cb)(int signo, void *ud);

/* Block signo in the thread and deliver it via the loop.  Returns false on
 * failure (e.g. unsupported platform). */
bool oriel_loop_watch_signal(oriel_loop *loop, int signo, oriel_signal_cb cb, void *ud);
/* Remove a signal watch. */
void oriel_loop_unwatch_signal(oriel_loop *loop, int signo);

/* Debugging/introspection: current number of watched fds / timers. */
size_t oriel_loop_fd_count(oriel_loop *loop);
/* Number of live timers (diagnostics for the fixed-limit regression tests). */
size_t oriel_loop_timer_count(oriel_loop *loop);

/* Test hook: run one non-blocking poll pass (dispatch ready callbacks).
 * Never runs idles.  A re-entrant call from inside a loop callback is
 * refused (returns immediately) to protect the outer pass's snapshot. */
void oriel_loop_poll_once(oriel_loop *loop);

#ifdef __cplusplus
}
#endif

#endif
