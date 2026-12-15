/* ipc_ping — E2E helper: send one line from stdin to the socket, print the
 * response.  Usage: ipc_ping /path/to/sock < line */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s SOCK\n", argv[0]);
        return 2;
    }
    char line[512] = "";
    if (!fgets(line, sizeof(line), stdin))
        return 2;

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return 2;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, argv[1], sizeof(addr.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("connect");
        return 2;
    }
    if (write(fd, line, strlen(line)) < 0) return 2;

    char buf[512];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    if (n < 0) return 2;
    buf[n] = '\0';
    /* strip trailing newline for clean shell comparison */
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
        buf[--n] = '\0';
    printf("%s\n", buf);
    close(fd);
    return 0;
}
