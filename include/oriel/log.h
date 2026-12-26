/* Structured logging: levels, pluggable sinks, colored tty output. */
#ifndef ORIEL_LOG_H
#define ORIEL_LOG_H

#include <stdbool.h>
#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ORIEL_LOG_TRACE = 0,
    ORIEL_LOG_DEBUG,
    ORIEL_LOG_INFO,
    ORIEL_LOG_WARN,
    ORIEL_LOG_ERROR,
    ORIEL_LOG_SILENT,  /* internal: never emitted */
} oriel_log_level;

/* Set the minimum emitted level; returns the previous one. */
oriel_log_level oriel_log_set_level(oriel_log_level lvl);
/* Is lvl >= current threshold? (For "should I compute this string?" checks.) */
bool oriel_log_wants(oriel_log_level lvl);

/* Sink callback: receives the formatted line (no newline). */
typedef void (*oriel_log_sink_t)(oriel_log_level lvl, const char *msg, void *ud);
/* Install a custom sink (NULL restores default: stderr).  Returns the old sink
 * and stores its userdata in *old_ud if non-NULL. */
void oriel_log_set_sink(oriel_log_sink_t sink, void *ud, oriel_log_sink_t *old_sink, void **old_ud);

/* Whether default stderr output uses ANSI colors. */
bool oriel_log_colors_enabled(void);
/* Enable/disable ANSI colors on stderr output. */
void oriel_log_set_colors(bool on);

/* va_list form of oriel_log. */
void oriel_vlog(oriel_log_level lvl, const char *fmt, va_list ap);
/* Log at a level through the library sink (printf format); below the configured level it is free. */
void oriel_log(oriel_log_level lvl, const char *fmt, ...);

/* Log at a level through the library sink (printf format); below the configured level it is free. */
#define oriel_trace(...) oriel_log(ORIEL_LOG_TRACE, __VA_ARGS__)
#define oriel_debug(...) oriel_log(ORIEL_LOG_DEBUG, __VA_ARGS__)
#define oriel_info(...)  oriel_log(ORIEL_LOG_INFO,  __VA_ARGS__)
#define oriel_warn(...)  oriel_log(ORIEL_LOG_WARN,  __VA_ARGS__)
#define oriel_error(...) oriel_log(ORIEL_LOG_ERROR, __VA_ARGS__)

/* Fatal helper: logs at ERROR and abort()s.  Used for programming errors
 * (bad API usage, OOM during startup) that a compositor must not survive. */
void oriel_fatal(const char *fmt, ...);

#ifdef __cplusplus
}
#endif

#endif
