#include <errno.h>
#include <fcntl.h>
#include <pty.h>
#include <stdbool.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <termios.h>
#include <unistd.h>

enum { PACKETS = 2, WAIT_MS = 5000 };

struct result {
    int events;
    int bytes;
};

static bool passed(struct result result) {
    return result.events == PACKETS && result.bytes == PACKETS;
}

static struct result check_side(const char *side, int writer, int reader,
                                const char *payload, bool framed) {
    struct result result = {0};
    int queue = epoll_create1(EPOLL_CLOEXEC);
    if (queue < 0) {
        printf("FAIL %s epoll_create1 errno=%d\n", side, errno);
        return result;
    }
    struct epoll_event interest = {.events = EPOLLIN | EPOLLET, .data.fd = reader};
    if (epoll_ctl(queue, EPOLL_CTL_ADD, reader, &interest) < 0) {
        printf("FAIL %s epoll_ctl errno=%d\n", side, errno);
        close(queue);
        return result;
    }

    int sent = 0;
    for (int i = 0; i < PACKETS; ++i) {
        if (write(writer, &payload[i], 1) != 1) {
            printf("FAIL %s write %d errno=%d\n", side, i + 1, errno);
            break;
        }
        ++sent;
        struct epoll_event event = {0};
        int count = epoll_wait(queue, &event, 1, WAIT_MS);
        if (count < 0) {
            printf("FAIL %s wait %d errno=%d\n", side, i + 1, errno);
            break;
        }
        if (count == 0) {
            printf("FAIL %s wait %d timeout\n", side, i + 1);
            break;
        }
        if (event.data.fd != reader || event.events != EPOLLIN) {
            printf("FAIL %s event %d fd=%d flags=%x\n", side, i + 1, event.data.fd, event.events);
            break;
        }
        ++result.events;
    }
    close(queue);

    const int header = framed ? 1 : 0;
    for (int i = 0; i < sent; ++i) {
        char packet[2];
        ssize_t length = read(reader, packet, header + 1);
        if (length < 0) {
            printf("FAIL %s read %d errno=%d\n", side, i + 1, errno);
            break;
        }
        if (length != header + 1 || (framed && packet[0] != 0) || packet[header] != payload[i]) {
            printf("FAIL %s packet %d mismatch\n", side, i + 1);
            break;
        }
        ++result.bytes;
    }
    if (passed(result)) {
        printf("PASS %s\n", side);
    }
    return result;
}

static bool configure(int master, int subterm) {
    struct termios settings;
    if (tcgetattr(subterm, &settings) < 0) {
        printf("FAIL tcgetattr errno=%d\n", errno);
        return false;
    }
    cfmakeraw(&settings);
    if (tcsetattr(subterm, TCSANOW, &settings) < 0) {
        printf("FAIL tcsetattr errno=%d\n", errno);
        return false;
    }
    if (fcntl(master, F_SETFL, O_NONBLOCK) < 0) {
        printf("FAIL master nonblock errno=%d\n", errno);
        return false;
    }
    if (fcntl(subterm, F_SETFL, O_NONBLOCK) < 0) {
        printf("FAIL subterm nonblock errno=%d\n", errno);
        return false;
    }
    return true;
}

int main(void) {
    struct result sub = {0}, ctrl = {0};
    int master, subterm;
    if (getuid() == 0 || geteuid() == 0) {
        puts("FAIL ordinary user required");
    } else if (openpty(&master, &subterm, NULL, NULL, NULL) < 0) {
        printf("FAIL openpty errno=%d\n", errno);
    } else {
        if (configure(master, subterm)) {
            sub = check_side("subterm", master, subterm, "ab", false);
            ctrl = check_side("master", subterm, master, "xy", true);
        }
        close(subterm);
        close(master);
    }
    printf("SUMMARY subterm_events=%d subterm_bytes=%d master_events=%d master_bytes=%d\n",
           sub.events, sub.bytes, ctrl.events, ctrl.bytes);
    return passed(sub) && passed(ctrl) ? 0 : 1;
}
