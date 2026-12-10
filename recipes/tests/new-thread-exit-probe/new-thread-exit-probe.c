#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum {
    EXIT_CODE_OK = 42,
    CONTROL_ROUNDS = 4,
    PTHREAD_EXIT_ROUNDS = 48,
    SIGKILL_RACE_ROUNDS = 32,
    DIRECT_RACE_ROUNDS = 48,
    CREATOR_THREADS = 4,
    MAX_CREATE_ITERS = 128,
    MAX_DIRECT_ITERS = 64,
    MAX_HANGS_PER_ROW = 3,
    WAIT_POLL_MS = 5,
    WAIT_MAX_POLLS = 600,
    READY_POLL_MAX = 4000,
    NS_PER_US = 1000L,
    NS_PER_MS = 1000000L,
};

#ifdef __redox__
extern size_t redox_cur_procfd_v0(void);
extern size_t redox_dup_v1(size_t fd, const uint8_t *buf, size_t len);
extern size_t redox_close_v1(size_t fd);
#endif

struct race_state {
    _Atomic int ready;
    _Atomic int go;
    int direct_mode;
};

static void sleep_ns(long ns)
{
    struct timespec ts;
    ts.tv_sec = ns / 1000000000L;
    ts.tv_nsec = ns % 1000000000L;
    (void)nanosleep(&ts, NULL);
}

static void *noop_worker(void *arg)
{
    return arg;
}

static void *creator_worker(void *arg)
{
    struct race_state *st = (struct race_state *)arg;
    int i;
    int spins;

    atomic_fetch_add_explicit(&st->ready, 1, memory_order_release);
    for (spins = 0; spins < READY_POLL_MAX * 100; spins++) {
        if (atomic_load_explicit(&st->go, memory_order_acquire) != 0) {
            break;
        }
    }

#ifdef __redox__
    if (st->direct_mode) {
        size_t pfd = redox_cur_procfd_v0();
        static const uint8_t path[10] = "new-thread";
        for (i = 0; i < MAX_DIRECT_ITERS; i++) {
            size_t fd = redox_dup_v1(pfd, path, sizeof(path));
            if (fd < (size_t)-4096) {
                (void)redox_close_v1(fd);
            }
        }
        return NULL;
    }
#endif

    for (i = 0; i < MAX_CREATE_ITERS; i++) {
        pthread_t th;
        int rc = pthread_create(&th, NULL, noop_worker, NULL);
        if (rc == 0) {
            (void)pthread_detach(th);
        }
    }
    return NULL;
}

struct reap_result {
    int reaped;
    int status;
    int err;
};

static struct reap_result wait_child_bounded(pid_t child)
{
    struct reap_result r = {0, 0, 0};
    int poll;

    for (poll = 0; poll < WAIT_MAX_POLLS; poll++) {
        int st = 0;
        pid_t got = waitpid(child, &st, WNOHANG);
        if (got == child) {
            r.reaped = 1;
            r.status = st;
            return r;
        }
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            r.err = errno;
            return r;
        }
        sleep_ns((long)WAIT_POLL_MS * NS_PER_MS);
    }
    return r;
}

static int run_control_row(const char *prefix)
{
    int round;
    int ok = 0;
    int hung = 0;
    int bad = 0;

    for (round = 0; round < CONTROL_ROUNDS; round++) {
        pid_t child = fork();
        if (child < 0) {
            bad++;
            continue;
        }
        if (child == 0) {
            pthread_t t1, t2;
            if (pthread_create(&t1, NULL, noop_worker, NULL) != 0) {
                _exit(91);
            }
            if (pthread_create(&t2, NULL, noop_worker, NULL) != 0) {
                _exit(92);
            }
            (void)pthread_join(t1, NULL);
            (void)pthread_join(t2, NULL);
            _exit(EXIT_CODE_OK);
        }
        {
            struct reap_result rr = wait_child_bounded(child);
            if (!rr.reaped) {
                hung++;
            } else if (WIFEXITED(rr.status) && WEXITSTATUS(rr.status) == EXIT_CODE_OK) {
                ok++;
            } else {
                bad++;
            }
        }
    }

    if (ok == CONTROL_ROUNDS && hung == 0 && bad == 0) {
        printf("PASS %s_row1_control_pthread_exit ok=%d/%d hung=0 bad=0\n", prefix, ok, CONTROL_ROUNDS);
        return 1;
    }
    printf("FAIL %s_row1_control_pthread_exit ok=%d/%d hung=%d bad=%d\n", prefix, ok, CONTROL_ROUNDS, hung, bad);
    return 0;
}

static int run_exit_race_row(const char *prefix, const char *row_name, int rounds, int direct_mode)
{
    int round;
    int ok = 0;
    int hung = 0;
    int bad = 0;
    long first_hung_pid = 0;
    int first_bad_status = -1;

    for (round = 0; round < rounds; round++) {
        pid_t child = fork();
        if (child < 0) {
            bad++;
            continue;
        }
        if (child == 0) {
            struct race_state st;
            pthread_t workers[CREATOR_THREADS];
            int created = 0;
            int i;
            int wait_i;

            atomic_init(&st.ready, 0);
            atomic_init(&st.go, 0);
            st.direct_mode = direct_mode;

            for (i = 0; i < CREATOR_THREADS; i++) {
                if (pthread_create(&workers[i], NULL, creator_worker, &st) == 0) {
                    created++;
                }
            }
            for (wait_i = 0; wait_i < READY_POLL_MAX; wait_i++) {
                if (atomic_load_explicit(&st.ready, memory_order_acquire) >= created) {
                    break;
                }
                sleep_ns(100L * NS_PER_US);
            }
            atomic_store_explicit(&st.go, 1, memory_order_release);
            sleep_ns((long)((round % 16) * (direct_mode ? 15 : 25)) * NS_PER_US);
            _exit(EXIT_CODE_OK);
        }
        {
            struct reap_result rr = wait_child_bounded(child);
            if (!rr.reaped) {
                hung++;
                if (first_hung_pid == 0) {
                    first_hung_pid = (long)child;
                }
                if (hung >= MAX_HANGS_PER_ROW) {
                    break;
                }
            } else if (WIFEXITED(rr.status) && WEXITSTATUS(rr.status) == EXIT_CODE_OK) {
                ok++;
            } else {
                bad++;
                if (first_bad_status < 0) {
                    first_bad_status = rr.status;
                }
            }
        }
    }

    if (ok == rounds && hung == 0 && bad == 0) {
        printf("PASS %s_%s ok=%d/%d hung=0 bad=0\n", prefix, row_name, ok, rounds);
        return 1;
    }
    printf(
        "FAIL %s_%s ok=%d/%d hung=%d first_hung_pid=%ld bad=%d first_bad_status=%d\n",
        prefix,
        row_name,
        ok,
        rounds,
        hung,
        first_hung_pid,
        bad,
        first_bad_status
    );
    return 0;
}

static int run_sigkill_race_row(const char *prefix)
{
    int round;
    int ok = 0;
    int hung = 0;
    int bad = 0;
    long first_hung_pid = 0;
    int first_bad_status = -1;

    for (round = 0; round < SIGKILL_RACE_ROUNDS; round++) {
        int pfd[2];
        pid_t child;
        uint8_t byte = 0;

        if (pipe(pfd) != 0) {
            bad++;
            continue;
        }
        child = fork();
        if (child < 0) {
            close(pfd[0]);
            close(pfd[1]);
            bad++;
            continue;
        }
        if (child == 0) {
            struct race_state st;
            pthread_t workers[CREATOR_THREADS];
            int created = 0;
            int i;
            int wait_i;
            uint8_t sig_byte = 1;

            close(pfd[0]);
            atomic_init(&st.ready, 0);
            atomic_init(&st.go, 0);
            st.direct_mode = 0;

            for (i = 0; i < CREATOR_THREADS; i++) {
                if (pthread_create(&workers[i], NULL, creator_worker, &st) == 0) {
                    created++;
                }
            }
            for (wait_i = 0; wait_i < READY_POLL_MAX; wait_i++) {
                if (atomic_load_explicit(&st.ready, memory_order_acquire) >= created) {
                    break;
                }
                sleep_ns(100L * NS_PER_US);
            }
            atomic_store_explicit(&st.go, 1, memory_order_release);
            (void)write(pfd[1], &sig_byte, 1);
            close(pfd[1]);
            for (i = 0; i < 1000; i++) {
                sleep_ns(10L * NS_PER_MS);
            }
            _exit(99);
        }
        close(pfd[1]);
        (void)read(pfd[0], &byte, 1);
        close(pfd[0]);
        sleep_ns((long)((round % 16) * 20) * NS_PER_US);
        (void)kill(child, SIGKILL);
        {
            struct reap_result rr = wait_child_bounded(child);
            if (!rr.reaped) {
                hung++;
                if (first_hung_pid == 0) {
                    first_hung_pid = (long)child;
                }
                if (hung >= MAX_HANGS_PER_ROW) {
                    break;
                }
            } else if (WIFSIGNALED(rr.status) && WTERMSIG(rr.status) == SIGKILL) {
                ok++;
            } else {
                bad++;
                if (first_bad_status < 0) {
                    first_bad_status = rr.status;
                }
            }
        }
    }

    if (ok == SIGKILL_RACE_ROUNDS && hung == 0 && bad == 0) {
        printf("PASS %s_row3_pthread_sigkill_race ok=%d/%d hung=0 bad=0\n", prefix, ok, SIGKILL_RACE_ROUNDS);
        return 1;
    }
    printf(
        "FAIL %s_row3_pthread_sigkill_race ok=%d/%d hung=%d first_hung_pid=%ld bad=%d first_bad_status=%d\n",
        prefix,
        ok,
        SIGKILL_RACE_ROUNDS,
        hung,
        first_hung_pid,
        bad,
        first_bad_status
    );
    return 0;
}

int main(int argc, char **argv)
{
    const char *prefix = (argc >= 2 && argv[1][0] != '\0') ? argv[1] : "run";
    int all_ok = 1;

    setvbuf(stdout, NULL, _IOLBF, 0);

    if (!run_control_row(prefix)) {
        all_ok = 0;
    }
    if (!run_exit_race_row(prefix, "row2_pthread_exit_race", PTHREAD_EXIT_ROUNDS, 0)) {
        all_ok = 0;
    }
    if (!run_sigkill_race_row(prefix)) {
        all_ok = 0;
    }
#ifdef __redox__
    if (!run_exit_race_row(prefix, "row4_direct_new_thread_race", DIRECT_RACE_ROUNDS, 1)) {
        all_ok = 0;
    }
#endif

    fflush(stdout);
    return all_ok ? 0 : 1;
}
