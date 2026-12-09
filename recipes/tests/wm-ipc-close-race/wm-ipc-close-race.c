#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

enum {
    MAX_ROUNDS = 4096,
    CLOSE_RACE_POLL_TIMEOUT_MS = 2000,
    MAX_EINTR_RETRIES = 8,
};

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: wm-ipc-close-race <socket_path> <rounds>\n");
        return 2;
    }

    const char *path = argv[1];
    char *end = NULL;
    long req_rounds = strtol(argv[2], &end, 10);
    if (end == argv[2] || *end != '\0' || req_rounds < 1 || req_rounds > MAX_ROUNDS) {
        fprintf(stderr, "invalid rounds (expected 1..%d)\n", MAX_ROUNDS);
        return 2;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t path_len = strlen(path);
    if (path_len == 0 || path_len >= sizeof(addr.sun_path)) {
        fprintf(stderr, "invalid socket path length\n");
        return 2;
    }
    memcpy(addr.sun_path, path, path_len + 1);

    int rounds = (int)req_rounds;
    int done_rounds = 0;
    int woken = 0;
    int timed_out = 0;
    int connect_err = 0;
    int err_round = 0;

    for (int r = 1; r <= rounds; r++) {
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
        if (fd < 0) {
            connect_err = errno;
            err_round = r;
            break;
        }

        int rc = connect(fd, (const struct sockaddr *)&addr, sizeof(addr));
        if (rc == 0) {
            close(fd);
            done_rounds = r;
            woken++;
            continue;
        }
        if (errno != EAGAIN && errno != EINPROGRESS) {
            connect_err = errno;
            err_round = r;
            close(fd);
            break;
        }

        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int pr = -1;
        int retries = 0;
        while (retries < MAX_EINTR_RETRIES) {
            pr = poll(&pfd, 1, CLOSE_RACE_POLL_TIMEOUT_MS);
            if (pr < 0 && errno == EINTR) {
                retries++;
                continue;
            }
            break;
        }
        int poll_errno = errno;
        close(fd);

        if (pr > 0) {
            done_rounds = r;
            woken++;
        } else if (pr == 0) {
            done_rounds = r;
            timed_out++;
        } else {
            connect_err = poll_errno;
            err_round = r;
            break;
        }
    }

    printf(
        "WM_IPC_CLOSE_RACE rounds=%d woken=%d timed_out=%d connect_err=%d err_round=%d\n",
        done_rounds,
        woken,
        timed_out,
        connect_err,
        err_round
    );
    return 0;
}
