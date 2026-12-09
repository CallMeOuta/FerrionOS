#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define WORKER_ROUNDS 200
#define WORKERS_PER_ROUND 4
#define NUM_SENDERS 3
#define MAX_SENDS_PER_SENDER 200000
#define SIGWAIT_ROUNDS 50
#define MAX_BENCH_ITERS 4096
#define MAX_WAIT_POLLS 200

static volatile sig_atomic_t g_usr2_hits = 0;
static volatile sig_atomic_t g_usr2_stray = 0;
static volatile sig_atomic_t g_usr2_unblocked = 0;
static volatile sig_atomic_t g_usr1_worker_hits = 0;
static volatile sig_atomic_t g_bad_mask_count = 0;
static volatile sig_atomic_t g_churn_stop = 0;
static pthread_t g_main_tid;

static void usr2_handler(int sig) {
    (void)sig;
    g_usr2_hits++;
    if (!g_usr2_unblocked || !pthread_equal(pthread_self(), g_main_tid)) {
        g_usr2_stray++;
    }
}

static void usr1_worker_handler(int sig) {
    (void)sig;
    g_usr1_worker_hits++;
}

static void *check_sig_blocked_worker(void *arg) {
    int sig = *(int *)arg;
    sigset_t cur;
    sigemptyset(&cur);
    if (pthread_sigmask(SIG_SETMASK, NULL, &cur) != 0 || sigismember(&cur, sig) != 1) {
        g_bad_mask_count++;
    }
    return NULL;
}

static void *noop_worker(void *arg) {
    (void)arg;
    return NULL;
}

struct sigwait_args {
    int ack_fd;
    int expected;
    int received;
};

static void *sigwait_worker(void *arg) {
    struct sigwait_args *a = (struct sigwait_args *)arg;
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    for (int i = 0; i < a->expected; i++) {
        int sig = 0;
        if (sigwait(&set, &sig) != 0 || sig != SIGUSR1) {
            break;
        }
        a->received++;
        char b = 'a';
        if (write(a->ack_fd, &b, 1) != 1) {
            break;
        }
    }
    return NULL;
}

static void *churn_worker_driver(void *arg) {
    (void)arg;
    int sig = SIGUSR1;
    for (int r = 0; r < WORKER_ROUNDS * 2 && !g_churn_stop; r++) {
        pthread_t th[2];
        int created = 0;
        for (int i = 0; i < 2; i++) {
            if (pthread_create(&th[i], NULL, check_sig_blocked_worker, &sig) == 0) {
                created++;
            }
        }
        for (int i = 0; i < created; i++) {
            (void)pthread_join(th[i], NULL);
        }
    }
    return NULL;
}

static pid_t spawn_sender(pid_t target, int sig, int stop_read_fd, int stop_write_fd) {
    pid_t pid = fork();
    if (pid == 0) {
        close(stop_write_fd);
        struct pollfd pf;
        pf.fd = stop_read_fd;
        pf.events = POLLIN;
        for (int i = 0; i < MAX_SENDS_PER_SENDER; i++) {
            if ((i & 63) == 0) {
                pf.revents = 0;
                if (poll(&pf, 1, 0) > 0) {
                    break;
                }
            }
            if (kill(target, sig) != 0 && errno == ESRCH) {
                break;
            }
        }
        close(stop_read_fd);
        _exit(0);
    }
    return pid;
}

static int run_row1_blocked_usr1(const char *tag) {
    int ready_pipe[2];
    int stop_pipe[2];
    if (pipe(ready_pipe) != 0 || pipe(stop_pipe) != 0) {
        printf("FAIL %s pipe_err=%d\n", tag, errno);
        return 1;
    }
    pid_t target = fork();
    if (target < 0) {
        printf("FAIL %s fork_err=%d\n", tag, errno);
        return 1;
    }
    if (target == 0) {
        close(ready_pipe[0]);
        close(stop_pipe[0]);
        close(stop_pipe[1]);
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = SIG_DFL;
        sigemptyset(&sa.sa_mask);
        if (sigaction(SIGUSR1, &sa, NULL) != 0) {
            _exit(20);
        }
        sigset_t blk;
        sigemptyset(&blk);
        sigaddset(&blk, SIGUSR1);
        if (pthread_sigmask(SIG_BLOCK, &blk, NULL) != 0) {
            _exit(21);
        }
        g_bad_mask_count = 0;
        char b = 'r';
        if (write(ready_pipe[1], &b, 1) != 1) {
            _exit(22);
        }
        close(ready_pipe[1]);
        int sig = SIGUSR1;
        for (int r = 0; r < WORKER_ROUNDS; r++) {
            pthread_t th[WORKERS_PER_ROUND];
            int created = 0;
            for (int i = 0; i < WORKERS_PER_ROUND; i++) {
                if (pthread_create(&th[i], NULL, check_sig_blocked_worker, &sig) == 0) {
                    created++;
                }
            }
            for (int i = 0; i < created; i++) {
                (void)pthread_join(th[i], NULL);
            }
            if (created != WORKERS_PER_ROUND) {
                _exit(23);
            }
        }
        sigset_t pend;
        sigemptyset(&pend);
        if (sigpending(&pend) != 0) {
            _exit(24);
        }
        int saw_pend = sigismember(&pend, SIGUSR1) == 1 ? 1 : 0;
        if (!saw_pend) {
            _exit(25);
        }
        if (g_bad_mask_count != 0) {
            _exit(26);
        }
        _exit(0);
    }
    close(ready_pipe[1]);
    char rdy = 0;
    (void)read(ready_pipe[0], &rdy, 1);
    close(ready_pipe[0]);

    pid_t senders[NUM_SENDERS];
    for (int i = 0; i < NUM_SENDERS; i++) {
        senders[i] = spawn_sender(target, SIGUSR1, stop_pipe[0], stop_pipe[1]);
    }
    close(stop_pipe[0]);

    int st = 0;
    pid_t wr = waitpid(target, &st, 0);
    close(stop_pipe[1]);
    for (int i = 0; i < NUM_SENDERS; i++) {
        if (senders[i] > 0) {
            (void)kill(senders[i], SIGKILL);
            int sst = 0;
            (void)waitpid(senders[i], &sst, 0);
        }
    }
    if (wr == target && WIFEXITED(st) && WEXITSTATUS(st) == 0) {
        printf("PASS %s rounds=%d workers=%d\n", tag, WORKER_ROUNDS, WORKER_ROUNDS * WORKERS_PER_ROUND);
        return 0;
    }
    printf(
        "FAIL %s signaled=%d termsig=%d exited=%d code=%d\n",
        tag,
        WIFSIGNALED(st) ? 1 : 0,
        WIFSIGNALED(st) ? WTERMSIG(st) : 0,
        WIFEXITED(st) ? 1 : 0,
        WIFEXITED(st) ? WEXITSTATUS(st) : -1
    );
    return 1;
}

static int run_row2_blocked_usr2(const char *tag) {
    int ready_pipe[2];
    int done_pipe[2];
    int ack_pipe[2];
    int stop_pipe[2];
    if (pipe(ready_pipe) != 0 || pipe(done_pipe) != 0 || pipe(ack_pipe) != 0 || pipe(stop_pipe) != 0) {
        printf("FAIL %s pipe_err=%d\n", tag, errno);
        return 1;
    }
    pid_t target = fork();
    if (target < 0) {
        printf("FAIL %s fork_err=%d\n", tag, errno);
        return 1;
    }
    if (target == 0) {
        close(ready_pipe[0]);
        close(done_pipe[0]);
        close(ack_pipe[1]);
        close(stop_pipe[0]);
        close(stop_pipe[1]);
        g_main_tid = pthread_self();
        g_usr2_hits = 0;
        g_usr2_stray = 0;
        g_usr2_unblocked = 0;
        g_bad_mask_count = 0;
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = usr2_handler;
        sigemptyset(&sa.sa_mask);
        if (sigaction(SIGUSR2, &sa, NULL) != 0) {
            _exit(20);
        }
        sigset_t blk;
        sigemptyset(&blk);
        sigaddset(&blk, SIGUSR2);
        if (pthread_sigmask(SIG_BLOCK, &blk, NULL) != 0) {
            _exit(21);
        }
        char b = 'r';
        if (write(ready_pipe[1], &b, 1) != 1) {
            _exit(22);
        }
        close(ready_pipe[1]);

        int sig = SIGUSR2;
        for (int r = 0; r < WORKER_ROUNDS; r++) {
            pthread_t th[WORKERS_PER_ROUND];
            int created = 0;
            for (int i = 0; i < WORKERS_PER_ROUND; i++) {
                if (pthread_create(&th[i], NULL, check_sig_blocked_worker, &sig) == 0) {
                    created++;
                }
            }
            for (int i = 0; i < created; i++) {
                (void)pthread_join(th[i], NULL);
            }
            if (created != WORKERS_PER_ROUND) {
                _exit(23);
            }
        }
        if (write(done_pipe[1], &b, 1) != 1) {
            _exit(24);
        }
        close(done_pipe[1]);
        char go = 0;
        if (read(ack_pipe[0], &go, 1) != 1) {
            _exit(25);
        }
        close(ack_pipe[0]);

        int hits_while_blocked = (int)g_usr2_hits;
        int stray_while_blocked = (int)g_usr2_stray;
        sigset_t pend;
        sigemptyset(&pend);
        if (sigpending(&pend) != 0) {
            _exit(26);
        }
        int pend_before = sigismember(&pend, SIGUSR2) == 1 ? 1 : 0;
        g_usr2_unblocked = 1;
        if (pthread_sigmask(SIG_UNBLOCK, &blk, NULL) != 0) {
            _exit(27);
        }
        int hits_after = (int)g_usr2_hits;
        int ok = (hits_while_blocked == 0 && stray_while_blocked == 0 && g_bad_mask_count == 0 && pend_before == 1 && hits_after >= 1);
        printf(
            "%s %s blocked_hits=%d stray=%d bad_mask=%d pend_before=%d after_hits=%d\n",
            ok ? "PASS" : "FAIL",
            tag,
            hits_while_blocked,
            stray_while_blocked,
            (int)g_bad_mask_count,
            pend_before,
            hits_after
        );
        fflush(stdout);
        _exit(ok ? 0 : 1);
    }
    close(ready_pipe[1]);
    close(done_pipe[1]);
    close(ack_pipe[0]);
    char rdy = 0;
    (void)read(ready_pipe[0], &rdy, 1);
    close(ready_pipe[0]);

    pid_t senders[NUM_SENDERS];
    for (int i = 0; i < NUM_SENDERS; i++) {
        senders[i] = spawn_sender(target, SIGUSR2, stop_pipe[0], stop_pipe[1]);
    }
    close(stop_pipe[0]);

    char dn = 0;
    (void)read(done_pipe[0], &dn, 1);
    close(done_pipe[0]);

    close(stop_pipe[1]);
    for (int i = 0; i < NUM_SENDERS; i++) {
        if (senders[i] > 0) {
            (void)kill(senders[i], SIGKILL);
            int sst = 0;
            (void)waitpid(senders[i], &sst, 0);
        }
    }
    char s = 'x';
    (void)write(ack_pipe[1], &s, 1);
    close(ack_pipe[1]);

    int st = 0;
    pid_t wr = waitpid(target, &st, 0);
    if (wr == target && WIFEXITED(st) && WEXITSTATUS(st) == 0) {
        return 0;
    }
    if (WIFSIGNALED(st)) {
        printf("FAIL %s signaled=1 termsig=%d\n", tag, WTERMSIG(st));
    }
    return 1;
}

static int run_row3_sigwait_no_loss(const char *tag) {
    int ready_pipe[2];
    int ack_pipe[2];
    if (pipe(ready_pipe) != 0 || pipe(ack_pipe) != 0) {
        printf("FAIL %s pipe_err=%d\n", tag, errno);
        return 1;
    }
    pid_t target = fork();
    if (target < 0) {
        printf("FAIL %s fork_err=%d\n", tag, errno);
        return 1;
    }
    if (target == 0) {
        close(ready_pipe[0]);
        close(ack_pipe[0]);
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = SIG_DFL;
        sigemptyset(&sa.sa_mask);
        if (sigaction(SIGUSR1, &sa, NULL) != 0) {
            _exit(20);
        }
        sigset_t blk;
        sigemptyset(&blk);
        sigaddset(&blk, SIGUSR1);
        if (pthread_sigmask(SIG_BLOCK, &blk, NULL) != 0) {
            _exit(21);
        }
        g_churn_stop = 0;
        g_bad_mask_count = 0;
        struct sigwait_args sw;
        sw.ack_fd = ack_pipe[1];
        sw.expected = SIGWAIT_ROUNDS;
        sw.received = 0;
        pthread_t sw_th;
        pthread_t churn_th;
        if (pthread_create(&sw_th, NULL, sigwait_worker, &sw) != 0) {
            _exit(22);
        }
        if (pthread_create(&churn_th, NULL, churn_worker_driver, NULL) != 0) {
            _exit(23);
        }
        char b = 'r';
        if (write(ready_pipe[1], &b, 1) != 1) {
            _exit(24);
        }
        close(ready_pipe[1]);
        (void)pthread_join(sw_th, NULL);
        g_churn_stop = 1;
        (void)pthread_join(churn_th, NULL);
        close(ack_pipe[1]);
        int ok = (sw.received == SIGWAIT_ROUNDS && g_bad_mask_count == 0);
        _exit(ok ? 0 : 1);
    }
    close(ready_pipe[1]);
    close(ack_pipe[1]);
    char rdy = 0;
    (void)read(ready_pipe[0], &rdy, 1);
    close(ready_pipe[0]);

    int sent = 0;
    int acked = 0;
    for (int i = 0; i < SIGWAIT_ROUNDS; i++) {
        if (kill(target, SIGUSR1) != 0) {
            break;
        }
        sent++;
        struct pollfd pf;
        pf.fd = ack_pipe[0];
        pf.events = POLLIN;
        pf.revents = 0;
        if (poll(&pf, 1, 2000) <= 0) {
            break;
        }
        char a = 0;
        if (read(ack_pipe[0], &a, 1) != 1) {
            break;
        }
        acked++;
    }
    close(ack_pipe[0]);
    if (acked != SIGWAIT_ROUNDS) {
        (void)kill(target, SIGKILL);
    }
    int st = 0;
    (void)waitpid(target, &st, 0);
    int ok = (sent == SIGWAIT_ROUNDS && acked == SIGWAIT_ROUNDS && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    printf(
        "%s %s sent=%d/%d received=%d/%d signaled=%d termsig=%d\n",
        ok ? "PASS" : "FAIL",
        tag,
        sent,
        SIGWAIT_ROUNDS,
        acked,
        SIGWAIT_ROUNDS,
        WIFSIGNALED(st) ? 1 : 0,
        WIFSIGNALED(st) ? WTERMSIG(st) : 0
    );
    return ok ? 0 : 1;
}

struct unblocked_ctrl_args {
    int ready_fd;
};

static void *unblocked_ctrl_worker(void *arg) {
    struct unblocked_ctrl_args *a = (struct unblocked_ctrl_args *)arg;
    char b = 'r';
    (void)write(a->ready_fd, &b, 1);
    for (int i = 0; i < MAX_WAIT_POLLS && g_usr1_worker_hits == 0; i++) {
        struct timespec ts = {0, 5 * 1000 * 1000};
        (void)nanosleep(&ts, NULL);
    }
    return NULL;
}

static int run_row4_unblocked_ctrl(const char *tag) {
    int pfd[2];
    if (pipe(pfd) != 0) {
        printf("FAIL %s pipe_err=%d\n", tag, errno);
        return 1;
    }
    g_usr1_worker_hits = 0;
    struct sigaction sa;
    struct sigaction old_sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = usr1_worker_handler;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR1, &sa, &old_sa) != 0) {
        close(pfd[0]);
        close(pfd[1]);
        printf("FAIL %s sigaction_err=%d\n", tag, errno);
        return 1;
    }
    sigset_t unblk;
    sigset_t old_mask;
    sigemptyset(&unblk);
    sigaddset(&unblk, SIGUSR1);
    (void)pthread_sigmask(SIG_UNBLOCK, &unblk, &old_mask);

    struct unblocked_ctrl_args a = {pfd[1]};
    pthread_t th;
    int rc = pthread_create(&th, NULL, unblocked_ctrl_worker, &a);
    if (rc != 0) {
        (void)pthread_sigmask(SIG_SETMASK, &old_mask, NULL);
        (void)sigaction(SIGUSR1, &old_sa, NULL);
        close(pfd[0]);
        close(pfd[1]);
        printf("FAIL %s create_err=%d\n", tag, rc);
        return 1;
    }
    char rdy = 0;
    (void)read(pfd[0], &rdy, 1);
    (void)pthread_kill(th, SIGUSR1);
    (void)pthread_join(th, NULL);
    close(pfd[0]);
    close(pfd[1]);
    (void)pthread_sigmask(SIG_SETMASK, &old_mask, NULL);
    (void)sigaction(SIGUSR1, &old_sa, NULL);
    int ok = (g_usr1_worker_hits == 1);
    printf("%s %s hits=%d\n", ok ? "PASS" : "FAIL", tag, (int)g_usr1_worker_hits);
    return ok ? 0 : 1;
}

struct mixed_mask_res {
    int usr1_blocked;
    int usr2_blocked;
};

static void *mixed_mask_worker(void *arg) {
    struct mixed_mask_res *res = (struct mixed_mask_res *)arg;
    sigset_t cur;
    sigemptyset(&cur);
    if (pthread_sigmask(SIG_SETMASK, NULL, &cur) == 0) {
        res->usr1_blocked = sigismember(&cur, SIGUSR1) == 1 ? 1 : 0;
        res->usr2_blocked = sigismember(&cur, SIGUSR2) == 1 ? 1 : 0;
    }
    return NULL;
}

static int run_row5_mixed_mask(const char *tag) {
    sigset_t set;
    sigset_t old_mask;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    (void)pthread_sigmask(SIG_SETMASK, &set, &old_mask);

    struct mixed_mask_res res = {-1, -1};
    pthread_t th;
    int rc = pthread_create(&th, NULL, mixed_mask_worker, &res);
    if (rc == 0) {
        (void)pthread_join(th, NULL);
    }
    (void)pthread_sigmask(SIG_SETMASK, &old_mask, NULL);
    int ok = (rc == 0 && res.usr1_blocked == 1 && res.usr2_blocked == 0);
    printf("%s %s usr1=%d usr2=%d\n", ok ? "PASS" : "FAIL", tag, res.usr1_blocked, res.usr2_blocked);
    return ok ? 0 : 1;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t ua = *(const uint64_t *)a;
    uint64_t ub = *(const uint64_t *)b;
    return (ua > ub) - (ua < ub);
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int run_bench(int n) {
    if (n <= 0 || n > MAX_BENCH_ITERS) {
        fprintf(stderr, "bench n out of bounds (1..%d)\n", MAX_BENCH_ITERS);
        return 2;
    }
    static uint64_t samples[MAX_BENCH_ITERS];
    uint64_t total_start = now_ns();
    for (int i = 0; i < n; i++) {
        uint64_t t0 = now_ns();
        pthread_t th;
        if (pthread_create(&th, NULL, noop_worker, NULL) != 0) {
            fprintf(stderr, "bench create failed at %d\n", i);
            return 1;
        }
        (void)pthread_join(th, NULL);
        samples[i] = now_ns() - t0;
    }
    uint64_t total_ns = now_ns() - total_start;
    qsort(samples, (size_t)n, sizeof(uint64_t), cmp_u64);
    uint64_t med_ns = samples[n / 2];
    uint64_t p95_ns = samples[(n * 95) / 100];
    printf(
        "BENCH n=%d median_us=%.1f p95_us=%.1f total_ms=%.1f\n",
        n,
        (double)med_ns / 1000.0,
        (double)p95_ns / 1000.0,
        (double)total_ns / 1000000.0
    );
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    (void)signal(SIGPIPE, SIG_IGN);
    if (argc >= 3 && strcmp(argv[1], "--bench") == 0) {
        return run_bench(atoi(argv[2]));
    }
    const char *prefix = (argc >= 2) ? argv[1] : "dyn";
    char tag[64];
    int fails = 0;

    snprintf(tag, sizeof(tag), "%s_row1_blocked_usr1_kill", prefix);
    fails += run_row1_blocked_usr1(tag);
    snprintf(tag, sizeof(tag), "%s_row2_blocked_usr2_handler", prefix);
    fails += run_row2_blocked_usr2(tag);
    snprintf(tag, sizeof(tag), "%s_row3_sigwait_no_loss", prefix);
    fails += run_row3_sigwait_no_loss(tag);
    snprintf(tag, sizeof(tag), "%s_row4_unblocked_ctrl", prefix);
    fails += run_row4_unblocked_ctrl(tag);
    snprintf(tag, sizeof(tag), "%s_row5_mixed_mask", prefix);
    fails += run_row5_mixed_mask(tag);

    printf("SUMMARY %s fails=%d\n", prefix, fails);
    return fails == 0 ? 0 : 1;
}
