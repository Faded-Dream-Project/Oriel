/* open() interposer for the VT-guard test: records every attempt to
 * open /dev/tty or /dev/tty0 (what oriel_seat_open's direct-VT path
 * does) into $ORIEL_VT_PROBE_LOG.  Loaded via LD_PRELOAD (read at
 * exec), so the test re-execs itself with it set.
 *
 * The recorder itself uses fopen -> open: guarded against recursion.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <stdarg.h>

static __thread int in_hook;

static void record(const char *path)
{
    const char *out = getenv("ORIEL_VT_PROBE_LOG");
    if (!out)
        return;
    in_hook = 1;
    FILE *f = fopen(out, "a");
    if (f) {
        fprintf(f, "open:%s\n", path);
        fclose(f);
    }
    in_hook = 0;
}

/* constructor: proves the library actually loaded */
__attribute__((constructor))
static void fake_vt_loaded(void)
{
    record("loaded");
}

int open(const char *path, int flags, ...)
{
    static int (*real_open)(const char *, int, ...);
    if (!real_open)
        real_open = dlsym(RTLD_NEXT, "open");
    if (!in_hook && path &&
        (strcmp(path, "/dev/tty") == 0 || strcmp(path, "/dev/tty0") == 0))
        record(path);
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    return real_open(path, flags, mode);
}
