/* List Wayland globals through Oriel's client connection layer.
 * Usage: wl-ls-globals <socket-name>
 * Part of the v0.3 E2E reconnaissance (tests the v0.1 foundation too). */
#include <stdio.h>
#include <stdlib.h>

#include "oriel/oriel.h"

int main(int argc, char **argv)
{
    oriel_init();
    const char *sock = argc > 1 ? argv[1] : NULL;
    oriel_wl_conn *c = oriel_wl_connect(sock);
    if (!c) {
        fprintf(stderr, "wl-ls-globals: cannot connect\n");
        return 1;
    }
    oriel_wl_roundtrip(c);
    for (size_t i = 0; i < oriel_wl_global_count(c); i++) {
        const oriel_wl_global *g = oriel_wl_global_at(c, i);
        printf("%s v%u\n", g->iface, g->version);
    }
    oriel_wl_disconnect(c);
    oriel_fini();
    return 0;
}
