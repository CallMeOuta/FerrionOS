#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

ssize_t bw_raw_read(int fd, void *buf, size_t len, int *err_out);
ssize_t bw_raw_pread(int fd, void *buf, size_t len, int64_t offset, int *err_out);
pid_t bw_raw_waitpid(pid_t pid, int *status_out, int options, int *err_out);
int bw_open_self_status(int *err_out);
int bw_send_context_interrupt(int status_fd, int *err_out);
int bw_raw_futex_wait(
    int32_t *addr,
    int32_t expected,
    int has_deadline,
    int64_t deadline_sec,
    int32_t deadline_nsec,
    int *err_out);
int bw_raw_futex_wake(int32_t *addr, int32_t count, int *err_out);
int bw_raw_nanosleep(
    int64_t req_sec,
    int32_t req_nsec,
    int64_t *rem_sec,
    int32_t *rem_nsec,
    int *err_out);
int bw_raw_event_read_timeout(int ep_fd, size_t timeout_ms, size_t *out_id, int *err_out);

enum {
    RAW_SMOKE_EXIT_CODE = 42,
    RAW_SMOKE_WATCHDOG_S = 15,
    CTRL_SIG_ROUNDS = 10,
    CTRL_SIG_SEND_DELAY_MS = 30,
    CTRL_SIG_FALLBACK_MS = 500,
    CTRL_SIG_WATCHDOG_S = 20,
    CTRL_STOP_ROUNDS = 10,
    CTRL_STOP_SEND_DELAY_MS = 30,
    CTRL_STOP_HOLD_MS = 30,
    CTRL_STOP_FALLBACK_MS = 500,
    CTRL_STOP_DONE_WAIT_MS = 1000,
    CTRL_STOP_WATCHDOG_S = 30,
    CTRL_INTR_ROUNDS = 10,
    CTRL_INTR_SEND_DELAY_MS = 30,
    CTRL_INTR_COMPLETE_DELAY_MS = 80,
    CTRL_INTR_TIMED_WAIT_MS = 150,
    CTRL_INTR_ACK_WAIT_STEPS = 5000,
    CTRL_INTR_WATCHDOG_S = 45,
    CTRL_TIMED_STOP_ROUNDS = 5,
    CTRL_TIMED_STOP_SHORT_WAIT_MS = 200,
    CTRL_TIMED_STOP_SHORT_SEND_MS = 30,
    CTRL_TIMED_STOP_SHORT_HOLD_MS = 40,
    CTRL_TIMED_STOP_SHORT_MIN_MS = 140,
    CTRL_TIMED_STOP_PAST_WAIT_MS = 80,
    CTRL_TIMED_STOP_PAST_SEND_MS = 25,
    CTRL_TIMED_STOP_PAST_HOLD_MS = 140,
    CTRL_TIMED_STOP_MAX_MS = 5000,
    CTRL_TIMED_STOP_WATCHDOG_S = 45,
    PARTA_ROUNDS = 50,
    PARTA_CONTROL_ROUNDS = 10,
    PARTA_EARLY_WAIT_MS = 200,
    PARTA_WAKE_DELAY_MS = 5,
    PARTA_CONTROL_WAIT_MS = 20,
    PARTA_FALLBACK_MS = 450,
    PARTA_WATCHDOG_S = 60,
    PARTA2_ROUNDS = 50,
    PARTA2_CONTROL_ROUNDS = 10,
    PARTA2_WAIT_MS = 20,
    PARTA2_BROADCAST_MS = 50,
    PARTA2_FALLBACK_MS = 450,
    PARTA2_WATCHDOG_S = 60,
    PARTB_CONTROL_ROUNDS = 200,
    PARTB_CONTROL_WAIT_MS = 5,
    PARTB_CONTROL_CHILD_MS = 15,
    PARTB_CONTROL_WATCHDOG_S = 30,
    PART_RUN_SECS = 10,
    PART_WATCHDOG_S = 22,
    MAX_SWEEP_WORKERS = 2,
    SWEEP_MAX_US = 120,
    SWEEP_STEP_US = 2,
    NUM_LEAD_BUCKETS = (SWEEP_MAX_US / SWEEP_STEP_US) + 1,
    ARM_OFFSET_US = 2000,
    EARLY_WAKE_US = 200,
    UNBLOCK_THRESHOLD_MS = 20,
    MAX_PART_ROUNDS = 20000,
    MAX_FORK_CHILDREN = 20000,
    MAX_PUMPER_YIELDS = 50000000,
    MAX_HELPER_LOOPS = 50000000,
    MAX_SPIN_ITERS = 20000000,
    MAX_DIR_ENTRIES = 1024,
    TSC_CAL_MS = 50,
    NVME_BLOCK_BYTES = 4096,
    NVME_LBA_SPAN = 256,
    ZERO_CHECK_BYTES = 64,
    RAND_CHECK_BYTES = 32,
    MAX_PROBE_IO_RETRIES = 16,
    SIGNAL_WAIT_MAX_EINTR = 64,
    SIGNAL_WAIT_SEND_DELAY_MS = 50,
    SIGNAL_WAIT_STOP_DELAY_MS = 80,
    SIGNAL_WAIT_FIRST_TIMEOUT_MS = 400,
    SIGNAL_WAIT_RETRY_TIMEOUT_MS = 150,
    SIGNAL_WAIT_TIMER_PERIOD_MS = 50,
    SIGNAL_WAIT_TIMER_WAIT_MS = 1000,
    SIGNAL_WAIT_TIMER_POLL_MS = 20,
    SIGNAL_WAIT_MAX_TIMER_POLLS = 100,
    SIGNAL_WAIT_WATCHDOG_S = 15,
    NS_PER_SEC = 1000000000LL,
    NS_PER_MS = 1000000LL,
    NS_PER_US = 1000LL
};

static double g_ticks_per_us = 1000.0;

static uint64_t read_tsc(void) {
#if defined(__x86_64__)
    uint32_t lo = 0;
    uint32_t hi = 0;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | (uint64_t)lo;
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * (uint64_t)NS_PER_SEC + (uint64_t)ts.tv_nsec;
#endif
}

static int64_t monotonic_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * NS_PER_SEC + (int64_t)ts.tv_nsec;
}

static struct timespec ns_to_timespec(int64_t ns) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ns / NS_PER_SEC);
    ts.tv_nsec = (long)(ns % NS_PER_SEC);
    return ts;
}

static int init_monotonic_cond(pthread_cond_t *cond) {
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr) != 0) {
        return -1;
    }
    int rc = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (rc == 0) {
        rc = pthread_cond_init(cond, &attr);
    }
    (void)pthread_condattr_destroy(&attr);
    return rc == 0 ? 0 : -1;
}

static int calibrate_tsc(void) {
    int64_t t0 = monotonic_ns();
    uint64_t c0 = read_tsc();
    struct timespec ts = {0, TSC_CAL_MS * NS_PER_MS};
    (void)nanosleep(&ts, NULL);
    uint64_t c1 = read_tsc();
    int64_t t1 = monotonic_ns();
    int64_t dns = t1 - t0;
    uint64_t dtsc = c1 - c0;
    if (dns <= 0 || dtsc == 0) {
        return -1;
    }
    g_ticks_per_us = ((double)dtsc * 1000.0) / (double)dns;
    return 0;
}

static void spin_until_tsc(uint64_t target) {
    for (int i = 0; i < MAX_SPIN_ITERS; i++) {
        if (read_tsc() >= target) {
            break;
        }
    }
}

static int check_unpartitioned_disk(const char *disk_path) {
    if (strncmp(disk_path, "/scheme/disk.", 13) != 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR invalid disk path %s\n", disk_path);
        return -1;
    }
    const char *slash = strrchr(disk_path, '/');
    if (slash == NULL || slash == disk_path || slash[1] == '\0') {
        fprintf(stderr, "BLOCKED-WAIT-ERROR missing unit in %s\n", disk_path);
        return -1;
    }
    size_t dir_len = (size_t)(slash - disk_path);
    if (dir_len >= 256) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR disk path too long\n");
        return -1;
    }
    char dir_path[256];
    memcpy(dir_path, disk_path, dir_len);
    dir_path[dir_len] = '\0';
    const char *unit = slash + 1;

    DIR *dir = opendir(dir_path);
    if (dir == NULL) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR opendir %s failed errno=%d\n", dir_path, errno);
        return -1;
    }
    int found_unit = 0;
    for (int i = 0; i < MAX_DIR_ENTRIES; i++) {
        struct dirent *ent = readdir(dir);
        if (ent == NULL) {
            break;
        }
        const char *name = ent->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
            continue;
        }
        if (strchr(name, 'p') != NULL) {
            fprintf(stderr, "BLOCKED-WAIT-ERROR refusing partitioned disk %s entry %s\n", dir_path, name);
            (void)closedir(dir);
            return -1;
        }
        if (strcmp(name, unit) == 0) {
            found_unit = 1;
        }
    }
    (void)closedir(dir);
    if (!found_unit) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR unit %s not found in %s\n", unit, dir_path);
        return -1;
    }
    return 0;
}

typedef struct {
    pthread_mutex_t mtx;
    pthread_cond_t cond;
    int pfd[2];
    atomic_int mode;
    atomic_int round_req;
    atomic_int round_ack;
    atomic_int read_done;
    atomic_int stop;
    atomic_int_fast64_t arm_ns;
} PartAState;

enum {
    PARTA_MODE_EARLY = 1,
    PARTA_MODE_CONTROL = 2
};

static void *parta_helper(void *arg) {
    PartAState *st = (PartAState *)arg;
    int done_id = 0;
    for (int loop = 0; loop < MAX_HELPER_LOOPS && !atomic_load(&st->stop); loop++) {
        int req_id = atomic_load(&st->round_req);
        if (req_id <= done_id) {
            struct timespec ts = {0, 1 * NS_PER_MS};
            (void)nanosleep(&ts, NULL);
            continue;
        }
        int mode = atomic_load(&st->mode);
        if (mode == PARTA_MODE_EARLY) {
            (void)pthread_mutex_lock(&st->mtx);
            (void)pthread_mutex_unlock(&st->mtx);
            struct timespec ws = {0, PARTA_WAKE_DELAY_MS * NS_PER_MS};
            (void)nanosleep(&ws, NULL);
            (void)pthread_cond_signal(&st->cond);
        }
        int64_t base_ns = atomic_load(&st->arm_ns);
        int64_t fb_ns = base_ns + (int64_t)PARTA_FALLBACK_MS * NS_PER_MS;
        for (int step = 0; step < 500 && !atomic_load(&st->stop); step++) {
            if (atomic_load(&st->read_done)) {
                break;
            }
            if (monotonic_ns() >= fb_ns) {
                char b = 1;
                (void)write(st->pfd[1], &b, 1);
                break;
            }
            struct timespec ts = {0, 2 * NS_PER_MS};
            (void)nanosleep(&ts, NULL);
        }
        done_id = req_id;
        atomic_store(&st->round_ack, done_id);
    }
    return NULL;
}

static int run_part_a(void) {
    PartAState st;
    memset(&st, 0, sizeof(st));
    if (pthread_mutex_init(&st.mtx, NULL) != 0 || init_monotonic_cond(&st.cond) != 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR parta init failed\n");
        return 2;
    }
    if (pipe(st.pfd) != 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR parta pipe failed errno=%d\n", errno);
        return 2;
    }
    atomic_init(&st.mode, 0);
    atomic_init(&st.round_req, 0);
    atomic_init(&st.round_ack, 0);
    atomic_init(&st.read_done, 0);
    atomic_init(&st.stop, 0);
    atomic_init(&st.arm_ns, 0);

    pthread_t helper_tid;
    if (pthread_create(&helper_tid, NULL, parta_helper, &st) != 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR parta pthread_create failed\n");
        return 2;
    }

    int early_ok = 0;
    int early_eintr = 0;
    int early_data = 0;
    int early_other = 0;
    int64_t early_min_ms = -1;
    int64_t early_max_ms = -1;

    int ctrl_timedout = 0;
    int ctrl_eintr = 0;
    int ctrl_data = 0;
    int ctrl_other = 0;
    int64_t ctrl_min_ms = -1;
    int64_t ctrl_max_ms = -1;

    int total_rounds = PARTA_ROUNDS + PARTA_CONTROL_ROUNDS;
    for (int r = 0; r < total_rounds; r++) {
        int id = r + 1;
        int is_early = (r < PARTA_ROUNDS);
        int wait_ms = is_early ? PARTA_EARLY_WAIT_MS : PARTA_CONTROL_WAIT_MS;
        (void)pthread_mutex_lock(&st.mtx);
        int64_t arm_ns = monotonic_ns();
        struct timespec abstime = ns_to_timespec(arm_ns + (int64_t)wait_ms * NS_PER_MS);
        atomic_store(&st.arm_ns, arm_ns);
        atomic_store(&st.read_done, 0);
        atomic_store(&st.mode, is_early ? PARTA_MODE_EARLY : PARTA_MODE_CONTROL);
        atomic_store(&st.round_req, id);
        int wrc = pthread_cond_timedwait(&st.cond, &st.mtx, &abstime);
        (void)pthread_mutex_unlock(&st.mtx);

        char buf = 0;
        int saved_errno = 0;
        ssize_t n = bw_raw_read(st.pfd[0], &buf, 1, &saved_errno);
        int64_t elapsed_ms = (monotonic_ns() - arm_ns) / NS_PER_MS;
        atomic_store(&st.read_done, 1);

        if (is_early) {
            if (wrc == 0) {
                early_ok++;
            }
            if (n == -1 && saved_errno == EINTR) {
                early_eintr++;
            } else if (n == 1) {
                early_data++;
            } else {
                early_other++;
            }
            if (early_min_ms < 0 || elapsed_ms < early_min_ms) {
                early_min_ms = elapsed_ms;
            }
            if (elapsed_ms > early_max_ms) {
                early_max_ms = elapsed_ms;
            }
        } else {
            if (wrc == ETIMEDOUT) {
                ctrl_timedout++;
            }
            if (n == -1 && saved_errno == EINTR) {
                ctrl_eintr++;
            } else if (n == 1) {
                ctrl_data++;
            } else {
                ctrl_other++;
            }
            if (ctrl_min_ms < 0 || elapsed_ms < ctrl_min_ms) {
                ctrl_min_ms = elapsed_ms;
            }
            if (elapsed_ms > ctrl_max_ms) {
                ctrl_max_ms = elapsed_ms;
            }
        }

        for (int wait_it = 0; wait_it < 2000; wait_it++) {
            if (atomic_load(&st.round_ack) >= id) {
                break;
            }
            struct timespec ts = {0, 1 * NS_PER_MS};
            (void)nanosleep(&ts, NULL);
        }
        int fl = fcntl(st.pfd[0], F_GETFL, 0);
        if (fl >= 0) {
            (void)fcntl(st.pfd[0], F_SETFL, fl | O_NONBLOCK);
            char drain[16];
            for (int d = 0; d < 16; d++) {
                if (read(st.pfd[0], drain, sizeof(drain)) <= 0) {
                    break;
                }
            }
            (void)fcntl(st.pfd[0], F_SETFL, fl);
        }
    }

    atomic_store(&st.stop, 1);
    (void)pthread_join(helper_tid, NULL);
    (void)close(st.pfd[0]);
    (void)close(st.pfd[1]);
    (void)pthread_cond_destroy(&st.cond);
    (void)pthread_mutex_destroy(&st.mtx);

    printf("BLOCKED-WAIT-PARTA early_rounds=%d early_ok=%d early_eintr=%d early_data=%d early_other=%d early_min_ms=%lld early_max_ms=%lld ctrl_rounds=%d ctrl_timedout=%d ctrl_eintr=%d ctrl_data=%d ctrl_other=%d ctrl_min_ms=%lld ctrl_max_ms=%lld\n",
           PARTA_ROUNDS, early_ok, early_eintr, early_data, early_other,
           (long long)early_min_ms, (long long)early_max_ms,
           PARTA_CONTROL_ROUNDS, ctrl_timedout, ctrl_eintr, ctrl_data, ctrl_other,
           (long long)ctrl_min_ms, (long long)ctrl_max_ms);
    fflush(stdout);
    return 0;
}

typedef struct {
    pthread_mutex_t mtx;
    pthread_cond_t cond;
    int pfd[2];
    atomic_int do_bcast;
    atomic_int round_req;
    atomic_int round_ack;
    atomic_int read_done;
    atomic_int stop;
    atomic_int_fast64_t read_start_ns;
} PartA2State;

static void *parta2_helper(void *arg) {
    PartA2State *st = (PartA2State *)arg;
    int done_id = 0;
    for (int loop = 0; loop < MAX_HELPER_LOOPS && !atomic_load(&st->stop); loop++) {
        int req_id = atomic_load(&st->round_req);
        if (req_id <= done_id) {
            struct timespec ts = {0, 1 * NS_PER_MS};
            (void)nanosleep(&ts, NULL);
            continue;
        }
        int64_t base_ns = atomic_load(&st->read_start_ns);
        int do_bcast = atomic_load(&st->do_bcast);
        int bcast_sent = 0;
        int64_t bcast_ns = base_ns + (int64_t)PARTA2_BROADCAST_MS * NS_PER_MS;
        int64_t fb_ns = base_ns + (int64_t)PARTA2_FALLBACK_MS * NS_PER_MS;
        for (int step = 0; step < 500 && !atomic_load(&st->stop); step++) {
            if (atomic_load(&st->read_done)) {
                break;
            }
            int64_t now_ns = monotonic_ns();
            if (do_bcast && !bcast_sent && now_ns >= bcast_ns) {
                (void)pthread_cond_broadcast(&st->cond);
                bcast_sent = 1;
            }
            if (now_ns >= fb_ns) {
                char b = 1;
                (void)write(st->pfd[1], &b, 1);
                break;
            }
            struct timespec ts = {0, 2 * NS_PER_MS};
            (void)nanosleep(&ts, NULL);
        }
        done_id = req_id;
        atomic_store(&st->round_ack, done_id);
    }
    return NULL;
}

static int run_part_a2(void) {
    PartA2State st;
    memset(&st, 0, sizeof(st));
    if (pthread_mutex_init(&st.mtx, NULL) != 0 || init_monotonic_cond(&st.cond) != 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR parta2 init failed\n");
        return 2;
    }
    if (pipe(st.pfd) != 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR parta2 pipe failed errno=%d\n", errno);
        return 2;
    }
    atomic_init(&st.do_bcast, 0);
    atomic_init(&st.round_req, 0);
    atomic_init(&st.round_ack, 0);
    atomic_init(&st.read_done, 0);
    atomic_init(&st.stop, 0);
    atomic_init(&st.read_start_ns, 0);

    pthread_t helper_tid;
    if (pthread_create(&helper_tid, NULL, parta2_helper, &st) != 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR parta2 pthread_create failed\n");
        return 2;
    }

    int bcast_timedout = 0;
    int bcast_eintr = 0;
    int bcast_data = 0;
    int bcast_other = 0;
    int64_t bcast_min_ms = -1;
    int64_t bcast_max_ms = -1;

    int ctrl_timedout = 0;
    int ctrl_eintr = 0;
    int ctrl_data = 0;
    int ctrl_other = 0;
    int64_t ctrl_min_ms = -1;
    int64_t ctrl_max_ms = -1;

    int total_rounds = PARTA2_ROUNDS + PARTA2_CONTROL_ROUNDS;
    for (int r = 0; r < total_rounds; r++) {
        int id = r + 1;
        int is_bcast = (r < PARTA2_ROUNDS);
        (void)pthread_mutex_lock(&st.mtx);
        struct timespec abstime = ns_to_timespec(monotonic_ns() + (int64_t)PARTA2_WAIT_MS * NS_PER_MS);
        int wrc = pthread_cond_timedwait(&st.cond, &st.mtx, &abstime);
        (void)pthread_mutex_unlock(&st.mtx);

        int64_t read_start_ns = monotonic_ns();
        atomic_store(&st.read_start_ns, read_start_ns);
        atomic_store(&st.read_done, 0);
        atomic_store(&st.do_bcast, is_bcast ? 1 : 0);
        atomic_store(&st.round_req, id);

        char buf = 0;
        int saved_errno = 0;
        ssize_t n = bw_raw_read(st.pfd[0], &buf, 1, &saved_errno);
        int64_t elapsed_ms = (monotonic_ns() - read_start_ns) / NS_PER_MS;
        atomic_store(&st.read_done, 1);

        if (is_bcast) {
            if (wrc == ETIMEDOUT) {
                bcast_timedout++;
            }
            if (n == -1 && saved_errno == EINTR) {
                bcast_eintr++;
            } else if (n == 1) {
                bcast_data++;
            } else {
                bcast_other++;
            }
            if (bcast_min_ms < 0 || elapsed_ms < bcast_min_ms) {
                bcast_min_ms = elapsed_ms;
            }
            if (elapsed_ms > bcast_max_ms) {
                bcast_max_ms = elapsed_ms;
            }
        } else {
            if (wrc == ETIMEDOUT) {
                ctrl_timedout++;
            }
            if (n == -1 && saved_errno == EINTR) {
                ctrl_eintr++;
            } else if (n == 1) {
                ctrl_data++;
            } else {
                ctrl_other++;
            }
            if (ctrl_min_ms < 0 || elapsed_ms < ctrl_min_ms) {
                ctrl_min_ms = elapsed_ms;
            }
            if (elapsed_ms > ctrl_max_ms) {
                ctrl_max_ms = elapsed_ms;
            }
        }

        for (int wait_it = 0; wait_it < 2000; wait_it++) {
            if (atomic_load(&st.round_ack) >= id) {
                break;
            }
            struct timespec ts = {0, 1 * NS_PER_MS};
            (void)nanosleep(&ts, NULL);
        }
        int fl = fcntl(st.pfd[0], F_GETFL, 0);
        if (fl >= 0) {
            (void)fcntl(st.pfd[0], F_SETFL, fl | O_NONBLOCK);
            char drain[16];
            for (int d = 0; d < 16; d++) {
                if (read(st.pfd[0], drain, sizeof(drain)) <= 0) {
                    break;
                }
            }
            (void)fcntl(st.pfd[0], F_SETFL, fl);
        }
    }

    atomic_store(&st.stop, 1);
    (void)pthread_join(helper_tid, NULL);
    (void)close(st.pfd[0]);
    (void)close(st.pfd[1]);
    (void)pthread_cond_destroy(&st.cond);
    (void)pthread_mutex_destroy(&st.mtx);

    printf("BLOCKED-WAIT-PARTA2 bcast_rounds=%d bcast_timedout=%d bcast_eintr=%d bcast_data=%d bcast_other=%d bcast_min_ms=%lld bcast_max_ms=%lld ctrl_rounds=%d ctrl_timedout=%d ctrl_eintr=%d ctrl_data=%d ctrl_other=%d ctrl_min_ms=%lld ctrl_max_ms=%lld\n",
           PARTA2_ROUNDS, bcast_timedout, bcast_eintr, bcast_data, bcast_other,
           (long long)bcast_min_ms, (long long)bcast_max_ms,
           PARTA2_CONTROL_ROUNDS, ctrl_timedout, ctrl_eintr, ctrl_data, ctrl_other,
           (long long)ctrl_min_ms, (long long)ctrl_max_ms);
    fflush(stdout);
    return 0;
}

enum {
    SWEEP_TARGET_UDS = 1,
    SWEEP_TARGET_NVME = 2,
    SWEEP_TARGET_PROCMGR = 3
};

typedef struct {
    int target;
    int num_workers;
    int enable_pumper;
    int enable_forker;
    int sv[MAX_SWEEP_WORKERS][2];
    int disk_fd;
    pid_t live_child;
    pthread_t worker_tids[MAX_SWEEP_WORKERS];
    pthread_mutex_t mtx[MAX_SWEEP_WORKERS];
    pthread_cond_t cond[MAX_SWEEP_WORKERS];
    atomic_int arm_state[MAX_SWEEP_WORKERS];
    atomic_uint_fast64_t enter_tsc[MAX_SWEEP_WORKERS];
    atomic_int fallback_fired[MAX_SWEEP_WORKERS];
    atomic_uint_fast64_t send_started[MAX_SWEEP_WORKERS];
    atomic_uint_fast64_t send_done[MAX_SWEEP_WORKERS];
    atomic_int stop;
    uint64_t rounds[MAX_SWEEP_WORKERS];
    uint64_t armed_ok[MAX_SWEEP_WORKERS];
    uint64_t eintr[MAX_SWEEP_WORKERS];
    uint64_t fallback_eintr[MAX_SWEEP_WORKERS];
    uint64_t stale_eintr[MAX_SWEEP_WORKERS];
    uint64_t ok[MAX_SWEEP_WORKERS];
    uint64_t err[MAX_SWEEP_WORKERS];
    uint64_t w0_rounds[MAX_SWEEP_WORKERS];
    uint64_t w0_eintr[MAX_SWEEP_WORKERS];
    uint64_t wto_rounds[MAX_SWEEP_WORKERS];
    uint64_t wto_eintr[MAX_SWEEP_WORKERS];
    uint64_t woth_rounds[MAX_SWEEP_WORKERS];
    uint64_t woth_eintr[MAX_SWEEP_WORKERS];
    int last_woth[MAX_SWEEP_WORKERS];
    uint64_t buckets[MAX_SWEEP_WORKERS][NUM_LEAD_BUCKETS];
    atomic_uint_fast64_t forks_done;
    atomic_uint_fast64_t fallbacks_sent;
} SweepState;

typedef struct {
    SweepState *st;
    int idx;
} SweepWorkerArg;

static volatile sig_atomic_t g_worker_sig_count[MAX_SWEEP_WORKERS];

static void worker_sig_handler(int sig) {
    if (sig == SIGUSR1) {
        g_worker_sig_count[0]++;
    } else if (sig == SIGUSR2) {
        g_worker_sig_count[1]++;
    }
}

static int worker_signal_for(int idx) {
    return (idx == 0) ? SIGUSR1 : SIGUSR2;
}

static void *sweep_waker_thread(void *arg) {
    SweepState *st = (SweepState *)arg;
    uint64_t wake_ticks = (uint64_t)(EARLY_WAKE_US * g_ticks_per_us);
    for (int loop = 0; loop < MAX_HELPER_LOOPS && !atomic_load(&st->stop); loop++) {
        int did = 0;
        for (int i = 0; i < st->num_workers; i++) {
            if (atomic_load(&st->arm_state[i]) == 1) {
                (void)pthread_mutex_lock(&st->mtx[i]);
                (void)pthread_mutex_unlock(&st->mtx[i]);
                spin_until_tsc(read_tsc() + wake_ticks);
                atomic_store(&st->arm_state[i], 0);
                (void)pthread_cond_signal(&st->cond[i]);
                did = 1;
            }
        }
        if (!did) {
            if (st->enable_pumper) {
                (void)sched_yield();
            } else {
                struct timespec ts = {0, 100000};
                (void)nanosleep(&ts, NULL);
            }
        }
    }
    for (int i = 0; i < st->num_workers; i++) {
        (void)pthread_cond_broadcast(&st->cond[i]);
    }
    return NULL;
}

static void *sweep_pumper_thread(void *arg) {
    SweepState *st = (SweepState *)arg;
    for (int i = 0; i < MAX_PUMPER_YIELDS && !atomic_load(&st->stop); i++) {
        (void)sched_yield();
    }
    return NULL;
}

static void *sweep_unblocker_thread(void *arg) {
    SweepState *st = (SweepState *)arg;
    uint64_t thresh_ticks = (uint64_t)(UNBLOCK_THRESHOLD_MS * 1000.0 * g_ticks_per_us);
    uint64_t last_ent[MAX_SWEEP_WORKERS];
    uint64_t last_send[MAX_SWEEP_WORKERS];
    memset(last_ent, 0, sizeof(last_ent));
    memset(last_send, 0, sizeof(last_send));
    for (int loop = 0; loop < MAX_HELPER_LOOPS && !atomic_load(&st->stop); loop++) {
        uint64_t now = read_tsc();
        for (int i = 0; i < st->num_workers; i++) {
            uint64_t ent = atomic_load(&st->enter_tsc[i]);
            if (ent == 0) {
                last_ent[i] = 0;
                last_send[i] = 0;
                continue;
            }
            if (ent != last_ent[i]) {
                last_ent[i] = ent;
                last_send[i] = 0;
            }
            uint64_t ref = (last_send[i] != 0) ? last_send[i] : ent;
            if (now > ref && (now - ref) >= thresh_ticks) {
                last_send[i] = now;
                atomic_fetch_add(&st->send_started[i], 1);
                atomic_store(&st->fallback_fired[i], 1);
                atomic_fetch_add(&st->fallbacks_sent, 1);
                if (st->target == SWEEP_TARGET_UDS) {
                    char b = 1;
                    (void)write(st->sv[i][1], &b, 1);
                } else if (st->target == SWEEP_TARGET_PROCMGR) {
                    (void)pthread_kill(st->worker_tids[i], worker_signal_for(i));
                }
                atomic_fetch_add(&st->send_done[i], 1);
            }
        }
        struct timespec ts = {0, 2 * NS_PER_MS};
        (void)nanosleep(&ts, NULL);
    }
    return NULL;
}

static void *sweep_forker_thread(void *arg) {
    SweepState *st = (SweepState *)arg;
    for (int i = 0; i < MAX_FORK_CHILDREN && !atomic_load(&st->stop); i++) {
        pid_t pid = fork();
        if (pid == 0) {
            _exit(0);
        }
        if (pid < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        int status = 0;
        for (int r = 0; r < 64; r++) {
            pid_t w = waitpid(pid, &status, 0);
            if (w == pid) {
                atomic_fetch_add(&st->forks_done, 1);
                break;
            }
            if (w == -1 && errno == EINTR) {
                continue;
            }
            break;
        }
    }
    return NULL;
}

static void *sweep_worker_thread(void *arg) {
    SweepWorkerArg *wa = (SweepWorkerArg *)arg;
    SweepState *st = wa->st;
    int idx = wa->idx;
    unsigned char block_buf[NVME_BLOCK_BYTES];
    uint64_t arm_ticks = (uint64_t)(ARM_OFFSET_US * g_ticks_per_us);

    for (int round = 0; round < MAX_PART_ROUNDS && !atomic_load(&st->stop); round++) {
        int bucket = round % NUM_LEAD_BUCKETS;
        int lead_us = bucket * SWEEP_STEP_US;
        uint64_t lead_ticks = (uint64_t)(lead_us * g_ticks_per_us);

        (void)pthread_mutex_lock(&st->mtx[idx]);
        int64_t t0_ns = monotonic_ns();
        uint64_t t0_tsc = read_tsc();
        struct timespec abstime = ns_to_timespec(t0_ns + (int64_t)ARM_OFFSET_US * NS_PER_US);
        uint64_t deadline_tsc = t0_tsc + arm_ticks;
        atomic_store(&st->fallback_fired[idx], 0);
        atomic_store(&st->arm_state[idx], 1);
        int wrc = pthread_cond_timedwait(&st->cond[idx], &st->mtx[idx], &abstime);
        (void)pthread_mutex_unlock(&st->mtx[idx]);

        if (atomic_load(&st->stop)) {
            break;
        }

        if (wrc == 0) {
            uint64_t target_tsc = (deadline_tsc > lead_ticks) ? (deadline_tsc - lead_ticks) : 0;
            spin_until_tsc(target_tsc);
        }

        sig_atomic_t sig_before = g_worker_sig_count[idx];
        atomic_store(&st->enter_tsc[idx], read_tsc());
        uint64_t started_at_entry = atomic_load(&st->send_started[idx]);
        uint64_t done_at_entry = atomic_load(&st->send_done[idx]);
        uint64_t inflight = (started_at_entry > done_at_entry)
            ? (started_at_entry - done_at_entry)
            : 0;
        int is_eintr = 0;
        int is_ok = 0;
        if (st->target == SWEEP_TARGET_UDS) {
            char b = 0;
            int saved_errno = 0;
            ssize_t n = bw_raw_read(st->sv[idx][0], &b, 1, &saved_errno);
            if (n > 0) {
                is_ok = 1;
            } else if (n == -1 && saved_errno == EINTR) {
                is_eintr = 1;
            } else if (n == 0 && atomic_load(&st->stop)) {
                atomic_store(&st->enter_tsc[idx], 0);
                break;
            }
        } else if (st->target == SWEEP_TARGET_NVME) {
            off_t off = (off_t)(round % NVME_LBA_SPAN) * (off_t)NVME_BLOCK_BYTES;
            int saved_errno = 0;
            ssize_t n = bw_raw_pread(st->disk_fd, block_buf, NVME_BLOCK_BYTES, (int64_t)off, &saved_errno);
            if (n == NVME_BLOCK_BYTES) {
                is_ok = 1;
            } else if (n == -1 && saved_errno == EINTR) {
                is_eintr = 1;
            }
        } else if (st->target == SWEEP_TARGET_PROCMGR) {
            int status = 0;
            int saved_errno = 0;
            pid_t rc = bw_raw_waitpid(st->live_child, &status, 0, &saved_errno);
            if (rc == -1 && saved_errno == EINTR) {
                is_eintr = 1;
            } else if (rc > 0) {
                is_ok = 1;
            }
        }
        atomic_store(&st->enter_tsc[idx], 0);
        int fb = atomic_exchange(&st->fallback_fired[idx], 0);
        int got_sig = (g_worker_sig_count[idx] != sig_before);
        uint64_t done_at_exit = atomic_load(&st->send_done[idx]);
        if (atomic_load(&st->stop)) {
            break;
        }

        st->rounds[idx]++;
        if (wrc == 0) {
            st->armed_ok[idx]++;
        }
        st->buckets[idx][bucket]++;
        int is_fb = (fb || got_sig);
        int is_stale_eintr = (is_eintr && !is_fb && inflight > 0 && done_at_exit > done_at_entry);
        int spont_eintr = (is_eintr && !is_fb && !is_stale_eintr);
        if (wrc == 0) {
            st->w0_rounds[idx]++;
            if (spont_eintr) {
                st->w0_eintr[idx]++;
            }
        } else if (wrc == ETIMEDOUT) {
            st->wto_rounds[idx]++;
            if (spont_eintr) {
                st->wto_eintr[idx]++;
            }
        } else {
            st->woth_rounds[idx]++;
            st->last_woth[idx] = wrc;
            if (spont_eintr) {
                st->woth_eintr[idx]++;
            }
        }
        if (is_eintr) {
            if (is_fb) {
                st->fallback_eintr[idx]++;
            } else if (is_stale_eintr) {
                st->stale_eintr[idx]++;
            } else {
                st->eintr[idx]++;
            }
        } else if (is_ok) {
            st->ok[idx]++;
        } else {
            st->err[idx]++;
        }
    }
    return NULL;
}

static int run_sweep_part(int target, const char *part_tag, const char *disk_path,
                          int num_workers, int enable_pumper, int enable_forker) {
    SweepState st;
    memset(&st, 0, sizeof(st));
    st.target = target;
    st.num_workers = num_workers;
    st.enable_pumper = enable_pumper;
    st.enable_forker = enable_forker;
    st.disk_fd = -1;
    st.live_child = -1;
    for (int i = 0; i < MAX_SWEEP_WORKERS; i++) {
        st.sv[i][0] = -1;
        st.sv[i][1] = -1;
    }
    atomic_init(&st.stop, 0);
    atomic_init(&st.forks_done, 0);
    atomic_init(&st.fallbacks_sent, 0);

    for (int i = 0; i < num_workers; i++) {
        if (pthread_mutex_init(&st.mtx[i], NULL) != 0 || init_monotonic_cond(&st.cond[i]) != 0) {
            fprintf(stderr, "BLOCKED-WAIT-ERROR %s sync init failed\n", part_tag);
            return 2;
        }
        atomic_init(&st.arm_state[i], 0);
        atomic_init(&st.enter_tsc[i], 0);
        atomic_init(&st.fallback_fired[i], 0);
        atomic_init(&st.send_started[i], 0);
        atomic_init(&st.send_done[i], 0);
    }

    if (target == SWEEP_TARGET_UDS) {
        for (int i = 0; i < num_workers; i++) {
            if (socketpair(AF_UNIX, SOCK_STREAM, 0, st.sv[i]) != 0) {
                fprintf(stderr, "BLOCKED-WAIT-ERROR %s socketpair failed errno=%d\n", part_tag, errno);
                return 2;
            }
        }
    } else if (target == SWEEP_TARGET_NVME) {
        st.disk_fd = open(disk_path, O_RDONLY | O_CLOEXEC);
        if (st.disk_fd < 0) {
            fprintf(stderr, "BLOCKED-WAIT-ERROR %s open %s failed errno=%d\n", part_tag, disk_path, errno);
            return 2;
        }
    } else if (target == SWEEP_TARGET_PROCMGR) {
        for (int i = 0; i < MAX_SWEEP_WORKERS; i++) {
            g_worker_sig_count[i] = 0;
        }
        struct sigaction sa;
        sa.sa_handler = worker_sig_handler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        if (sigaction(SIGUSR1, &sa, NULL) != 0 || sigaction(SIGUSR2, &sa, NULL) != 0) {
            fprintf(stderr, "BLOCKED-WAIT-ERROR %s sigaction failed errno=%d\n", part_tag, errno);
            return 2;
        }
        st.live_child = fork();
        if (st.live_child < 0) {
            fprintf(stderr, "BLOCKED-WAIT-ERROR %s fork live child failed errno=%d\n", part_tag, errno);
            return 2;
        }
        if (st.live_child == 0) {
            for (int s = 0; s < PART_RUN_SECS + 30; s++) {
                (void)sleep(1);
            }
            _exit(0);
        }
    }

    int64_t start_ns = monotonic_ns();
    SweepWorkerArg wargs[MAX_SWEEP_WORKERS];
    for (int i = 0; i < num_workers; i++) {
        wargs[i].st = &st;
        wargs[i].idx = i;
        if (pthread_create(&st.worker_tids[i], NULL, sweep_worker_thread, &wargs[i]) != 0) {
            fprintf(stderr, "BLOCKED-WAIT-ERROR %s worker create failed\n", part_tag);
            atomic_store(&st.stop, 1);
            return 2;
        }
    }

    pthread_t waker_tid;
    pthread_t pumper_tid;
    pthread_t unblock_tid;
    pthread_t forker_tid;
    int has_unblocker = (target == SWEEP_TARGET_UDS || target == SWEEP_TARGET_PROCMGR);

    if (pthread_create(&waker_tid, NULL, sweep_waker_thread, &st) != 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR %s waker create failed\n", part_tag);
        atomic_store(&st.stop, 1);
        return 2;
    }
    if (enable_pumper && pthread_create(&pumper_tid, NULL, sweep_pumper_thread, &st) != 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR %s pumper create failed\n", part_tag);
        atomic_store(&st.stop, 1);
        return 2;
    }
    if (has_unblocker && pthread_create(&unblock_tid, NULL, sweep_unblocker_thread, &st) != 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR %s unblocker create failed\n", part_tag);
        atomic_store(&st.stop, 1);
        return 2;
    }
    if (enable_forker && pthread_create(&forker_tid, NULL, sweep_forker_thread, &st) != 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR %s forker create failed\n", part_tag);
        atomic_store(&st.stop, 1);
        return 2;
    }

    for (int s = 0; s < PART_RUN_SECS; s++) {
        (void)sleep(1);
    }
    atomic_store(&st.stop, 1);

    for (int i = 0; i < num_workers; i++) {
        (void)pthread_cond_broadcast(&st.cond[i]);
    }
    if (target == SWEEP_TARGET_UDS) {
        for (int i = 0; i < num_workers; i++) {
            if (st.sv[i][1] >= 0) {
                (void)close(st.sv[i][1]);
                st.sv[i][1] = -1;
            }
        }
    } else if (target == SWEEP_TARGET_PROCMGR) {
        (void)kill(st.live_child, SIGKILL);
        for (int i = 0; i < num_workers; i++) {
            atomic_store(&st.fallback_fired[i], 1);
            (void)pthread_kill(st.worker_tids[i], worker_signal_for(i));
        }
    }

    (void)pthread_join(waker_tid, NULL);
    if (enable_pumper) {
        (void)pthread_join(pumper_tid, NULL);
    }
    if (has_unblocker) {
        (void)pthread_join(unblock_tid, NULL);
    }
    if (enable_forker) {
        (void)pthread_join(forker_tid, NULL);
    }
    for (int i = 0; i < num_workers; i++) {
        (void)pthread_join(st.worker_tids[i], NULL);
    }

    if (st.live_child > 0) {
        (void)waitpid(st.live_child, NULL, 0);
    }
    for (int i = 0; i < num_workers; i++) {
        if (st.sv[i][0] >= 0) {
            (void)close(st.sv[i][0]);
        }
        if (st.sv[i][1] >= 0) {
            (void)close(st.sv[i][1]);
        }
        (void)pthread_cond_destroy(&st.cond[i]);
        (void)pthread_mutex_destroy(&st.mtx[i]);
    }
    if (st.disk_fd >= 0) {
        (void)close(st.disk_fd);
    }

    uint64_t total_rounds = 0;
    uint64_t total_armed = 0;
    uint64_t total_eintr = 0;
    uint64_t total_fb_eintr = 0;
    uint64_t total_stale_eintr = 0;
    uint64_t total_ok = 0;
    uint64_t total_err = 0;
    uint64_t total_w0_r = 0;
    uint64_t total_w0_e = 0;
    uint64_t total_wto_r = 0;
    uint64_t total_wto_e = 0;
    uint64_t total_woth_r = 0;
    uint64_t total_woth_e = 0;
    int last_woth = 0;
    uint64_t merged_buckets[NUM_LEAD_BUCKETS];
    memset(merged_buckets, 0, sizeof(merged_buckets));
    for (int i = 0; i < num_workers; i++) {
        total_rounds += st.rounds[i];
        total_armed += st.armed_ok[i];
        total_eintr += st.eintr[i];
        total_fb_eintr += st.fallback_eintr[i];
        total_stale_eintr += st.stale_eintr[i];
        total_ok += st.ok[i];
        total_err += st.err[i];
        total_w0_r += st.w0_rounds[i];
        total_w0_e += st.w0_eintr[i];
        total_wto_r += st.wto_rounds[i];
        total_wto_e += st.wto_eintr[i];
        total_woth_r += st.woth_rounds[i];
        total_woth_e += st.woth_eintr[i];
        if (st.last_woth[i] != 0) {
            last_woth = st.last_woth[i];
        }
        for (int b = 0; b < NUM_LEAD_BUCKETS; b++) {
            merged_buckets[b] += st.buckets[i][b];
        }
    }
    int64_t elapsed_ms = (monotonic_ns() - start_ns) / NS_PER_MS;

    printf("BLOCKED-WAIT-PART%s rounds=%llu armed_ok=%llu eintr=%llu fb_eintr=%llu stale_eintr=%llu fallbacks=%llu ok=%llu err=%llu forks=%llu w0=%llu/%llu wto=%llu/%llu woth=%llu/%llu/%d elapsed_ms=%lld\n",
           part_tag,
           (unsigned long long)total_rounds,
           (unsigned long long)total_armed,
           (unsigned long long)total_eintr,
           (unsigned long long)total_fb_eintr,
           (unsigned long long)total_stale_eintr,
           (unsigned long long)atomic_load(&st.fallbacks_sent),
           (unsigned long long)total_ok,
           (unsigned long long)total_err,
           (unsigned long long)atomic_load(&st.forks_done),
           (unsigned long long)total_w0_r,
           (unsigned long long)total_w0_e,
           (unsigned long long)total_wto_r,
           (unsigned long long)total_wto_e,
           (unsigned long long)total_woth_r,
           (unsigned long long)total_woth_e,
           last_woth,
           (long long)elapsed_ms);
    printf("BLOCKED-WAIT-LEADS part=%s buckets=", part_tag);
    for (int b = 0; b < NUM_LEAD_BUCKETS; b++) {
        printf("%s%d:%llu", b == 0 ? "" : ",", b * SWEEP_STEP_US, (unsigned long long)merged_buckets[b]);
    }
    printf("\n");
    fflush(stdout);
    return 0;
}

static int run_part_b_control(void) {
    SweepState st;
    memset(&st, 0, sizeof(st));
    atomic_init(&st.stop, 0);
    atomic_init(&st.forks_done, 0);

    pthread_mutex_t mtx;
    pthread_cond_t cond;
    if (pthread_mutex_init(&mtx, NULL) != 0 || init_monotonic_cond(&cond) != 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR bctrl sync init failed\n");
        return 2;
    }

    pthread_t forker_tid;
    if (pthread_create(&forker_tid, NULL, sweep_forker_thread, &st) != 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR bctrl forker create failed\n");
        return 2;
    }

    int64_t start_ns = monotonic_ns();
    int timedout = 0;
    int eintr = 0;
    int ok = 0;
    int err = 0;

    for (int r = 0; r < PARTB_CONTROL_ROUNDS; r++) {
        pid_t child = fork();
        if (child < 0) {
            err++;
            continue;
        }
        if (child == 0) {
            struct timespec cs = {0, PARTB_CONTROL_CHILD_MS * NS_PER_MS};
            (void)nanosleep(&cs, NULL);
            _exit(0);
        }

        (void)pthread_mutex_lock(&mtx);
        struct timespec abstime = ns_to_timespec(monotonic_ns() + (int64_t)PARTB_CONTROL_WAIT_MS * NS_PER_MS);
        int wrc = pthread_cond_timedwait(&cond, &mtx, &abstime);
        (void)pthread_mutex_unlock(&mtx);

        int status = 0;
        int saved_errno = 0;
        pid_t w = bw_raw_waitpid(child, &status, 0, &saved_errno);
        if (wrc == ETIMEDOUT) {
            timedout++;
        }
        if (w == child) {
            ok++;
        } else if (w == -1 && saved_errno == EINTR) {
            eintr++;
            for (int k = 0; k < 64; k++) {
                if (waitpid(child, &status, 0) == child) {
                    break;
                }
            }
        } else {
            err++;
        }
    }

    atomic_store(&st.stop, 1);
    (void)pthread_join(forker_tid, NULL);
    (void)pthread_cond_destroy(&cond);
    (void)pthread_mutex_destroy(&mtx);

    int64_t elapsed_ms = (monotonic_ns() - start_ns) / NS_PER_MS;
    printf("BLOCKED-WAIT-PARTBCTRL rounds=%d timedout=%d eintr=%d ok=%d err=%d fallbacks=0 forks=%llu elapsed_ms=%lld\n",
           PARTB_CONTROL_ROUNDS, timedout, eintr, ok, err,
           (unsigned long long)atomic_load(&st.forks_done),
           (long long)elapsed_ms);
    fflush(stdout);
    return 0;
}

static int run_in_child(const char *name, int watchdog_s, int (*fn)(const char *), const char *arg) {
    pid_t pid = fork();
    if (pid < 0) {
        printf("BLOCKED-WAIT-CHILD part=%s exit=-1 timed_out=0 fork_errno=%d\n", name, errno);
        fflush(stdout);
        return -1;
    }
    if (pid == 0) {
        _exit(fn(arg));
    }
    int64_t deadline_ns = monotonic_ns() + (int64_t)watchdog_s * NS_PER_SEC;
    int max_polls = watchdog_s * 10 + 20;
    for (int p = 0; p < max_polls; p++) {
        int status = 0;
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
            printf("BLOCKED-WAIT-CHILD part=%s exit=%d timed_out=0\n", name, code);
            fflush(stdout);
            return code;
        }
        if (w < 0 && errno != EINTR) {
            printf("BLOCKED-WAIT-CHILD part=%s exit=-1 timed_out=0\n", name);
            fflush(stdout);
            return -1;
        }
        if (monotonic_ns() >= deadline_ns) {
            (void)kill(pid, SIGKILL);
            for (int k = 0; k < 20; k++) {
                if (waitpid(pid, &status, WNOHANG) == pid) {
                    break;
                }
                struct timespec ts = {0, 50 * NS_PER_MS};
                (void)nanosleep(&ts, NULL);
            }
            printf("BLOCKED-WAIT-CHILD part=%s exit=-1 timed_out=1\n", name);
            fflush(stdout);
            return 1;
        }
        struct timespec ts = {0, 100 * NS_PER_MS};
        (void)nanosleep(&ts, NULL);
    }
    printf("BLOCKED-WAIT-CHILD part=%s exit=-1 timed_out=1\n", name);
    fflush(stdout);
    return 1;
}

static int part_a_entry(const char *arg) {
    (void)arg;
    return run_part_a();
}

static int part_a2_entry(const char *arg) {
    (void)arg;
    return run_part_a2();
}

static int part_c1_entry(const char *arg) {
    (void)arg;
    return run_sweep_part(SWEEP_TARGET_UDS, "C1", NULL, 2, 1, 0);
}

static int part_c2_entry(const char *arg) {
    return run_sweep_part(SWEEP_TARGET_NVME, "C2", arg, 2, 1, 0);
}

static int part_b_entry(const char *arg) {
    (void)arg;
    return run_sweep_part(SWEEP_TARGET_PROCMGR, "B", NULL, 2, 1, 1);
}

static int part_bctrl_entry(const char *arg) {
    (void)arg;
    return run_part_b_control();
}

static int part_bidle_entry(const char *arg) {
    (void)arg;
    return run_sweep_part(SWEEP_TARGET_PROCMGR, "BIDLE", NULL, 1, 0, 0);
}

static int part_bpump_entry(const char *arg) {
    (void)arg;
    return run_sweep_part(SWEEP_TARGET_PROCMGR, "BPUMP", NULL, 1, 1, 0);
}

static int run_zero_dev(void) {
    struct stat st_zero;
    struct stat st_null;
    if (stat("/scheme/zero", &st_zero) != 0 || stat("/scheme/null", &st_null) != 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR stat zero/null failed errno=%d\n", errno);
        return 2;
    }
    printf("BLOCKED-WAIT-ZERO-DEV zero=%llu null=%llu\n",
           (unsigned long long)st_zero.st_dev,
           (unsigned long long)st_null.st_dev);
    fflush(stdout);
    return 0;
}

static int run_zero_read(void) {
    int fd = open("/scheme/zero", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        printf("BLOCKED-WAIT-ZERO-READ ok=0 bytes=0 errno=%d\n", errno);
        fflush(stdout);
        return 1;
    }
    unsigned char buf[ZERO_CHECK_BYTES];
    memset(buf, 0xaa, sizeof(buf));
    ssize_t n = -1;
    int saved = 0;
    for (int i = 0; i < MAX_PROBE_IO_RETRIES; i++) {
        n = read(fd, buf, sizeof(buf));
        if (n >= 0) {
            break;
        }
        saved = errno;
        if (saved != EINTR) {
            break;
        }
    }
    (void)close(fd);
    int all_zero = (n == ZERO_CHECK_BYTES);
    for (int i = 0; all_zero && i < ZERO_CHECK_BYTES; i++) {
        if (buf[i] != 0) {
            all_zero = 0;
        }
    }
    printf("BLOCKED-WAIT-ZERO-READ ok=%d bytes=%lld errno=%d\n",
           all_zero ? 1 : 0, (long long)(n > 0 ? n : 0), saved);
    fflush(stdout);
    return all_zero ? 0 : 1;
}

static int run_rand_read(void) {
    int fd = open("/scheme/rand", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        printf("BLOCKED-WAIT-RAND-READ ok=0 bytes=0 errno=%d\n", errno);
        fflush(stdout);
        return 1;
    }
    unsigned char buf[RAND_CHECK_BYTES];
    memset(buf, 0, sizeof(buf));
    ssize_t n = -1;
    int saved = 0;
    for (int i = 0; i < MAX_PROBE_IO_RETRIES; i++) {
        n = read(fd, buf, sizeof(buf));
        if (n >= 0) {
            break;
        }
        saved = errno;
        if (saved != EINTR) {
            break;
        }
    }
    (void)close(fd);
    int any_nonzero = 0;
    for (int i = 0; n == RAND_CHECK_BYTES && i < RAND_CHECK_BYTES; i++) {
        if (buf[i] != 0) {
            any_nonzero = 1;
            break;
        }
    }
    int ok = (n == RAND_CHECK_BYTES && any_nonzero);
    printf("BLOCKED-WAIT-RAND-READ ok=%d bytes=%lld errno=%d\n",
           ok ? 1 : 0, (long long)(n > 0 ? n : 0), saved);
    fflush(stdout);
    return ok ? 0 : 1;
}

static int run_disk_read(const char *disk_path) {
    if (check_unpartitioned_disk(disk_path) != 0) {
        printf("BLOCKED-WAIT-DISK-READ ok=0 bytes=0 errno=0\n");
        fflush(stdout);
        return 2;
    }
    int fd = open(disk_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        printf("BLOCKED-WAIT-DISK-READ ok=0 bytes=0 errno=%d\n", errno);
        fflush(stdout);
        return 1;
    }
    unsigned char buf[NVME_BLOCK_BYTES];
    ssize_t n = -1;
    int saved = 0;
    for (int i = 0; i < MAX_PROBE_IO_RETRIES; i++) {
        n = pread(fd, buf, sizeof(buf), 0);
        if (n >= 0) {
            break;
        }
        saved = errno;
        if (saved != EINTR) {
            break;
        }
    }
    (void)close(fd);
    int ok = (n == NVME_BLOCK_BYTES);
    printf("BLOCKED-WAIT-DISK-READ ok=%d bytes=%lld errno=%d\n",
           ok ? 1 : 0, (long long)(n > 0 ? n : 0), saved);
    fflush(stdout);
    return ok ? 0 : 1;
}

static int run_uds_ping(void) {
    int sv[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        printf("BLOCKED-WAIT-UDS-PING ok=0 errno=%d\n", errno);
        fflush(stdout);
        return 1;
    }
    unsigned char tx = 0x5a;
    unsigned char rx = 0;
    ssize_t wn = -1;
    ssize_t rn = -1;
    int saved = 0;
    for (int i = 0; i < MAX_PROBE_IO_RETRIES; i++) {
        wn = write(sv[1], &tx, 1);
        if (wn >= 0) {
            break;
        }
        saved = errno;
        if (saved != EINTR) {
            break;
        }
    }
    if (wn == 1) {
        for (int i = 0; i < MAX_PROBE_IO_RETRIES; i++) {
            rn = read(sv[0], &rx, 1);
            if (rn >= 0) {
                break;
            }
            saved = errno;
            if (saved != EINTR) {
                break;
            }
        }
    }
    (void)close(sv[0]);
    (void)close(sv[1]);
    int ok = (wn == 1 && rn == 1 && rx == tx);
    printf("BLOCKED-WAIT-UDS-PING ok=%d errno=%d\n", ok ? 1 : 0, saved);
    fflush(stdout);
    return ok ? 0 : 1;
}

static int run_stop_cont(const char *pid_arg) {
    char *end = NULL;
    errno = 0;
    long val = strtol(pid_arg, &end, 10);
    if (errno != 0 || end == pid_arg || *end != '\0' || val <= 1 || val > 2147483647L) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR invalid pid: %s\n", pid_arg);
        return 2;
    }
    pid_t pid = (pid_t)val;
    if (kill(pid, SIGSTOP) != 0) {
        printf("BLOCKED-WAIT-STOP-CONT pid=%ld ok=0 stage=stop errno=%d\n", val, errno);
        fflush(stdout);
        return 1;
    }
    struct timespec rem;
    rem.tv_sec = 0;
    rem.tv_nsec = 200000000L;
    for (int i = 0; i < MAX_PROBE_IO_RETRIES; i++) {
        struct timespec req = rem;
        if (nanosleep(&req, &rem) == 0) {
            break;
        }
        if (errno != EINTR) {
            break;
        }
    }
    if (kill(pid, SIGCONT) != 0) {
        printf("BLOCKED-WAIT-STOP-CONT pid=%ld ok=0 stage=cont errno=%d\n", val, errno);
        fflush(stdout);
        return 1;
    }
    printf("BLOCKED-WAIT-STOP-CONT pid=%ld ok=1\n", val);
    fflush(stdout);
    return 0;
}

enum {
    SW_KIND_EPOLL = 1,
    SW_KIND_POLL = 2,
    SW_KIND_SELECT = 3
};

static volatile sig_atomic_t g_sw_handler_ran = 0;
static volatile sig_atomic_t g_sw_timer_ticks = 0;

static void sw_usr1_handler(int sig) {
    (void)sig;
    g_sw_handler_ran++;
}

static void sw_usr2_handler(int sig) {
    (void)sig;
    g_sw_timer_ticks++;
}

static void sw_sleep_ms(int ms) {
    struct timespec rem;
    rem.tv_sec = ms / 1000;
    rem.tv_nsec = (long)(ms % 1000) * (long)NS_PER_MS;
    for (int i = 0; i < MAX_PROBE_IO_RETRIES; i++) {
        struct timespec req = rem;
        if (nanosleep(&req, &rem) == 0) {
            break;
        }
        if (errno != EINTR) {
            break;
        }
    }
}

static int sw_reap_child(pid_t pid) {
    int status = 0;
    for (int i = 0; i < MAX_PROBE_IO_RETRIES; i++) {
        pid_t w = waitpid(pid, &status, 0);
        if (w == pid) {
            return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
        }
        if (w < 0 && errno != EINTR) {
            return -1;
        }
    }
    return -1;
}

typedef struct {
    const char *name;
    int kind;
    int sa_flags;
    int use_sigmask;
} SwMuxSpec;

static int run_signal_wait_mux_entry(const char *arg) {
    const SwMuxSpec *spec = (const SwMuxSpec *)arg;
    g_sw_handler_ran = 0;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sw_usr1_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = spec->sa_flags;
    if (sigaction(SIGUSR1, &sa, NULL) != 0) {
        printf("SIGNAL-WAIT-CASE name=%s handler_ran=0 eintr=0 timed_out=0 err=%d elapsed_ms=0 pass=0\n",
               spec->name, errno);
        fflush(stdout);
        return 1;
    }

    int pfd[2] = {-1, -1};
    if (pipe(pfd) != 0) {
        printf("SIGNAL-WAIT-CASE name=%s handler_ran=0 eintr=0 timed_out=0 err=%d elapsed_ms=0 pass=0\n",
               spec->name, errno);
        fflush(stdout);
        return 1;
    }

    int epfd = -1;
    if (spec->kind == SW_KIND_EPOLL) {
        epfd = epoll_create1(EPOLL_CLOEXEC);
        if (epfd < 0) {
            int saved = errno;
            (void)close(pfd[0]);
            (void)close(pfd[1]);
            printf("SIGNAL-WAIT-CASE name=%s handler_ran=0 eintr=0 timed_out=0 err=%d elapsed_ms=0 pass=0\n",
                   spec->name, saved);
            fflush(stdout);
            return 1;
        }
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.fd = pfd[0];
        if (epoll_ctl(epfd, EPOLL_CTL_ADD, pfd[0], &ev) != 0) {
            int saved = errno;
            (void)close(epfd);
            (void)close(pfd[0]);
            (void)close(pfd[1]);
            printf("SIGNAL-WAIT-CASE name=%s handler_ran=0 eintr=0 timed_out=0 err=%d elapsed_ms=0 pass=0\n",
                   spec->name, saved);
            fflush(stdout);
            return 1;
        }
    }

    pid_t parent = getpid();
    pid_t ctrl = fork();
    if (ctrl < 0) {
        int saved = errno;
        if (epfd >= 0) {
            (void)close(epfd);
        }
        (void)close(pfd[0]);
        (void)close(pfd[1]);
        printf("SIGNAL-WAIT-CASE name=%s handler_ran=0 eintr=0 timed_out=0 err=%d elapsed_ms=0 pass=0\n",
               spec->name, saved);
        fflush(stdout);
        return 1;
    }
    if (ctrl == 0) {
        sw_sleep_ms(SIGNAL_WAIT_SEND_DELAY_MS);
        int krc = kill(parent, SIGUSR1);
        _exit(krc == 0 ? 0 : 1);
    }

    sigset_t empty_mask;
    sigemptyset(&empty_mask);
    int eintr = 0;
    int timed_out = 0;
    int err = 0;
    int64_t start_ns = monotonic_ns();

    for (int i = 0; i < SIGNAL_WAIT_MAX_EINTR; i++) {
        int tmo_ms = (i == 0) ? SIGNAL_WAIT_FIRST_TIMEOUT_MS : SIGNAL_WAIT_RETRY_TIMEOUT_MS;
        int rc = -1;
        if (spec->kind == SW_KIND_EPOLL) {
            struct epoll_event out;
            if (spec->use_sigmask) {
                rc = epoll_pwait(epfd, &out, 1, tmo_ms, &empty_mask);
            } else {
                rc = epoll_wait(epfd, &out, 1, tmo_ms);
            }
        } else if (spec->kind == SW_KIND_POLL) {
            struct pollfd pf;
            pf.fd = pfd[0];
            pf.events = POLLIN;
            pf.revents = 0;
            if (spec->use_sigmask) {
                struct timespec ts;
                ts.tv_sec = tmo_ms / 1000;
                ts.tv_nsec = (long)(tmo_ms % 1000) * (long)NS_PER_MS;
                rc = ppoll(&pf, 1, &ts, &empty_mask);
            } else {
                rc = poll(&pf, 1, tmo_ms);
            }
        } else {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(pfd[0], &rfds);
            if (spec->use_sigmask) {
                struct timespec ts;
                ts.tv_sec = tmo_ms / 1000;
                ts.tv_nsec = (long)(tmo_ms % 1000) * (long)NS_PER_MS;
                rc = pselect(pfd[0] + 1, &rfds, NULL, NULL, &ts, &empty_mask);
            } else {
                struct timeval tv;
                tv.tv_sec = tmo_ms / 1000;
                tv.tv_usec = (long)(tmo_ms % 1000) * 1000L;
                rc = select(pfd[0] + 1, &rfds, NULL, NULL, &tv);
            }
        }
        if (rc == 0) {
            timed_out = 1;
            break;
        }
        if (rc < 0 && errno == EINTR) {
            eintr++;
            continue;
        }
        err = (rc < 0) ? errno : -rc;
        break;
    }

    int64_t elapsed_ms = (monotonic_ns() - start_ns) / NS_PER_MS;
    int handler_ran = (int)g_sw_handler_ran;
    int ctrl_rc = sw_reap_child(ctrl);
    if (epfd >= 0) {
        (void)close(epfd);
    }
    (void)close(pfd[0]);
    (void)close(pfd[1]);
    int pass = (ctrl_rc == 0 && handler_ran == 1 && eintr == 1 && timed_out == 1 && err == 0);
    printf("SIGNAL-WAIT-CASE name=%s handler_ran=%d eintr=%d timed_out=%d err=%d elapsed_ms=%lld pass=%d\n",
           spec->name, handler_ran, eintr, timed_out, err, (long long)elapsed_ms, pass ? 1 : 0);
    fflush(stdout);
    return pass ? 0 : 1;
}

static int run_signal_wait_timer_entry(const char *arg) {
    (void)arg;
    g_sw_timer_ticks = 0;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sw_usr2_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGUSR2, &sa, NULL) != 0) {
        printf("SIGNAL-WAIT-TIMER pre_ticks=0 post_ticks=0 err=%d elapsed_ms=0 pass=0\n", errno);
        fflush(stdout);
        return 1;
    }

    struct sigevent sev;
    memset(&sev, 0, sizeof(sev));
    sev.sigev_notify = SIGEV_SIGNAL;
    sev.sigev_signo = SIGUSR2;
    timer_t tid;
    if (timer_create(CLOCK_MONOTONIC, &sev, &tid) != 0) {
        printf("SIGNAL-WAIT-TIMER pre_ticks=0 post_ticks=0 err=%d elapsed_ms=0 pass=0\n", errno);
        fflush(stdout);
        return 1;
    }

    struct itimerspec its;
    its.it_value.tv_sec = 0;
    its.it_value.tv_nsec = SIGNAL_WAIT_TIMER_PERIOD_MS * (long)NS_PER_MS;
    its.it_interval.tv_sec = 0;
    its.it_interval.tv_nsec = SIGNAL_WAIT_TIMER_PERIOD_MS * (long)NS_PER_MS;
    if (timer_settime(tid, 0, &its, NULL) != 0) {
        int saved = errno;
        (void)timer_delete(tid);
        printf("SIGNAL-WAIT-TIMER pre_ticks=0 post_ticks=0 err=%d elapsed_ms=0 pass=0\n", saved);
        fflush(stdout);
        return 1;
    }

    int64_t start_ns = monotonic_ns();
    int64_t pre_deadline = start_ns + (int64_t)SIGNAL_WAIT_TIMER_WAIT_MS * NS_PER_MS;
    for (int i = 0; i < SIGNAL_WAIT_MAX_TIMER_POLLS && g_sw_timer_ticks < 1; i++) {
        if (monotonic_ns() >= pre_deadline) {
            break;
        }
        sw_sleep_ms(SIGNAL_WAIT_TIMER_POLL_MS);
    }

    int pre_ticks = (int)g_sw_timer_ticks;
    int ctrl_rc = -1;
    if (pre_ticks >= 1) {
        pid_t parent = getpid();
        pid_t ctrl = fork();
        if (ctrl == 0) {
            int stopped = (kill(parent, SIGSTOP) == 0);
            sw_sleep_ms(SIGNAL_WAIT_STOP_DELAY_MS);
            int resumed = stopped ? (kill(parent, SIGCONT) == 0) : 0;
            _exit((stopped && resumed) ? 0 : 1);
        }
        if (ctrl > 0) {
            int64_t post_deadline = monotonic_ns() + (int64_t)SIGNAL_WAIT_TIMER_WAIT_MS * NS_PER_MS;
            for (int i = 0; i < SIGNAL_WAIT_MAX_TIMER_POLLS && g_sw_timer_ticks < pre_ticks + 2; i++) {
                if (monotonic_ns() >= post_deadline) {
                    break;
                }
                sw_sleep_ms(SIGNAL_WAIT_TIMER_POLL_MS);
            }
            ctrl_rc = sw_reap_child(ctrl);
        }
    }

    int post_ticks = (int)g_sw_timer_ticks - pre_ticks;
    int64_t elapsed_ms = (monotonic_ns() - start_ns) / NS_PER_MS;
    (void)timer_delete(tid);
    int pass = (ctrl_rc == 0 && pre_ticks >= 1 && post_ticks >= 2);
    printf("SIGNAL-WAIT-TIMER pre_ticks=%d post_ticks=%d err=%d elapsed_ms=%lld pass=%d\n",
           pre_ticks, post_ticks, ctrl_rc == 0 ? 0 : -1, (long long)elapsed_ms, pass ? 1 : 0);
    fflush(stdout);
    return pass ? 0 : 1;
}

static int run_signal_wait(void) {
    static const SwMuxSpec mux_specs[] = {
        {"epoll_wait", SW_KIND_EPOLL, 0, 0},
        {"poll", SW_KIND_POLL, 0, 0},
        {"select", SW_KIND_SELECT, 0, 0},
        {"epoll_wait_restart", SW_KIND_EPOLL, SA_RESTART, 0},
        {"poll_restart", SW_KIND_POLL, SA_RESTART, 0},
        {"select_restart", SW_KIND_SELECT, SA_RESTART, 0},
        {"epoll_pwait_ctrl", SW_KIND_EPOLL, 0, 1},
        {"ppoll_ctrl", SW_KIND_POLL, 0, 1},
        {"pselect_ctrl", SW_KIND_SELECT, 0, 1}
    };
    int all_ok = 1;
    int mux_count = (int)(sizeof(mux_specs) / sizeof(mux_specs[0]));
    for (int i = 0; i < mux_count; i++) {
        int rc = run_in_child(mux_specs[i].name, SIGNAL_WAIT_WATCHDOG_S,
                              run_signal_wait_mux_entry, (const char *)&mux_specs[i]);
        if (rc != 0) {
            all_ok = 0;
        }
    }

    int timer_rc = run_in_child("timer", SIGNAL_WAIT_WATCHDOG_S, run_signal_wait_timer_entry, NULL);
    if (timer_rc != 0) {
        all_ok = 0;
    }
    printf("SIGNAL-WAIT-DONE ok=%d timer_rc=%d\n", all_ok ? 1 : 0, timer_rc);
    fflush(stdout);
    return all_ok ? 0 : 1;
}

static int write_one_byte(int fd, char b) {
    for (int i = 0; i < MAX_PROBE_IO_RETRIES; i++) {
        ssize_t n = write(fd, &b, 1);
        if (n == 1) {
            return 0;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        return -1;
    }
    return -1;
}

static int read_one_byte(int fd, char *out) {
    for (int i = 0; i < MAX_PROBE_IO_RETRIES; i++) {
        ssize_t n = read(fd, out, 1);
        if (n == 1) {
            return 0;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        return -1;
    }
    return -1;
}

static void drain_pipe_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) {
        (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        char drain[16];
        for (int d = 0; d < 16; d++) {
            if (read(fd, drain, sizeof(drain)) <= 0) {
                break;
            }
        }
        (void)fcntl(fd, F_SETFL, fl);
    }
}

static int poll_readable_ms(int fd, int timeout_ms) {
    int64_t deadline_ns = monotonic_ns() + (int64_t)timeout_ms * NS_PER_MS;
    for (int i = 0; i < MAX_PROBE_IO_RETRIES; i++) {
        int64_t rem_ns = deadline_ns - monotonic_ns();
        if (rem_ns <= 0) {
            return 0;
        }
        int rem_ms = (int)((rem_ns + NS_PER_MS - 1) / NS_PER_MS);
        struct pollfd pf;
        pf.fd = fd;
        pf.events = POLLIN;
        pf.revents = 0;
        int rc = poll(&pf, 1, rem_ms);
        if (rc > 0) {
            return (pf.revents & POLLIN) ? 1 : -1;
        }
        if (rc == 0) {
            return 0;
        }
        if (errno != EINTR) {
            return -1;
        }
    }
    return 0;
}

static int run_raw_smoke(void) {
    pid_t c1 = fork();
    if (c1 < 0) {
        printf("BLOCKED-WAIT-RAW-SMOKE ok=0 raw_pid_ok=0 raw_status=-1 libc_status=-1 raw_err=%d\n", errno);
        fflush(stdout);
        return 1;
    }
    if (c1 == 0) {
        _exit(RAW_SMOKE_EXIT_CODE);
    }
    int raw_status = -1;
    int raw_err = 0;
    pid_t raw_pid = -1;
    for (int i = 0; i < MAX_PROBE_IO_RETRIES; i++) {
        raw_err = 0;
        raw_pid = bw_raw_waitpid(c1, &raw_status, 0, &raw_err);
        if (raw_pid >= 0 || raw_err != EINTR) {
            break;
        }
    }

    pid_t c2 = fork();
    if (c2 < 0) {
        printf("BLOCKED-WAIT-RAW-SMOKE ok=0 raw_pid_ok=%d raw_status=%d libc_status=-1 raw_err=%d\n",
               raw_pid == c1 ? 1 : 0, raw_status, raw_err);
        fflush(stdout);
        return 1;
    }
    if (c2 == 0) {
        _exit(RAW_SMOKE_EXIT_CODE);
    }
    int libc_status = -1;
    pid_t libc_pid = -1;
    for (int i = 0; i < MAX_PROBE_IO_RETRIES; i++) {
        libc_pid = waitpid(c2, &libc_status, 0);
        if (libc_pid >= 0 || errno != EINTR) {
            break;
        }
    }

    int raw_pid_ok = (raw_pid == c1 && raw_err == 0);
    int ok = (raw_pid_ok
              && libc_pid == c2
              && raw_status == libc_status
              && WIFEXITED(raw_status)
              && WEXITSTATUS(raw_status) == RAW_SMOKE_EXIT_CODE);
    printf("BLOCKED-WAIT-RAW-SMOKE ok=%d raw_pid_ok=%d raw_status=%d libc_status=%d raw_err=%d\n",
           ok ? 1 : 0, raw_pid_ok ? 1 : 0, raw_status, libc_status, raw_err);
    fflush(stdout);
    return ok ? 0 : 1;
}

static int raw_smoke_entry(const char *arg) {
    (void)arg;
    return run_raw_smoke();
}

static volatile sig_atomic_t g_ctrl_sig_count = 0;

static void ctrl_sig_handler(int sig) {
    (void)sig;
    g_ctrl_sig_count++;
}

static int run_raw_ctrl_sig(void) {
    g_ctrl_sig_count = 0;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = ctrl_sig_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGUSR1, &sa, NULL) != 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR ctrl_sig sigaction failed errno=%d\n", errno);
        return 2;
    }

    int data_pfd[2] = {-1, -1};
    int sync_pfd[2] = {-1, -1};
    int done_pfd[2] = {-1, -1};
    int ack_pfd[2] = {-1, -1};
    if (pipe(data_pfd) != 0 || pipe(sync_pfd) != 0 || pipe(done_pfd) != 0 || pipe(ack_pfd) != 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR ctrl_sig pipe failed errno=%d\n", errno);
        return 2;
    }

    pid_t parent = getpid();
    pid_t ctrl = fork();
    if (ctrl < 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR ctrl_sig fork failed errno=%d\n", errno);
        return 2;
    }
    if (ctrl == 0) {
        (void)close(data_pfd[0]);
        (void)close(sync_pfd[1]);
        (void)close(done_pfd[1]);
        (void)close(ack_pfd[0]);
        for (int r = 0; r < CTRL_SIG_ROUNDS; r++) {
            char tok = 0;
            if (read_one_byte(sync_pfd[0], &tok) != 0) {
                _exit(1);
            }
            sw_sleep_ms(CTRL_SIG_SEND_DELAY_MS);
            if (kill(parent, SIGUSR1) != 0) {
                _exit(1);
            }
            int ready = poll_readable_ms(done_pfd[0], CTRL_SIG_FALLBACK_MS);
            if (ready == 0) {
                if (write_one_byte(data_pfd[1], 1) != 0) {
                    _exit(1);
                }
                ready = poll_readable_ms(done_pfd[0], CTRL_STOP_DONE_WAIT_MS);
            }
            if (ready <= 0) {
                _exit(1);
            }
            if (read_one_byte(done_pfd[0], &tok) != 0) {
                _exit(1);
            }
            if (write_one_byte(ack_pfd[1], 'A') != 0) {
                _exit(1);
            }
        }
        (void)close(data_pfd[1]);
        (void)close(sync_pfd[0]);
        (void)close(done_pfd[0]);
        (void)close(ack_pfd[1]);
        _exit(0);
    }

    (void)close(data_pfd[1]);
    (void)close(sync_pfd[0]);
    (void)close(done_pfd[0]);
    (void)close(ack_pfd[1]);

    int raw_eintr = 0;
    int data = 0;
    int other = 0;
    int sync_err = 0;
    for (int r = 0; r < CTRL_SIG_ROUNDS; r++) {
        if (write_one_byte(sync_pfd[1], 'R') != 0) {
            sync_err = 1;
            break;
        }
        char buf = 0;
        int saved_errno = 0;
        ssize_t n = bw_raw_read(data_pfd[0], &buf, 1, &saved_errno);
        if (write_one_byte(done_pfd[1], '1') != 0) {
            sync_err = 1;
            break;
        }
        char ack = 0;
        if (read_one_byte(ack_pfd[0], &ack) != 0) {
            sync_err = 1;
            break;
        }
        if (n == -1 && saved_errno == EINTR) {
            raw_eintr++;
        } else if (n == 1) {
            data++;
        } else {
            other++;
        }
        drain_pipe_nonblock(data_pfd[0]);
    }

    (void)close(data_pfd[0]);
    (void)close(sync_pfd[1]);
    (void)close(done_pfd[1]);
    (void)close(ack_pfd[0]);
    int ctrl_rc = sw_reap_child(ctrl);

    int handler_ran = (int)g_ctrl_sig_count;
    printf("BLOCKED-WAIT-CTRL-SIG rounds=%d raw_eintr=%d handler_ran=%d data=%d other=%d\n",
           CTRL_SIG_ROUNDS, raw_eintr, handler_ran, data, other);
    fflush(stdout);
    return (!sync_err && ctrl_rc == 0 && raw_eintr > 0 && handler_ran > 0 && other == 0) ? 0 : 1;
}

static int raw_ctrl_sig_entry(const char *arg) {
    (void)arg;
    return run_raw_ctrl_sig();
}

static int run_raw_ctrl_stop(void) {
    int data_pfd[2] = {-1, -1};
    int sync_pfd[2] = {-1, -1};
    int done_pfd[2] = {-1, -1};
    int ack_pfd[2] = {-1, -1};
    if (pipe(data_pfd) != 0 || pipe(sync_pfd) != 0 || pipe(done_pfd) != 0 || pipe(ack_pfd) != 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR ctrl_stop pipe failed errno=%d\n", errno);
        return 2;
    }

    pid_t parent = getpid();
    pid_t ctrl = fork();
    if (ctrl < 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR ctrl_stop fork failed errno=%d\n", errno);
        return 2;
    }
    if (ctrl == 0) {
        (void)close(data_pfd[0]);
        (void)close(sync_pfd[1]);
        (void)close(done_pfd[1]);
        (void)close(ack_pfd[0]);
        int total = CTRL_STOP_ROUNDS * 2;
        for (int r = 0; r < total; r++) {
            char tok = 0;
            if (read_one_byte(sync_pfd[0], &tok) != 0) {
                _exit(1);
            }
            sw_sleep_ms(CTRL_STOP_SEND_DELAY_MS);
            if (kill(parent, SIGSTOP) != 0) {
                _exit(1);
            }
            sw_sleep_ms(CTRL_STOP_HOLD_MS);
            if (kill(parent, SIGCONT) != 0) {
                _exit(1);
            }
            int ready = poll_readable_ms(done_pfd[0], CTRL_STOP_FALLBACK_MS);
            if (ready == 0) {
                if (write_one_byte(data_pfd[1], 1) != 0) {
                    _exit(1);
                }
                ready = poll_readable_ms(done_pfd[0], CTRL_STOP_DONE_WAIT_MS);
            }
            if (ready <= 0) {
                _exit(1);
            }
            if (read_one_byte(done_pfd[0], &tok) != 0) {
                _exit(1);
            }
            if (write_one_byte(ack_pfd[1], 'A') != 0) {
                _exit(1);
            }
        }
        (void)close(data_pfd[1]);
        (void)close(sync_pfd[0]);
        (void)close(done_pfd[0]);
        (void)close(ack_pfd[1]);
        _exit(0);
    }

    (void)close(data_pfd[1]);
    (void)close(sync_pfd[0]);
    (void)close(done_pfd[0]);
    (void)close(ack_pfd[1]);

    int raw_eintr = 0;
    int raw_data = 0;
    int raw_other = 0;
    int libc_eintr = 0;
    int libc_data = 0;
    int libc_other = 0;
    int total = CTRL_STOP_ROUNDS * 2;
    int sync_err = 0;

    for (int r = 0; r < total; r++) {
        int is_raw = (r < CTRL_STOP_ROUNDS);
        if (write_one_byte(sync_pfd[1], 'R') != 0) {
            sync_err = 1;
            break;
        }
        char buf = 0;
        int saved_errno = 0;
        ssize_t n = -1;
        if (is_raw) {
            n = bw_raw_read(data_pfd[0], &buf, 1, &saved_errno);
        } else {
            n = read(data_pfd[0], &buf, 1);
            saved_errno = errno;
        }
        if (write_one_byte(done_pfd[1], '1') != 0) {
            sync_err = 1;
            break;
        }
        char ack = 0;
        if (read_one_byte(ack_pfd[0], &ack) != 0) {
            sync_err = 1;
            break;
        }
        if (is_raw) {
            if (n == -1 && saved_errno == EINTR) {
                raw_eintr++;
            } else if (n == 1) {
                raw_data++;
            } else {
                raw_other++;
            }
        } else {
            if (n == -1 && saved_errno == EINTR) {
                libc_eintr++;
            } else if (n == 1) {
                libc_data++;
            } else {
                libc_other++;
            }
        }
        drain_pipe_nonblock(data_pfd[0]);
    }

    (void)close(data_pfd[0]);
    (void)close(sync_pfd[1]);
    (void)close(done_pfd[1]);
    (void)close(ack_pfd[0]);
    int ctrl_rc = sw_reap_child(ctrl);

    printf("BLOCKED-WAIT-CTRL-STOP rounds=%d raw_eintr=%d raw_data=%d raw_other=%d libc_eintr=%d libc_data=%d libc_other=%d\n",
           CTRL_STOP_ROUNDS, raw_eintr, raw_data, raw_other, libc_eintr, libc_data, libc_other);
    fflush(stdout);
    return (!sync_err && ctrl_rc == 0 && raw_eintr == 0 && raw_data == CTRL_STOP_ROUNDS
            && raw_other == 0 && libc_eintr == 0 && libc_data == CTRL_STOP_ROUNDS
            && libc_other == 0) ? 0 : 1;
}

static int raw_ctrl_stop_entry(const char *arg) {
    (void)arg;
    return run_raw_ctrl_stop();
}

enum {
    CTRL_INTR_PATH_PIPE = 1,
    CTRL_INTR_PATH_WAITPID = 2,
    CTRL_INTR_PATH_FUTEX = 3,
    CTRL_INTR_PATH_NANOSLEEP = 4,
    CTRL_INTR_PATH_EVENT = 5
};

typedef struct {
    int status_fd;
    int pipe_wfd;
    int child_go_wfd;
    int32_t futex_word;
    atomic_int path_kind;
    atomic_int round_req;
    atomic_int round_ack;
    atomic_int wait_done;
    atomic_int child_released;
    atomic_int stop;
    atomic_int helper_err;
} CtrlIntrState;

static void *ctrl_intr_helper(void *arg) {
    CtrlIntrState *st = (CtrlIntrState *)arg;
    int done_id = 0;
    for (int loop = 0; loop < MAX_HELPER_LOOPS && !atomic_load(&st->stop); loop++) {
        int req_id = atomic_load(&st->round_req);
        if (req_id <= done_id) {
            sw_sleep_ms(1);
            continue;
        }
        int kind = atomic_load(&st->path_kind);
        sw_sleep_ms(CTRL_INTR_SEND_DELAY_MS);
        int intr_err = 0;
        if (bw_send_context_interrupt(st->status_fd, &intr_err) != 0) {
            atomic_store(&st->helper_err, intr_err != 0 ? intr_err : EIO);
        }
        int64_t complete_at = monotonic_ns() + (int64_t)CTRL_INTR_COMPLETE_DELAY_MS * NS_PER_MS;
        for (int step = 0; step < CTRL_INTR_ACK_WAIT_STEPS && !atomic_load(&st->stop); step++) {
            if (atomic_load(&st->wait_done)) {
                break;
            }
            if (monotonic_ns() >= complete_at) {
                if (kind == CTRL_INTR_PATH_PIPE) {
                    (void)write_one_byte(st->pipe_wfd, 1);
                } else if (kind == CTRL_INTR_PATH_WAITPID) {
                    if (atomic_exchange(&st->child_released, 1) == 0 && st->child_go_wfd >= 0) {
                        (void)write_one_byte(st->child_go_wfd, 1);
                    }
                } else if (kind == CTRL_INTR_PATH_FUTEX) {
                    __atomic_store_n(&st->futex_word, 1, __ATOMIC_RELEASE);
                    int wake_err = 0;
                    (void)bw_raw_futex_wake(&st->futex_word, 1, &wake_err);
                }
                break;
            }
            sw_sleep_ms(2);
        }
        done_id = req_id;
        atomic_store(&st->round_ack, done_id);
    }
    return NULL;
}

static int ctrl_intr_wait_ack(CtrlIntrState *st, int expected) {
    for (int i = 0; i < CTRL_INTR_ACK_WAIT_STEPS; i++) {
        if (atomic_load(&st->round_ack) >= expected) {
            return 0;
        }
        sw_sleep_ms(1);
    }
    return -1;
}

static int run_raw_ctrl_intr(void) {
    int status_err = 0;
    int status_fd = bw_open_self_status(&status_err);
    if (status_fd < 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR ctrl_intr open self status failed errno=%d\n", status_err);
        return 2;
    }
    int data_pfd[2] = {-1, -1};
    if (pipe(data_pfd) != 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR ctrl_intr pipe failed errno=%d\n", errno);
        (void)close(status_fd);
        return 2;
    }
    int ep_fd = open("/scheme/event", O_RDWR | O_CLOEXEC);
    if (ep_fd < 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR ctrl_intr event open failed errno=%d\n", errno);
        (void)close(data_pfd[0]);
        (void)close(data_pfd[1]);
        (void)close(status_fd);
        return 2;
    }

    CtrlIntrState st;
    memset(&st, 0, sizeof(st));
    st.status_fd = status_fd;
    st.pipe_wfd = data_pfd[1];
    st.child_go_wfd = -1;
    atomic_init(&st.path_kind, 0);
    atomic_init(&st.round_req, 0);
    atomic_init(&st.round_ack, 0);
    atomic_init(&st.wait_done, 0);
    atomic_init(&st.child_released, 0);
    atomic_init(&st.stop, 0);
    atomic_init(&st.helper_err, 0);

    pthread_t helper_tid;
    if (pthread_create(&helper_tid, NULL, ctrl_intr_helper, &st) != 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR ctrl_intr pthread_create failed\n");
        (void)close(ep_fd);
        (void)close(data_pfd[0]);
        (void)close(data_pfd[1]);
        (void)close(status_fd);
        return 2;
    }

    const int path_kinds[5] = {
        CTRL_INTR_PATH_PIPE,
        CTRL_INTR_PATH_WAITPID,
        CTRL_INTR_PATH_FUTEX,
        CTRL_INTR_PATH_NANOSLEEP,
        CTRL_INTR_PATH_EVENT
    };
    const char *path_names[5] = {
        "pipe",
        "waitpid",
        "futex",
        "nanosleep",
        "event"
    };

    int req_id = 0;
    int all_paths_ok = 1;
    int sync_err = 0;

    for (int p = 0; p < 5 && !sync_err; p++) {
        int kind = path_kinds[p];
        int ok = 0;
        int eintr = 0;
        int other = 0;

        for (int r = 0; r < CTRL_INTR_ROUNDS; r++) {
            int child_go_pfd[2] = {-1, -1};
            pid_t child = -1;
            if (kind == CTRL_INTR_PATH_WAITPID) {
                if (pipe(child_go_pfd) != 0) {
                    sync_err = 1;
                    break;
                }
                child = fork();
                if (child < 0) {
                    (void)close(child_go_pfd[0]);
                    (void)close(child_go_pfd[1]);
                    sync_err = 1;
                    break;
                }
                if (child == 0) {
                    (void)close(child_go_pfd[1]);
                    char b = 0;
                    (void)read_one_byte(child_go_pfd[0], &b);
                    (void)close(child_go_pfd[0]);
                    _exit(0);
                }
                (void)close(child_go_pfd[0]);
                child_go_pfd[0] = -1;
                st.child_go_wfd = child_go_pfd[1];
                atomic_store(&st.child_released, 0);
            } else if (kind == CTRL_INTR_PATH_FUTEX) {
                __atomic_store_n(&st.futex_word, 0, __ATOMIC_RELEASE);
            }

            req_id++;
            atomic_store(&st.wait_done, 0);
            atomic_store(&st.path_kind, kind);
            atomic_store(&st.round_req, req_id);

            int saved_errno = 0;
            if (kind == CTRL_INTR_PATH_PIPE) {
                char b = 0;
                ssize_t n = bw_raw_read(data_pfd[0], &b, 1, &saved_errno);
                atomic_store(&st.wait_done, 1);
                if (n == -1 && saved_errno == EINTR) {
                    eintr++;
                } else if (n == 1) {
                    ok++;
                } else {
                    other++;
                }
            } else if (kind == CTRL_INTR_PATH_WAITPID) {
                int wst = 0;
                pid_t got = bw_raw_waitpid(child, &wst, 0, &saved_errno);
                atomic_store(&st.wait_done, 1);
                if (got == -1 && saved_errno == EINTR) {
                    eintr++;
                } else if (got == child && WIFEXITED(wst) && WEXITSTATUS(wst) == 0) {
                    ok++;
                } else {
                    other++;
                }
            } else if (kind == CTRL_INTR_PATH_FUTEX) {
                int rc = bw_raw_futex_wait(&st.futex_word, 0, 0, 0, 0, &saved_errno);
                atomic_store(&st.wait_done, 1);
                if (rc == -1 && saved_errno == EINTR) {
                    eintr++;
                } else if (rc == 0) {
                    ok++;
                } else {
                    other++;
                }
            } else if (kind == CTRL_INTR_PATH_NANOSLEEP) {
                int64_t rem_s = 0;
                int32_t rem_ns = 0;
                int rc = bw_raw_nanosleep(
                    0,
                    (int32_t)(CTRL_INTR_TIMED_WAIT_MS * NS_PER_MS),
                    &rem_s,
                    &rem_ns,
                    &saved_errno);
                atomic_store(&st.wait_done, 1);
                if (rc == -1 && saved_errno == EINTR) {
                    eintr++;
                } else if (rc == 0) {
                    ok++;
                } else {
                    other++;
                }
            } else {
                size_t out_id = 0;
                int rc = bw_raw_event_read_timeout(
                    ep_fd,
                    (size_t)CTRL_INTR_TIMED_WAIT_MS,
                    &out_id,
                    &saved_errno);
                atomic_store(&st.wait_done, 1);
                if (rc == -1 && saved_errno == EINTR) {
                    eintr++;
                } else if (rc == 0) {
                    ok++;
                } else {
                    other++;
                }
            }

            if (ctrl_intr_wait_ack(&st, req_id) != 0) {
                sync_err = 1;
            }
            if (kind == CTRL_INTR_PATH_PIPE) {
                drain_pipe_nonblock(data_pfd[0]);
            } else if (kind == CTRL_INTR_PATH_WAITPID) {
                if (atomic_exchange(&st.child_released, 1) == 0 && child_go_pfd[1] >= 0) {
                    (void)write_one_byte(child_go_pfd[1], 1);
                }
                if (child_go_pfd[1] >= 0) {
                    (void)close(child_go_pfd[1]);
                }
                st.child_go_wfd = -1;
                if (child > 0) {
                    (void)sw_reap_child(child);
                }
            }
            if (sync_err) {
                break;
            }
        }

        if (ok != CTRL_INTR_ROUNDS || eintr != 0 || other != 0) {
            all_paths_ok = 0;
        }
        printf("BLOCKED-WAIT-CTRL-INTR path=%s rounds=%d ok=%d eintr=%d other=%d\n",
               path_names[p], CTRL_INTR_ROUNDS, ok, eintr, other);
        fflush(stdout);
    }

    atomic_store(&st.stop, 1);
    (void)pthread_join(helper_tid, NULL);
    (void)close(ep_fd);
    (void)close(data_pfd[0]);
    (void)close(data_pfd[1]);
    (void)close(status_fd);
    int helper_err = atomic_load(&st.helper_err);
    return (!sync_err && helper_err == 0 && all_paths_ok) ? 0 : 1;
}

static int raw_ctrl_intr_entry(const char *arg) {
    (void)arg;
    return run_raw_ctrl_intr();
}

enum {
    CTRL_TIMED_PATH_NANOSLEEP = 1,
    CTRL_TIMED_PATH_FUTEX = 2,
    CTRL_TIMED_PATH_EVENT = 3
};

static int run_raw_ctrl_timed_stop(void) {
    int sync_pfd[2] = {-1, -1};
    int done_pfd[2] = {-1, -1};
    int ack_pfd[2] = {-1, -1};
    if (pipe(sync_pfd) != 0 || pipe(done_pfd) != 0 || pipe(ack_pfd) != 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR ctrl_timed_stop pipe failed errno=%d\n", errno);
        return 2;
    }
    int ep_fd = open("/scheme/event", O_RDWR | O_CLOEXEC);
    if (ep_fd < 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR ctrl_timed_stop event open failed errno=%d\n", errno);
        (void)close(sync_pfd[0]);
        (void)close(sync_pfd[1]);
        (void)close(done_pfd[0]);
        (void)close(done_pfd[1]);
        (void)close(ack_pfd[0]);
        (void)close(ack_pfd[1]);
        return 2;
    }

    pid_t parent = getpid();
    pid_t ctrl = fork();
    if (ctrl < 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR ctrl_timed_stop fork failed errno=%d\n", errno);
        (void)close(ep_fd);
        return 2;
    }
    if (ctrl == 0) {
        (void)close(ep_fd);
        (void)close(sync_pfd[1]);
        (void)close(done_pfd[1]);
        (void)close(ack_pfd[0]);
        int total = CTRL_TIMED_STOP_ROUNDS * 6;
        for (int r = 0; r < total; r++) {
            char mode = 0;
            if (read_one_byte(sync_pfd[0], &mode) != 0) {
                _exit(1);
            }
            int send_ms = (mode == 'S') ? CTRL_TIMED_STOP_SHORT_SEND_MS : CTRL_TIMED_STOP_PAST_SEND_MS;
            int hold_ms = (mode == 'S') ? CTRL_TIMED_STOP_SHORT_HOLD_MS : CTRL_TIMED_STOP_PAST_HOLD_MS;
            sw_sleep_ms(send_ms);
            if (kill(parent, SIGSTOP) != 0) {
                _exit(1);
            }
            sw_sleep_ms(hold_ms);
            if (kill(parent, SIGCONT) != 0) {
                _exit(1);
            }
            char tok = 0;
            if (read_one_byte(done_pfd[0], &tok) != 0) {
                _exit(1);
            }
            if (write_one_byte(ack_pfd[1], 'A') != 0) {
                _exit(1);
            }
        }
        (void)close(sync_pfd[0]);
        (void)close(done_pfd[0]);
        (void)close(ack_pfd[1]);
        _exit(0);
    }

    (void)close(sync_pfd[0]);
    (void)close(done_pfd[0]);
    (void)close(ack_pfd[1]);

    const char *mode_names[2] = {"short", "past"};
    const char mode_bytes[2] = {'S', 'P'};
    const int wait_ms_by_mode[2] = {CTRL_TIMED_STOP_SHORT_WAIT_MS, CTRL_TIMED_STOP_PAST_WAIT_MS};
    const int path_kinds[3] = {
        CTRL_TIMED_PATH_NANOSLEEP,
        CTRL_TIMED_PATH_FUTEX,
        CTRL_TIMED_PATH_EVENT
    };
    const char *path_names[3] = {"nanosleep", "futex", "event"};

    int32_t futex_word = 0;
    int sync_err = 0;
    int all_cases_ok = 1;

    for (int m = 0; m < 2 && !sync_err; m++) {
        int is_short = (m == 0);
        int wait_ms = wait_ms_by_mode[m];
        for (int p = 0; p < 3 && !sync_err; p++) {
            int kind = path_kinds[p];
            int ok = 0;
            int eintr = 0;
            int early = 0;
            int other = 0;

            for (int r = 0; r < CTRL_TIMED_STOP_ROUNDS; r++) {
                if (write_one_byte(sync_pfd[1], mode_bytes[m]) != 0) {
                    sync_err = 1;
                    break;
                }
                int64_t t0 = monotonic_ns();
                int saved_errno = 0;
                int rc = -1;
                int is_timeout = 0;
                if (kind == CTRL_TIMED_PATH_NANOSLEEP) {
                    int64_t rem_s = 0;
                    int32_t rem_ns = 0;
                    rc = bw_raw_nanosleep(
                        0,
                        (int32_t)(wait_ms * NS_PER_MS),
                        &rem_s,
                        &rem_ns,
                        &saved_errno);
                    is_timeout = (rc == 0);
                } else if (kind == CTRL_TIMED_PATH_FUTEX) {
                    struct timespec abstime = ns_to_timespec(t0 + (int64_t)wait_ms * NS_PER_MS);
                    rc = bw_raw_futex_wait(
                        &futex_word,
                        0,
                        1,
                        (int64_t)abstime.tv_sec,
                        (int32_t)abstime.tv_nsec,
                        &saved_errno);
                    is_timeout = (rc == -1 && saved_errno == ETIMEDOUT);
                } else {
                    size_t out_id = 0;
                    rc = bw_raw_event_read_timeout(ep_fd, (size_t)wait_ms, &out_id, &saved_errno);
                    is_timeout = (rc == 0);
                }
                int64_t elapsed_ms = (monotonic_ns() - t0) / NS_PER_MS;

                if (write_one_byte(done_pfd[1], '1') != 0) {
                    sync_err = 1;
                    break;
                }
                char ack = 0;
                if (read_one_byte(ack_pfd[0], &ack) != 0) {
                    sync_err = 1;
                    break;
                }

                if (rc == -1 && saved_errno == EINTR) {
                    eintr++;
                } else if (is_timeout) {
                    if (elapsed_ms > CTRL_TIMED_STOP_MAX_MS) {
                        other++;
                    } else if (is_short && elapsed_ms < CTRL_TIMED_STOP_SHORT_MIN_MS) {
                        early++;
                    } else {
                        ok++;
                    }
                } else {
                    other++;
                }
            }

            if (ok != CTRL_TIMED_STOP_ROUNDS || eintr != 0 || early != 0 || other != 0) {
                all_cases_ok = 0;
            }
            printf("BLOCKED-WAIT-CTRL-TIMED-STOP mode=%s path=%s rounds=%d ok=%d eintr=%d early=%d other=%d\n",
                   mode_names[m], path_names[p], CTRL_TIMED_STOP_ROUNDS, ok, eintr, early, other);
            fflush(stdout);
        }
    }

    (void)close(ep_fd);
    (void)close(sync_pfd[1]);
    (void)close(done_pfd[1]);
    (void)close(ack_pfd[0]);
    int ctrl_rc = sw_reap_child(ctrl);
    return (!sync_err && ctrl_rc == 0 && all_cases_ok) ? 0 : 1;
}

static int raw_ctrl_timed_stop_entry(const char *arg) {
    (void)arg;
    return run_raw_ctrl_timed_stop();
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR usage: blocked-wait-probe [--zero-dev|--zero-read|--rand-read|--uds-ping|--disk-read <path>|--stop-cont <pid>|--signal-wait|<disk-path>]\n");
        return 2;
    }
    if (strcmp(argv[1], "--zero-dev") == 0) {
        return run_zero_dev();
    }
    if (strcmp(argv[1], "--zero-read") == 0) {
        return run_zero_read();
    }
    if (strcmp(argv[1], "--rand-read") == 0) {
        return run_rand_read();
    }
    if (strcmp(argv[1], "--uds-ping") == 0) {
        return run_uds_ping();
    }
    if (strcmp(argv[1], "--disk-read") == 0) {
        if (argc < 3) {
            fprintf(stderr, "BLOCKED-WAIT-ERROR --disk-read requires /scheme/disk.<pci>-nvme/<unit>\n");
            return 2;
        }
        return run_disk_read(argv[2]);
    }
    if (strcmp(argv[1], "--stop-cont") == 0) {
        if (argc < 3) {
            fprintf(stderr, "BLOCKED-WAIT-ERROR --stop-cont requires <pid>\n");
            return 2;
        }
        return run_stop_cont(argv[2]);
    }
    if (strcmp(argv[1], "--signal-wait") == 0) {
        return run_signal_wait();
    }
    const char *disk_path = argv[1];
    if (check_unpartitioned_disk(disk_path) != 0) {
        return 2;
    }
    if (calibrate_tsc() != 0) {
        fprintf(stderr, "BLOCKED-WAIT-ERROR TSC calibration failed\n");
        return 2;
    }
    printf("BLOCKED-WAIT-TSC ticks_per_us=%.2f\n", g_ticks_per_us);
    fflush(stdout);

    int rc_smoke = run_in_child("SMOKE", RAW_SMOKE_WATCHDOG_S, raw_smoke_entry, NULL);
    if (rc_smoke != 0) {
        printf("BLOCKED-WAIT-DONE rc_smoke=%d\n", rc_smoke);
        fflush(stdout);
        return 1;
    }

    int rc_ctrl_sig = run_in_child("CTRLSIG", CTRL_SIG_WATCHDOG_S, raw_ctrl_sig_entry, NULL);
    int rc_ctrl_stop = run_in_child("CTRLSTOP", CTRL_STOP_WATCHDOG_S, raw_ctrl_stop_entry, NULL);
    int rc_ctrl_intr = run_in_child("CTRLINTR", CTRL_INTR_WATCHDOG_S, raw_ctrl_intr_entry, NULL);
    int rc_ctrl_timed_stop = run_in_child(
        "CTRLTIMEDSTOP", CTRL_TIMED_STOP_WATCHDOG_S, raw_ctrl_timed_stop_entry, NULL);
    int rc_a = run_in_child("A", PARTA_WATCHDOG_S, part_a_entry, NULL);
    int rc_a2 = run_in_child("A2", PARTA2_WATCHDOG_S, part_a2_entry, NULL);
    int rc_c1 = run_in_child("C1", PART_WATCHDOG_S, part_c1_entry, NULL);
    int rc_c2 = run_in_child("C2", PART_WATCHDOG_S, part_c2_entry, disk_path);
    int rc_bctrl = run_in_child("BCTRL", PARTB_CONTROL_WATCHDOG_S, part_bctrl_entry, NULL);
    int rc_b = run_in_child("B", PART_WATCHDOG_S, part_b_entry, NULL);
    int rc_bidle = run_in_child("BIDLE", PART_WATCHDOG_S, part_bidle_entry, NULL);
    int rc_bpump = run_in_child("BPUMP", PART_WATCHDOG_S, part_bpump_entry, NULL);

    printf("BLOCKED-WAIT-DONE rc_smoke=%d rc_ctrl_sig=%d rc_ctrl_stop=%d rc_ctrl_intr=%d rc_ctrl_timed_stop=%d rc_a=%d rc_a2=%d rc_c1=%d rc_c2=%d rc_bctrl=%d rc_b=%d rc_bidle=%d rc_bpump=%d\n",
           rc_smoke, rc_ctrl_sig, rc_ctrl_stop, rc_ctrl_intr, rc_ctrl_timed_stop, rc_a, rc_a2, rc_c1, rc_c2, rc_bctrl, rc_b, rc_bidle, rc_bpump);
    fflush(stdout);
    return (rc_smoke == 0 && rc_ctrl_sig == 0 && rc_ctrl_stop == 0
            && rc_ctrl_intr == 0 && rc_ctrl_timed_stop == 0
            && rc_a == 0 && rc_a2 == 0 && rc_c1 == 0 && rc_c2 == 0
            && rc_bctrl == 0 && rc_b == 0 && rc_bidle == 0 && rc_bpump == 0) ? 0 : 1;
}
