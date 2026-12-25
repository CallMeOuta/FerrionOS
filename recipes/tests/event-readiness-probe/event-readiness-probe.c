#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

enum {
    ALARM_SECONDS = 180,
    EPOLL_POLL_ROUNDS = 20,
    UNSUBSCRIBE_ROUNDS = 20,
    SUBSCRIBE_ROUNDS = 20,
    POLL_LEAK_ROUNDS = 50,
    DRAINED_EPOLL_ROUNDS = 20,
    POLL_FILE_ROUNDS = 10,
    PIPE_FILL_BYTES = 4096,
    PTY_RACE_ROUNDS = 200,
    DISPLAY_GUARD_ROUNDS = 20,
    DISPLAY_RACE_ROUNDS = 200,
    DISPLAY_FLIP_GUARD_ROUNDS = 20,
    DISPLAY_FLIP_RACE_ROUNDS = 200,
    TCP_RACE_ROUNDS = 200,
    FORK_POLL_ROUNDS = 200,
    FORK_CHILD_MAX_ITERS = 5000000,
    FORK_HANG_WAIT_STEPS = 80,
    FORK_HANG_WAIT_STEP_MS = 5,
    POLL_ZERO_INF_ROUNDS = 50,
    POLL_ZERO_INF_WRITE_DELAY_MS = 200,
    POLL_ZERO_INF_MIN_WAIT_MS = 150,
    EPOLL_MOD_DATA_ROUNDS = 20,
    EPOLL_MOD_DATA_TOTAL = EPOLL_MOD_DATA_ROUNDS + 4,
    DUP_BATCH_ROUNDS = 10,
    DUP_BATCH_TOTAL = DUP_BATCH_ROUNDS * 5,
    DUP_BATCH_CONNECT_DELAY_MS = 20,
    DUP_BATCH_EPOLL_ATTEMPTS = 3,
    DUP_BATCH_DRAIN_LIMIT = 4,
    DUP_BATCH_POLL_MS = 50,
    DUP_BATCH_BLOCK_WAIT_MS = 500,
    DUP_BATCH_WRITE_DELAY_MS = 30,
    CHURN_THREADS = 256,
    CHURN_POLL_MS = 100,
    CHURN_PARK_DELAY_MS = 20,
    CHURN_EPOLL_FDS = 32,
    CHURN_BOUNDED_ROUNDS = 100,
    CHURN_BOUNDED_WAIT_MS = 30,
    CHURN_BOUNDED_LATE_MS = 1000,
    CHURN_WAITERS = 16,
    CHURN_UNBOUNDED_ROUNDS = 100,
    CHURN_GUARD_ROUNDS = 200,
    CHURN_LATE_STEPS = 60,
    CHURN_HUNG_STEPS = 400,
    CHURN_WATCHDOG_STEP_MS = 5,
    CHURN_SIG_RETRIES = 40,
    CHURN_SIG_RETRY_MS = 25,
    POLL_1024_THREADS = 1024,
    POLL_1024_STACK_SIZE = 128 * 1024,
    POLL_1024_TIMEOUT_MS = 15000,
    POLL_1024_READY_WAIT_STEPS = 1000,
    POLL_1024_READY_STEP_MS = 10,
    MAX_SLEEP_RETRIES = 16,
    EPOLL_WAIT_MS = 100,
    RACE_WAIT_MS = 200,
    FLIP_WAIT_MS = 1000,
    FLIP_POLL_SPINS = 64,
    HELPER_POLL_MS = 500,
    IDLE_POLL_MS = 20,
    ARM_ONLY_DELAY_NS = 50000000,
    ARM_ONLY_WAIT_MS = 2000,
    TIMERFD_DELAY_NS = 1000000,
    TIMERFD_WAIT_ITERS = 500,
    MAX_DRAIN_ITERS = 256,
    MAX_EXTRA_DRAIN = 16,
};

static void fail(const char *expr, int line) {
    fprintf(stderr, "event-readiness-probe: FAIL line %d: %s (errno %d: %s)\n",
            line, expr, errno, strerror(errno));
    exit(1);
}

#define CHECK(expr) do { if (!(expr)) fail(#expr, __LINE__); } while (0)

static void timed_out(int signo) {
    static const char msg[] = "event-readiness-probe: FAIL alarm timeout\n";
    (void)signo;
    (void)write(STDERR_FILENO, msg, sizeof msg - 1);
    _exit(124);
}

static void set_nb_cloexec(int fd) {
    int fd_flags = fcntl(fd, F_GETFD);
    CHECK(fd_flags >= 0);
    CHECK(fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC) == 0);
    int fl = fcntl(fd, F_GETFL);
    CHECK(fl >= 0);
    CHECK(fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0);
}

static void wait_barrier(pthread_barrier_t *bar) {
    int rc = pthread_barrier_wait(bar);
    CHECK(rc == 0 || rc == PTHREAD_BARRIER_SERIAL_THREAD);
}

static void make_nb_pipe(int fds[2]) {
    CHECK(pipe2(fds, O_CLOEXEC | O_NONBLOCK) == 0);
}

static void write_byte(int fd, uint8_t b) {
    ssize_t n;
    do {
        n = write(fd, &b, 1);
    } while (n < 0 && errno == EINTR);
    CHECK(n == 1);
}

static void read_byte_blocking(int fd) {
    uint8_t b = 0;
    ssize_t n;
    do {
        n = read(fd, &b, 1);
    } while (n < 0 && errno == EINTR);
    CHECK(n == 1);
}

static int drain_nonblocking(int fd) {
    uint8_t buf[64];
    int total = 0;
    for (int i = 0; i < MAX_DRAIN_ITERS; i++) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n > 0) {
            total += (int)n;
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        CHECK(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
        return total;
    }
    fail("drain_nonblocking exceeded MAX_DRAIN_ITERS", __LINE__);
    return total;
}

static int count_epoll_events(int ep, int first_timeout_ms) {
    struct epoll_event ev = {0};
    int n = epoll_wait(ep, &ev, 1, first_timeout_ms);
    CHECK(n >= 0);
    if (n == 0) {
        return 0;
    }
    int total = n;
    for (int k = 0; k < MAX_EXTRA_DRAIN; k++) {
        struct epoll_event extra = {0};
        int more = epoll_wait(ep, &extra, 1, 0);
        CHECK(more >= 0);
        if (more == 0) {
            break;
        }
        total += more;
    }
    return total;
}

struct poll_drain_ctx {
    int pipe_r;
    int go_r;
    int done_w;
    int rounds;
};

static void *poll_drain_worker(void *arg) {
    struct poll_drain_ctx *ctx = (struct poll_drain_ctx *)arg;
    for (int i = 0; i < ctx->rounds; i++) {
        read_byte_blocking(ctx->go_r);
        struct pollfd pfd = { .fd = ctx->pipe_r, .events = POLLIN, .revents = 0 };
        int rc = poll(&pfd, 1, HELPER_POLL_MS);
        CHECK(rc == 1 && (pfd.revents & POLLIN) != 0);
        CHECK(drain_nonblocking(ctx->pipe_r) >= 1);
        write_byte(ctx->done_w, 1);
    }
    return NULL;
}

static int case_epoll_poll_drained_pipe(void) {
    int p[2];
    int go[2];
    int done[2];
    make_nb_pipe(p);
    CHECK(pipe(go) == 0);
    CHECK(pipe(done) == 0);

    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0);
    struct epoll_event reg = {0};
    reg.events = EPOLLIN;
    reg.data.fd = p[0];
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &reg) == 0);

    struct poll_drain_ctx ctx = {
        .pipe_r = p[0],
        .go_r = go[0],
        .done_w = done[1],
        .rounds = EPOLL_POLL_ROUNDS,
    };
    pthread_t th;
    CHECK(pthread_create(&th, NULL, poll_drain_worker, &ctx) == 0);

    int stale = 0;
    for (int i = 0; i < EPOLL_POLL_ROUNDS; i++) {
        write_byte(p[1], 0x41);
        write_byte(go[1], 1);
        read_byte_blocking(done[0]);

        uint8_t check_b = 0;
        errno = 0;
        CHECK(read(p[0], &check_b, 1) == -1 && (errno == EAGAIN || errno == EWOULDBLOCK));

        struct epoll_event ev = {0};
        int n = epoll_wait(ep, &ev, 1, EPOLL_WAIT_MS);
        CHECK(n >= 0);
        if (n > 0) {
            stale++;
            for (int k = 0; k < 4; k++) {
                struct epoll_event extra = {0};
                if (epoll_wait(ep, &extra, 1, 0) <= 0) {
                    break;
                }
            }
        }
    }

    CHECK(pthread_join(th, NULL) == 0);
    CHECK(close(ep) == 0);
    CHECK(close(p[0]) == 0 && close(p[1]) == 0);
    CHECK(close(go[0]) == 0 && close(go[1]) == 0);
    CHECK(close(done[0]) == 0 && close(done[1]) == 0);

    printf("event-readiness-probe: case epoll-poll-drained-pipe stale=%d/%d\n",
           stale, EPOLL_POLL_ROUNDS);
    return stale;
}

struct unsub_ctx {
    int pipe_r;
    int armed_w;
    int drain_r;
    int drained_w;
    int rounds;
};

static void *unsub_worker(void *arg) {
    struct unsub_ctx *ctx = (struct unsub_ctx *)arg;
    for (int i = 0; i < ctx->rounds; i++) {
        struct pollfd pfd = { .fd = ctx->pipe_r, .events = POLLIN, .revents = 0 };
        write_byte(ctx->armed_w, 1);
        int rc = poll(&pfd, 1, HELPER_POLL_MS);
        CHECK(rc == 1 && (pfd.revents & POLLIN) != 0);
        read_byte_blocking(ctx->drain_r);
        CHECK(drain_nonblocking(ctx->pipe_r) >= 1);
        write_byte(ctx->drained_w, 1);
    }
    return NULL;
}

static int case_poll_unsubscribe_retrigger(void) {
    int p[2];
    int armed[2];
    int drain_go[2];
    int drained[2];
    make_nb_pipe(p);
    CHECK(pipe(armed) == 0);
    CHECK(pipe(drain_go) == 0);
    CHECK(pipe(drained) == 0);

    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0);
    struct epoll_event reg = {0};
    reg.events = EPOLLIN;
    reg.data.fd = p[0];
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &reg) == 0);

    struct unsub_ctx ctx = {
        .pipe_r = p[0],
        .armed_w = armed[1],
        .drain_r = drain_go[0],
        .drained_w = drained[1],
        .rounds = UNSUBSCRIBE_ROUNDS,
    };
    pthread_t th;
    CHECK(pthread_create(&th, NULL, unsub_worker, &ctx) == 0);

    int retriggered = 0;
    for (int i = 0; i < UNSUBSCRIBE_ROUNDS; i++) {
        read_byte_blocking(armed[0]);
        usleep(5000);
        write_byte(p[1], 0x42);

        struct epoll_event ev = {0};
        int first = epoll_wait(ep, &ev, 1, HELPER_POLL_MS);
        CHECK(first == 1 && ev.data.fd == p[0] && (ev.events & EPOLLIN) != 0);

        usleep(5000);
        write_byte(drain_go[1], 1);
        read_byte_blocking(drained[0]);

        uint8_t check_b = 0;
        errno = 0;
        CHECK(read(p[0], &check_b, 1) == -1 && (errno == EAGAIN || errno == EWOULDBLOCK));

        retriggered += count_epoll_events(ep, EPOLL_WAIT_MS);
    }

    CHECK(pthread_join(th, NULL) == 0);
    CHECK(close(ep) == 0);
    CHECK(close(p[0]) == 0 && close(p[1]) == 0);
    CHECK(close(armed[0]) == 0 && close(armed[1]) == 0);
    CHECK(close(drain_go[0]) == 0 && close(drain_go[1]) == 0);
    CHECK(close(drained[0]) == 0 && close(drained[1]) == 0);

    printf("event-readiness-probe: case poll-unsubscribe-retrigger extra=%d rounds=%d\n",
           retriggered, UNSUBSCRIBE_ROUNDS);
    return retriggered;
}

struct leak_writer_ctx {
    int pipe_w;
    volatile int stop;
};

static void *leak_writer_worker(void *arg) {
    struct leak_writer_ctx *ctx = (struct leak_writer_ctx *)arg;
    uint8_t b = 0x55;
    while (!ctx->stop) {
        ssize_t n = write(ctx->pipe_w, &b, 1);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            usleep(200);
        } else {
            usleep(50);
        }
    }
    return NULL;
}

static int case_poll_stale_across_fds(void) {
    int pa[2];
    int pb[2];
    make_nb_pipe(pa);
    make_nb_pipe(pb);

    struct leak_writer_ctx ctx = { .pipe_w = pa[1], .stop = 0 };
    pthread_t th;
    CHECK(pthread_create(&th, NULL, leak_writer_worker, &ctx) == 0);

    int leaked = 0;
    for (int i = 0; i < POLL_LEAK_ROUNDS; i++) {
        struct pollfd pfda = { .fd = pa[0], .events = POLLIN, .revents = 0 };
        int ra = poll(&pfda, 1, HELPER_POLL_MS);
        CHECK(ra == 1 && (pfda.revents & POLLIN) != 0);
        uint8_t sink[64];
        (void)read(pa[0], sink, sizeof sink);

        struct pollfd pfdb = { .fd = pb[0], .events = POLLIN, .revents = 0 };
        int rb = poll(&pfdb, 1, IDLE_POLL_MS);
        CHECK(rb >= 0);
        if (rb > 0 || pfdb.revents != 0) {
            leaked++;
        }
    }

    ctx.stop = 1;
    CHECK(pthread_join(th, NULL) == 0);
    (void)drain_nonblocking(pa[0]);
    CHECK(close(pa[0]) == 0 && close(pa[1]) == 0);
    CHECK(close(pb[0]) == 0 && close(pb[1]) == 0);

    printf("event-readiness-probe: case poll-stale-across-fds stale=%d/%d\n",
           leaked, POLL_LEAK_ROUNDS);
    return leaked;
}

static int case_epoll_drained_without_poll(void) {
    int p[2];
    make_nb_pipe(p);

    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0);
    struct epoll_event reg = {0};
    reg.events = EPOLLIN;
    reg.data.fd = p[0];
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &reg) == 0);

    int stale = 0;
    for (int i = 0; i < DRAINED_EPOLL_ROUNDS; i++) {
        write_byte(p[1], 0x43);
        write_byte(p[1], 0x44);
        CHECK(drain_nonblocking(p[0]) == 2);

        struct epoll_event ev = {0};
        int n = epoll_wait(ep, &ev, 1, EPOLL_WAIT_MS);
        CHECK(n >= 0);
        if (n > 0) {
            stale++;
            for (int k = 0; k < 4; k++) {
                struct epoll_event extra = {0};
                if (epoll_wait(ep, &extra, 1, 0) <= 0) {
                    break;
                }
            }
        }
    }

    CHECK(close(ep) == 0);
    CHECK(close(p[0]) == 0 && close(p[1]) == 0);

    printf("event-readiness-probe: case epoll-drained-without-poll stale=%d/%d\n",
           stale, DRAINED_EPOLL_ROUNDS);
    return stale;
}

static int case_poll_subscribe_retrigger(void) {
    int p[2];
    int go[2];
    int done[2];
    make_nb_pipe(p);
    CHECK(pipe(go) == 0);
    CHECK(pipe(done) == 0);

    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0);
    struct epoll_event reg = {0};
    reg.events = EPOLLIN;
    reg.data.fd = p[0];
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &reg) == 0);

    struct poll_drain_ctx ctx = {
        .pipe_r = p[0],
        .go_r = go[0],
        .done_w = done[1],
        .rounds = SUBSCRIBE_ROUNDS,
    };
    pthread_t th;
    CHECK(pthread_create(&th, NULL, poll_drain_worker, &ctx) == 0);

    int extra = 0;
    for (int i = 0; i < SUBSCRIBE_ROUNDS; i++) {
        write_byte(p[1], 0x45);

        struct epoll_event ev = {0};
        int first = epoll_wait(ep, &ev, 1, HELPER_POLL_MS);
        CHECK(first == 1 && ev.data.fd == p[0] && (ev.events & EPOLLIN) != 0);

        write_byte(go[1], 1);
        read_byte_blocking(done[0]);

        uint8_t check_b = 0;
        errno = 0;
        CHECK(read(p[0], &check_b, 1) == -1 && (errno == EAGAIN || errno == EWOULDBLOCK));

        extra += count_epoll_events(ep, EPOLL_WAIT_MS);
    }

    CHECK(pthread_join(th, NULL) == 0);
    CHECK(close(ep) == 0);
    CHECK(close(p[0]) == 0 && close(p[1]) == 0);
    CHECK(close(go[0]) == 0 && close(go[1]) == 0);
    CHECK(close(done[0]) == 0 && close(done[1]) == 0);

    printf("event-readiness-probe: case poll-subscribe-retrigger extra=%d rounds=%d\n",
           extra, SUBSCRIBE_ROUNDS);
    return extra;
}

static int case_epoll_arm_only_still_reported(void) {
#ifdef __redox__
    struct redox_timespec {
        int64_t tv_sec;
        int32_t tv_nsec;
        int32_t _pad;
    };
    int tfd = open("/scheme/time/4", O_RDWR | O_CLOEXEC);
    CHECK(tfd >= 0);

    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0);
    struct epoll_event reg = {0};
    reg.events = EPOLLIN;
    reg.data.fd = tfd;
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, tfd, &reg) == 0);

    struct redox_timespec ts = {0};
    CHECK(read(tfd, &ts, sizeof ts) == (ssize_t)sizeof ts);
    ts.tv_nsec += ARM_ONLY_DELAY_NS;
    if (ts.tv_nsec >= 1000000000) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000;
    }
    ts._pad = 0;
    CHECK(write(tfd, &ts, sizeof ts) == (ssize_t)sizeof ts);

    struct epoll_event ev = {0};
    int n = epoll_wait(ep, &ev, 1, ARM_ONLY_WAIT_MS);
    CHECK(n >= 0);
    int missed = !(n == 1 && ev.data.fd == tfd && (ev.events & EPOLLIN) != 0);

    CHECK(close(ep) == 0);
    CHECK(close(tfd) == 0);

    printf("event-readiness-probe: case epoll-arm-only-still-reported missed=%d/1\n", missed);
    return missed;
#else
    printf("event-readiness-probe: case epoll-arm-only-still-reported skipped (host)\n");
    return 0;
#endif
}

static int64_t monotonic_ms(void);

static int case_poll_regular_file(void) {
    int reg_fd = open("/etc/os-release", O_RDONLY | O_CLOEXEC);
    CHECK(reg_fd >= 0);

    int pipe_fd[2];
    make_nb_pipe(pipe_fd);
    const short both = POLLIN | POLLOUT;
    struct pollfd file = { .fd = reg_fd, .events = both };
    struct pollfd mixed[2] = {
        { .fd = pipe_fd[0], .events = POLLIN },
        { .fd = reg_fd, .events = both },
    };
    int alone = poll(&file, 1, -1);
    int alone_errno = alone < 0 ? errno : 0;
    int together = poll(mixed, 2, -1);
    int together_errno = together < 0 ? errno : 0;
    printf("event-readiness-probe: case poll-file alone=%d errno=%d file=%#x "
           "mixed=%d errno=%d file=%#x pipe=%#x\n",
           alone, alone_errno, file.revents, together, together_errno, mixed[1].revents, mixed[0].revents);
    CHECK(alone == 1 && file.revents == both);
    CHECK(together == 1 && mixed[1].revents == both && mixed[0].revents == 0);
    mixed[0] = file;
    mixed[1] = (struct pollfd){ .fd = pipe_fd[0], .events = POLLIN };
    CHECK(poll(mixed, 2, -1) == 1 && mixed[0].revents == both && mixed[1].revents == 0);

    uint8_t bytes[PIPE_FILL_BYTES] = {0};
    int full = 0;
    for (int i = 0; i < MAX_DRAIN_ITERS; i++) {
        ssize_t n = write(pipe_fd[1], bytes, sizeof bytes);
        if (n < 0 && errno == EAGAIN) {
            full = 1;
            break;
        }
        CHECK(n > 0 || (n < 0 && errno == EINTR));
    }
    CHECK(full);
    CHECK(poll(mixed, 2, -1) == 2 && mixed[0].revents == both && mixed[1].revents == POLLIN);
    CHECK(close(pipe_fd[0]) == 0 && close(pipe_fd[1]) == 0);
    CHECK(poll(mixed, 2, -1) == 2 && mixed[0].revents == both && mixed[1].revents == POLLNVAL);

    mixed[0].events = POLLIN;
    mixed[1] = (struct pollfd){ .fd = reg_fd, .events = POLLOUT };
    CHECK(poll(mixed, 2, -1) == 2 && mixed[0].revents == POLLIN && mixed[1].revents == POLLOUT);
    file.events = POLLOUT;
    CHECK(poll(&file, 1, 0) == 1 && file.revents == POLLOUT);
    file.events = 0;
    int64_t start = monotonic_ms();
    CHECK(poll(&file, 1, IDLE_POLL_MS) == 0 && file.revents == 0);
    CHECK(monotonic_ms() - start >= IDLE_POLL_MS - 1);

    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0);
    struct epoll_event reg = { .events = EPOLLIN | EPOLLOUT };
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, reg_fd, &reg) == -1 && errno == EPERM);
    CHECK(close(ep) == 0);

    int leaked = 0;
    for (int i = 0; i < POLL_FILE_ROUNDS; i++) {
        int pa[2];
        int pb[2];
        make_nb_pipe(pa);
        make_nb_pipe(pb);

        write_byte(pa[1], 0x61);

        struct pollfd pair[2] = {
            { .fd = pa[0], .events = POLLIN, .revents = 0 },
            { .fd = reg_fd, .events = POLLIN, .revents = 0 },
        };
        CHECK(poll(pair, 2, 0) == 2);
        CHECK(pair[0].revents == POLLIN && pair[1].revents == POLLIN);

        CHECK(drain_nonblocking(pa[0]) == 1);
        write_byte(pa[1], 0x62);

        struct pollfd pfdb = { .fd = pb[0], .events = POLLIN, .revents = 0 };
        int rb = poll(&pfdb, 1, IDLE_POLL_MS);
        CHECK(rb >= 0);
        if (rb > 0 || pfdb.revents != 0) {
            leaked++;
            for (int k = 0; k < MAX_EXTRA_DRAIN; k++) {
                struct pollfd drain_pfd = { .fd = pb[0], .events = POLLIN, .revents = 0 };
                int more = poll(&drain_pfd, 1, 0);
                CHECK(more >= 0);
                if (more == 0 && drain_pfd.revents == 0) {
                    break;
                }
            }
        }

        CHECK(close(pa[0]) == 0 && close(pa[1]) == 0);
        CHECK(close(pb[0]) == 0 && close(pb[1]) == 0);
    }

    CHECK(close(reg_fd) == 0);
    printf("event-readiness-probe: case poll-file-subscription leaked=%d/%d\n",
           leaked, POLL_FILE_ROUNDS);
    return leaked;
}

static int case_epoll_drained_uds_stream(void) {
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    set_nb_cloexec(sv[0]);
    set_nb_cloexec(sv[1]);

    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0);
    struct epoll_event reg = {0};
    reg.events = EPOLLIN;
    reg.data.fd = sv[0];
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, sv[0], &reg) == 0);

    int stale = 0;
    for (int i = 0; i < DRAINED_EPOLL_ROUNDS; i++) {
        write_byte(sv[1], 0x51);
        write_byte(sv[1], 0x52);
        CHECK(drain_nonblocking(sv[0]) == 2);

        if (count_epoll_events(ep, EPOLL_WAIT_MS) > 0) {
            stale++;
        }
    }

    CHECK(close(ep) == 0);
    CHECK(close(sv[0]) == 0 && close(sv[1]) == 0);

    printf("event-readiness-probe: case epoll-drained-uds-stream stale=%d/%d\n",
           stale, DRAINED_EPOLL_ROUNDS);
    return stale;
}

static int case_epoll_drained_uds_dgram(void) {
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0);
    set_nb_cloexec(sv[0]);
    set_nb_cloexec(sv[1]);

    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0);
    struct epoll_event reg = {0};
    reg.events = EPOLLIN;
    reg.data.fd = sv[1];
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, sv[1], &reg) == 0);

    int stale = 0;
    for (int i = 0; i < DRAINED_EPOLL_ROUNDS; i++) {
        write_byte(sv[0], 0x53);
        CHECK(drain_nonblocking(sv[1]) == 1);

        if (count_epoll_events(ep, EPOLL_WAIT_MS) > 0) {
            stale++;
        }
    }

    CHECK(close(ep) == 0);
    CHECK(close(sv[0]) == 0 && close(sv[1]) == 0);

    printf("event-readiness-probe: case epoll-drained-uds-dgram stale=%d/%d\n",
           stale, DRAINED_EPOLL_ROUNDS);
    return stale;
}

static int case_epoll_drained_eventfd(void) {
    int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    CHECK(efd >= 0);

    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0);
    struct epoll_event reg = {0};
    reg.events = EPOLLIN;
    reg.data.fd = efd;
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, efd, &reg) == 0);

    int stale = 0;
    for (int i = 0; i < DRAINED_EPOLL_ROUNDS; i++) {
        uint64_t one = 1;
        CHECK(write(efd, &one, sizeof one) == (ssize_t)sizeof one);
        uint64_t got = 0;
        CHECK(read(efd, &got, sizeof got) == (ssize_t)sizeof got && got == 1);
        errno = 0;
        CHECK(read(efd, &got, sizeof got) == -1 && (errno == EAGAIN || errno == EWOULDBLOCK));

        if (count_epoll_events(ep, EPOLL_WAIT_MS) > 0) {
            stale++;
        }
    }

    CHECK(close(ep) == 0);
    CHECK(close(efd) == 0);

    printf("event-readiness-probe: case epoll-drained-eventfd stale=%d/%d\n",
           stale, DRAINED_EPOLL_ROUNDS);
    return stale;
}

static int case_epoll_drained_timerfd(void) {
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    CHECK(tfd >= 0);

    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0);
    struct epoll_event reg = {0};
    reg.events = EPOLLIN;
    reg.data.fd = tfd;
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, tfd, &reg) == 0);

    int stale = 0;
    for (int i = 0; i < DRAINED_EPOLL_ROUNDS; i++) {
        struct itimerspec its = {0};
        its.it_value.tv_nsec = TIMERFD_DELAY_NS;
        CHECK(timerfd_settime(tfd, 0, &its, NULL) == 0);

        uint64_t exp = 0;
        int drained = 0;
        for (int k = 0; k < TIMERFD_WAIT_ITERS; k++) {
            errno = 0;
            ssize_t n = read(tfd, &exp, sizeof exp);
            if (n == (ssize_t)sizeof exp && exp >= 1) {
                drained = 1;
                break;
            }
            CHECK(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR));
            usleep(1000);
        }
        CHECK(drained == 1);
        errno = 0;
        CHECK(read(tfd, &exp, sizeof exp) == -1 && (errno == EAGAIN || errno == EWOULDBLOCK));

        if (count_epoll_events(ep, EPOLL_WAIT_MS) > 0) {
            stale++;
        }
    }

    CHECK(close(ep) == 0);
    CHECK(close(tfd) == 0);

    printf("event-readiness-probe: case epoll-drained-timerfd stale=%d/%d\n",
           stale, DRAINED_EPOLL_ROUNDS);
    return stale;
}

struct pty_race_ctx {
    int master_fd;
    int slave_fd;
    int rounds;
    pthread_barrier_t start_bar;
    pthread_barrier_t end_bar;
};

static void *pty_writer_worker(void *arg) {
    struct pty_race_ctx *ctx = (struct pty_race_ctx *)arg;
    for (int i = 0; i < ctx->rounds; i++) {
        wait_barrier(&ctx->start_bar);
        write_byte(ctx->master_fd, 0x70);
        wait_barrier(&ctx->end_bar);
    }
    return NULL;
}

static void *pty_poller_worker(void *arg) {
    struct pty_race_ctx *ctx = (struct pty_race_ctx *)arg;
    for (int i = 0; i < ctx->rounds; i++) {
        wait_barrier(&ctx->start_bar);
        struct pollfd pfd = { .fd = ctx->slave_fd, .events = POLLIN, .revents = 0 };
        int rc = poll(&pfd, 1, 0);
        CHECK(rc >= 0);
        wait_barrier(&ctx->end_bar);
    }
    return NULL;
}

static int case_pty_subscribe_steals_post(void) {
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    CHECK(master >= 0);
    CHECK(grantpt(master) == 0);
    CHECK(unlockpt(master) == 0);
    char slave_name[128];
    CHECK(ptsname_r(master, slave_name, sizeof slave_name) == 0);

    int slave = open(slave_name, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    CHECK(slave >= 0);
    struct termios tio;
    CHECK(tcgetattr(slave, &tio) == 0);
    cfmakeraw(&tio);
    CHECK(tcsetattr(slave, TCSANOW, &tio) == 0);

    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0);
    struct epoll_event reg = {0};
    reg.events = EPOLLIN;
    reg.data.fd = slave;
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, slave, &reg) == 0);

    struct pty_race_ctx ctx = {
        .master_fd = master,
        .slave_fd = slave,
        .rounds = PTY_RACE_ROUNDS,
    };
    CHECK(pthread_barrier_init(&ctx.start_bar, NULL, 3) == 0);
    CHECK(pthread_barrier_init(&ctx.end_bar, NULL, 3) == 0);

    pthread_t th_w;
    pthread_t th_b;
    CHECK(pthread_create(&th_w, NULL, pty_writer_worker, &ctx) == 0);
    CHECK(pthread_create(&th_b, NULL, pty_poller_worker, &ctx) == 0);

    int missed = 0;
    for (int i = 0; i < PTY_RACE_ROUNDS; i++) {
        wait_barrier(&ctx.start_bar);
        struct epoll_event ev = {0};
        int n = epoll_wait(ep, &ev, 1, RACE_WAIT_MS);
        CHECK(n >= 0);
        if (n == 0) {
            missed++;
        }
        wait_barrier(&ctx.end_bar);

        CHECK(drain_nonblocking(slave) >= 1);
        (void)count_epoll_events(ep, 0);
    }

    CHECK(pthread_join(th_w, NULL) == 0);
    CHECK(pthread_join(th_b, NULL) == 0);
    CHECK(pthread_barrier_destroy(&ctx.start_bar) == 0);
    CHECK(pthread_barrier_destroy(&ctx.end_bar) == 0);
    CHECK(close(ep) == 0);
    CHECK(close(slave) == 0);
    CHECK(close(master) == 0);

    printf("event-readiness-probe: case pty-subscribe-steals-post missed=%d/%d\n",
           missed, PTY_RACE_ROUNDS);
    return missed;
}

#ifdef __redox__
#define DRM_IOC(dir, nr, size) \
    ((unsigned long)(((unsigned long)(dir) << 30) | ((unsigned long)(size) << 16) | (0x64UL << 8) | (nr)))
#define DRM_IOWR(nr, type) DRM_IOC(3, nr, sizeof(type))

struct drm_wait_vblank_request {
    uint32_t type;
    uint32_t sequence;
    unsigned long signal;
};

struct drm_wait_vblank_reply {
    uint32_t type;
    uint32_t sequence;
    long tval_sec;
    long tval_usec;
};

union drm_wait_vblank {
    struct drm_wait_vblank_request request;
    struct drm_wait_vblank_reply reply;
};

struct drm_event {
    uint32_t type;
    uint32_t length;
};

struct drm_event_vblank {
    struct drm_event base;
    uint64_t user_data;
    uint32_t tv_sec;
    uint32_t tv_usec;
    uint32_t sequence;
    uint32_t crtc_id;
};

#define DRM_IOCTL_WAIT_VBLANK DRM_IOWR(0x3a, union drm_wait_vblank)
#define DRM_VBLANK_RELATIVE 0x1U
#define DRM_VBLANK_EVENT 0x4000000U

struct drm_mode_card_res {
    uint64_t fb_id_ptr;
    uint64_t crtc_id_ptr;
    uint64_t connector_id_ptr;
    uint64_t encoder_id_ptr;
    uint32_t count_fbs;
    uint32_t count_crtcs;
    uint32_t count_connectors;
    uint32_t count_encoders;
    uint32_t min_width;
    uint32_t max_width;
    uint32_t min_height;
    uint32_t max_height;
};

struct drm_mode_modeinfo {
    uint32_t clock;
    uint16_t hdisplay, hsync_start, hsync_end, htotal, hskew;
    uint16_t vdisplay, vsync_start, vsync_end, vtotal, vscan;
    uint32_t vrefresh;
    uint32_t flags;
    uint32_t type;
    char name[32];
};

struct drm_mode_crtc {
    uint64_t set_connectors_ptr;
    uint32_t count_connectors;
    uint32_t crtc_id;
    uint32_t fb_id;
    uint32_t x;
    uint32_t y;
    uint32_t gamma_size;
    uint32_t mode_valid;
    struct drm_mode_modeinfo mode;
};

struct drm_mode_get_encoder {
    uint32_t encoder_id;
    uint32_t encoder_type;
    uint32_t crtc_id;
    uint32_t possible_crtcs;
    uint32_t possible_clones;
};

struct drm_mode_get_connector {
    uint64_t encoders_ptr;
    uint64_t modes_ptr;
    uint64_t props_ptr;
    uint64_t prop_values_ptr;
    uint32_t count_modes;
    uint32_t count_props;
    uint32_t count_encoders;
    uint32_t encoder_id;
    uint32_t connector_id;
    uint32_t connector_type;
    uint32_t connector_type_id;
    uint32_t connection;
    uint32_t mm_width;
    uint32_t mm_height;
    uint32_t subpixel;
    uint32_t pad;
};

struct drm_mode_fb_cmd {
    uint32_t fb_id;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t bpp;
    uint32_t depth;
    uint32_t handle;
};

struct drm_mode_crtc_page_flip {
    uint32_t crtc_id;
    uint32_t fb_id;
    uint32_t flags;
    uint32_t reserved;
    uint64_t user_data;
};

struct drm_mode_create_dumb {
    uint32_t height;
    uint32_t width;
    uint32_t bpp;
    uint32_t flags;
    uint32_t handle;
    uint32_t pitch;
    uint64_t size;
};

struct drm_mode_destroy_dumb {
    uint32_t handle;
};

struct inputd_control_event {
    size_t kind;
    size_t data;
};

#define DRM_IOCTL_MODE_GETRESOURCES DRM_IOWR(0xa0, struct drm_mode_card_res)
#define DRM_IOCTL_MODE_SETCRTC DRM_IOWR(0xa2, struct drm_mode_crtc)
#define DRM_IOCTL_MODE_GETENCODER DRM_IOWR(0xa6, struct drm_mode_get_encoder)
#define DRM_IOCTL_MODE_GETCONNECTOR DRM_IOWR(0xa7, struct drm_mode_get_connector)
#define DRM_IOCTL_MODE_ADDFB DRM_IOWR(0xae, struct drm_mode_fb_cmd)
#define DRM_IOCTL_MODE_RMFB DRM_IOWR(0xaf, unsigned int)
#define DRM_IOCTL_MODE_PAGE_FLIP DRM_IOWR(0xb0, struct drm_mode_crtc_page_flip)
#define DRM_IOCTL_MODE_CREATE_DUMB DRM_IOWR(0xb2, struct drm_mode_create_dumb)
#define DRM_IOCTL_MODE_DESTROY_DUMB DRM_IOWR(0xb4, struct drm_mode_destroy_dumb)
#define DRM_MODE_CONNECTED 1U
#define DRM_MODE_PAGE_FLIP_EVENT 0x01U
#define DRM_EVENT_FLIP_COMPLETE 0x02U

extern ssize_t redox_fpath(int fd, void *buf, size_t count);

static void activate_vt_from_drm_fd(int drm_fd) {
    char path[256];
    ssize_t n = redox_fpath(drm_fd, path, sizeof path - 1);
    CHECK(n > 0);
    path[n] = '\0';
    const char *slash = strrchr(path, '/');
    CHECK(slash != NULL && slash[1] != '\0');
    char *end = NULL;
    unsigned long vt = strtoul(slash + 1, &end, 10);
    CHECK(end != NULL && *end == '\0');
    int ctrl = open("/scheme/input/control", O_WRONLY | O_CLOEXEC);
    CHECK(ctrl >= 0);
    struct inputd_control_event cmd = { .kind = 1, .data = (size_t)vt };
    CHECK(write(ctrl, &cmd, sizeof cmd) == (ssize_t)sizeof cmd);
    CHECK(close(ctrl) == 0);
}

static void create_dumb_fb(int drm_fd, uint32_t width, uint32_t height,
                           uint32_t *handle_out, uint32_t *fb_out) {
    struct drm_mode_create_dumb dumb = { .height = height, .width = width, .bpp = 32, .flags = 0 };
    CHECK(ioctl(drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb) == 0);
    struct drm_mode_fb_cmd fb = {
        .width = width,
        .height = height,
        .pitch = dumb.pitch,
        .bpp = 32,
        .depth = 24,
        .handle = dumb.handle,
    };
    CHECK(ioctl(drm_fd, DRM_IOCTL_MODE_ADDFB, &fb) == 0);
    *handle_out = dumb.handle;
    *fb_out = fb.fb_id;
}

struct flip_race_ctx {
    int drm_fd;
    uint32_t crtc_id;
    uint32_t fb_ids[2];
    int rounds;
    volatile int stop_poll;
    pthread_barrier_t start_bar;
    pthread_barrier_t end_bar;
};

static void *flip_issuer_worker(void *arg) {
    struct flip_race_ctx *ctx = (struct flip_race_ctx *)arg;
    for (int i = 0; i < ctx->rounds; i++) {
        wait_barrier(&ctx->start_bar);
        struct drm_mode_crtc_page_flip flip = {
            .crtc_id = ctx->crtc_id,
            .fb_id = ctx->fb_ids[i & 1],
            .flags = DRM_MODE_PAGE_FLIP_EVENT,
            .reserved = 0,
            .user_data = 0x464C524300000000ULL | (uint64_t)i,
        };
        CHECK(ioctl(ctx->drm_fd, DRM_IOCTL_MODE_PAGE_FLIP, &flip) == 0);
        wait_barrier(&ctx->end_bar);
    }
    return NULL;
}

static void *flip_poller_worker(void *arg) {
    struct flip_race_ctx *ctx = (struct flip_race_ctx *)arg;
    for (int i = 0; i < ctx->rounds; i++) {
        wait_barrier(&ctx->start_bar);
        for (int k = 0; k < FLIP_POLL_SPINS && !ctx->stop_poll; k++) {
            struct pollfd pfd = { .fd = ctx->drm_fd, .events = POLLIN, .revents = 0 };
            int rc = poll(&pfd, 1, 0);
            CHECK(rc >= 0);
            if (rc > 0) {
                break;
            }
            usleep(200);
        }
        wait_barrier(&ctx->end_bar);
    }
    return NULL;
}

static int run_display_flip_mode(void) {
    int input_fd = open("/scheme/input/consumer", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    CHECK(input_fd >= 0);
    int drm_fd = openat(input_fd, "display", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    CHECK(drm_fd >= 0);
    activate_vt_from_drm_fd(drm_fd);

    uint32_t fbs[32];
    uint32_t crtcs[32];
    uint32_t conns[32];
    uint32_t encs[32];
    struct drm_mode_card_res res = {
        .fb_id_ptr = (uintptr_t)fbs,
        .crtc_id_ptr = (uintptr_t)crtcs,
        .connector_id_ptr = (uintptr_t)conns,
        .encoder_id_ptr = (uintptr_t)encs,
        .count_fbs = 32,
        .count_crtcs = 32,
        .count_connectors = 32,
        .count_encoders = 32,
    };
    CHECK(ioctl(drm_fd, DRM_IOCTL_MODE_GETRESOURCES, &res) == 0);
    CHECK(res.count_connectors > 0 && res.count_crtcs > 0);

    uint32_t conn_id = 0;
    uint32_t crtc_id = 0;
    struct drm_mode_modeinfo chosen_mode;
    memset(&chosen_mode, 0, sizeof chosen_mode);
    int found_conn = 0;
    for (uint32_t i = 0; i < res.count_connectors && i < 32; i++) {
        struct drm_mode_modeinfo modes[32];
        uint32_t c_encs[8];
        struct drm_mode_get_connector gc;
        memset(&gc, 0, sizeof gc);
        gc.connector_id = conns[i];
        gc.modes_ptr = (uintptr_t)modes;
        gc.count_modes = 32;
        gc.encoders_ptr = (uintptr_t)c_encs;
        gc.count_encoders = 8;
        if (ioctl(drm_fd, DRM_IOCTL_MODE_GETCONNECTOR, &gc) < 0) {
            continue;
        }
        if (gc.connection != DRM_MODE_CONNECTED || gc.count_modes == 0) {
            continue;
        }
        conn_id = conns[i];
        chosen_mode = modes[0];
        if (gc.encoder_id != 0) {
            struct drm_mode_get_encoder ge;
            memset(&ge, 0, sizeof ge);
            ge.encoder_id = gc.encoder_id;
            if (ioctl(drm_fd, DRM_IOCTL_MODE_GETENCODER, &ge) == 0 && ge.crtc_id != 0) {
                crtc_id = ge.crtc_id;
            }
        }
        if (crtc_id == 0) {
            crtc_id = crtcs[0];
        }
        found_conn = 1;
        break;
    }
    CHECK(found_conn == 1);

    uint32_t h0 = 0;
    uint32_t h1 = 0;
    uint32_t fb0 = 0;
    uint32_t fb1 = 0;
    create_dumb_fb(drm_fd, chosen_mode.hdisplay, chosen_mode.vdisplay, &h0, &fb0);
    create_dumb_fb(drm_fd, chosen_mode.hdisplay, chosen_mode.vdisplay, &h1, &fb1);

    struct drm_mode_crtc set_crtc = {
        .set_connectors_ptr = (uintptr_t)&conn_id,
        .count_connectors = 1,
        .crtc_id = crtc_id,
        .fb_id = fb0,
        .mode_valid = 1,
        .mode = chosen_mode,
    };
    CHECK(ioctl(drm_fd, DRM_IOCTL_MODE_SETCRTC, &set_crtc) == 0);

    int c9_flip = 0;
    for (int i = 0; i < DISPLAY_FLIP_GUARD_ROUNDS; i++) {
        struct drm_mode_crtc_page_flip flip = {
            .crtc_id = crtc_id,
            .fb_id = (i & 1) ? fb0 : fb1,
            .flags = DRM_MODE_PAGE_FLIP_EVENT,
            .reserved = 0,
            .user_data = 0x464C475200000000ULL | (uint64_t)i,
        };
        CHECK(ioctl(drm_fd, DRM_IOCTL_MODE_PAGE_FLIP, &flip) == 0);
        usleep(20000);

        struct pollfd pfd = { .fd = drm_fd, .events = POLLIN, .revents = 0 };
        int rc = poll(&pfd, 1, FLIP_WAIT_MS);
        CHECK(rc >= 0);
        if (rc != 1 || (pfd.revents & POLLIN) == 0) {
            c9_flip++;
        }
        struct drm_event_vblank ev;
        int got = 0;
        for (int k = 0; k < 200; k++) {
            ssize_t n = read(drm_fd, &ev, sizeof ev);
            if (n == (ssize_t)sizeof ev) {
                CHECK(ev.base.type == DRM_EVENT_FLIP_COMPLETE);
                got = 1;
                break;
            }
            CHECK(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR));
            usleep(1000);
        }
        CHECK(got == 1);
    }
    printf("event-readiness-probe: case display-flip-poll-guard missed=%d/%d\n",
           c9_flip, DISPLAY_FLIP_GUARD_ROUNDS);

    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0);
    struct epoll_event reg = {0};
    reg.events = EPOLLIN;
    reg.data.fd = drm_fd;
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, drm_fd, &reg) == 0);

    struct flip_race_ctx ctx = {
        .drm_fd = drm_fd,
        .crtc_id = crtc_id,
        .fb_ids = { fb1, fb0 },
        .rounds = DISPLAY_FLIP_RACE_ROUNDS,
        .stop_poll = 0,
    };
    CHECK(pthread_barrier_init(&ctx.start_bar, NULL, 3) == 0);
    CHECK(pthread_barrier_init(&ctx.end_bar, NULL, 3) == 0);

    pthread_t th_w;
    pthread_t th_b;
    CHECK(pthread_create(&th_w, NULL, flip_issuer_worker, &ctx) == 0);
    CHECK(pthread_create(&th_b, NULL, flip_poller_worker, &ctx) == 0);

    int c10_flip = 0;
    for (int i = 0; i < DISPLAY_FLIP_RACE_ROUNDS; i++) {
        ctx.stop_poll = 0;
        wait_barrier(&ctx.start_bar);
        struct epoll_event ev = {0};
        int n = epoll_wait(ep, &ev, 1, FLIP_WAIT_MS);
        CHECK(n >= 0);
        ctx.stop_poll = 1;
        if (n == 0) {
            c10_flip++;
        }
        wait_barrier(&ctx.end_bar);

        struct drm_event_vblank dev;
        int got = 0;
        for (int k = 0; k < 200; k++) {
            ssize_t r = read(drm_fd, &dev, sizeof dev);
            if (r == (ssize_t)sizeof dev) {
                CHECK(dev.base.type == DRM_EVENT_FLIP_COMPLETE);
                got = 1;
                break;
            }
            CHECK(r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR));
            usleep(1000);
        }
        CHECK(got == 1);
        (void)count_epoll_events(ep, 0);
    }

    CHECK(pthread_join(th_w, NULL) == 0);
    CHECK(pthread_join(th_b, NULL) == 0);
    CHECK(pthread_barrier_destroy(&ctx.start_bar) == 0);
    CHECK(pthread_barrier_destroy(&ctx.end_bar) == 0);
    CHECK(close(ep) == 0);

    printf("event-readiness-probe: case display-flip-subscribe-steals-post missed=%d/%d\n",
           c10_flip, DISPLAY_FLIP_RACE_ROUNDS);

    unsigned int rm = fb1;
    (void)ioctl(drm_fd, DRM_IOCTL_MODE_RMFB, &rm);
    rm = fb0;
    (void)ioctl(drm_fd, DRM_IOCTL_MODE_RMFB, &rm);
    struct drm_mode_destroy_dumb d1 = { .handle = h1 };
    (void)ioctl(drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &d1);
    struct drm_mode_destroy_dumb d0 = { .handle = h0 };
    (void)ioctl(drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &d0);
    CHECK(close(drm_fd) == 0);
    CHECK(close(input_fd) == 0);

    if (c9_flip == 0 && c10_flip == 0) {
        printf("event-readiness-probe: PASS display-flip c9_flip=0 c10_flip=0\n");
        return 0;
    }
    printf("event-readiness-probe: FAIL display-flip c9_flip=%d c10_flip=%d\n",
           c9_flip, c10_flip);
    return 1;
}

static int open_display_handle(void) {
    int fd = open("/scheme/display.vesa/2", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        fd = open("/scheme/display.virtio-gpu/2", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    }
    CHECK(fd >= 0);
    return fd;
}

static void queue_vblank_event(int drm_fd, unsigned long cookie) {
    union drm_wait_vblank vbl;
    memset(&vbl, 0, sizeof vbl);
    vbl.request.type = DRM_VBLANK_RELATIVE | DRM_VBLANK_EVENT;
    vbl.request.sequence = 0;
    vbl.request.signal = cookie;
    CHECK(ioctl(drm_fd, DRM_IOCTL_WAIT_VBLANK, &vbl) == 0);
}

struct display_race_ctx {
    int drm_fd;
    int rounds;
    pthread_barrier_t start_bar;
    pthread_barrier_t end_bar;
};

static void *display_vblank_worker(void *arg) {
    struct display_race_ctx *ctx = (struct display_race_ctx *)arg;
    for (int i = 0; i < ctx->rounds; i++) {
        wait_barrier(&ctx->start_bar);
        queue_vblank_event(ctx->drm_fd, 0x56424C4B00000000UL | (unsigned long)i);
        wait_barrier(&ctx->end_bar);
    }
    return NULL;
}

static void *display_poller_worker(void *arg) {
    struct display_race_ctx *ctx = (struct display_race_ctx *)arg;
    for (int i = 0; i < ctx->rounds; i++) {
        wait_barrier(&ctx->start_bar);
        struct pollfd pfd = { .fd = ctx->drm_fd, .events = POLLIN, .revents = 0 };
        int rc = poll(&pfd, 1, 0);
        CHECK(rc >= 0);
        wait_barrier(&ctx->end_bar);
    }
    return NULL;
}
#endif

static int case_display_vblank_poll_guard(void) {
#ifdef __redox__
    int drm_fd = open_display_handle();
    int missed = 0;
    for (int i = 0; i < DISPLAY_GUARD_ROUNDS; i++) {
        queue_vblank_event(drm_fd, 0x5642475200000000UL | (unsigned long)i);
        usleep(5000);

        struct pollfd pfd = { .fd = drm_fd, .events = POLLIN, .revents = 0 };
        int rc = poll(&pfd, 1, RACE_WAIT_MS);
        CHECK(rc >= 0);
        if (rc != 1 || (pfd.revents & POLLIN) == 0) {
            missed++;
        }
        CHECK(drain_nonblocking(drm_fd) >= (int)sizeof(struct drm_event_vblank));
    }
    CHECK(close(drm_fd) == 0);

    printf("event-readiness-probe: case display-vblank-poll-guard missed=%d/%d\n",
           missed, DISPLAY_GUARD_ROUNDS);
    return missed;
#else
    printf("event-readiness-probe: case display-vblank-poll-guard skipped (host)\n");
    return 0;
#endif
}

static int case_display_subscribe_steals_post(void) {
#ifdef __redox__
    int drm_fd = open_display_handle();

    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0);
    struct epoll_event reg = {0};
    reg.events = EPOLLIN;
    reg.data.fd = drm_fd;
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, drm_fd, &reg) == 0);

    struct display_race_ctx ctx = {
        .drm_fd = drm_fd,
        .rounds = DISPLAY_RACE_ROUNDS,
    };
    CHECK(pthread_barrier_init(&ctx.start_bar, NULL, 3) == 0);
    CHECK(pthread_barrier_init(&ctx.end_bar, NULL, 3) == 0);

    pthread_t th_w;
    pthread_t th_b;
    CHECK(pthread_create(&th_w, NULL, display_vblank_worker, &ctx) == 0);
    CHECK(pthread_create(&th_b, NULL, display_poller_worker, &ctx) == 0);

    int missed = 0;
    for (int i = 0; i < DISPLAY_RACE_ROUNDS; i++) {
        wait_barrier(&ctx.start_bar);
        struct epoll_event ev = {0};
        int n = epoll_wait(ep, &ev, 1, RACE_WAIT_MS);
        CHECK(n >= 0);
        if (n == 0) {
            missed++;
        }
        wait_barrier(&ctx.end_bar);

        CHECK(drain_nonblocking(drm_fd) >= (int)sizeof(struct drm_event_vblank));
        (void)count_epoll_events(ep, 0);
    }

    CHECK(pthread_join(th_w, NULL) == 0);
    CHECK(pthread_join(th_b, NULL) == 0);
    CHECK(pthread_barrier_destroy(&ctx.start_bar) == 0);
    CHECK(pthread_barrier_destroy(&ctx.end_bar) == 0);
    CHECK(close(ep) == 0);
    CHECK(close(drm_fd) == 0);

    printf("event-readiness-probe: case display-subscribe-steals-post missed=%d/%d\n",
           missed, DISPLAY_RACE_ROUNDS);
    return missed;
#else
    printf("event-readiness-probe: case display-subscribe-steals-post skipped (host)\n");
    return 0;
#endif
}

struct tcp_race_ctx {
    int writer_fd;
    int reader_fd;
    int rounds;
    pthread_barrier_t start_bar;
    pthread_barrier_t end_bar;
};

static void *tcp_writer_worker(void *arg) {
    struct tcp_race_ctx *ctx = (struct tcp_race_ctx *)arg;
    for (int i = 0; i < ctx->rounds; i++) {
        wait_barrier(&ctx->start_bar);
        write_byte(ctx->writer_fd, 0x74);
        wait_barrier(&ctx->end_bar);
    }
    return NULL;
}

static void *tcp_poller_worker(void *arg) {
    struct tcp_race_ctx *ctx = (struct tcp_race_ctx *)arg;
    for (int i = 0; i < ctx->rounds; i++) {
        wait_barrier(&ctx->start_bar);
        struct pollfd pfd = { .fd = ctx->reader_fd, .events = POLLIN, .revents = 0 };
        int rc = poll(&pfd, 1, 0);
        CHECK(rc >= 0);
        wait_barrier(&ctx->end_bar);
    }
    return NULL;
}

static int case_tcp_subscribe_steals_post(void) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(listener >= 0);
    int one = 1;
    CHECK(setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) == 0);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    CHECK(bind(listener, (struct sockaddr *)&addr, sizeof addr) == 0);
    CHECK(listen(listener, 4) == 0);

    socklen_t addr_len = sizeof addr;
    CHECK(getsockname(listener, (struct sockaddr *)&addr, &addr_len) == 0);

    int client = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(client >= 0);
    CHECK(setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one) == 0);
    CHECK(connect(client, (struct sockaddr *)&addr, sizeof addr) == 0);

    int server = accept(listener, NULL, NULL);
    CHECK(server >= 0);
    CHECK(close(listener) == 0);
    set_nb_cloexec(server);
    int cfd_flags = fcntl(client, F_GETFD);
    CHECK(cfd_flags >= 0);
    CHECK(fcntl(client, F_SETFD, cfd_flags | FD_CLOEXEC) == 0);

    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0);
    struct epoll_event reg = {0};
    reg.events = EPOLLIN;
    reg.data.fd = server;
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, server, &reg) == 0);

    struct tcp_race_ctx ctx = {
        .writer_fd = client,
        .reader_fd = server,
        .rounds = TCP_RACE_ROUNDS,
    };
    CHECK(pthread_barrier_init(&ctx.start_bar, NULL, 3) == 0);
    CHECK(pthread_barrier_init(&ctx.end_bar, NULL, 3) == 0);

    pthread_t th_w;
    pthread_t th_b;
    CHECK(pthread_create(&th_w, NULL, tcp_writer_worker, &ctx) == 0);
    CHECK(pthread_create(&th_b, NULL, tcp_poller_worker, &ctx) == 0);

    int missed = 0;
    for (int i = 0; i < TCP_RACE_ROUNDS; i++) {
        wait_barrier(&ctx.start_bar);
        struct epoll_event ev = {0};
        int n = epoll_wait(ep, &ev, 1, RACE_WAIT_MS);
        CHECK(n >= 0);
        if (n == 0) {
            missed++;
        }
        wait_barrier(&ctx.end_bar);

        int got = 0;
        for (int k = 0; k < 200; k++) {
            got += drain_nonblocking(server);
            if (got >= 1) {
                break;
            }
            usleep(1000);
        }
        CHECK(got >= 1);
        (void)count_epoll_events(ep, 0);
    }

    CHECK(pthread_join(th_w, NULL) == 0);
    CHECK(pthread_join(th_b, NULL) == 0);
    CHECK(pthread_barrier_destroy(&ctx.start_bar) == 0);
    CHECK(pthread_barrier_destroy(&ctx.end_bar) == 0);
    CHECK(close(ep) == 0);
    CHECK(close(server) == 0);
    CHECK(close(client) == 0);

    printf("event-readiness-probe: case tcp-subscribe-steals-post missed=%d/%d\n",
           missed, TCP_RACE_ROUNDS);
    return missed;
}

static int64_t monotonic_ms(void) {
    struct timespec ts;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)ts.tv_nsec / 1000000LL;
}

static void sleep_ms(int ms) {
    struct timespec req = {
        .tv_sec = ms / 1000,
        .tv_nsec = (long)(ms % 1000) * 1000000L,
    };
    struct timespec rem = {0};
    for (int i = 0; i < MAX_SLEEP_RETRIES; i++) {
        if (nanosleep(&req, &rem) == 0) {
            return;
        }
        CHECK(errno == EINTR);
        req = rem;
    }
}

struct fork_poll_ctx {
    int write_fd;
    int rounds;
    pthread_t parent_tid;
    volatile int round_done;
    pthread_barrier_t start_bar;
    pthread_barrier_t end_bar;
};

static void fork_poll_sigusr1(int signo) {
    (void)signo;
}

static void *fork_poll_writer(void *arg) {
    struct fork_poll_ctx *ctx = (struct fork_poll_ctx *)arg;
    for (int i = 0; i < ctx->rounds; i++) {
        wait_barrier(&ctx->start_bar);
        sleep_ms(1);
        write_byte(ctx->write_fd, 0x66);
        for (int w = 0; w < FORK_HANG_WAIT_STEPS; w++) {
            if (__atomic_load_n(&ctx->round_done, __ATOMIC_ACQUIRE)) {
                break;
            }
            sleep_ms(FORK_HANG_WAIT_STEP_MS);
        }
        for (int k = 0; k < 20 && !__atomic_load_n(&ctx->round_done, __ATOMIC_ACQUIRE); k++) {
            (void)pthread_kill(ctx->parent_tid, SIGUSR1);
            sleep_ms(25);
        }
        wait_barrier(&ctx->end_bar);
    }
    return NULL;
}

static int case_fork_shared_poll_queue(int *hung_out) {
    int parent_p[2];
    int child_p[2];
    int stop_p[2];
    make_nb_pipe(parent_p);
    make_nb_pipe(child_p);
    make_nb_pipe(stop_p);

    struct sigaction sa;
    struct sigaction old_sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = fork_poll_sigusr1;
    CHECK(sigaction(SIGUSR1, &sa, &old_sa) == 0);

    struct pollfd prime = { .fd = parent_p[0], .events = POLLIN, .revents = 0 };
    CHECK(poll(&prime, 1, 0) == 0);

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        (void)close(parent_p[0]);
        (void)close(parent_p[1]);
        (void)close(stop_p[1]);
        for (int i = 0; i < FORK_CHILD_MAX_ITERS; i++) {
            struct pollfd pfds[2] = {
                { .fd = child_p[0], .events = POLLIN, .revents = 0 },
                { .fd = stop_p[0], .events = POLLIN, .revents = 0 },
            };
            int rc = poll(pfds, 2, 0);
            if (rc < 0) {
                if (errno == EINTR) {
                    continue;
                }
                _exit(2);
            }
            if (rc > 0 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
                break;
            }
        }
        _exit(0);
    }

    CHECK(close(child_p[0]) == 0);
    CHECK(close(child_p[1]) == 0);
    CHECK(close(stop_p[0]) == 0);

    struct fork_poll_ctx ctx = {
        .write_fd = parent_p[1],
        .rounds = FORK_POLL_ROUNDS,
        .parent_tid = pthread_self(),
        .round_done = 0,
    };
    CHECK(pthread_barrier_init(&ctx.start_bar, NULL, 2) == 0);
    CHECK(pthread_barrier_init(&ctx.end_bar, NULL, 2) == 0);

    pthread_t th_w;
    CHECK(pthread_create(&th_w, NULL, fork_poll_writer, &ctx) == 0);

    int missed = 0;
    int hung = 0;
    for (int i = 0; i < FORK_POLL_ROUNDS; i++) {
        __atomic_store_n(&ctx.round_done, 0, __ATOMIC_RELEASE);
        wait_barrier(&ctx.start_bar);
        struct pollfd pfd = { .fd = parent_p[0], .events = POLLIN, .revents = 0 };
        int rc = poll(&pfd, 1, RACE_WAIT_MS);
        __atomic_store_n(&ctx.round_done, 1, __ATOMIC_RELEASE);
        if (rc < 0 && errno == EINTR) {
            hung++;
        } else {
            CHECK(rc >= 0);
            if (rc != 1 || (pfd.revents & POLLIN) == 0) {
                missed++;
            }
        }
        wait_barrier(&ctx.end_bar);

        int got = 0;
        for (int k = 0; k < 200; k++) {
            got += drain_nonblocking(parent_p[0]);
            if (got >= 1) {
                break;
            }
            sleep_ms(1);
        }
        CHECK(got >= 1);
    }

    CHECK(pthread_join(th_w, NULL) == 0);
    CHECK(pthread_barrier_destroy(&ctx.start_bar) == 0);
    CHECK(pthread_barrier_destroy(&ctx.end_bar) == 0);

    unsigned char stop_byte = 0x01;
    ssize_t stop_rc = write(stop_p[1], &stop_byte, 1);
    (void)stop_rc;
    CHECK(close(stop_p[1]) == 0);
    int status = 0;
    pid_t waited = 0;
    for (int k = 0; k < 500; k++) {
        waited = waitpid(pid, &status, WNOHANG);
        if (waited == pid) {
            break;
        }
        CHECK(waited == 0);
        sleep_ms(1);
    }
    if (waited != pid) {
        (void)kill(pid, SIGTERM);
        CHECK(waitpid(pid, &status, 0) == pid);
    }

    CHECK(sigaction(SIGUSR1, &old_sa, NULL) == 0);
    CHECK(close(parent_p[0]) == 0);
    CHECK(close(parent_p[1]) == 0);

    *hung_out = hung;
    printf("event-readiness-probe: case fork-shared-poll-queue missed=%d/%d hung=%d/%d\n",
           missed, FORK_POLL_ROUNDS, hung, FORK_POLL_ROUNDS);
    return missed;
}

struct poll_zero_inf_ctx {
    int write_fd;
    int rounds;
    pthread_barrier_t start_bar;
    pthread_barrier_t end_bar;
};

static void *poll_zero_inf_writer(void *arg) {
    struct poll_zero_inf_ctx *ctx = (struct poll_zero_inf_ctx *)arg;
    for (int i = 0; i < ctx->rounds; i++) {
        wait_barrier(&ctx->start_bar);
        sleep_ms(POLL_ZERO_INF_WRITE_DELAY_MS);
        write_byte(ctx->write_fd, 0x7a);
        wait_barrier(&ctx->end_bar);
    }
    return NULL;
}

static int case_poll_zero_then_infinite(void) {
    int p[2];
    make_nb_pipe(p);

    struct poll_zero_inf_ctx ctx = {
        .write_fd = p[1],
        .rounds = POLL_ZERO_INF_ROUNDS,
    };
    CHECK(pthread_barrier_init(&ctx.start_bar, NULL, 2) == 0);
    CHECK(pthread_barrier_init(&ctx.end_bar, NULL, 2) == 0);

    pthread_t th_w;
    CHECK(pthread_create(&th_w, NULL, poll_zero_inf_writer, &ctx) == 0);

    int early = 0;
    for (int i = 0; i < POLL_ZERO_INF_ROUNDS; i++) {
        struct pollfd pfd = { .fd = p[0], .events = POLLIN, .revents = 0 };
        CHECK(poll(&pfd, 1, 0) == 0);

        wait_barrier(&ctx.start_bar);
        int64_t t0 = monotonic_ms();
        pfd.revents = 0;
        int rc = poll(&pfd, 1, -1);
        int64_t dt = monotonic_ms() - t0;
        CHECK(rc >= 0);
        if (rc != 1 || (pfd.revents & POLLIN) == 0 || dt < POLL_ZERO_INF_MIN_WAIT_MS) {
            early++;
        }
        wait_barrier(&ctx.end_bar);

        int got = 0;
        for (int k = 0; k < 300; k++) {
            got += drain_nonblocking(p[0]);
            if (got >= 1) {
                break;
            }
            sleep_ms(1);
        }
        CHECK(got >= 1);
    }

    CHECK(pthread_join(th_w, NULL) == 0);
    CHECK(pthread_barrier_destroy(&ctx.start_bar) == 0);
    CHECK(pthread_barrier_destroy(&ctx.end_bar) == 0);
    CHECK(close(p[0]) == 0);
    CHECK(close(p[1]) == 0);

    printf("event-readiness-probe: case poll-zero-then-infinite early=%d/%d\n",
           early, POLL_ZERO_INF_ROUNDS);
    return early;
}

static int case_epoll_mod_updates_data(void) {
    int p[2];
    make_nb_pipe(p);

    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0);

    const uint64_t tok_a = 0x1111111122222222ULL;
    const uint64_t tok_b = 0x3333333344444444ULL;
    const uint64_t tok_c = 0x5555555566666666ULL;
    const uint64_t tok_d1 = 0x7777777788888888ULL;
    const uint64_t tok_d2 = 0x99999999aaaaaaaaULL;

    struct epoll_event reg = {0};
    reg.events = EPOLLIN;
    reg.data.u64 = tok_a;
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &reg) == 0);

    int s1 = 0;
    int s2 = 0;
    int s3 = 0;
    int s4 = 0;
    int s5 = 0;

    reg.events = EPOLLIN;
    reg.data.u64 = tok_b;
    CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &reg) == 0);
    write_byte(p[1], 0x41);
    struct epoll_event ev = {0};
    int n = epoll_wait(ep, &ev, 1, EPOLL_WAIT_MS);
    CHECK(n >= 0);
    if (n != 1 || (ev.events & EPOLLIN) == 0 || ev.data.u64 != tok_b) {
        s1++;
    }
    CHECK(drain_nonblocking(p[0]) >= 1);
    (void)count_epoll_events(ep, 0);

    write_byte(p[1], 0x42);
    reg.events = EPOLLIN;
    reg.data.u64 = tok_c;
    CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &reg) == 0);
    memset(&ev, 0, sizeof ev);
    n = epoll_wait(ep, &ev, 1, EPOLL_WAIT_MS);
    CHECK(n >= 0);
    if (n != 1 || (ev.events & EPOLLIN) == 0 || ev.data.u64 != tok_c) {
        s2++;
    }
    CHECK(drain_nonblocking(p[0]) >= 1);
    (void)count_epoll_events(ep, 0);

    reg.events = EPOLLIN;
    reg.data.u64 = tok_d1;
    CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &reg) == 0);
    reg.events = EPOLLIN;
    reg.data.u64 = tok_d2;
    CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &reg) == 0);
    write_byte(p[1], 0x43);
    memset(&ev, 0, sizeof ev);
    n = epoll_wait(ep, &ev, 1, EPOLL_WAIT_MS);
    CHECK(n >= 0);
    if (n != 1 || (ev.events & EPOLLIN) == 0 || ev.data.u64 != tok_d2) {
        s3++;
    }
    CHECK(drain_nonblocking(p[0]) >= 1);
    (void)count_epoll_events(ep, 0);

    for (int r = 0; r < EPOLL_MOD_DATA_ROUNDS; r++) {
        uint64_t tok = 0x6d696f0000000000ULL | (uint64_t)(r + 1);
        reg.events = EPOLLIN;
        reg.data.u64 = tok;
        CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &reg) == 0);
        write_byte(p[1], (uint8_t)(0x50 + r));
        memset(&ev, 0, sizeof ev);
        n = epoll_wait(ep, &ev, 1, EPOLL_WAIT_MS);
        CHECK(n >= 0);
        if (n != 1 || (ev.events & EPOLLIN) == 0 || ev.data.u64 != tok) {
            s4++;
        }
        CHECK(drain_nonblocking(p[0]) >= 1);
        (void)count_epoll_events(ep, 0);
    }

    write_byte(p[1], 0x7f);
    CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, p[0], NULL) == 0);
    memset(&ev, 0, sizeof ev);
    n = epoll_wait(ep, &ev, 1, IDLE_POLL_MS);
    CHECK(n >= 0);
    if (n != 0) {
        s5++;
    }
    CHECK(drain_nonblocking(p[0]) >= 1);

    CHECK(close(ep) == 0);
    CHECK(close(p[0]) == 0);
    CHECK(close(p[1]) == 0);

    int wrong = s1 + s2 + s3 + s4 + s5;
    printf("event-readiness-probe: case epoll-mod-updates-data wrong=%d/%d (s1=%d/1 s2=%d/1 s3=%d/1 s4=%d/%d s5=%d/1)\n",
           wrong, EPOLL_MOD_DATA_TOTAL, s1, s2, s3, s4, EPOLL_MOD_DATA_ROUNDS, s5);
    return wrong;
}

struct churn_worker_ctx {
    int fd;
    int rounds;
    pthread_barrier_t *start_bar;
    pthread_barrier_t *end_bar;
};

static void *trigger_churn_worker(void *arg) {
    struct churn_worker_ctx *ctx = (struct churn_worker_ctx *)arg;
    for (int r = 0; r < ctx->rounds; r++) {
        wait_barrier(ctx->start_bar);
        struct pollfd pfd = { .fd = ctx->fd, .events = POLLIN, .revents = 0 };
        int rc = poll(&pfd, 1, CHURN_POLL_MS);
        CHECK(rc >= 0 || errno == EINTR);
        wait_barrier(ctx->end_bar);
    }
    return NULL;
}

static int case_trigger_churn_bounded(int *late_out) {
    int p[2];
    make_nb_pipe(p);

    int eps[CHURN_EPOLL_FDS];
    for (int j = 0; j < CHURN_EPOLL_FDS; j++) {
        eps[j] = epoll_create1(EPOLL_CLOEXEC);
        CHECK(eps[j] >= 0);
    }

    pthread_barrier_t start_bar;
    pthread_barrier_t end_bar;
    CHECK(pthread_barrier_init(&start_bar, NULL, CHURN_THREADS + 1) == 0);
    CHECK(pthread_barrier_init(&end_bar, NULL, CHURN_THREADS + 1) == 0);

    pthread_t ths[CHURN_THREADS];
    struct churn_worker_ctx wctx[CHURN_THREADS];
    pthread_attr_t attr;
    CHECK(pthread_attr_init(&attr) == 0);
    CHECK(pthread_attr_setstacksize(&attr, POLL_1024_STACK_SIZE) == 0);
    for (int t = 0; t < CHURN_THREADS; t++) {
        wctx[t].fd = p[0];
        wctx[t].rounds = CHURN_BOUNDED_ROUNDS;
        wctx[t].start_bar = &start_bar;
        wctx[t].end_bar = &end_bar;
        CHECK(pthread_create(&ths[t], &attr, trigger_churn_worker, &wctx[t]) == 0);
    }
    CHECK(pthread_attr_destroy(&attr) == 0);

    int lost = 0;
    int late = 0;
    for (int r = 0; r < CHURN_BOUNDED_ROUNDS; r++) {
        wait_barrier(&start_bar);
        sleep_ms(CHURN_PARK_DELAY_MS);
        for (int j = 0; j < CHURN_EPOLL_FDS; j++) {
            struct epoll_event reg = {0};
            reg.events = EPOLLIN;
            reg.data.u64 = (uint64_t)(j + 1);
            CHECK(epoll_ctl(eps[j], EPOLL_CTL_ADD, p[0], &reg) == 0);
        }
        write_byte(p[1], (uint8_t)(0x21 + (r & 0x3f)));
        for (int j = 0; j < CHURN_EPOLL_FDS; j++) {
            struct epoll_event ev = {0};
            int n = epoll_wait(eps[j], &ev, 1, CHURN_BOUNDED_WAIT_MS);
            CHECK(n >= 0);
            if (n > 0 && (ev.events & EPOLLIN) != 0 && ev.data.u64 == (uint64_t)(j + 1)) {
                continue;
            }
            if (n > 0) {
                lost++;
                continue;
            }
            struct epoll_event ev2 = {0};
            int n2 = epoll_wait(eps[j], &ev2, 1, CHURN_BOUNDED_LATE_MS);
            CHECK(n2 >= 0);
            if (n2 > 0 && (ev2.events & EPOLLIN) != 0 && ev2.data.u64 == (uint64_t)(j + 1)) {
                late++;
            } else {
                lost++;
            }
        }
        wait_barrier(&end_bar);
        CHECK(drain_nonblocking(p[0]) >= 1);
        for (int j = 0; j < CHURN_EPOLL_FDS; j++) {
            CHECK(epoll_ctl(eps[j], EPOLL_CTL_DEL, p[0], NULL) == 0);
            (void)count_epoll_events(eps[j], 0);
        }
    }

    for (int t = 0; t < CHURN_THREADS; t++) {
        CHECK(pthread_join(ths[t], NULL) == 0);
    }
    CHECK(pthread_barrier_destroy(&start_bar) == 0);
    CHECK(pthread_barrier_destroy(&end_bar) == 0);
    for (int j = 0; j < CHURN_EPOLL_FDS; j++) {
        CHECK(close(eps[j]) == 0);
    }
    CHECK(close(p[0]) == 0);
    CHECK(close(p[1]) == 0);

    *late_out = late;
    printf("event-readiness-probe: case trigger-churn-bounded lost=%d late=%d/%d\n",
           lost, late, CHURN_BOUNDED_ROUNDS * CHURN_EPOLL_FDS);
    return lost;
}

struct unbounded_waiter_ctx {
    int fd;
    int rounds;
    int enter_delay_ms;
    volatile int done;
    volatile int got_eintr;
    pthread_barrier_t *start_bar;
    pthread_barrier_t *end_bar;
};

static void *unbounded_waiter_worker(void *arg) {
    struct unbounded_waiter_ctx *ctx = (struct unbounded_waiter_ctx *)arg;
    for (int r = 0; r < ctx->rounds; r++) {
        __atomic_store_n(&ctx->done, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&ctx->got_eintr, 0, __ATOMIC_RELEASE);
        wait_barrier(ctx->start_bar);
        if (ctx->enter_delay_ms > 0) {
            sleep_ms(ctx->enter_delay_ms);
        }
        struct pollfd pfd = { .fd = ctx->fd, .events = POLLIN, .revents = 0 };
        int rc = poll(&pfd, 1, -1);
        if (rc < 0 && errno == EINTR) {
            __atomic_store_n(&ctx->got_eintr, 1, __ATOMIC_RELEASE);
        } else {
            CHECK(rc == 1 && (pfd.revents & POLLIN) != 0);
        }
        __atomic_store_n(&ctx->done, 1, __ATOMIC_RELEASE);
        wait_barrier(ctx->end_bar);
    }
    return NULL;
}

static int case_trigger_churn_unbounded(int *late_out) {
    int p[2];
    make_nb_pipe(p);

    struct sigaction sa;
    struct sigaction old_sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = fork_poll_sigusr1;
    CHECK(sigaction(SIGUSR1, &sa, &old_sa) == 0);

    pthread_barrier_t start_bar;
    pthread_barrier_t end_bar;
    CHECK(pthread_barrier_init(&start_bar, NULL, CHURN_THREADS + CHURN_WAITERS + 1) == 0);
    CHECK(pthread_barrier_init(&end_bar, NULL, CHURN_THREADS + CHURN_WAITERS + 1) == 0);

    pthread_t churn_ths[CHURN_THREADS];
    struct churn_worker_ctx cctx[CHURN_THREADS];
    pthread_attr_t attr;
    CHECK(pthread_attr_init(&attr) == 0);
    CHECK(pthread_attr_setstacksize(&attr, POLL_1024_STACK_SIZE) == 0);
    for (int t = 0; t < CHURN_THREADS; t++) {
        cctx[t].fd = p[0];
        cctx[t].rounds = CHURN_UNBOUNDED_ROUNDS;
        cctx[t].start_bar = &start_bar;
        cctx[t].end_bar = &end_bar;
        CHECK(pthread_create(&churn_ths[t], &attr, trigger_churn_worker, &cctx[t]) == 0);
    }

    pthread_t waiter_ths[CHURN_WAITERS];
    struct unbounded_waiter_ctx wctx[CHURN_WAITERS];
    for (int w = 0; w < CHURN_WAITERS; w++) {
        wctx[w].fd = p[0];
        wctx[w].rounds = CHURN_UNBOUNDED_ROUNDS;
        wctx[w].enter_delay_ms = 5;
        wctx[w].done = 0;
        wctx[w].got_eintr = 0;
        wctx[w].start_bar = &start_bar;
        wctx[w].end_bar = &end_bar;
        CHECK(pthread_create(&waiter_ths[w], &attr, unbounded_waiter_worker, &wctx[w]) == 0);
    }
    CHECK(pthread_attr_destroy(&attr) == 0);

    int hung = 0;
    int late = 0;
    for (int r = 0; r < CHURN_UNBOUNDED_ROUNDS; r++) {
        wait_barrier(&start_bar);
        sleep_ms(CHURN_PARK_DELAY_MS);
        write_byte(p[1], (uint8_t)(0x31 + (r & 0x3f)));
        int all_done = 0;
        for (int s = 0; s < CHURN_LATE_STEPS; s++) {
            all_done = 1;
            for (int w = 0; w < CHURN_WAITERS; w++) {
                if (!__atomic_load_n(&wctx[w].done, __ATOMIC_ACQUIRE)) {
                    all_done = 0;
                    break;
                }
            }
            if (all_done) {
                break;
            }
            sleep_ms(CHURN_WATCHDOG_STEP_MS);
        }
        int was_late[CHURN_WAITERS];
        for (int w = 0; w < CHURN_WAITERS; w++) {
            was_late[w] = !__atomic_load_n(&wctx[w].done, __ATOMIC_ACQUIRE);
        }
        if (!all_done) {
            for (int s = CHURN_LATE_STEPS; s < CHURN_HUNG_STEPS; s++) {
                all_done = 1;
                for (int w = 0; w < CHURN_WAITERS; w++) {
                    if (!__atomic_load_n(&wctx[w].done, __ATOMIC_ACQUIRE)) {
                        all_done = 0;
                        break;
                    }
                }
                if (all_done) {
                    break;
                }
                sleep_ms(CHURN_WATCHDOG_STEP_MS);
            }
        }
        for (int w = 0; w < CHURN_WAITERS; w++) {
            if (!__atomic_load_n(&wctx[w].done, __ATOMIC_ACQUIRE)) {
                hung++;
                for (int k = 0; k < CHURN_SIG_RETRIES && !__atomic_load_n(&wctx[w].done, __ATOMIC_ACQUIRE); k++) {
                    (void)pthread_kill(waiter_ths[w], SIGUSR1);
                    sleep_ms(CHURN_SIG_RETRY_MS);
                }
            } else if (was_late[w]) {
                late++;
            }
            CHECK(__atomic_load_n(&wctx[w].done, __ATOMIC_ACQUIRE) == 1);
        }
        wait_barrier(&end_bar);
        CHECK(drain_nonblocking(p[0]) >= 1);
    }

    for (int w = 0; w < CHURN_WAITERS; w++) {
        CHECK(pthread_join(waiter_ths[w], NULL) == 0);
    }
    for (int t = 0; t < CHURN_THREADS; t++) {
        CHECK(pthread_join(churn_ths[t], NULL) == 0);
    }
    CHECK(pthread_barrier_destroy(&start_bar) == 0);
    CHECK(pthread_barrier_destroy(&end_bar) == 0);
    CHECK(sigaction(SIGUSR1, &old_sa, NULL) == 0);
    CHECK(close(p[0]) == 0);
    CHECK(close(p[1]) == 0);

    *late_out = late;
    printf("event-readiness-probe: case trigger-churn-unbounded hung=%d late=%d/%d\n",
           hung, late, CHURN_UNBOUNDED_ROUNDS * CHURN_WAITERS);
    return hung;
}

struct reg_race_writer_ctx {
    int write_fd;
    int rounds;
    pthread_barrier_t *start_bar;
    pthread_barrier_t *end_bar;
};

static void *reg_race_writer_worker(void *arg) {
    struct reg_race_writer_ctx *ctx = (struct reg_race_writer_ctx *)arg;
    for (int r = 0; r < ctx->rounds; r++) {
        wait_barrier(ctx->start_bar);
        write_byte(ctx->write_fd, (uint8_t)(0x41 + (r & 0x3f)));
        wait_barrier(ctx->end_bar);
    }
    return NULL;
}

static int case_trigger_register_race_guard(int *late_out) {
    int p[2];
    make_nb_pipe(p);

    struct sigaction sa;
    struct sigaction old_sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = fork_poll_sigusr1;
    CHECK(sigaction(SIGUSR1, &sa, &old_sa) == 0);

    pthread_barrier_t start_bar;
    pthread_barrier_t end_bar;
    CHECK(pthread_barrier_init(&start_bar, NULL, 3) == 0);
    CHECK(pthread_barrier_init(&end_bar, NULL, 3) == 0);

    struct reg_race_writer_ctx wr = {
        .write_fd = p[1],
        .rounds = CHURN_GUARD_ROUNDS,
        .start_bar = &start_bar,
        .end_bar = &end_bar,
    };
    struct unbounded_waiter_ctx wt = {
        .fd = p[0],
        .rounds = CHURN_GUARD_ROUNDS,
        .enter_delay_ms = 0,
        .done = 0,
        .got_eintr = 0,
        .start_bar = &start_bar,
        .end_bar = &end_bar,
    };

    pthread_t th_wr;
    pthread_t th_wt;
    CHECK(pthread_create(&th_wr, NULL, reg_race_writer_worker, &wr) == 0);
    CHECK(pthread_create(&th_wt, NULL, unbounded_waiter_worker, &wt) == 0);

    int hung = 0;
    int late = 0;
    for (int r = 0; r < CHURN_GUARD_ROUNDS; r++) {
        wait_barrier(&start_bar);
        for (int s = 0; s < CHURN_LATE_STEPS; s++) {
            if (__atomic_load_n(&wt.done, __ATOMIC_ACQUIRE)) {
                break;
            }
            sleep_ms(CHURN_WATCHDOG_STEP_MS);
        }
        int was_late = !__atomic_load_n(&wt.done, __ATOMIC_ACQUIRE);
        if (was_late) {
            for (int s = CHURN_LATE_STEPS; s < CHURN_HUNG_STEPS; s++) {
                if (__atomic_load_n(&wt.done, __ATOMIC_ACQUIRE)) {
                    break;
                }
                sleep_ms(CHURN_WATCHDOG_STEP_MS);
            }
        }
        if (!__atomic_load_n(&wt.done, __ATOMIC_ACQUIRE)) {
            hung++;
            for (int k = 0; k < CHURN_SIG_RETRIES && !__atomic_load_n(&wt.done, __ATOMIC_ACQUIRE); k++) {
                (void)pthread_kill(th_wt, SIGUSR1);
                sleep_ms(CHURN_SIG_RETRY_MS);
            }
        } else if (was_late) {
            late++;
        }
        CHECK(__atomic_load_n(&wt.done, __ATOMIC_ACQUIRE) == 1);
        wait_barrier(&end_bar);
        CHECK(drain_nonblocking(p[0]) >= 1);
    }

    CHECK(pthread_join(th_wr, NULL) == 0);
    CHECK(pthread_join(th_wt, NULL) == 0);
    CHECK(pthread_barrier_destroy(&start_bar) == 0);
    CHECK(pthread_barrier_destroy(&end_bar) == 0);
    CHECK(sigaction(SIGUSR1, &old_sa, NULL) == 0);
    CHECK(close(p[0]) == 0);
    CHECK(close(p[1]) == 0);

    *late_out = late;
    printf("event-readiness-probe: case trigger-register-race hung=%d late=%d/%d\n",
           hung, late, CHURN_GUARD_ROUNDS);
    return hung;
}

struct poll_1024_ctx {
    int fd;
    volatile int ready;
    volatile int ok;
    volatile int emfile;
    volatile int timeout;
    volatile int other;
};

static void *poll_1024_worker(void *arg) {
    struct poll_1024_ctx *ctx = (struct poll_1024_ctx *)arg;
    __atomic_fetch_add(&ctx->ready, 1, __ATOMIC_ACQ_REL);
    struct pollfd pfd = { .fd = ctx->fd, .events = POLLIN, .revents = 0 };
    int rc = poll(&pfd, 1, POLL_1024_TIMEOUT_MS);
    if (rc == 1 && (pfd.revents & POLLIN) != 0) {
        __atomic_fetch_add(&ctx->ok, 1, __ATOMIC_RELAXED);
    } else if (rc == 0) {
        __atomic_fetch_add(&ctx->timeout, 1, __ATOMIC_RELAXED);
    } else if (rc < 0 && errno == EMFILE) {
        __atomic_fetch_add(&ctx->emfile, 1, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&ctx->other, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}

static int case_trigger_poll_1024(int *ok_out, int *timeout_out, int64_t *elapsed_out) {
    int p[2];
    make_nb_pipe(p);

    struct poll_1024_ctx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.fd = p[0];

    pthread_t *ths = calloc(POLL_1024_THREADS, sizeof *ths);
    CHECK(ths != NULL);
    pthread_attr_t attr;
    CHECK(pthread_attr_init(&attr) == 0);
    CHECK(pthread_attr_setstacksize(&attr, POLL_1024_STACK_SIZE) == 0);

    int spawned = 0;
    for (int i = 0; i < POLL_1024_THREADS; i++) {
        if (pthread_create(&ths[i], &attr, poll_1024_worker, &ctx) == 0) {
            spawned++;
        } else {
            break;
        }
    }
    CHECK(pthread_attr_destroy(&attr) == 0);

    for (int s = 0; s < POLL_1024_READY_WAIT_STEPS; s++) {
        if (__atomic_load_n(&ctx.ready, __ATOMIC_ACQUIRE) >= spawned) {
            break;
        }
        sleep_ms(POLL_1024_READY_STEP_MS);
    }
    sleep_ms(100);

    int64_t t0 = monotonic_ms();
    write_byte(p[1], 0x55);
    for (int i = 0; i < spawned; i++) {
        CHECK(pthread_join(ths[i], NULL) == 0);
    }
    int64_t elapsed_ms = monotonic_ms() - t0;

    CHECK(drain_nonblocking(p[0]) >= 1);
    free(ths);
    CHECK(close(p[0]) == 0);
    CHECK(close(p[1]) == 0);

    int ok = __atomic_load_n(&ctx.ok, __ATOMIC_ACQUIRE);
    int emfile = __atomic_load_n(&ctx.emfile, __ATOMIC_ACQUIRE);
    int timeout = __atomic_load_n(&ctx.timeout, __ATOMIC_ACQUIRE);
    int other = __atomic_load_n(&ctx.other, __ATOMIC_ACQUIRE);
    *ok_out = ok;
    *timeout_out = timeout;
    *elapsed_out = elapsed_ms;

    printf("event-readiness-probe: case trigger-poll-1024 spawned=%d ok=%d emfile=%d timeout=%d other=%d elapsed_ms=%lld\n",
           spawned, ok, emfile, timeout, other, (long long)elapsed_ms);
    return (spawned == POLL_1024_THREADS && ok == POLL_1024_THREADS && emfile == 0 && timeout == 0 && other == 0) ? 0 : 1;
}

static int run_trigger_churn_mode(void) {
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    printf("event-readiness-probe: trigger-churn cpus=%ld\n", cpus);
    if (cpus < 2) {
        printf("event-readiness-probe: FAIL trigger-churn cpus=%ld needs >= 2 CPUs\n", cpus);
        return 1;
    }

    int bounded_late = 0;
    int unbounded_late = 0;
    int guard_late = 0;
    int bounded_lost = case_trigger_churn_bounded(&bounded_late);
    int unbounded_hung = case_trigger_churn_unbounded(&unbounded_late);
    int guard_hung = case_trigger_register_race_guard(&guard_late);
    int poll1024_ok = 0;
    int poll1024_timeout = 0;
    int64_t poll1024_ms = 0;
    int poll1024_fail = case_trigger_poll_1024(&poll1024_ok, &poll1024_timeout, &poll1024_ms);

    if (bounded_lost == 0 && unbounded_hung == 0 && guard_hung == 0 && poll1024_fail == 0) {
        printf("event-readiness-probe: PASS trigger-churn cpus=%ld bounded_lost=0 bounded_late=%d unbounded_hung=0 unbounded_late=%d guard_hung=0 guard_late=%d poll1024_ok=%d poll1024_timeout=0 poll1024_ms=%lld\n",
               cpus, bounded_late, unbounded_late, guard_late, poll1024_ok, (long long)poll1024_ms);
        return 0;
    }
    printf("event-readiness-probe: FAIL trigger-churn cpus=%ld bounded_lost=%d bounded_late=%d unbounded_hung=%d unbounded_late=%d guard_hung=%d guard_late=%d poll1024_ok=%d poll1024_timeout=%d poll1024_ms=%lld\n",
           cpus, bounded_lost, bounded_late, unbounded_hung, unbounded_late, guard_hung, guard_late, poll1024_ok, poll1024_timeout, (long long)poll1024_ms);
    return 1;
}

struct dup_writer_ctx {
    int fd;
    int delay_ms;
    uint8_t byte;
};

static void *dup_delayed_writer(void *arg) {
    struct dup_writer_ctx *ctx = (struct dup_writer_ctx *)arg;
    sleep_ms(ctx->delay_ms);
    write_byte(ctx->fd, ctx->byte);
    return NULL;
}

static int case_same_batch_duplicate_id(void) {
    int s1 = 0;
    int s2 = 0;
    int s3 = 0;
    int s4 = 0;
    int s5 = 0;

    char sock_path[96];
    int path_len = snprintf(sock_path, sizeof sock_path, "/tmp/er-k37-%d.sock", (int)getpid());
    CHECK(path_len > 0 && (size_t)path_len < sizeof sock_path);
    (void)unlink(sock_path);

    int lsn = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(lsn >= 0);
    set_nb_cloexec(lsn);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    CHECK((size_t)path_len < sizeof addr.sun_path);
    memcpy(addr.sun_path, sock_path, (size_t)path_len + 1);
    CHECK(bind(lsn, (struct sockaddr *)&addr, sizeof addr) == 0);
    CHECK(listen(lsn, 8) == 0);

    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0);
    struct epoll_event reg = {0};
    reg.events = EPOLLIN;
    reg.data.u64 = 0x3701ULL;
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, lsn, &reg) == 0);

    for (int r = 0; r < DUP_BATCH_ROUNDS; r++) {
        int c1 = socket(AF_UNIX, SOCK_STREAM, 0);
        int c2 = socket(AF_UNIX, SOCK_STREAM, 0);
        CHECK(c1 >= 0 && c2 >= 0);
        set_nb_cloexec(c1);
        set_nb_cloexec(c2);
        int rc1 = connect(c1, (struct sockaddr *)&addr, sizeof addr);
        CHECK(rc1 == 0 || errno == EINPROGRESS || errno == EAGAIN);
        int rc2 = connect(c2, (struct sockaddr *)&addr, sizeof addr);
        CHECK(rc2 == 0 || errno == EINPROGRESS || errno == EAGAIN);
        sleep_ms(DUP_BATCH_CONNECT_DELAY_MS);

        int acc[2] = { -1, -1 };
        int accepted = 0;
        for (int attempt = 0; attempt < DUP_BATCH_EPOLL_ATTEMPTS && accepted < 2; attempt++) {
            struct epoll_event evs[8];
            int n = epoll_wait(ep, evs, 8, EPOLL_WAIT_MS);
            CHECK(n >= 0);
            if (n == 0) {
                break;
            }
            for (int i = 0; i < n && accepted < 2; i++) {
                if ((evs[i].events & EPOLLIN) != 0 && evs[i].data.u64 == 0x3701ULL) {
                    int a = accept(lsn, NULL, NULL);
                    if (a >= 0) {
                        acc[accepted++] = a;
                    }
                }
            }
        }
        if (accepted != 2) {
            s1++;
        }
        for (int i = 0; i < accepted; i++) {
            CHECK(close(acc[i]) == 0);
        }
        for (int drain = 0; drain < DUP_BATCH_DRAIN_LIMIT; drain++) {
            int extra = accept(lsn, NULL, NULL);
            if (extra < 0) {
                break;
            }
            CHECK(close(extra) == 0);
        }
        (void)count_epoll_events(ep, 0);
        CHECK(close(c1) == 0);
        CHECK(close(c2) == 0);
    }

    CHECK(close(ep) == 0);
    CHECK(close(lsn) == 0);
    (void)unlink(sock_path);

    for (int r = 0; r < DUP_BATCH_ROUNDS; r++) {
        int p[2];
        make_nb_pipe(p);
        write_byte(p[1], 0x11);
        struct pollfd pfds[2] = {
            { .fd = p[0], .events = POLLIN, .revents = 0 },
            { .fd = p[0], .events = POLLIN, .revents = 0 },
        };
        int rc = poll(pfds, 2, DUP_BATCH_POLL_MS);
        if (rc != 2 || (pfds[0].revents & POLLIN) == 0 || (pfds[1].revents & POLLIN) == 0) {
            s2++;
        }
        CHECK(close(p[0]) == 0 && close(p[1]) == 0);
    }

    for (int r = 0; r < DUP_BATCH_ROUNDS; r++) {
        int sv[2];
        CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        set_nb_cloexec(sv[0]);
        set_nb_cloexec(sv[1]);
        write_byte(sv[1], 0x22);
        struct pollfd pfds[2] = {
            { .fd = sv[0], .events = POLLIN, .revents = 0 },
            { .fd = sv[0], .events = POLLOUT, .revents = 0 },
        };
        int rc = poll(pfds, 2, DUP_BATCH_POLL_MS);
        if (rc != 2 || pfds[0].revents != POLLIN || pfds[1].revents != POLLOUT) {
            s3++;
        }
        CHECK(close(sv[0]) == 0 && close(sv[1]) == 0);
    }

    for (int r = 0; r < DUP_BATCH_ROUNDS; r++) {
        int p[2];
        make_nb_pipe(p);
        struct dup_writer_ctx wctx = {
            .fd = p[1],
            .delay_ms = DUP_BATCH_WRITE_DELAY_MS,
            .byte = 0x33,
        };
        pthread_t th;
        CHECK(pthread_create(&th, NULL, dup_delayed_writer, &wctx) == 0);
        struct pollfd pfds[2] = {
            { .fd = p[0], .events = POLLIN, .revents = 0 },
            { .fd = p[0], .events = POLLIN, .revents = 0 },
        };
        int rc = poll(pfds, 2, DUP_BATCH_BLOCK_WAIT_MS);
        CHECK(pthread_join(th, NULL) == 0);
        if (rc != 2 || (pfds[0].revents & POLLIN) == 0 || (pfds[1].revents & POLLIN) == 0) {
            s4++;
        }
        CHECK(close(p[0]) == 0 && close(p[1]) == 0);
    }

    for (int r = 0; r < DUP_BATCH_ROUNDS; r++) {
        int p[2];
        make_nb_pipe(p);
        struct dup_writer_ctx wctx = {
            .fd = p[1],
            .delay_ms = DUP_BATCH_WRITE_DELAY_MS,
            .byte = 0x44,
        };
        pthread_t th;
        CHECK(pthread_create(&th, NULL, dup_delayed_writer, &wctx) == 0);
        struct pollfd pfds[2] = {
            { .fd = p[0], .events = POLLIN, .revents = 0 },
            { .fd = p[0], .events = 0, .revents = 0 },
        };
        int rc = poll(pfds, 2, DUP_BATCH_BLOCK_WAIT_MS);
        CHECK(pthread_join(th, NULL) == 0);
        if (rc != 1 || (pfds[0].revents & POLLIN) == 0 || pfds[1].revents != 0) {
            s5++;
        }
        CHECK(close(p[0]) == 0 && close(p[1]) == 0);
    }

    int failed = s1 + s2 + s3 + s4 + s5;
    printf("event-readiness-probe: case same-batch-duplicate-id failed=%d/%d (s1=%d/%d s2=%d/%d s3=%d/%d s4=%d/%d s5=%d/%d)\n",
           failed, DUP_BATCH_TOTAL,
           s1, DUP_BATCH_ROUNDS,
           s2, DUP_BATCH_ROUNDS,
           s3, DUP_BATCH_ROUNDS,
           s4, DUP_BATCH_ROUNDS,
           s5, DUP_BATCH_ROUNDS);
    return failed;
}

static int check_always_ready(const char *path, int create) {
    int flags = O_RDWR | O_CLOEXEC;
    if (create) {
        flags |= O_CREAT | O_EXCL;
    }
    int fd = open(path, flags, 0600);
    if (fd < 0) {
        printf("event-readiness-probe: open %s failed errno=%d\n", path, errno);
        return 1;
    }
    if (create) {
        CHECK(unlink(path) == 0);
    }

    struct pollfd pfd = { .fd = fd, .events = POLLIN | POLLOUT };
    int ready = poll(&pfd, 1, IDLE_POLL_MS);
    int poll_err = ready < 0 ? errno : 0;
    fd_set readable;
    fd_set writable;
    FD_ZERO(&readable);
    FD_ZERO(&writable);
    FD_SET(fd, &readable);
    FD_SET(fd, &writable);
    struct timeval idle = { .tv_usec = IDLE_POLL_MS * 1000 };
    int selected = select(fd + 1, &readable, &writable, NULL, &idle);
    int select_ok = selected > 0 && FD_ISSET(fd, &readable) && FD_ISSET(fd, &writable);
    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0);
    struct epoll_event ev = { .events = EPOLLIN | EPOLLOUT };
    int add = epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
    int add_err = add < 0 ? errno : 0;
    CHECK(close(ep) == 0);
    CHECK(close(fd) == 0);
    printf("event-readiness-probe: %s poll=%d errno=%d bits=%#x select=%d add=%d errno=%d\n",
           path, ready, poll_err, pfd.revents, select_ok, add, add_err);
    return ready != 1 || pfd.revents != pfd.events || !select_ok || add != -1 || add_err != EPERM;
}

static int run_always_ready_mode(void) {
    int failed = check_always_ready("/dev/null", 0);
    failed += check_always_ready("/dev/zero", 0);
#ifdef __redox__
    failed += check_always_ready("/scheme/logging/event-readiness-probe", 1);
#endif
    printf("event-readiness-probe: %s always-ready failed=%d\n", failed ? "FAIL" : "PASS", failed);
    return failed != 0;
}

static int run_display_vblank_mode(void) {
    int c9 = case_display_vblank_poll_guard();
    int c10 = case_display_subscribe_steals_post();
    if (c9 == 0 && c10 == 0) {
        printf("event-readiness-probe: PASS display-vblank c9=0 c10=0\n");
        return 0;
    }
    printf("event-readiness-probe: FAIL display-vblank c9=%d c10=%d\n", c9, c10);
    return 1;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGALRM, timed_out);
    alarm(ALARM_SECONDS);

    if (argc == 2 && strcmp(argv[1], "--always-ready") == 0) {
        return run_always_ready_mode();
    }
    if (argc == 2 && strcmp(argv[1], "--display-flip") == 0) {
#ifdef __redox__
        return run_display_flip_mode();
#else
        printf("event-readiness-probe: PASS display-flip skipped (host)\n");
        return 0;
#endif
    }
    if (argc == 2 && strcmp(argv[1], "--display-vblank") == 0) {
        return run_display_vblank_mode();
    }
    if (argc == 2 && strcmp(argv[1], "--trigger-churn") == 0) {
        return run_trigger_churn_mode();
    }
    CHECK(argc == 1);

    int c1 = case_epoll_poll_drained_pipe();
    int c2 = case_poll_unsubscribe_retrigger();
    int c3 = case_poll_stale_across_fds();
    int c4 = case_epoll_drained_without_poll();
    int c4s = case_epoll_drained_uds_stream();
    int c4d = case_epoll_drained_uds_dgram();
    int c4e = case_epoll_drained_eventfd();
    int c4t = case_epoll_drained_timerfd();
    int c5 = case_poll_subscribe_retrigger();
    int c6 = case_epoll_arm_only_still_reported();
    int c7 = case_poll_regular_file();
    int c8 = case_pty_subscribe_steals_post();
    int c9 = 0;
    int c10 = 0;
    int c11 = case_tcp_subscribe_steals_post();
    int c12_hung = 0;
    int c12_missed = case_fork_shared_poll_queue(&c12_hung);
    int c13 = case_poll_zero_then_infinite();
    int c14 = case_epoll_mod_updates_data();
    int c15 = case_same_batch_duplicate_id();

    int extra_events = c2 + c5;
    int stale = c1 + c4 + c4s + c4d + c4e + c4t;

    if (extra_events == 0 && stale == 0 && c3 == 0 && c6 == 0 && c7 == 0 && c8 == 0 && c9 == 0 && c10 == 0 && c11 == 0 && c12_missed == 0 && c12_hung == 0 && c13 == 0 && c14 == 0 && c15 == 0) {
        printf("event-readiness-probe: PASS extra_events=0 stale=0 c3=0 c6=0 c7=0 c8=0 c9=0 c10=0 c11=0 c12_missed=0 c12_hung=0 c13=0 c14=0 c15=0 (c1=0 c2=0 c3=0 c4=0 c4s=0 c4d=0 c4e=0 c4t=0 c5=0 c6=0 c7=0 c8=0 c9=0 c10=0 c11=0 c12_missed=0 c12_hung=0 c13=0 c14=0 c15=0)\n");
        return 0;
    }
    printf("event-readiness-probe: FAIL extra_events=%d stale=%d c3=%d c6=%d c7=%d c8=%d c9=%d c10=%d c11=%d c12_missed=%d c12_hung=%d c13=%d c14=%d c15=%d (c1=%d c2=%d c3=%d c4=%d c4s=%d c4d=%d c4e=%d c4t=%d c5=%d c6=%d c7=%d c8=%d c9=%d c10=%d c11=%d c12_missed=%d c12_hung=%d c13=%d c14=%d c15=%d)\n",
           extra_events, stale, c3, c6, c7, c8, c9, c10, c11, c12_missed, c12_hung, c13, c14, c15,
           c1, c2, c3, c4, c4s, c4d, c4e, c4t, c5, c6, c7, c8, c9, c10, c11, c12_missed, c12_hung, c13, c14, c15);
    return 1;
}
