/* Structured logging — see include/oriel/log.h.
 *
 * A tiny dispatcher: level filter, then format, then sink (default:
 * stderr with level tags and ANSI colors when the tty supports them).
 * The sink indirection is what lets tests capture output and WMs embed
 * Oriel logs into their own channels.
 */
#include "oriel/log.h"

#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>

static oriel_log_level g_level   = ORIEL_LOG_INFO;
static oriel_log_sink_t g_sink   = NULL;   /* NULL = default stderr sink */
static void            *g_sink_ud = NULL;
static bool             g_colors  = false;

static const char *level_tag(oriel_log_level lvl)
{
    switch (lvl) {
    case ORIEL_LOG_TRACE: return "trace";
    case ORIEL_LOG_DEBUG: return "debug";
    case ORIEL_LOG_INFO:  return "info ";
    case ORIEL_LOG_WARN:  return "warn ";
    case ORIEL_LOG_ERROR: return "error";
    default:              return "?????";
    }
}

/* ANSI color per level (dim trace, red error); only used when enabled. */
static const char *level_color(oriel_log_level lvl)
{
    switch (lvl) {
    case ORIEL_LOG_TRACE: return "\x1b[2m";
    case ORIEL_LOG_DEBUG: return "\x1b[2m";
    case ORIEL_LOG_INFO:  return "\x1b[32m";
    case ORIEL_LOG_WARN:  return "\x1b[33m";
    case ORIEL_LOG_ERROR: return "\x1b[31m";
    default:              return "";
    }
}

static void default_sink(oriel_log_level lvl, const char *msg, void *ud)
{
    FILE *out = (FILE *)ud;   /* NULL -> stderr */
    if (!out) out = stderr;
    if (g_colors)
        fprintf(out, "%s[%s]\x1b[0m %s\n", level_color(lvl), level_tag(lvl), msg);
    else
        fprintf(out, "[%s] %s\n", level_tag(lvl), msg);
}

oriel_log_level oriel_log_set_level(oriel_log_level lvl)
{
    oriel_log_level old = g_level;
    g_level = lvl;
    return old;
}

bool oriel_log_wants(oriel_log_level lvl)
{
    return lvl >= g_level && lvl < ORIEL_LOG_SILENT;
}

void oriel_log_set_sink(oriel_log_sink_t sink, void *ud,
                        oriel_log_sink_t *old_sink, void **old_ud)
{
    if (old_sink) *old_sink = g_sink ? g_sink : default_sink;
    if (old_ud)   *old_ud   = g_sink ? g_sink_ud : NULL;
    g_sink    = (sink != default_sink) ? sink : NULL;
    g_sink_ud = (sink != default_sink) ? ud : NULL;
}

bool oriel_log_colors_enabled(void)
{
    return g_colors;
}

void oriel_log_set_colors(bool on)
{
    g_colors = on;
}

void oriel_vlog(oriel_log_level lvl, const char *fmt, va_list ap)
{
    if (!oriel_log_wants(lvl))
        return;

    char stack[256];
    char *buf = stack;
    va_list ap2;
    va_copy(ap2, ap);
    int need = vsnprintf(stack, sizeof(stack), fmt, ap);
    if (need < 0) {
        va_end(ap2);
        return;
    }
    if ((size_t)need >= sizeof(stack)) {
        /* long line: format again into an exact-size heap buffer */
        buf = malloc((size_t)need + 1);
        if (!buf) {
            va_end(ap2);
            return;
        }
        vsnprintf(buf, (size_t)need + 1, fmt, ap2);
    }
    va_end(ap2);

    if (g_sink)
        g_sink(lvl, buf, g_sink_ud);
    else
        default_sink(lvl, buf, NULL);

    if (buf != stack)
        free(buf);
}

void oriel_log(oriel_log_level lvl, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    oriel_vlog(lvl, fmt, ap);
    va_end(ap);
}

void oriel_fatal(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    oriel_vlog(ORIEL_LOG_ERROR, fmt, ap);
    va_end(ap);
    abort();
}
