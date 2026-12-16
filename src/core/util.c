/* Utilities: time, string helpers — see include/oriel/util.h.
 *
 * The xmalloc family is inline in the header; what remains here is the
 * POSIX-dependent half (clock_gettime, strndup) so a user's feature-test
 * macros never interact with ours.
 */
#define _POSIX_C_SOURCE 200809L

#include "oriel/util.h"

#include <time.h>

int64_t oriel_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int64_t oriel_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

char *oriel_xstrdup(const char *s)
{
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *d = oriel_xmalloc(n);
    memcpy(d, s, n);
    return d;
}

char *oriel_xstrndup(const char *s, size_t n)
{
    if (!s) return NULL;
    size_t len = strnlen(s, n);
    char *d = oriel_xmalloc(len + 1);
    memcpy(d, s, len);
    d[len] = '\0';
    return d;
}
