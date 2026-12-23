/* Fake libsystemd.so.0 for the seat logind ABI test.
 *
 * Built as tests/fakesys/libsystemd.so.0 and found through
 * LD_LIBRARY_PATH (dlopen caches the search path at process start, so
 * the test re-execs itself with the environment set).  The signatures
 * below are the REAL public systemd API: sd_bus_call_method is
 *   (bus, destination, path, interface, member, ret_error, reply,
 *    types, ...)
 * The fake records the argument layout it was called with into the
 * file named by $ORIEL_FAKE_SYSTEMD_VERDICT; a caller using the
 * pre-fix declaration (ret_error omitted) shifts every slot after
 * 'member' by one -- 'types' arrives as NULL -- and the fake refuses
 * the call instead of dereferencing the misaligned pointers.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct sd_bus { int live; };
struct sd_bus_message { int refcnt; };

int sd_bus_open_system(struct sd_bus **bus)
{
    static struct sd_bus b = { 1 };
    *bus = &b;
    return 0;
}

void sd_bus_unref(struct sd_bus *bus)
{
    (void)bus;
}

void sd_bus_message_unref(struct sd_bus_message *m)
{
    (void)m;
}

int sd_bus_call_method(struct sd_bus *bus, const char *destination,
                       const char *path, const char *interface,
                       const char *member, void *ret_error,
                       struct sd_bus_message **reply,
                       const char *types, ...)
{
    (void)bus;
    (void)destination;
    (void)path;
    (void)interface;
    (void)ret_error;
    const char *verdict = getenv("ORIEL_FAKE_SYSTEMD_VERDICT");
    if (verdict) {
        /* Append: the seat makes several calls (TakeControl at open,
         * ReleaseControl at close) and the test wants them all. */
        FILE *f = fopen(verdict, "a");
        if (f) {
            fprintf(f, "types=%s member=%s ret_error=%p reply=%p\n",
                    types ? types : "NULL",
                    member ? member : "NULL",
                    ret_error, (const void *)reply);
            fclose(f);
        }
    }
    /* The real ABI always carries a format string in 'types'; a slot
     * shift makes it NULL.  Refuse without touching *reply: writing
     * the reply pointer into the caller's "b" string literal would
     * crash before the test could report anything. */
    if (!types || strcmp(types, "b") != 0)
        return -22;
    if (reply) {
        static struct sd_bus_message m = { 1 };
        *reply = &m;
    }
    return 0;
}

int sd_session_get_vt(const char *id, unsigned *vt)
{
    (void)id;
    if (vt)
        *vt = 0;
    return -5;   /* no real VT in a test process */
}

char *sd_session_get_type(const char *id)
{
    (void)id;
    return strdup("test");
}
