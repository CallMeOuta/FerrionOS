#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum {
    DEFAULT_ROUNDS = 1000,
    MAX_ROUNDS = 2000,
    DEFAULT_SPACING_US = 100,
    MAX_SPACING_US = 100000,
    READY_WAIT_MS = 5000,
    ENTER_WAIT_US = 1000,
    PROBE_DEADLINE_MS = 30000,
    MAX_B_POLLS = 50000000,
    MAX_DRAIN_ATTEMPTS = 64,
    MAX_SLEEP_RETRIES = 64,
    MAX_WAIT_LOOPS = 500000
};

static pthread_t g_tid_a;
static atomic_int g_sigusr1_on_a = 0;
static atomic_int g_handled_on_a = 0;

static uint64_t now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static int sleep_us(uint64_t us) {
    struct timespec ts;
    ts.tv_sec = (time_t)(us / 1000000ULL);
    ts.tv_nsec = (long)((us % 1000000ULL) * 1000ULL);
    for (int i = 0; i < MAX_SLEEP_RETRIES; i++) {
        if (nanosleep(&ts, &ts) == 0) {
            return 0;
        }
        if (errno != EINTR) {
            return errno;
        }
    }
    return ELOOP;
}

static void on_sigusr1(int sig) {
    (void)sig;
    if (pthread_equal(pthread_self(), g_tid_a)) {
        atomic_fetch_add_explicit(&g_sigusr1_on_a, 1, memory_order_relaxed);
    }
}

static void on_sigusr2(int sig) {
    (void)sig;
    if (pthread_equal(pthread_self(), g_tid_a)) {
        atomic_fetch_add_explicit(&g_handled_on_a, 1, memory_order_relaxed);
    }
}

struct race_ctx {
    int pipe_r;
    int pipe_w;
    int rounds;
    int spacing_us;
    uint64_t deadline_ms;
    atomic_int b_ready;
    atomic_int c_ready;
    atomic_int round_req;
    atomic_int round_sent;
    atomic_int done;
    atomic_int claimed_by_b;
    atomic_int b_polls;
    atomic_int b_error;
    atomic_int c_error;
};

struct row_result {
    const char *name;
    int rounds_completed;
    int eintr_on_a;
    int handled_on_a;
    int claimed_by_b;
    int sigusr1_primes;
    int b_polls;
    int err_code;
    uint64_t elapsed_ms;
};

typedef int (*row_block_fn)(struct race_ctx *ctx, int *out_errno);

struct race_row {
    const char *name;
    row_block_fn block_fn;
};

static void *thread_b_fn(void *arg) {
    struct race_ctx *ctx = (struct race_ctx *)arg;
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    struct timespec zero_ts = {0, 0};

    atomic_store_explicit(&ctx->b_ready, 1, memory_order_release);

    for (int i = 0; i < MAX_B_POLLS; i++) {
        if (atomic_load_explicit(&ctx->done, memory_order_acquire) != 0) {
            break;
        }
        if ((i & 1023) == 0 && now_ms() >= ctx->deadline_ms) {
            atomic_store_explicit(&ctx->b_error, ETIMEDOUT, memory_order_release);
            break;
        }
        int sig = sigtimedwait(&set, NULL, &zero_ts);
        atomic_fetch_add_explicit(&ctx->b_polls, 1, memory_order_relaxed);
        if (sig == SIGUSR2) {
            atomic_fetch_add_explicit(&ctx->claimed_by_b, 1, memory_order_relaxed);
        } else if (sig < 0 && errno != EAGAIN && errno != EINTR) {
            atomic_store_explicit(&ctx->b_error, errno, memory_order_release);
            break;
        }
    }
    if (atomic_load_explicit(&ctx->done, memory_order_acquire) == 0 &&
        atomic_load_explicit(&ctx->b_error, memory_order_acquire) == 0) {
        atomic_store_explicit(&ctx->b_error, E2BIG, memory_order_release);
    }
    return NULL;
}

static void *thread_c_fn(void *arg) {
    struct race_ctx *ctx = (struct race_ctx *)arg;
    pid_t self = getpid();
    atomic_store_explicit(&ctx->c_ready, 1, memory_order_release);

    for (int r = 1; r <= ctx->rounds; r++) {
        int waited = 0;
        for (int spin = 0; spin < MAX_WAIT_LOOPS; spin++) {
            if (atomic_load_explicit(&ctx->done, memory_order_acquire) != 0) {
                return NULL;
            }
            if (atomic_load_explicit(&ctx->round_req, memory_order_acquire) >= r) {
                waited = 1;
                break;
            }
            if (now_ms() >= ctx->deadline_ms) {
                atomic_store_explicit(&ctx->c_error, ETIMEDOUT, memory_order_release);
                return NULL;
            }
            int s_err = sleep_us(200);
            if (s_err != 0) {
                atomic_store_explicit(&ctx->c_error, s_err, memory_order_release);
                return NULL;
            }
        }
        if (!waited) {
            atomic_store_explicit(&ctx->c_error, ETIMEDOUT, memory_order_release);
            return NULL;
        }
        int e_err = sleep_us((uint64_t)ENTER_WAIT_US);
        if (e_err != 0) {
            atomic_store_explicit(&ctx->c_error, e_err, memory_order_release);
            return NULL;
        }
        if (kill(self, SIGUSR2) != 0) {
            atomic_store_explicit(&ctx->c_error, errno, memory_order_release);
            return NULL;
        }
        int p_err = sleep_us((uint64_t)ctx->spacing_us);
        if (p_err != 0) {
            atomic_store_explicit(&ctx->c_error, p_err, memory_order_release);
            return NULL;
        }
        char b = 'X';
        ssize_t nw = -1;
        for (int w = 0; w < MAX_DRAIN_ATTEMPTS; w++) {
            nw = write(ctx->pipe_w, &b, 1);
            if (nw == 1) {
                break;
            }
            if (nw < 0 && errno == EINTR) {
                continue;
            }
            atomic_store_explicit(&ctx->c_error, errno, memory_order_release);
            return NULL;
        }
        if (nw != 1) {
            atomic_store_explicit(&ctx->c_error, EIO, memory_order_release);
            return NULL;
        }
        atomic_store_explicit(&ctx->round_sent, r, memory_order_release);
    }
    return NULL;
}

static int block_read_pipe(struct race_ctx *ctx, int *out_errno) {
    char ch = 0;
    ssize_t n = read(ctx->pipe_r, &ch, 1);
    if (n == 1 && ch == 'X') {
        *out_errno = 0;
        return 1;
    }
    if (n < 0 && errno == EINTR) {
        *out_errno = EINTR;
        return 0;
    }
    *out_errno = (n < 0) ? errno : EIO;
    return -1;
}

static int drain_pipe_byte(struct race_ctx *ctx) {
    for (int i = 0; i < MAX_DRAIN_ATTEMPTS; i++) {
        if (now_ms() >= ctx->deadline_ms) {
            return ETIMEDOUT;
        }
        char ch = 0;
        ssize_t n = read(ctx->pipe_r, &ch, 1);
        if (n == 1 && ch == 'X') {
            return 0;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        return (n < 0) ? errno : EIO;
    }
    return ELOOP;
}

static int wait_ready(atomic_int *flag, uint64_t deadline_ms) {
    for (int i = 0; i < MAX_WAIT_LOOPS; i++) {
        if (atomic_load_explicit(flag, memory_order_acquire) != 0) {
            return 0;
        }
        if (now_ms() >= deadline_ms) {
            return ETIMEDOUT;
        }
        int s_err = sleep_us(200);
        if (s_err != 0) {
            return s_err;
        }
    }
    return ETIMEDOUT;
}

static int run_race_row(const struct race_row *row, int rounds, int spacing_us, struct row_result *out) {
    memset(out, 0, sizeof(*out));
    out->name = row->name;
    uint64_t start_ms = now_ms();

    int pfd[2] = {-1, -1};
    if (pipe(pfd) != 0) {
        out->err_code = errno;
        return -1;
    }

    g_tid_a = pthread_self();
    atomic_store_explicit(&g_sigusr1_on_a, 0, memory_order_relaxed);
    atomic_store_explicit(&g_handled_on_a, 0, memory_order_relaxed);

    struct sigaction sa1;
    memset(&sa1, 0, sizeof(sa1));
    sa1.sa_handler = on_sigusr1;
    sigemptyset(&sa1.sa_mask);
    sa1.sa_flags = 0;
    if (sigaction(SIGUSR1, &sa1, NULL) != 0) {
        out->err_code = errno;
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }

    struct sigaction sa2;
    memset(&sa2, 0, sizeof(sa2));
    sa2.sa_handler = on_sigusr2;
    sigemptyset(&sa2.sa_mask);
    sa2.sa_flags = SA_RESTART;
    if (sigaction(SIGUSR2, &sa2, NULL) != 0) {
        out->err_code = errno;
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }

    sigset_t block_both;
    sigemptyset(&block_both);
    sigaddset(&block_both, SIGUSR1);
    sigaddset(&block_both, SIGUSR2);

    sigset_t old_mask;
    if (pthread_sigmask(SIG_BLOCK, &block_both, &old_mask) != 0) {
        out->err_code = errno;
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }

    struct race_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.pipe_r = pfd[0];
    ctx.pipe_w = pfd[1];
    ctx.rounds = rounds;
    ctx.spacing_us = spacing_us;
    ctx.deadline_ms = start_ms + PROBE_DEADLINE_MS;

    pthread_t tb, tc;
    int b_created = 0;
    int c_created = 0;
    int rc = pthread_create(&tb, NULL, thread_b_fn, &ctx);
    if (rc != 0) {
        out->err_code = rc;
        goto cleanup;
    }
    b_created = 1;

    rc = pthread_create(&tc, NULL, thread_c_fn, &ctx);
    if (rc != 0) {
        out->err_code = rc;
        goto cleanup;
    }
    c_created = 1;

    if (pthread_sigmask(SIG_UNBLOCK, &block_both, NULL) != 0) {
        out->err_code = errno;
        goto cleanup;
    }

    uint64_t ready_dl = now_ms() + READY_WAIT_MS;
    rc = wait_ready(&ctx.b_ready, ready_dl);
    if (rc != 0) {
        out->err_code = rc;
        goto cleanup;
    }
    rc = wait_ready(&ctx.c_ready, ready_dl);
    if (rc != 0) {
        out->err_code = rc;
        goto cleanup;
    }

    for (int r = 1; r <= rounds; r++) {
        if (now_ms() >= ctx.deadline_ms) {
            out->err_code = ETIMEDOUT;
            break;
        }
        int err_b = atomic_load_explicit(&ctx.b_error, memory_order_acquire);
        int err_c = atomic_load_explicit(&ctx.c_error, memory_order_acquire);
        if (err_b != 0 || err_c != 0) {
            out->err_code = err_b != 0 ? err_b : err_c;
            break;
        }
        int before_u1 = atomic_load_explicit(&g_sigusr1_on_a, memory_order_relaxed);
        if (pthread_kill(g_tid_a, SIGUSR1) != 0) {
            out->err_code = errno;
            break;
        }
        int after_u1 = atomic_load_explicit(&g_sigusr1_on_a, memory_order_relaxed);
        if (after_u1 != before_u1 + 1) {
            out->err_code = EFAULT;
            break;
        }
        out->sigusr1_primes++;

        atomic_store_explicit(&ctx.round_req, r, memory_order_release);

        int b_err = 0;
        int br = row->block_fn(&ctx, &b_err);
        if (br == 1) {
            out->rounds_completed++;
        } else if (br == 0 && b_err == EINTR) {
            out->eintr_on_a++;
            int drain_rc = drain_pipe_byte(&ctx);
            if (drain_rc != 0) {
                out->err_code = drain_rc;
                break;
            }
            out->rounds_completed++;
        } else {
            out->err_code = b_err != 0 ? b_err : EIO;
            break;
        }
    }

cleanup:
    atomic_store_explicit(&ctx.done, 1, memory_order_release);
    if (c_created) {
        pthread_join(tc, NULL);
    }
    if (b_created) {
        pthread_join(tb, NULL);
    }
    pthread_sigmask(SIG_SETMASK, &old_mask, NULL);
    close(pfd[0]);
    close(pfd[1]);

    out->handled_on_a = atomic_load_explicit(&g_handled_on_a, memory_order_relaxed);
    out->claimed_by_b = atomic_load_explicit(&ctx.claimed_by_b, memory_order_relaxed);
    out->b_polls = atomic_load_explicit(&ctx.b_polls, memory_order_relaxed);
    out->elapsed_ms = now_ms() - start_ms;
    if (out->err_code == 0) {
        int err_b = atomic_load_explicit(&ctx.b_error, memory_order_acquire);
        int err_c = atomic_load_explicit(&ctx.c_error, memory_order_acquire);
        if (err_b != 0) {
            out->err_code = err_b;
        } else if (err_c != 0) {
            out->err_code = err_c;
        }
    }
    return (out->err_code == 0 && out->rounds_completed == rounds) ? 0 : -1;
}

static const struct race_row ROWS[] = {
    {"read", block_read_pipe},
};

int main(int argc, char **argv) {
    int rounds = DEFAULT_ROUNDS;
    int spacing_us = DEFAULT_SPACING_US;
    const char *selected = "all";

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--rounds") == 0 && i + 1 < argc) {
            rounds = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--spacing-us") == 0 && i + 1 < argc) {
            spacing_us = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--row") == 0 && i + 1 < argc) {
            selected = argv[++i];
        } else {
            fprintf(stderr, "usage: %s [--row NAME|all] [--rounds N] [--spacing-us US]\n", argv[0]);
            return 2;
        }
    }
    if (rounds < 1 || rounds > MAX_ROUNDS || spacing_us < 0 || spacing_us > MAX_SPACING_US) {
        fprintf(stderr, "invalid bounds: rounds=%d spacing_us=%d\n", rounds, spacing_us);
        return 2;
    }

    int any_fail = 0;
    size_t row_count = sizeof(ROWS) / sizeof(ROWS[0]);
    for (size_t i = 0; i < row_count; i++) {
        if (strcmp(selected, "all") != 0 && strcmp(selected, ROWS[i].name) != 0) {
            continue;
        }
        struct row_result res;
        int ok = run_race_row(&ROWS[i], rounds, spacing_us, &res);
        printf("SPURIOUS-SIG-ROW {\"row\":\"%s\",\"rounds\":%d,\"requested\":%d,"
               "\"eintr_on_a\":%d,\"handled_on_a\":%d,\"claimed_by_b\":%d,"
               "\"sigusr1_primes\":%d,\"b_polls\":%d,\"err\":%d,\"elapsed_ms\":%llu}\n",
               res.name, res.rounds_completed, rounds, res.eintr_on_a, res.handled_on_a,
               res.claimed_by_b, res.sigusr1_primes, res.b_polls, res.err_code,
               (unsigned long long)res.elapsed_ms);
        fflush(stdout);
        if (ok != 0 || res.eintr_on_a != 0 || res.claimed_by_b <= 0) {
            any_fail = 1;
        }
    }
    return any_fail ? 1 : 0;
}
