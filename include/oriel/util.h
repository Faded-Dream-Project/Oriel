/* Small utilities: time, string helpers, safe alloc wrappers.
 *
 * Self-sufficient: only ISO C headers and functions appear inline here.
 * POSIX-dependent helpers (clock_gettime, strndup) live in util.c so
 * users' feature-test macros never interact with ours. */
#ifndef ORIEL_UTIL_H
#define ORIEL_UTIL_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

#define ORIEL_UNUSED(x) (void)(x)
#define ORIEL_MIN(a, b) ((a) < (b) ? (a) : (b))
#define ORIEL_MAX(a, b) ((a) > (b) ? (a) : (b))
#define ORIEL_CLAMP(v, lo, hi) ((v) < (lo) ? (lo) : ((v) > (hi) ? (hi) : (v)))
#define ORIEL_ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

/* Monotonic clock in milliseconds (implemented in util.c). */
int64_t oriel_now_ms(void);
/* Monotonic clock in nanoseconds, for benchmarking (util.c). */
int64_t oriel_now_ns(void);

/* xmalloc family: abort the process on OOM (a WM/DE must not limp on). */
/* The x* allocation family NEVER returns NULL: out of memory aborts
 * (documented contract; also what lets static analysis prove the
 * memcpy targets below are non-NULL). */
static inline void *oriel_xmalloc(size_t n)
{
    void *p = malloc(n);
    if (!p) abort();
    return p;
}

static inline void *oriel_xcalloc(size_t n, size_t sz)
{
    void *p = calloc(n ? n : 1, sz);
    if (!p) abort();
    return p;
}

static inline void *oriel_xrealloc(void *p, size_t n)
{
    void *r = realloc(p, n);
    if (!r && n) abort();
    return r;
}

char *oriel_xstrdup(const char *s);
/* Duplicate at most n bytes; result is always NUL-terminated. */
char *oriel_xstrndup(const char *s, size_t n);

/* Case-insensitive comparison (locale independent, ASCII only). */
static inline int oriel_strcasecmp_ascii(const char *a, const char *b)
{
    while (*a && *b) {
        int ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return ca - cb;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

/* Trim ASCII whitespace in place; returns s. */
static inline char *oriel_trim(char *s)
{
    if (!s) return s;
    char *end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\n' ||
                       end[-1] == '\r'))
        *--end = '\0';
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r')
        s++;
    return s;
}

static inline bool oriel_starts_with(const char *s, const char *prefix)
{
    return s && prefix && strncmp(s, prefix, strlen(prefix)) == 0;
}

static inline bool oriel_ends_with(const char *s, const char *suffix)
{
    size_t ls = strlen(s), lf = strlen(suffix);
    return ls >= lf && strcmp(s + ls - lf, suffix) == 0;
}

#endif
