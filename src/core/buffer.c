/* Growable byte buffer — see include/oriel/buffer.h.
 *
 * One rule keeps every caller simple: the buffer is ALWAYS NUL-
 * terminated one byte past len, so b->data is a valid C string the
 * moment a byte or string lands in it.  Costs one extra byte per
 * reserve; buys printf/strcmp/puts on partially-built data everywhere.
 */
#include "oriel/buffer.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>

void oriel_buffer_init(oriel_buffer *b)
{
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->owns = true;
}

void oriel_buffer_attach(oriel_buffer *b, void *mem, size_t len)
{
    /* Foreign memory: we never free, realloc or grow through it —
     * reserve() on an unowned buffer copies into fresh storage first. */
    b->data = mem;
    b->len = len;
    b->cap = len;
    b->owns = false;
}

void oriel_buffer_free(oriel_buffer *b)
{
    if (b->owns)
        free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->owns = true;
}

bool oriel_buffer_reserve(oriel_buffer *b, size_t cap)
{
    if (cap <= b->cap)
        return true;

    /* Attach()ed memory must be copied out, never realloc'ed. */
    size_t newcap = b->cap ? b->cap : 64;
    while (newcap < cap)
        newcap *= 2;   /* doubling keeps append amortized O(1) */

    char *nd = malloc(newcap);
    if (!nd)
        return false;   /* buffer stays valid (old contents intact) */
    if (b->len)
        memcpy(nd, b->data, b->len);
    if (b->owns)
        free(b->data);
    b->data = nd;
    b->cap = newcap;
    b->owns = true;
    return true;
}

bool oriel_buffer_append(oriel_buffer *b, const void *data, size_t len)
{
    if (!oriel_buffer_reserve(b, b->len + len + 1))   /* +1: NUL slot */
        return false;
    memcpy(b->data + b->len, data, len);
    b->len += len;
    b->data[b->len] = '\0';
    return true;
}

bool oriel_buffer_puts(oriel_buffer *b, const char *s)
{
    return s ? oriel_buffer_append(b, s, strlen(s)) : true;
}

bool oriel_buffer_putc(oriel_buffer *b, char c)
{
    return oriel_buffer_append(b, &c, 1);
}

int oriel_buffer_vprintf(oriel_buffer *b, const char *fmt, va_list ap)
{
    /* Two-pass vsnprintf.  The va_list MUST be copied before the first
     * pass: vsnprintf is allowed to consume it, so a copy taken after
     * the sizing pass sees indeterminate state and the second pass
     * formats garbage (observed on x86-64 glibc: "94" became "0"). */
    va_list ap2;
    va_copy(ap2, ap);

    size_t avail = b->cap - b->len;
    int need = vsnprintf(b->data ? b->data + b->len : NULL, avail, fmt, ap);
    if (need < 0) {
        va_end(ap2);
        return -1;
    }
    if ((size_t)need < avail) {
        va_end(ap2);
        b->len += (size_t)need;
        b->data[b->len] = '\0';
        return need;
    }
    if (!oriel_buffer_reserve(b, b->len + (size_t)need + 1)) {
        va_end(ap2);
        return -1;
    }
    int n2 = vsnprintf(b->data + b->len, (size_t)need + 1, fmt, ap2);
    va_end(ap2);
    if (n2 < 0)
        return -1;
    b->len += (size_t)n2;
    b->data[b->len] = '\0';
    return n2;
}

int oriel_buffer_printf(oriel_buffer *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = oriel_buffer_vprintf(b, fmt, ap);
    va_end(ap);
    return n;
}

void oriel_buffer_reset(oriel_buffer *b)
{
    b->len = 0;
    if (b->data)
        b->data[0] = '\0';   /* keep it a valid empty string */
}

char *oriel_buffer_release(oriel_buffer *b)
{
    /* Detach: caller owns the bytes (needs them NUL-terminated too). */
    char *d = b->data;
    if (d && b->owns) {
        if (!oriel_buffer_reserve(b, b->len + 1))
            return NULL;
        d = b->data;
        d[b->len] = '\0';
    }
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->owns = true;
    return d;
}
