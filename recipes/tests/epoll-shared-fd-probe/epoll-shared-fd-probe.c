#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifdef __redox__
extern intptr_t redox_fpath_v1(size_t fd, void *buf, size_t len);
#endif

enum {
    ROUNDS = 10,
    ROUND_TIMEOUT_MS = 500,
    POLL_GUARD_EXTRA_MS = 200,
    STALE_EPOLL_WAIT_MS = 100,
    SETTLE_MS = 30,
    MAX_FPATH_BUF = 256,
    MAX_DRAIN_ITERS = 64,
    MAX_EPOLL_FLUSH_ITERS = 64,
    MAX_EINTR_RETRIES = 16,
    PAYLOAD_BYTES = 8
};

struct read_state {
    pthread_mutex_t mutex;
    pthread_cond_t reader_cond;
    int reader_count;
    uint32_t read_serial;
    int fd;
    int last_read_bytes;
};

static void sleep_ms(int ms) {
    assert(ms >= 0);
    struct timespec req;
    req.tv_sec = ms / 1000;
    req.tv_nsec = (long)(ms % 1000) * 1000000L;
    for (int i = 0; i < MAX_EINTR_RETRIES; i++) {
        if (nanosleep(&req, &req) == 0 || errno != EINTR) {
            break;
        }
    }
}

static struct timespec monotonic_deadline_ms(int timeout_ms) {
    assert(timeout_ms >= 0);
    struct timespec ts;
    int rc = clock_gettime(CLOCK_MONOTONIC, &ts);
    assert(rc == 0);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    return ts;
}

static void read_state_init(struct read_state *st, int fd) {
    assert(st != NULL);
    assert(fd >= 0);
    int rc = pthread_mutex_init(&st->mutex, NULL);
    assert(rc == 0);
    pthread_condattr_t attr;
    rc = pthread_condattr_init(&attr);
    assert(rc == 0);
    rc = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    assert(rc == 0);
    rc = pthread_cond_init(&st->reader_cond, &attr);
    assert(rc == 0);
    rc = pthread_condattr_destroy(&attr);
    assert(rc == 0);
    st->reader_count = 0;
    st->read_serial = 0;
    st->fd = fd;
    st->last_read_bytes = 0;
}

static void read_state_reset(struct read_state *st) {
    assert(st != NULL);
    int rc = pthread_mutex_lock(&st->mutex);
    assert(rc == 0);
    st->reader_count = 0;
    st->read_serial = 0;
    st->last_read_bytes = 0;
    rc = pthread_mutex_unlock(&st->mutex);
    assert(rc == 0);
}

static void read_state_destroy(struct read_state *st) {
    assert(st != NULL);
    (void)pthread_cond_destroy(&st->reader_cond);
    (void)pthread_mutex_destroy(&st->mutex);
}

static void prepare_read(struct read_state *st) {
    int rc = pthread_mutex_lock(&st->mutex);
    assert(rc == 0);
    st->reader_count += 1;
    rc = pthread_mutex_unlock(&st->mutex);
    assert(rc == 0);
}

static void cancel_read(struct read_state *st) {
    int rc = pthread_mutex_lock(&st->mutex);
    assert(rc == 0);
    if (st->reader_count > 0) {
        st->reader_count -= 1;
        if (st->reader_count == 0) {
            st->read_serial += 1;
            (void)pthread_cond_broadcast(&st->reader_cond);
        }
    }
    rc = pthread_mutex_unlock(&st->mutex);
    assert(rc == 0);
}

static int read_events_timed(struct read_state *st, int timeout_ms) {
    int rc = pthread_mutex_lock(&st->mutex);
    assert(rc == 0);
    assert(st->reader_count > 0);
    st->reader_count -= 1;
    if (st->reader_count == 0) {
        unsigned char buf[64];
        ssize_t got = -1;
        for (int i = 0; i < MAX_EINTR_RETRIES; i++) {
            got = recv(st->fd, buf, sizeof(buf), MSG_DONTWAIT);
            if (got >= 0 || errno != EINTR) {
                break;
            }
        }
        st->last_read_bytes = (got > 0) ? (int)got : 0;
        st->read_serial += 1;
        (void)pthread_cond_broadcast(&st->reader_cond);
        rc = pthread_mutex_unlock(&st->mutex);
        assert(rc == 0);
        return 0;
    }

    uint32_t serial = st->read_serial;
    struct timespec deadline = monotonic_deadline_ms(timeout_ms);
    int timed_out = 0;
    while (st->read_serial == serial) {
        int wrc = pthread_cond_timedwait(&st->reader_cond, &st->mutex, &deadline);
        if (wrc == ETIMEDOUT) {
            timed_out = 1;
            break;
        }
        assert(wrc == 0);
    }
    rc = pthread_mutex_unlock(&st->mutex);
    assert(rc == 0);
    return timed_out;
}

static int write_all_exact(int fd, const unsigned char *data, size_t len) {
    size_t off = 0;
    for (int i = 0; i < MAX_EINTR_RETRIES && off < len; i++) {
        ssize_t n = send(fd, data + off, len - off, MSG_DONTWAIT);
        if (n > 0) {
            off += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return -1;
        }
    }
    return (off == len) ? 0 : -1;
}

static int drain_socket_exact(int fd, size_t expected_min) {
    size_t total = 0;
    unsigned char buf[64];
    for (int i = 0; i < MAX_DRAIN_ITERS; i++) {
        ssize_t n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n > 0) {
            total += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (total >= expected_min) {
                return (int)total;
            }
            sleep_ms(5);
            continue;
        }
        return -1;
    }
    return (total >= expected_min) ? (int)total : -1;
}

static void flush_epoll(int epfd) {
    struct epoll_event ev;
    for (int i = 0; i < MAX_EPOLL_FLUSH_ITERS; i++) {
        int n = epoll_wait(epfd, &ev, 1, 0);
        if (n <= 0) {
            break;
        }
    }
}

static int wait_poll_in(int fd, int timeout_ms) {
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    for (int i = 0; i < MAX_EINTR_RETRIES; i++) {
        int rc = poll(&pfd, 1, timeout_ms);
        if (rc >= 0) {
            return (rc > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR))) ? 1 : 0;
        }
        if (errno != EINTR) {
            return -1;
        }
    }
    return -1;
}

static int wait_epoll_in(int epfd, int timeout_ms) {
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    for (int i = 0; i < MAX_EINTR_RETRIES; i++) {
        int rc = epoll_wait(epfd, &ev, 1, timeout_ms);
        if (rc >= 0) {
            return (rc > 0 && (ev.events & (EPOLLIN | EPOLLHUP | EPOLLERR))) ? 1 : 0;
        }
        if (errno != EINTR) {
            return -1;
        }
    }
    return -1;
}

struct stale_ctx {
    struct read_state *st;
    int client_fd;
    int epfd;
    atomic_int b_entering_poll;
    atomic_int a_done;
    int a_saw_epollin;
    int a_hung;
    int b_poll_rc;
};

static void *stale_thread_b(void *arg) {
    struct stale_ctx *ctx = (struct stale_ctx *)arg;
    prepare_read(ctx->st);
    atomic_store(&ctx->b_entering_poll, 1);
    ctx->b_poll_rc = wait_poll_in(ctx->client_fd, ROUND_TIMEOUT_MS + POLL_GUARD_EXTRA_MS);
    cancel_read(ctx->st);
    return NULL;
}

static void *stale_thread_a(void *arg) {
    struct stale_ctx *ctx = (struct stale_ctx *)arg;
    prepare_read(ctx->st);
    int ready = wait_epoll_in(ctx->epfd, STALE_EPOLL_WAIT_MS);
    if (ready > 0) {
        ctx->a_saw_epollin = 1;
        ctx->a_hung = read_events_timed(ctx->st, ROUND_TIMEOUT_MS);
    } else {
        ctx->a_saw_epollin = 0;
        ctx->a_hung = 0;
        cancel_read(ctx->st);
    }
    atomic_store(&ctx->a_done, 1);
    return NULL;
}

struct data_ctx {
    struct read_state *st;
    int client_fd;
    int epfd;
    int prefill;
    atomic_int a_ready;
    atomic_int b_prepared;
    atomic_int b_go_poll;
    atomic_int b_ready;
    int a_woke;
    int b_woke;
    int a_hung;
    int b_hung;
};

static void *data_thread_a(void *arg) {
    struct data_ctx *ctx = (struct data_ctx *)arg;
    prepare_read(ctx->st);
    atomic_store(&ctx->a_ready, 1);
    int ready = wait_epoll_in(ctx->epfd, ROUND_TIMEOUT_MS);
    if (ready > 0) {
        ctx->a_woke = 1;
        ctx->a_hung = read_events_timed(ctx->st, ROUND_TIMEOUT_MS);
    } else {
        ctx->a_woke = 0;
        ctx->a_hung = 1;
        cancel_read(ctx->st);
    }
    return NULL;
}

static void *data_thread_b(void *arg) {
    struct data_ctx *ctx = (struct data_ctx *)arg;
    prepare_read(ctx->st);
    atomic_store(&ctx->b_prepared, 1);
    if (ctx->prefill) {
        for (int i = 0; i < MAX_DRAIN_ITERS && !atomic_load(&ctx->b_go_poll); i++) {
            sleep_ms(5);
        }
        assert(atomic_load(&ctx->b_go_poll) == 1);
    }
    atomic_store(&ctx->b_ready, 1);
    int ready = wait_poll_in(ctx->client_fd, ROUND_TIMEOUT_MS);
    if (ready > 0) {
        ctx->b_woke = 1;
        ctx->b_hung = read_events_timed(ctx->st, ROUND_TIMEOUT_MS);
    } else {
        ctx->b_woke = 0;
        ctx->b_hung = 1;
        cancel_read(ctx->st);
    }
    return NULL;
}

static void run_stale_case(
    int server_fd,
    int client_fd,
    int epfd,
    struct read_state *st,
    int *out_stale_epollin,
    int *out_stale_hangs
) {
    const unsigned char payload[PAYLOAD_BYTES] = {1, 2, 3, 4, 5, 6, 7, 8};
    const unsigned char wake_byte[1] = {0x5a};
    int stale_epollin = 0;
    int stale_hangs = 0;

    for (int round = 0; round < ROUNDS; round++) {
        read_state_reset(st);
        (void)drain_socket_exact(client_fd, 0);
        flush_epoll(epfd);

        int wrc = write_all_exact(server_fd, payload, sizeof(payload));
        assert(wrc == 0);
        int drained = drain_socket_exact(client_fd, sizeof(payload));
        assert(drained == (int)sizeof(payload));

        struct stale_ctx ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.st = st;
        ctx.client_fd = client_fd;
        ctx.epfd = epfd;
        atomic_init(&ctx.b_entering_poll, 0);
        atomic_init(&ctx.a_done, 0);

        pthread_t tb;
        pthread_t ta;
        int rc = pthread_create(&tb, NULL, stale_thread_b, &ctx);
        assert(rc == 0);
        for (int i = 0; i < MAX_DRAIN_ITERS && !atomic_load(&ctx.b_entering_poll); i++) {
            sleep_ms(2);
        }
        assert(atomic_load(&ctx.b_entering_poll) == 1);
        sleep_ms(SETTLE_MS);

        rc = pthread_create(&ta, NULL, stale_thread_a, &ctx);
        assert(rc == 0);
        rc = pthread_join(ta, NULL);
        assert(rc == 0);

        (void)write_all_exact(server_fd, wake_byte, sizeof(wake_byte));
        rc = pthread_join(tb, NULL);
        assert(rc == 0);
        (void)drain_socket_exact(client_fd, 0);
        flush_epoll(epfd);

        if (ctx.a_saw_epollin) {
            stale_epollin += 1;
        }
        if (ctx.a_hung) {
            stale_hangs += 1;
        }
    }

    *out_stale_epollin = stale_epollin;
    *out_stale_hangs = stale_hangs;
}

static void run_data_case(
    int server_fd,
    int client_fd,
    int epfd,
    struct read_state *st,
    int prefill,
    int *out_hangs,
    int *out_epoll_missed,
    int *out_poll_missed
) {
    const unsigned char payload[PAYLOAD_BYTES] = {9, 10, 11, 12, 13, 14, 15, 16};
    int hangs = 0;
    int epoll_missed = 0;
    int poll_missed = 0;

    for (int round = 0; round < ROUNDS; round++) {
        read_state_reset(st);
        (void)drain_socket_exact(client_fd, 0);
        flush_epoll(epfd);

        struct data_ctx ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.st = st;
        ctx.client_fd = client_fd;
        ctx.epfd = epfd;
        ctx.prefill = prefill;
        atomic_init(&ctx.a_ready, 0);
        atomic_init(&ctx.b_prepared, 0);
        atomic_init(&ctx.b_go_poll, 0);
        atomic_init(&ctx.b_ready, 0);

        pthread_t ta;
        pthread_t tb;
        int rc = pthread_create(&ta, NULL, data_thread_a, &ctx);
        assert(rc == 0);
        rc = pthread_create(&tb, NULL, data_thread_b, &ctx);
        assert(rc == 0);
        for (int i = 0; i < MAX_DRAIN_ITERS && !atomic_load(&ctx.a_ready); i++) {
            sleep_ms(2);
        }
        assert(atomic_load(&ctx.a_ready) == 1);
        for (int i = 0; i < MAX_DRAIN_ITERS && !atomic_load(&ctx.b_prepared); i++) {
            sleep_ms(2);
        }
        assert(atomic_load(&ctx.b_prepared) == 1);

        if (prefill) {
            sleep_ms(SETTLE_MS);
            int wrc = write_all_exact(server_fd, payload, sizeof(payload));
            assert(wrc == 0);
            sleep_ms(SETTLE_MS);
            atomic_store(&ctx.b_go_poll, 1);
        } else {
            for (int i = 0; i < MAX_DRAIN_ITERS && !atomic_load(&ctx.b_ready); i++) {
                sleep_ms(2);
            }
            assert(atomic_load(&ctx.b_ready) == 1);
            sleep_ms(SETTLE_MS);
            int wrc = write_all_exact(server_fd, payload, sizeof(payload));
            assert(wrc == 0);
        }

        rc = pthread_join(ta, NULL);
        assert(rc == 0);
        rc = pthread_join(tb, NULL);
        assert(rc == 0);
        (void)drain_socket_exact(client_fd, 0);
        flush_epoll(epfd);

        if (!ctx.a_woke) {
            epoll_missed += 1;
        }
        if (!ctx.b_woke) {
            poll_missed += 1;
        }
        if (!ctx.a_woke || !ctx.b_woke || ctx.a_hung || ctx.b_hung || st->last_read_bytes != PAYLOAD_BYTES) {
            hangs += 1;
        }
    }

    *out_hangs = hangs;
    *out_epoll_missed = epoll_missed;
    *out_poll_missed = poll_missed;
}

int main(void) {
    int sv[2] = {-1, -1};
    int rc = socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv);
    if (rc != 0) {
        fprintf(stderr, "FAIL epoll-shared-fd socketpair errno=%d\n", errno);
        return 2;
    }
    int server_fd = sv[0];
    int client_fd = sv[1];

    char fpath[MAX_FPATH_BUF];
#ifdef __redox__
    intptr_t fn = redox_fpath_v1((size_t)client_fd, fpath, sizeof(fpath) - 1);
    if (fn <= 0 || (size_t)fn >= sizeof(fpath)) {
        fprintf(stderr, "FAIL epoll-shared-fd fpath_err=%ld\n", (long)fn);
        close(server_fd);
        close(client_fd);
        return 2;
    }
    fpath[fn] = '\0';
    if (strncmp(fpath, "/scheme/uds_stream/", 19) != 0) {
        fprintf(stderr, "FAIL epoll-shared-fd unexpected_fpath=%s\n", fpath);
        close(server_fd);
        close(client_fd);
        return 2;
    }
#else
    snprintf(fpath, sizeof(fpath), "host-unix-stream");
#endif

    int epfd = epoll_create1(EPOLL_CLOEXEC);
    if (epfd < 0) {
        fprintf(stderr, "FAIL epoll-shared-fd epoll_create1 errno=%d\n", errno);
        close(server_fd);
        close(client_fd);
        return 2;
    }
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.fd = client_fd;
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, client_fd, &ev) != 0) {
        fprintf(stderr, "FAIL epoll-shared-fd epoll_ctl errno=%d\n", errno);
        close(epfd);
        close(server_fd);
        close(client_fd);
        return 2;
    }

    struct read_state st;
    read_state_init(&st, client_fd);

    printf("FPATH client_fd=%s\n", fpath);
    printf("WAITS thread_a=epoll_wait thread_b=poll\n");
    fflush(stdout);

    int stale_epollin = 0;
    int stale_hangs = 0;
    run_stale_case(server_fd, client_fd, epfd, &st, &stale_epollin, &stale_hangs);
    printf(
        "CASE stale_epollin rounds=%d round_timeout_ms=%d stale_epollin=%d hangs=%d\n",
        ROUNDS,
        ROUND_TIMEOUT_MS,
        stale_epollin,
        stale_hangs
    );
    fflush(stdout);

    int data_conc_hangs = 0;
    int data_conc_epoll_missed = 0;
    int data_conc_poll_missed = 0;
    run_data_case(
        server_fd,
        client_fd,
        epfd,
        &st,
        0,
        &data_conc_hangs,
        &data_conc_epoll_missed,
        &data_conc_poll_missed
    );
    printf(
        "CASE data_concurrent rounds=%d round_timeout_ms=%d hangs=%d epoll_missed=%d poll_missed=%d\n",
        ROUNDS,
        ROUND_TIMEOUT_MS,
        data_conc_hangs,
        data_conc_epoll_missed,
        data_conc_poll_missed
    );
    fflush(stdout);

    int data_pre_hangs = 0;
    int data_pre_epoll_missed = 0;
    int data_pre_poll_missed = 0;
    run_data_case(
        server_fd,
        client_fd,
        epfd,
        &st,
        1,
        &data_pre_hangs,
        &data_pre_epoll_missed,
        &data_pre_poll_missed
    );
    printf(
        "CASE data_prefilled rounds=%d round_timeout_ms=%d hangs=%d epoll_missed=%d poll_missed=%d\n",
        ROUNDS,
        ROUND_TIMEOUT_MS,
        data_pre_hangs,
        data_pre_epoll_missed,
        data_pre_poll_missed
    );
    fflush(stdout);

    read_state_destroy(&st);
    close(epfd);
    close(server_fd);
    close(client_fd);

    int total_hangs = stale_hangs + data_conc_hangs + data_pre_hangs;
    int total_epoll_missed = data_conc_epoll_missed + data_pre_epoll_missed;
    int total_poll_missed = data_conc_poll_missed + data_pre_poll_missed;
    int ok = (stale_epollin == 0 && total_hangs == 0 && total_epoll_missed == 0 && total_poll_missed == 0);
    printf(
        "%s epoll-shared-fd rounds=%d round_timeout_ms=%d stale_epollin=%d stale_hangs=%d data_conc_hangs=%d data_pre_hangs=%d epoll_missed=%d poll_missed=%d thread_a=epoll_wait thread_b=poll fpath=%s\n",
        ok ? "PASS" : "FAIL",
        ROUNDS,
        ROUND_TIMEOUT_MS,
        stale_epollin,
        stale_hangs,
        data_conc_hangs,
        data_pre_hangs,
        total_epoll_missed,
        total_poll_missed,
        fpath
    );
    fflush(stdout);
    return ok ? 0 : 1;
}
