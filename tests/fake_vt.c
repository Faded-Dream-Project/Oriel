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
#include <signal.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/vt.h>


static __thread int in_hook;

/* ---- fake VT console (ioctl interposer) --------------------------------
 * Emulates just enough kernel VT semantics for the seat's no-hang
 * test: VT_GETSTATE works, VT_SETMODE(VT_PROCESS) arms the console,
 * VT_ACTIVATE on an armed console asks the owner to release (raises
 * the relsig the same way the kernel would -- the seat blocks it and
 * reads it through signalfd), VT_RELDISP answers.  Recorded in
 * $ORIEL_VT_PROBE_LOG like the open() probes. */
static int fake_tty_fd = -1;
static int fake_vt_mode = 0 /* VT_AUTO */;

static void vt_log(const char *fmt, int arg)
{
    const char *out = getenv("ORIEL_VT_PROBE_LOG");
    if (!out)
        return;
    in_hook = 1;
    FILE *f = fopen(out, "a");
    if (f) {
        fprintf(f, fmt, arg);
        fclose(f);
    }
    in_hook = 0;
}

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
    const char *path_ = path;   /* compare via local: the parameter is
                                 * declared nonnull in glibc headers */
    if (!real_open) {
        void *p_ = dlsym(RTLD_NEXT, "open");   /* pedantic fnptr set */
        memcpy(&real_open, &p_, sizeof(real_open));
    }
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    if (!in_hook && path_ && strcmp(path_, "/dev/tty") == 0) {
        /* the fake console */
        record(path_);
        if (fake_tty_fd < 0) {
            int fds[2];
            if (pipe(fds) == 0) {
                close(fds[0]);
                fake_tty_fd = fds[1];
            }
        }
        if (fake_tty_fd >= 0) {
            int fl = fcntl(fake_tty_fd, F_GETFL);
            if (fl >= 0 && !(fl & O_RDWR))
                fcntl(fake_tty_fd, F_SETFL, (fl & ~O_ACCMODE) | O_RDWR);
            return fake_tty_fd;
        }
    }
    if (!in_hook && path_ && strcmp(path_, "/dev/tty0") == 0)
        record(path_);
    return real_open(path, flags, mode);
}

int ioctl(int fd, unsigned long request, ...)
{
    static int (*real_ioctl)(int, unsigned long, ...);
    if (!real_ioctl) {
        void *p_ = dlsym(RTLD_NEXT, "ioctl");  /* pedantic fnptr set */
        memcpy(&real_ioctl, &p_, sizeof(real_ioctl));
    }
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);

    if (fd == fake_tty_fd && fake_tty_fd >= 0) {
        switch (request) {
        case VT_GETSTATE: {
            struct vt_stat *st = arg;
            if (st) {
                st->v_active = 1;
                st->v_state = 0x3;
            }
            vt_log("getstate\n", 0);
            return 0;
        }
        case VT_SETMODE: {
            struct vt_mode *m = arg;
            fake_vt_mode = m ? (int)m->mode : VT_AUTO;
            vt_log("setmode:%d\n", fake_vt_mode);
            return 0;
        }
        case VT_ACTIVATE: {
            int vt = (int)(unsigned long)arg;
            vt_log("activate:%d\n", vt);
            if (fake_vt_mode == VT_PROCESS) {
                /* the kernel asks the current owner to release: the
                 * relsig is blocked and lands in the seat's signalfd */
                kill(getpid(), SIGUSR1);
            }
            return 0;
        }
        case VT_RELDISP: {
            vt_log("reldisp:%d\n", (int)(unsigned long)arg);
            return 0;
        }
        default:
            vt_log("ioctl:%lu\n", (int)request);
            return 0;
        }
    }
    return real_ioctl(fd, request, arg);
}
