/* Growable byte buffer + string builder. */
#ifndef ORIEL_BUFFER_H
#define ORIEL_BUFFER_H

#include <stddef.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct oriel_buffer {
    char    *data;
    size_t   len;   /* bytes in use (excluding NUL when NUL-terminated) */
    size_t   cap;   /* allocated bytes */
    bool     owns;  /* data was malloc'ed by us */
} oriel_buffer;

/* Zeroed buffer (borrowed NULL data). */
void oriel_buffer_init(oriel_buffer *b);

/* Attach to foreign memory (unowned; never freed by the buffer). */
void oriel_buffer_attach(oriel_buffer *b, void *mem, size_t len);

/* Free the buffer if it owns its memory. */
void oriel_buffer_free(oriel_buffer *b);

/* Reserve cap bytes; returns false on OOM (buffer stays valid). */
bool oriel_buffer_reserve(oriel_buffer *b, size_t cap);

/* Append raw bytes; returns false on OOM. */
bool oriel_buffer_append(oriel_buffer *b, const void *data, size_t len);
/* Append a NUL-terminated string. */
bool oriel_buffer_puts(oriel_buffer *b, const char *s);
/* Append a single byte. */
bool oriel_buffer_putc(oriel_buffer *b, char c);
/* printf-style append; returns the number of appended chars or -1. */
int  oriel_buffer_printf(oriel_buffer *b, const char *fmt, ...);
/* Append printf-style output (va_list form of oriel_buffer_printf). */
int  oriel_buffer_vprintf(oriel_buffer *b, const char *fmt, va_list ap);

/* Clear (keeps allocation). */
void oriel_buffer_reset(oriel_buffer *b);

/* Steal the malloc'ed data (caller frees); buffer is left zeroed. */
char *oriel_buffer_release(oriel_buffer *b);

#ifdef __cplusplus
}
#endif

#endif
