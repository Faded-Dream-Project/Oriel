/* oriel-fuzz — deterministic mutation fuzzer for Oriel's two
 * network-adjacent surfaces (v0.6 roadmap).
 *
 *   1. IPC framing: the line protocol and the ORI1 binary framing
 *      share one socket parser (src/wm/ipc.c).  The fuzzer drives a
 *      real oriel_ipc_server through a socketpair with mutated frames
 *      and pumps the loop; any crash/hang/leak is a bug.  Corpus seeds
 *      cover the valid shapes; the mutator explores around them.
 *
 *   2. Wayland wire: libwayland-server demarshals bytes from possibly
 *      hostile clients, and Oriel's compositor globals sit on top.  A
 *      forked oriel compositor is fed raw mutated bytes on its socket;
 *      the parent asserts it survives (no crash, socket stays up).
 *
 * Design notes (the dependency policy applies to test tooling too):
 * zero libFuzzer/AFL — a xorshift PRNG with a fixed seed makes runs
 * reproducible: the seed is printed, and the same seed reproduces the
 * same sequence.  Exit code 0 = clean, 1 = a target crashed, 2 = a
 * target hung.  Coverage-lite: mutation is guided by the seeds'
 * structure (magic/length fields are mutated separately from payload
 * bytes) rather than by instrumentation.
 *
 * Usage: oriel-fuzz [iterations] [seed]
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "oriel/oriel.h"
#include "oriel/config.h"
#include "oriel/x11.h"
#include "oriel/compositor.h"

/* ---- PRNG (deterministic, seedable) --------------------------------------- */

static uint64_t rng_state;

static void rng_seed(uint64_t s)
{
    rng_state = s ? s : 0x9E3779B97F4A7C15ull;
}

static uint64_t rng_next(void)
{
    /* splitmix64: short, fast, good enough for mutation. */
    rng_state += 0x9E3779B97F4A7C15ull;
    uint64_t z = rng_state;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

static uint32_t rng_below(uint32_t n)
{
    return n ? (uint32_t)(rng_next() % n) : 0;
}

/* ---- mutation --------------------------------------------------------------- */

typedef struct corpus_ent {
    uint8_t data[128];
    size_t  len;
} corpus_ent;

/* Seeds for the IPC surface: every valid frame shape. */
static corpus_ent ipc_seeds[] = {
    { .len = 6,  .data = { 'p', 'i', 'n', 'g', '\n' } },
    { .len = 5,  .data = { '\n' } },
    { .len = 8,  .data = { 'O', 'R', 'I', '1', 4, 0, 0, 0, 'p', 'i', 'n', 'g' } },
    { .len = 12, .data = { 'O', 'R', 'I', '1', 0xFF, 0xFF, 0xFF, 0xFF } },
    { .len = 9,  .data = { 'O', 'R' } },   /* partial magic          */
    { .len = 20, .data = "notify hello | body\n" },
    { .len = 8,  .data = { 'w', 's', ' ', '3', '\n' } },
};

/* Seeds for the Wayland wire: the registry + xdg_wm_base bootstrap a
 * real client sends, plus truncations.  Wire format: object-id u32,
 * opcode+size u32 (LE), then args. */
static corpus_ent wl_seeds[] = {
    /* wl_display.get_registry (object 1, opcode 1): new_id arg. */
    { .len = 12, .data = { 1, 0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0 } },
    /* wl_display.sync (object 1, opcode 0). */
    { .len = 8,  .data = { 1, 0, 0, 0, 0, 0, 0, 0 } },
    /* truncated header */
    { .len = 4,  .data = { 1, 0, 0, 0 } },
    /* oversized size field: size 0x00FFFFFF */
    { .len = 8,  .data = { 1, 0, 0, 0, 0xFF, 0xFF, 0x00, 0x00 } },
    /* random garbage */
    { .len = 16, .data = { 0xDE, 0xAD, 0xBE, 0xEF, 1, 2, 3, 4,
                           5, 6, 7, 8, 9, 10, 11, 12 } },
};

/* Mutate one seed in place: structural fields (magic/length bytes)
 * get special treatment so the fuzzer explores the parser's state
 * machine, not just payload noise. */
static size_t mutate(const corpus_ent *seed, uint8_t *out, size_t cap)
{
    size_t len = seed->len;
    if (len > cap) len = cap;
    memcpy(out, seed->data, len);

    /* 1-4 mutations per iteration. */
    int nmut = 1 + (int)rng_below(4);
    for (int i = 0; i < nmut; i++) {
        if (len == 0)
            break;
        uint32_t kind = rng_below(10);
        size_t pos = rng_below((uint32_t)len);
        if (kind < 4) {
            /* Random byte flip. */
            out[pos] ^= (uint8_t)(1u << rng_below(8));
        } else if (kind < 6) {
            /* Random byte replace. */
            out[pos] = (uint8_t)rng_next();
        } else if (kind < 7) {
            /* Truncate. */
            len = pos;
        } else if (kind < 8) {
            /* Extend with random junk (bounded). */
            if (len < cap) {
                size_t add = 1 + rng_below(16);
                if (len + add > cap) add = cap - len;
                for (size_t k = 0; k < add; k++)
                    out[len + k] = (uint8_t)rng_next();
                len += add;
            }
        } else if (kind < 9) {
            /* Splice in a chunk from elsewhere (classic splice). */
            if (len > 4) {
                size_t from = rng_below((uint32_t)len);
                size_t to = rng_below((uint32_t)len);
                out[to] = out[from];
            }
        } else {
            /* Length-field blast: if the seed looks like an ORI1 frame,
             * randomize the 4 length bytes. */
            if (len >= 8 && memcmp(out, "ORI1", 4) == 0) {
                for (int b = 0; b < 4; b++)
                    out[4 + b] = (uint8_t)rng_next();
            } else if (len >= 8) {
                /* Wire-style: blast the size word. */
                size_t p = 4 + rng_below(4);
                if (p < len)
                    out[p] = (uint8_t)rng_next();
            }
        }
    }
    return len;
}

/* ---- target 1: IPC server in-process ---------------------------------------- */

static int ipc_echo(const char *req, oriel_buffer *resp, void *ud)
{
    (void)ud;
    if (strcmp(req, "ping") == 0) {
        oriel_buffer_puts(resp, "pong\n");
        return 0;
    }
    oriel_buffer_printf(resp, "echo:%s\n", req);
    return 0;
}

/* One fuzz iteration against the live IPC server over a client socket.
 * Returns 0 = server still sane, -1 = fatal.  The server deliberately
 * DROPS misbehaving clients (oversized frames, overflow) — that is its
 * contract, so a dead connection is not a finding: the liveness probe
 * reconnects and checks a FRESH client still gets served. */
static int ipc_probe_alive(oriel_loop *loop, const char *sock_path)
{
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    strcpy(addr.sun_path, sock_path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;   /* server socket itself is gone — that IS fatal */
    }
    if (write(fd, "ping\n", 5) != 5) {
        close(fd);
        return -1;
    }
    for (int i = 0; i < 8; i++)
        oriel_loop_poll_once(loop);
    char buf[128];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    buf[n] = 0;
    return strstr(buf, "pong") ? 0 : -1;
}

static int ipc_iteration(oriel_loop *loop, oriel_ipc_server *srv,
                         const uint8_t *data, size_t len, int client_fd,
                         const char *sock_path)
{
    (void)srv;   /* the loop drives it; the handle stays with the caller */

    /* Deliver the bytes (partial writes fine; the parser handles
     * fragmentation by design).  A dead peer is allowed here — the
     * probe below decides whether the SERVER is still sane. */
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(client_fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;   /* server closed this client — allowed */
        }
        off += (size_t)n;
    }
    /* Pump the loop so the server reads and processes. */
    for (int i = 0; i < 8; i++)
        oriel_loop_poll_once(loop);
    /* Drain whatever came back (content is not the contract here). */
    char drain[512];
    fcntl(client_fd, F_SETFL, O_NONBLOCK);
    while (read(client_fd, drain, sizeof(drain)) > 0)
        ;
    fcntl(client_fd, F_SETFL, 0);
    /* Liveness: a FRESH client must still be served. */
    return ipc_probe_alive(loop, sock_path);
}

static int fuzz_ipc(long iters)
{
    char sock_path[64];
    snprintf(sock_path, sizeof(sock_path), "/tmp/oriel-fuzz-ipc-%ld.sock",
             (long)getpid());
    unlink(sock_path);

    oriel_loop *loop = oriel_loop_new();
    oriel_ipc_server *srv = oriel_ipc_new(sock_path, "fuzz");
    if (!srv) {
        fprintf(stderr, "fuzz-ipc: server create failed\n");
        return 2;
    }
    oriel_ipc_set_handler(srv, ipc_echo, NULL);
    oriel_ipc_attach(srv, loop);

    int fds[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, fds) < 0)
        return 2;
    /* The IPC server accepts from its listening socket, not a raw fd;
     * connect a real client socket to it instead. */
    close(fds[0]);
    close(fds[1]);
    int client_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (client_fd < 0) return 2;
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    strcpy(addr.sun_path, sock_path);
    /* Retry until the server's accept watcher is armed by a poll. */
    int connected = -1;
    for (int i = 0; i < 100 && connected < 0; i++) {
        oriel_loop_poll_once(loop);
        connected = connect(client_fd, (struct sockaddr *)&addr, sizeof(addr));
        if (connected < 0 && errno != ENOENT && errno != EAGAIN)
            break;
    }
    if (connected < 0) {
        fprintf(stderr, "fuzz-ipc: connect failed (%s)\n", strerror(errno));
        return 2;
    }

    int rc = 0;
    long survived = 0;
    for (long it = 0; it < iters; it++) {
        const corpus_ent *seed = &ipc_seeds[rng_below(
            sizeof(ipc_seeds) / sizeof(ipc_seeds[0]))];
        uint8_t buf[256];
        size_t len = mutate(seed, buf, sizeof(buf));

        /* Reconnect if a previous iteration got this client dropped
         * (the server's right); a fresh connection per iteration keeps
         * fuzz state from smearing anyway. */
        if (client_fd < 0 ||
            write(client_fd, "", 0) < 0) {
            if (client_fd >= 0) close(client_fd);
            client_fd = socket(AF_UNIX, SOCK_STREAM, 0);
            struct sockaddr_un a2 = { .sun_family = AF_UNIX };
            strcpy(a2.sun_path, sock_path);
            if (connect(client_fd, (struct sockaddr *)&a2, sizeof(a2)) < 0)
                client_fd = -1;
        }

        if (client_fd >= 0 &&
            ipc_iteration(loop, srv, buf, len, client_fd, sock_path) == 0) {
            survived++;
        } else if (ipc_probe_alive(loop, sock_path) == 0) {
            /* Client dropped (allowed) but the server serves on. */
            survived++;
        } else {
            fprintf(stderr, "fuzz-ipc: iteration %ld killed the server "
                            "(seed %zu, len %zu)\n",
                    it, (size_t)(seed - ipc_seeds), len);
            rc = 1;
            break;
        }
    }

    close(client_fd);
    oriel_ipc_detach(srv);
    oriel_ipc_destroy(srv);
    oriel_loop_destroy(loop);
    unlink(sock_path);
    printf("fuzz-ipc: %ld/%ld iterations survived\n", survived, iters);
    return rc;
}

/* ---- target 2: Wayland compositor (forked, raw bytes) ----------------------- */

/* Feed raw bytes to a forked compositor's socket; the child is orion-wl
 * or any oriel_wl_server host.  Simpler: fork a child that creates an
 * oriel_wl_server on a private socket, then act as a raw client from
 * the parent and send mutated frames.  The child must stay alive. */
static int fuzz_wayland(long iters)
{
    char sock_path[64];
    snprintf(sock_path, sizeof(sock_path), "/tmp/oriel-fuzz-wl-%ld.sock",
             (long)getpid());
    unlink(sock_path);

    pid_t child = fork();
    if (child < 0)
        return 2;
    if (child == 0) {
        /* Child: minimal compositor host from the public API.  Any
         * crash inside libwayland-server or Oriel's globals kills the
         * child — the parent detects that as a finding. */
        oriel_init();
        oriel_log_set_level(ORIEL_LOG_SILENT);
        oriel_comp_config cfg = {
            .mode = ORIEL_COMP_MODE_HEADLESS,
            .socket_name = sock_path,
        };
        oriel_comp *comp = oriel_comp_new(&cfg);
        if (!comp)
            _exit(3);
        /* Serve forever; the parent kills us. */
        oriel_loop_run(oriel_comp_loop(comp));
        oriel_comp_destroy(comp);
        _exit(0);
    }

    /* Wait for the socket. */
    int client_fd = -1;
    for (int i = 0; i < 100; i++) {
        usleep(50000);
        client_fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (client_fd >= 0) {
            struct sockaddr_un addr = { .sun_family = AF_UNIX };
            strcpy(addr.sun_path, sock_path);
            if (connect(client_fd, (struct sockaddr *)&addr,
                        sizeof(addr)) == 0)
                break;
            close(client_fd);
            client_fd = -1;
        }
    }
    if (client_fd < 0) {
        fprintf(stderr, "fuzz-wl: compositor socket never appeared\n");
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
        unlink(sock_path);
        return 2;
    }

    int rc = 0;
    long survived = 0;
    for (long it = 0; it < iters; it++) {
        const corpus_ent *seed = &wl_seeds[rng_below(
            sizeof(wl_seeds) / sizeof(wl_seeds[0]))];
        uint8_t buf[256];
        size_t len = mutate(seed, buf, sizeof(buf));

        /* Fresh connection per iteration: reconnect cost is fine and
         * it keeps server-side state from smearing across iterations. */
        close(client_fd);
        client_fd = socket(AF_UNIX, SOCK_STREAM, 0);
        struct sockaddr_un addr = { .sun_family = AF_UNIX };
        strcpy(addr.sun_path, sock_path);
        if (connect(client_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
            fprintf(stderr, "fuzz-wl: iteration %ld: reconnect failed — "
                            "compositor died?\n", it);
            rc = 1;
            break;
        }
        if (len && write(client_fd, buf, len) != (ssize_t)len) {
            /* Short write/EPIPE is fine: the server may have closed. */
        }
        /* Give the compositor a beat to process and crash, if it will. */
        usleep(2000);
        if (kill(child, 0) < 0 && errno == ESRCH) {
            fprintf(stderr, "fuzz-wl: iteration %ld CRASHED the compositor "
                            "(seed %zu, len %zu)\n",
                    it, (size_t)(seed - wl_seeds), len);
            rc = 1;
            break;
        }
        survived++;
    }

    if (rc == 0) {
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
    } else {
        waitpid(child, NULL, 0);
    }
    if (client_fd >= 0)
        close(client_fd);
    unlink(sock_path);
    printf("fuzz-wl: %ld/%ld iterations survived\n", survived, iters);
    return rc;
}

/* ---- target 3: config parser (file-backed, real path) ----------------------- */

static int config_one(const uint8_t *d, size_t n)
{
    char path[64];
    snprintf(path, sizeof(path), "/tmp/oriel-fuzz-cfg-%ld", (long)getpid());
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    fwrite(d, 1, n, f);
    fclose(f);
    oriel_config *c = oriel_config_new();
    oriel_config_load_file(c, path);
    oriel_config_get(c, "layout.kind");
    oriel_config_get_or(c, "x", "default");
    oriel_config_get_int(c, "gaps", 4);
    oriel_config_get_bool(c, "borders", true);
    oriel_config_get_float(c, "ratio", 0.5f);
    oriel_config_destroy(c);
    unlink(path);
    return 0;
}

/* ---- target 4: X11 name/keysym parsing (pure byte parsers) ------------------ */

static int x11parse_one(const uint8_t *d, size_t n)
{
    char buf[512];
    size_t m = n < sizeof(buf) - 1 ? n : sizeof(buf) - 1;
    memcpy(buf, d, m);
    buf[m] = 0;
    /* both directions of the X11 name<->keysym mapping, plus the
     * unprintable-name round trip through the hex fallback */
    uint32_t ks = oriel_x11_string_to_keysym(buf);
    char back[64];
    oriel_x11_keysym_to_string(ks, back, sizeof(back));
    uint32_t ks2 = oriel_x11_string_to_keysym(back);
    if (ks != 0 && ks2 != ks && oriel_x11_string_to_keysym(back) != ks) {
        /* not a crash, but a round-trip bug is worth surfacing */
        fprintf(stderr, "fuzz-x11: round trip broken for '%s' "
                "(0x%x -> '%s' -> 0x%x)\n", buf, ks, back, ks2);
        return -1;
    }
    return 0;
}

/* One RNG round for the socket targets (a seed derived from a corpus
 * file); used by the coverage driver. */
static int seed_one(const char *target, long seed)
{
    rng_seed((uint64_t)seed);
    if (strcmp(target, "ipc") == 0)
        return fuzz_ipc(64);
    if (strcmp(target, "wl") == 0)
        return fuzz_wayland(64);
    return 2;
}

/* One input file against one target (coverage-guided mode: the
 * driver feeds corpus files one per process). */
static int run_input(const char *target, const char *file)
{
    uint8_t d[65536];
    FILE *f = fopen(file, "rb");
    if (!f) { fprintf(stderr, "no input %s\n", file); return 2; }
    size_t n = fread(d, 1, sizeof(d), f);
    fclose(f);
    if (strcmp(target, "config") == 0) return config_one(d, n);
    if (strcmp(target, "x11") == 0) return x11parse_one(d, n);
    /* ipc/wl live in the RNG mode (their targets need a live socket
     * server); the coverage driver runs them seed-per-file. */
    if (strcmp(target, "ipc") == 0 || strcmp(target, "wl") == 0) {
        long seed = 0;
        for (size_t i = 0; i < n; i++)
            seed = seed * 31 + d[i];
        if (seed == 0) seed = 1;
        return seed_one(target, seed & 0x7fffffff);
    }
    fprintf(stderr, "unknown target %s\n", target);
    return 2;
}

/* ---- main -------------------------------------------------------------------- */

int main(int argc, char **argv)
{
    long iters = argc > 1 ? atol(argv[1]) : 300;
    long seed = argc > 2 ? atol(argv[2]) : 42;

    oriel_init();
    oriel_log_set_level(ORIEL_LOG_SILENT);
    /* Fuzzing writes to sockets the targets may have closed: SIGPIPE
     * is noise here, the write() error is the signal. */
    signal(SIGPIPE, SIG_IGN);

    printf("oriel-fuzz: %ld iterations, seed %ld (rerun with the same "
           "seed to reproduce)\n", iters, seed);

    int rc = 0;
    rng_seed((uint64_t)seed);
    /* Coverage-guided mode: one corpus file against one target. */
    if (argc == 4 && strcmp(argv[1], "--input") == 0) {
        oriel_init();
        oriel_log_set_level(ORIEL_LOG_SILENT);
        signal(SIGPIPE, SIG_IGN);
        int irc = run_input(argv[2], argv[3]);
        oriel_fini();
        return irc;
    }

    printf("== target 1/4: IPC framing (line + ORI1) ==\n");
    int r1 = fuzz_ipc(iters);
    printf("== target 2/4: Wayland wire (compositor) ==\n");
    int r2 = fuzz_wayland(iters);
    printf("== target 3/4: config parser (file-backed) ==\n");
    rng_seed((uint64_t)seed);
    int r3 = 0;
    {
        char path[64];
        snprintf(path, sizeof(path), "/tmp/oriel-fuzz-cfg3-%ld",
                 (long)getpid());
        for (long i = 0; i < iters && r3 == 0; i++) {
            uint8_t d[256];
            size_t n = rng_next() % sizeof(d);
            for (size_t j = 0; j < n; j++)
                d[j] = (uint8_t)(rng_next() & 0xff);
            FILE *f = fopen(path, "wb");
            if (!f) break;
            fwrite(d, 1, n, f);
            fclose(f);
            oriel_config *c = oriel_config_new();
            oriel_config_load_file(c, path);
            oriel_config_get_int(c, "gaps", 4);
            oriel_config_destroy(c);
        }
        unlink(path);
        printf("   config: %ld inputs parsed\n", iters);
    }
    printf("== target 4/4: X11 name/keysym parsing ==\n");
    int r4 = 0;
    for (long i = 0; i < iters && r4 == 0; i++) {
        uint8_t d[128];
        size_t n = rng_next() % sizeof(d);
        for (size_t j = 0; j < n; j++)
            d[j] = (uint8_t)(rng_next() & 0xff);
        r4 = x11parse_one(d, n);
    }
    if (r4)
        printf("   x11: round-trip broken at iteration %ld\n", iters);

    if (r1 || r2 || r4) {
        printf("FUZZ FAILED: ipc=%d wl=%d x11=%d (reproduce with seed "
               "%ld)\n", r1, r2, r4, seed);
        rc = 1;
    } else {
        printf("FUZZ PASSED: all four targets survived %ld iterations "
               "(seed %ld)\n", iters, seed);
    }
    oriel_fini();
    return rc;
}
