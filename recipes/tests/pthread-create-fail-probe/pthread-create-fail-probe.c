#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum {
    MAX_FILL_FDS = 65536,
    ATTEMPTS_PER_SLOT = 50,
    MAX_BARRIER_POLLS = 12000,
    MAX_WORKER_POLLS = 5000,
    POLL_STEP_NS = 10000000L,
    WORKER_POLL_NS = 1000000L,
    LINUX_NOFILE_LIMIT = 64,
    MAGIC_BOUNDARY = 0x50434633,
    MAGIC_SURVIVOR = 0x50434634,
    EXIT_RACE_CODE = 42,
    EXIT_RACE_ROUNDS = 4,
    EXIT_RACE_DELAY_NS = 5000000L,
    EXIT_RACE_MAX_ITERS = 2000,
};

static _Thread_local uint8_t tls_pad[4096];

#ifdef __redox__
static int fill_fds[MAX_FILL_FDS];
#define ERRNO_CUTOFF ((size_t)-4096)
#define THREAD_CALL_DISCARD_UNSTARTED 0x46450005ULL

extern size_t redox_cur_thrfd_v0(void);
extern size_t redox_dup_v1(size_t fd, const uint8_t *buf, size_t len);
extern size_t redox_close_v1(size_t fd);
extern size_t redox_sys_call_v0(
    size_t fd,
    uint8_t *payload,
    size_t payload_len,
    size_t flags,
    const uint64_t *metadata,
    size_t metadata_len
);

static int raw_to_errno(size_t r)
{
    if (r >= ERRNO_CUTOFF) {
        return (int)(-(intptr_t)r);
    }
    return 0;
}

static void sleep_ns(long ns)
{
    struct timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = ns;
    (void)nanosleep(&ts, NULL);
}

static int wait_for_file(const char *path)
{
    int i;
    for (i = 0; i < MAX_BARRIER_POLLS; i++) {
        if (access(path, F_OK) == 0) {
            return 0;
        }
        sleep_ns(POLL_STEP_NS);
    }
    return -1;
}
#endif

static void *boundary_worker(void *arg)
{
    uintptr_t tag = (uintptr_t)arg;
    tls_pad[0] = (uint8_t)(tag & 0xffU);
    tls_pad[sizeof(tls_pad) - 1] = (uint8_t)((tag >> 8) & 0xffU);
    return (void *)(uintptr_t)((uint32_t)MAGIC_BOUNDARY ^ (uint32_t)tls_pad[0] ^ (uint32_t)tls_pad[0]);
}

#ifdef __redox__
typedef struct {
    _Atomic size_t thr_fd;
    _Atomic int ready;
    _Atomic int release;
} live_worker_state_t;

static void *live_worker(void *arg)
{
    live_worker_state_t *st = (live_worker_state_t *)arg;
    int i;
    tls_pad[0] = 0x5a;
    atomic_store_explicit(&st->thr_fd, redox_cur_thrfd_v0(), memory_order_release);
    atomic_store_explicit(&st->ready, 1, memory_order_release);
    for (i = 0; i < MAX_WORKER_POLLS; i++) {
        if (atomic_load_explicit(&st->release, memory_order_acquire) != 0) {
            break;
        }
        sleep_ns(WORKER_POLL_NS);
    }
    return (void *)(uintptr_t)MAGIC_SURVIVOR;
}

static void *exit_race_helper(void *arg)
{
    _Atomic int *go = (_Atomic int *)arg;
    int i;
    for (i = 0; i < MAX_WORKER_POLLS; i++) {
        if (atomic_load_explicit(go, memory_order_acquire) != 0) {
            break;
        }
        sleep_ns(WORKER_POLL_NS);
    }
    sleep_ns(EXIT_RACE_DELAY_NS);
    _exit(EXIT_RACE_CODE);
}

static void raise_nofile_to_hard(void)
{
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < rl.rlim_max) {
        rl.rlim_cur = rl.rlim_max;
        (void)setrlimit(RLIMIT_NOFILE, &rl);
    }
}

static int run_exit_race_row(void)
{
    int round;
    for (round = 0; round < EXIT_RACE_ROUNDS; round++) {
        pid_t child = fork();
        if (child < 0) {
            return 0;
        }
        if (child == 0) {
            _Atomic int go;
            pthread_t helper;
            int nfd = open("/dev/null", O_RDONLY);
            int filled = 0;
            int i;
            raise_nofile_to_hard();
            atomic_init(&go, 0);
            if (nfd < 0 || pthread_create(&helper, NULL, exit_race_helper, &go) != 0) {
                _exit(91);
            }
            for (i = 0; i < MAX_FILL_FDS; i++) {
                int fd = dup(nfd);
                if (fd < 0) {
                    break;
                }
                fill_fds[filled++] = fd;
            }
            if (filled < 2) {
                _exit(92);
            }
            close(fill_fds[--filled]);
            atomic_store_explicit(&go, 1, memory_order_release);
            for (i = 0; i < EXIT_RACE_MAX_ITERS; i++) {
                pthread_t th;
                int rc = pthread_create(&th, NULL, boundary_worker, (void *)(uintptr_t)9);
                if (rc == 0) {
                    (void)pthread_join(th, NULL);
                }
            }
            _exit(93);
        }
        {
            int st = 0;
            if (waitpid(child, &st, 0) != child || !WIFEXITED(st) || WEXITSTATUS(st) != EXIT_RACE_CODE) {
                return 0;
            }
        }
    }
    return 1;
}

static int run_redox_hold(const char *go1, const char *go2, const char *label)
{
    int null_fd = -1;
    int filled = 0;
    int fill_errno = 0;
    int eagain1 = 0, other1 = 0, ok1 = 0;
    int eagain2 = 0, other2 = 0, ok2 = 0;
    int boundary3 = 0;
    int dworker_err = -1;
    int dself_err = -1;
    int dother_err = -1;
    int wsurv = 0;
    int exit_race = 0;
    int i;
    int all_ok = 1;

    memset(fill_fds, -1, sizeof(fill_fds));

    printf("PCF_BEFORE_READY label=%s pid=%ld\n", label, (long)getpid());
    fflush(stdout);

    if (wait_for_file(go1) != 0) {
        fprintf(stderr, "PCF_ERR timeout waiting for %s\n", go1);
        return 1;
    }

    raise_nofile_to_hard();

    null_fd = open("/dev/null", O_RDONLY);
    if (null_fd < 0) {
        fprintf(stderr, "PCF_ERR open /dev/null errno=%d\n", errno);
        return 1;
    }

    for (i = 0; i < MAX_FILL_FDS; i++) {
        int fd = dup(null_fd);
        if (fd < 0) {
            fill_errno = errno;
            break;
        }
        fill_fds[filled++] = fd;
    }

    if (fill_errno != EMFILE || filled < 4) {
        fprintf(stderr, "PCF_ERR fill failed filled=%d errno=%d\n", filled, fill_errno);
        all_ok = 0;
    } else {
        close(fill_fds[--filled]);
        for (i = 0; i < ATTEMPTS_PER_SLOT; i++) {
            pthread_t th;
            int rc = pthread_create(&th, NULL, boundary_worker, (void *)(uintptr_t)1);
            if (rc == EAGAIN) {
                eagain1++;
            } else if (rc == 0) {
                ok1++;
                (void)pthread_join(th, NULL);
            } else {
                other1++;
            }
        }

        close(fill_fds[--filled]);
        for (i = 0; i < ATTEMPTS_PER_SLOT; i++) {
            pthread_t th;
            int rc = pthread_create(&th, NULL, boundary_worker, (void *)(uintptr_t)2);
            if (rc == EAGAIN) {
                eagain2++;
            } else if (rc == 0) {
                ok2++;
                (void)pthread_join(th, NULL);
            } else {
                other2++;
            }
        }

        close(fill_fds[--filled]);
        {
            pthread_t th;
            void *ret = NULL;
            int rc = pthread_create(&th, NULL, boundary_worker, (void *)(uintptr_t)3);
            if (rc == 0) {
                if (pthread_join(th, &ret) == 0 && (uintptr_t)ret == (uintptr_t)MAGIC_BOUNDARY) {
                    boundary3 = 1;
                }
            }
        }
    }

    for (i = 0; i < filled; i++) {
        close(fill_fds[i]);
    }
    close(null_fd);

    {
        live_worker_state_t st;
        pthread_t th;
        void *ret = NULL;
        uint64_t meta = THREAD_CALL_DISCARD_UNSTARTED;
        atomic_init(&st.thr_fd, 0);
        atomic_init(&st.ready, 0);
        atomic_init(&st.release, 0);

        if (pthread_create(&th, NULL, live_worker, &st) == 0) {
            for (i = 0; i < MAX_WORKER_POLLS; i++) {
                if (atomic_load_explicit(&st.ready, memory_order_acquire) != 0) {
                    break;
                }
                sleep_ns(WORKER_POLL_NS);
            }
            if (atomic_load_explicit(&st.ready, memory_order_acquire) != 0) {
                size_t wfd = atomic_load_explicit(&st.thr_fd, memory_order_acquire);
                size_t r1 = redox_sys_call_v0(wfd, NULL, 0, 0, &meta, 1);
                size_t r2 = redox_sys_call_v0(redox_cur_thrfd_v0(), NULL, 0, 0, &meta, 1);
                dworker_err = raw_to_errno(r1);
                dself_err = raw_to_errno(r2);
            }
            atomic_store_explicit(&st.release, 1, memory_order_release);
            if (pthread_join(th, &ret) == 0 && (uintptr_t)ret == (uintptr_t)MAGIC_SURVIVOR) {
                wsurv = 1;
            }
        }
    }

    {
        size_t inherited_thr = redox_dup_v1(redox_cur_thrfd_v0(), NULL, 0);
        if (raw_to_errno(inherited_thr) == 0) {
            pid_t child = fork();
            if (child == 0) {
                uint64_t meta = THREAD_CALL_DISCARD_UNSTARTED;
                size_t rc = redox_sys_call_v0(inherited_thr, NULL, 0, 0, &meta, 1);
                int e = raw_to_errno(rc);
                _exit(e > 0 && e < 126 ? e : 125);
            }
            if (child > 0) {
                int st = 0;
                if (waitpid(child, &st, 0) == child && WIFEXITED(st)) {
                    dother_err = WEXITSTATUS(st);
                }
            }
            (void)redox_close_v1(inherited_thr);
        }
    }

    exit_race = run_exit_race_row();

    if (eagain1 != ATTEMPTS_PER_SLOT || other1 != 0 || ok1 != 0 ||
        eagain2 != ATTEMPTS_PER_SLOT || other2 != 0 || ok2 != 0 ||
        boundary3 != 1 || dworker_err != EBUSY || dself_err != EBUSY ||
        dother_err != EPERM || wsurv != 1 || exit_race != 1) {
        all_ok = 0;
    }

    printf(
        "PCF_AFTER_READY label=%s pid=%ld filled=%d eagain1=%d other1=%d ok1=%d "
        "eagain2=%d other2=%d ok2=%d boundary3=%d dworker=%d dself=%d dother=%d wsurv=%d exitrace=%d\n",
        label,
        (long)getpid(),
        filled,
        eagain1,
        other1,
        ok1,
        eagain2,
        other2,
        ok2,
        boundary3,
        dworker_err,
        dself_err,
        dother_err,
        wsurv,
        exit_race
    );
    fflush(stdout);

    if (wait_for_file(go2) != 0) {
        fprintf(stderr, "PCF_ERR timeout waiting for %s\n", go2);
        return 1;
    }

    printf("PCF_DONE label=%s pid=%ld ok=%d\n", label, (long)getpid(), all_ok);
    fflush(stdout);
    return all_ok ? 0 : 1;
}
#endif

static int run_linux_diff(void)
{
    struct rlimit rl;
    int null_fd;
    int fds[LINUX_NOFILE_LIMIT + 16];
    int filled = 0;
    int fill_errno = 0;
    int slot;
    int fail_ok = 0;
    int post_ok = 0;
    int i;

    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
        fprintf(stderr, "LINUX_ERR getrlimit errno=%d\n", errno);
        return 1;
    }
    rl.rlim_cur = LINUX_NOFILE_LIMIT;
    if (rl.rlim_max < rl.rlim_cur) {
        rl.rlim_cur = rl.rlim_max;
    }
    if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
        fprintf(stderr, "LINUX_ERR setrlimit errno=%d\n", errno);
        return 1;
    }

    raise_nofile_to_hard();

    null_fd = open("/dev/null", O_RDONLY);
    if (null_fd < 0) {
        fprintf(stderr, "LINUX_ERR open /dev/null errno=%d\n", errno);
        return 1;
    }

    for (i = 0; i < LINUX_NOFILE_LIMIT + 16; i++) {
        int fd = dup(null_fd);
        if (fd < 0) {
            fill_errno = errno;
            break;
        }
        fds[filled++] = fd;
    }
    if (fill_errno != EMFILE || filled < 4) {
        fprintf(stderr, "LINUX_ERR fill failed filled=%d errno=%d\n", filled, fill_errno);
        return 1;
    }

    for (slot = 1; slot <= 3; slot++) {
        pthread_t th;
        void *ret = NULL;
        close(fds[--filled]);
        int rc = pthread_create(&th, NULL, boundary_worker, (void *)(uintptr_t)slot);
        if (rc != 0 || pthread_join(th, &ret) != 0 || (uintptr_t)ret != (uintptr_t)MAGIC_BOUNDARY) {
            fprintf(stderr, "LINUX_ERR slot=%d rc=%d\n", slot, rc);
            return 1;
        }
    }

    for (i = 0; i < filled; i++) {
        close(fds[i]);
    }
    close(null_fd);

    for (i = 0; i < ATTEMPTS_PER_SLOT; i++) {
        pthread_attr_t attr;
        pthread_t th;
        if (pthread_attr_init(&attr) != 0) {
            return 1;
        }
        if (pthread_attr_setstacksize(&attr, (size_t)1 << 46) == 0) {
            int rc = pthread_create(&th, &attr, boundary_worker, (void *)(uintptr_t)4);
            if (rc != 0) {
                fail_ok++;
            } else {
                (void)pthread_join(th, NULL);
            }
        } else {
            fail_ok++;
        }
        (void)pthread_attr_destroy(&attr);
    }

    {
        pthread_t th;
        void *ret = NULL;
        if (pthread_create(&th, NULL, boundary_worker, (void *)(uintptr_t)5) == 0 &&
            pthread_join(th, &ret) == 0 && (uintptr_t)ret == (uintptr_t)MAGIC_BOUNDARY) {
            post_ok = 1;
        }
    }

    printf(
        "LINUX_DIFF PASS emfile_slots_ok=3 failed_attempts=%d post_join_ok=%d\n",
        fail_ok,
        post_ok
    );
    return (fail_ok == ATTEMPTS_PER_SLOT && post_ok == 1) ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--linux") == 0) {
        return run_linux_diff();
    }
#ifdef __redox__
    if (argc == 5 && strcmp(argv[1], "--hold") == 0) {
        return run_redox_hold(argv[2], argv[3], argv[4]);
    }
#endif
    fprintf(stderr, "usage: %s --linux | --hold <go1> <go2> <label>\n", argv[0]);
    return 2;
}
