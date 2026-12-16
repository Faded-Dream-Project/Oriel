/* oriel-remote — the stable CLI for any Oriel IPC socket (v0.5).
 *
 * One command, every Oriel-based WM/DE: oriel-remote sends one request
 * and prints the reply.  Talks the v2 binary framing by default (safe
 * for payloads with newlines); -l forces the shell-friendly line form
 * (what `printf 'cmd\n' | socat` does).  The socket is $ORIEL_IPC_SOCK
 * or an explicit -s path; with no -s and no env var it probes the
 * well-known /run/user/$UID/oriel-*.sock names.
 *
 * Usage: oriel-remote [-s sock] [-l] [-e] <command...>
 *   -e  also print the framing info (mode, payload length) on stderr
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>

#include "oriel/oriel.h"

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [-s sock] [-l] [-e] <command...>\n"
            "  -s sock   IPC socket path (default: $ORIEL_IPC_SOCK, then\n"
            "            /run/user/$UID/oriel-*.sock probe)\n"
            "  -l        line framing (v0.1 form) instead of binary v2\n"
            "  -e        print framing info to stderr\n",
            argv0);
    exit(1);
}

/* Find a likely socket when nothing was named: the first
 * /run/user/$UID/oriel-*.sock.  Returns a static-ish malloc'd path or
 * NULL. */
static char *probe_socket(void)
{
    char dir[128];
    snprintf(dir, sizeof(dir), "/run/user/%ld", (long)geteuid());
    DIR *d = opendir(dir);
    if (!d)
        return NULL;
    struct dirent *e;
    char *found = NULL;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "oriel-", 6) == 0 &&
            strstr(e->d_name, ".sock")) {
            size_t n = strlen(dir) + strlen(e->d_name) + 2;
            found = malloc(n);
            if (found)
                snprintf(found, n, "%s/%s", dir, e->d_name);
            break;
        }
    }
    closedir(d);
    return found;
}

int main(int argc, char **argv)
{
    const char *sock = NULL;
    bool line_mode = false, verbose = false;
    int arg0 = 1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            sock = argv[++i];
            arg0 = i + 1;
        } else if (strcmp(argv[i], "-l") == 0) {
            line_mode = true;
            arg0 = i + 1;
        } else if (strcmp(argv[i], "-e") == 0) {
            verbose = true;
            arg0 = i + 1;
        } else {
            arg0 = i;
            break;
        }
    }
    if (arg0 >= argc)
        usage(argv[0]);

    oriel_init();
    if (!sock)
        sock = getenv("ORIEL_IPC_SOCK");
    char *probed = NULL;
    if (!sock) {
        probed = probe_socket();
        if (!probed) {
            fprintf(stderr, "oriel-remote: no socket found "
                            "(set ORIEL_IPC_SOCK or use -s)\n");
            return 1;
        }
        sock = probed;
    }

    /* Join the remaining argv into one request. */
    oriel_buffer req;
    oriel_buffer_init(&req);
    for (int i = arg0; i < argc; i++) {
        if (i > arg0)
            oriel_buffer_putc(&req, ' ');
        oriel_buffer_puts(&req, argv[i]);
    }

    oriel_buffer resp;
    oriel_buffer_init(&resp);
    int rc = line_mode
        ? oriel_ipc_call(sock, req.data, &resp)
        : oriel_ipc_call_v2(sock, req.data, &resp);
    oriel_buffer_free(&req);
    if (rc != 0) {
        fprintf(stderr, "oriel-remote: call failed on %s\n", sock);
        oriel_buffer_free(&resp);
        free(probed);
        return 1;
    }
    if (verbose)
        fprintf(stderr, "oriel-remote: %s framing, %zu-byte reply from %s\n",
                line_mode ? "line" : "binary(v2)", resp.len, sock);
    if (resp.len) {
        fwrite(resp.data, 1, resp.len, stdout);
        if (line_mode && (resp.len == 0 || resp.data[resp.len - 1] != '\n'))
            putchar('\n');
        else if (!line_mode && resp.data[resp.len - 1] != '\n')
            putchar('\n');
    }
    oriel_buffer_free(&resp);
    free(probed);
    oriel_fini();
    return 0;
}
