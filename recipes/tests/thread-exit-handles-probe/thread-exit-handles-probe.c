#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define UPPER_FDTBL_TAG ((size_t)1 << (sizeof(size_t) * 8 - 2))
#define CALL_FLAG_CONSUME ((size_t)1 << 8)
#define CALL_FLAG_WRITE ((size_t)1 << 9)
#define CALL_FLAG_STD_FS ((size_t)1 << 16)
#define ERRNO_CUTOFF ((size_t)-4096)

#define MAX_TABLE_FDS 65536
#define READ_CHUNK_FDS 256
#define MAX_READ_ITERS 1024
#define PATH_BUF_SIZE 256
#define PS_BUF_SIZE 65536
#define PS_MAX_READS 256
#define PS_MAX_LINES 4096
#define MAX_WAIT_POLLS 500
#define POLL_STEP_NS 10000000L
#define CUSTOM_STACK_SIZE (256U * 1024U)
#define STATUS_EXIT_ITERS 8
#define HOLD_WAIT_POLLS 3000
#define RACE_ROUNDS 10
#define RACE_THREADS 8
#define DETACHED_EXIT_ROUNDS 20
#define DETACHED_EXIT_THREADS 100
#define FORK_SIBLING_COUNT 2
#define MAX_SIBLING_LOOPS 2000
#define MAX_PTHREAD_BATCH 100
#define FUTEX_SEM_ROUNDS 10
#define FUTEX_SEM_ITERS 500
#define FUTEX_JOIN_ROUNDS 8
#define FUTEX_JOIN_WORKERS 4
#define FUTEX_JOIN_ITERS 60
#define FUTEX_FAST_SPINS 4096
#define FUTEX_SLOW_WAIT_MS 5000
#define FUTEX_ERR_BUF_SIZE 512
#define FUTEX_ERR_READ_LIMIT 64
#define BAD_FD_SENTINEL 999999UL

extern size_t redox_cur_thrfd_v0(void);
extern size_t redox_dup_v1(size_t fd, const uint8_t *buf, size_t len);
extern size_t redox_read_v1(size_t fd, uint8_t *dst_base, size_t dst_len);
extern size_t redox_fpath_v1(size_t fd, uint8_t *dst_base, size_t dst_len);
extern size_t redox_close_v1(size_t fd);
extern size_t redox_sys_call_v0(
    size_t fd,
    uint8_t *payload,
    size_t payload_len,
    size_t flags,
    const uint64_t *metadata,
    size_t metadata_len
);
extern size_t redox_sys_call_multiple_v0(
    const size_t *fds,
    size_t fds_len,
    uint8_t *payload,
    size_t payload_len,
    size_t flags,
    const uint64_t *metadata,
    size_t metadata_len
);

typedef struct {
    size_t upper_total;
    size_t upper_kproc;
    size_t upper_proc;
    size_t all_kproc;
    size_t all_proc;
    size_t max_upper_slot;
} handle_counts_t;

static int is_raw_err(size_t r)
{
    return r >= ERRNO_CUTOFF;
}

static int raw_errno(size_t r)
{
    return (int)(0 - r);
}

static uint64_t monotonic_us(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

static void sleep_ns(long ns)
{
    struct timespec ts;
    ts.tv_sec = ns / 1000000000L;
    ts.tv_nsec = ns % 1000000000L;
    (void)nanosleep(&ts, NULL);
}

static int read_self_nthrd(void)
{
    int fd = open("/scheme/proc/ps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    char *buf = malloc(PS_BUF_SIZE);
    if (!buf) {
        (void)close(fd);
        return -1;
    }
    size_t total = 0;
    for (int i = 0; i < PS_MAX_READS && total + 1 < PS_BUF_SIZE; i++) {
        ssize_t n = read(fd, buf + total, PS_BUF_SIZE - 1 - total);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            free(buf);
            (void)close(fd);
            return -1;
        }
        if (n == 0) {
            break;
        }
        total += (size_t)n;
    }
    (void)close(fd);
    buf[total] = '\0';

    long my_pid = (long)getpid();
    int found = -1;
    char *p = buf;
    for (size_t line_no = 0; line_no < PS_MAX_LINES && *p != '\0'; line_no++) {
        char *nl = strchr(p, '\n');
        if (nl) {
            *nl = '\0';
        }
        long pid = -1;
        long pgid = 0, ppid = 0, sid = 0, ruid = 0, rgid = 0, euid = 0, egid = 0;
        int nthrd = -1;
        if (sscanf(p, "%ld %ld %ld %ld %ld %ld %ld %ld %d",
                &pid, &pgid, &ppid, &sid, &ruid, &rgid, &euid, &egid, &nthrd) == 9) {
            if (pid == my_pid) {
                found = nthrd;
                break;
            }
        }
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
    free(buf);
    return found;
}

static int wait_for_single_thread(void)
{
    for (int i = 0; i < MAX_WAIT_POLLS; i++) {
        int nthrd = read_self_nthrd();
        if (nthrd == 1) {
            return 0;
        }
        sleep_ns(POLL_STEP_NS);
    }
    return -1;
}

static int count_handles(handle_counts_t *out)
{
    memset(out, 0, sizeof(*out));
    uint64_t *fds = malloc(MAX_TABLE_FDS * sizeof(uint64_t));
    if (!fds) {
        return -ENOMEM;
    }

    size_t thr_fd = redox_cur_thrfd_v0();
    static const uint8_t ft_name[] = "filetable-binary";
    size_t ft_res = redox_dup_v1(thr_fd, ft_name, sizeof(ft_name) - 1);
    if (is_raw_err(ft_res)) {
        free(fds);
        return -raw_errno(ft_res);
    }

    size_t total_bytes = 0;
    const size_t max_bytes = MAX_TABLE_FDS * sizeof(uint64_t);
    int read_ok = 0;
    for (int iter = 0; iter < MAX_READ_ITERS; iter++) {
        size_t want = READ_CHUNK_FDS * sizeof(uint64_t);
        if (want > max_bytes - total_bytes) {
            want = max_bytes - total_bytes;
        }
        if (want == 0) {
            break;
        }
        size_t r = redox_read_v1(ft_res, ((uint8_t *)fds) + total_bytes, want);
        if (is_raw_err(r)) {
            int err = raw_errno(r);
            if (err == EINTR) {
                continue;
            }
            (void)redox_close_v1(ft_res);
            free(fds);
            return -err;
        }
        if (r == 0) {
            read_ok = 1;
            break;
        }
        total_bytes += r;
    }

    if (!read_ok || (total_bytes % sizeof(uint64_t)) != 0) {
        (void)redox_close_v1(ft_res);
        free(fds);
        return -EIO;
    }

    size_t fd_count = total_bytes / sizeof(uint64_t);
    for (size_t i = 0; i < fd_count; i++) {
        size_t fd = (size_t)fds[i];
        if (fd == ft_res) {
            continue;
        }
        int is_upper = (fd & UPPER_FDTBL_TAG) != 0;
        if (is_upper) {
            out->upper_total++;
            size_t slot = fd & ~UPPER_FDTBL_TAG;
            if (slot > out->max_upper_slot) {
                out->max_upper_slot = slot;
            }
        }
        uint8_t path_buf[PATH_BUF_SIZE];
        size_t pr = redox_fpath_v1(fd, path_buf, sizeof(path_buf) - 1);
        if (!is_raw_err(pr) && pr < sizeof(path_buf)) {
            path_buf[pr] = '\0';
            if (strncmp((const char *)path_buf, "/scheme/kernel.proc/", 20) == 0) {
                out->all_kproc++;
                if (is_upper) {
                    out->upper_kproc++;
                }
            } else if (strncmp((const char *)path_buf, "/scheme/proc/", 13) == 0) {
                out->all_proc++;
                if (is_upper) {
                    out->upper_proc++;
                }
            }
        }
    }

    (void)redox_close_v1(ft_res);
    free(fds);
    return 0;
}

static int run_consume_multi_fd(void)
{
    int ok = 1;
    int pfd[2] = {-1, -1};
    if (pipe(pfd) != 0) {
        fprintf(stderr, "thread-exit-handles-probe: consume-multi-fd pipe failed errno=%d\n", errno);
        return 0;
    }
    int rflags = fcntl(pfd[0], F_GETFL);
    if (rflags < 0 || fcntl(pfd[0], F_SETFL, rflags | O_NONBLOCK) < 0) {
        fprintf(stderr, "thread-exit-handles-probe: consume-multi-fd nonblock failed errno=%d\n", errno);
        (void)close(pfd[0]);
        (void)close(pfd[1]);
        return 0;
    }
    int null_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (null_fd < 0) {
        fprintf(stderr, "thread-exit-handles-probe: consume-multi-fd open /dev/null failed errno=%d\n", errno);
        (void)close(pfd[0]);
        (void)close(pfd[1]);
        return 0;
    }

    size_t pair_xdev[2] = {(size_t)pfd[1], (size_t)null_fd};
    size_t rc_xdev = redox_sys_call_multiple_v0(pair_xdev, 2, NULL, 0, CALL_FLAG_CONSUME, NULL, 0);
    int err_xdev = is_raw_err(rc_xdev) ? raw_errno(rc_xdev) : 0;
    int pw_open_1 = (fcntl(pfd[1], F_GETFL) >= 0);
    int null_open_1 = (fcntl(null_fd, F_GETFL) >= 0);
    uint8_t byte = 0;
    ssize_t pr_after_1 = read(pfd[0], &byte, 1);
    int pr_errno_1 = (pr_after_1 < 0) ? errno : 0;

    printf("thread-exit-handles-probe: consume-multi-xdev err=%d pw_open=%d null_open=%d pipe_r=%zd pipe_r_err=%d\n",
        err_xdev, pw_open_1, null_open_1, pr_after_1, pr_errno_1);
    if (err_xdev != EINVAL || !pw_open_1 || !null_open_1) {
        ok = 0;
    }

    int pfd2[2] = {-1, -1};
    if (pipe(pfd2) != 0) {
        ok = 0;
    } else {
        int rf2 = fcntl(pfd2[0], F_GETFL);
        if (rf2 >= 0) {
            (void)fcntl(pfd2[0], F_SETFL, rf2 | O_NONBLOCK);
        }
        size_t pair_bad[2] = {(size_t)pfd2[1], BAD_FD_SENTINEL};
        size_t rc_bad = redox_sys_call_multiple_v0(pair_bad, 2, NULL, 0, CALL_FLAG_CONSUME, NULL, 0);
        int err_bad = is_raw_err(rc_bad) ? raw_errno(rc_bad) : 0;
        int pw_open_2 = (fcntl(pfd2[1], F_GETFL) >= 0);
        ssize_t pr_after_2 = read(pfd2[0], &byte, 1);
        int pr_errno_2 = (pr_after_2 < 0) ? errno : 0;
        printf("thread-exit-handles-probe: consume-multi-badfd err=%d pw_open=%d pipe_r=%zd pipe_r_err=%d\n",
            err_bad, pw_open_2, pr_after_2, pr_errno_2);
        if (err_bad != EINVAL || !pw_open_2) {
            ok = 0;
        }
        if (pw_open_2) {
            (void)close(pfd2[1]);
            ssize_t eof2 = read(pfd2[0], &byte, 1);
            if (eof2 != 0) {
                printf("thread-exit-handles-probe: consume-multi-badfd eof=%zd errno=%d\n", eof2, errno);
                ok = 0;
            }
        }
        (void)close(pfd2[0]);
    }

    uint64_t meta_stdfs[3] = {4, 0, 0};
    uint8_t stat_buf[128];
    size_t rc_stdfs = redox_sys_call_v0(
        (size_t)null_fd,
        stat_buf,
        sizeof(stat_buf),
        CALL_FLAG_CONSUME | CALL_FLAG_STD_FS,
        meta_stdfs,
        3
    );
    int err_stdfs = is_raw_err(rc_stdfs) ? raw_errno(rc_stdfs) : 0;
    int null_open_2 = (fcntl(null_fd, F_GETFL) >= 0);
    printf("thread-exit-handles-probe: consume-stdfs err=%d null_open=%d\n", err_stdfs, null_open_2);
    if (err_stdfs != EINVAL || !null_open_2) {
        ok = 0;
    }

    if (pw_open_1) {
        (void)close(pfd[1]);
        ssize_t eof1 = read(pfd[0], &byte, 1);
        if (eof1 != 0) {
            printf("thread-exit-handles-probe: consume-multi-xdev eof=%zd errno=%d\n", eof1, errno);
            ok = 0;
        }
    }
    (void)close(pfd[0]);
    if (null_open_2) {
        (void)close(null_fd);
    }

    if (ok) {
        printf("thread-exit-handles-probe: pass consume-multi-fd\n");
    } else {
        printf("thread-exit-handles-probe: FAIL consume-multi-fd\n");
    }
    return ok;
}

static int run_hold_consume_multi(const char *go1_path, const char *go2_path)
{
    int pfd[2] = {-1, -1};
    if (pipe(pfd) != 0) {
        fprintf(stderr, "hold-consume-multi: pipe failed errno=%d\n", errno);
        return 1;
    }
    int rflags = fcntl(pfd[0], F_GETFL);
    if (rflags < 0 || fcntl(pfd[0], F_SETFL, rflags | O_NONBLOCK) < 0) {
        fprintf(stderr, "hold-consume-multi: nonblock failed errno=%d\n", errno);
        return 1;
    }
    int null_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (null_fd < 0) {
        fprintf(stderr, "hold-consume-multi: open /dev/null failed errno=%d\n", errno);
        return 1;
    }

    printf("HOLD_READY pid=%ld pipe_r=%d pipe_w=%d null_fd=%d\n",
        (long)getpid(), pfd[0], pfd[1], null_fd);
    fflush(stdout);

    int saw_go1 = 0;
    for (int i = 0; i < HOLD_WAIT_POLLS; i++) {
        struct stat st;
        if (stat(go1_path, &st) == 0) {
            saw_go1 = 1;
            break;
        }
        sleep_ns(POLL_STEP_NS);
    }
    if (!saw_go1) {
        fprintf(stderr, "hold-consume-multi: timed out waiting for %s\n", go1_path);
        return 1;
    }

    size_t pair_xdev[2] = {(size_t)pfd[1], (size_t)null_fd};
    size_t rc = redox_sys_call_multiple_v0(pair_xdev, 2, NULL, 0, CALL_FLAG_CONSUME, NULL, 0);
    int err = is_raw_err(rc) ? raw_errno(rc) : 0;
    int pw_open = (fcntl(pfd[1], F_GETFL) >= 0);
    int null_open = (fcntl(null_fd, F_GETFL) >= 0);
    uint8_t byte = 0;
    ssize_t pr = read(pfd[0], &byte, 1);
    int pr_err = (pr < 0) ? errno : 0;

    printf("HOLD_AFTER err=%d pw_open=%d null_open=%d pipe_r=%zd pipe_r_err=%d\n",
        err, pw_open, null_open, pr, pr_err);
    fflush(stdout);

    for (int i = 0; i < HOLD_WAIT_POLLS; i++) {
        struct stat st;
        if (stat(go2_path, &st) == 0) {
            break;
        }
        sleep_ns(POLL_STEP_NS);
    }

    if (pw_open) {
        (void)close(pfd[1]);
    }
    (void)close(pfd[0]);
    if (null_open) {
        (void)close(null_fd);
    }
    return 0;
}

typedef struct {
    void *stack_base;
    size_t stack_size;
    int duplicate_status;
    atomic_int go;
    atomic_int ready;
    atomic_int returned;
    atomic_int ret_errno;
    atomic_int still_open;
    atomic_int dup_fd;
    atomic_size_t status_fd;
} status_exit_ctx_t;

static void *status_exit_worker(void *arg)
{
    status_exit_ctx_t *ctx = (status_exit_ctx_t *)arg;
    for (int i = 0; i < MAX_WAIT_POLLS; i++) {
        if (atomic_load_explicit(&ctx->go, memory_order_acquire) != 0) {
            break;
        }
        sleep_ns(1000000L);
    }
    size_t thr_fd = redox_cur_thrfd_v0();
    static const uint8_t st_name[] = "status";
    size_t st_fd = redox_dup_v1(thr_fd, st_name, sizeof(st_name) - 1);
    if (is_raw_err(st_fd)) {
        atomic_store_explicit(&ctx->ret_errno, raw_errno(st_fd), memory_order_relaxed);
        atomic_store_explicit(&ctx->returned, 1, memory_order_release);
        atomic_store_explicit(&ctx->ready, 1, memory_order_release);
        return NULL;
    }
    atomic_store_explicit(&ctx->status_fd, st_fd, memory_order_relaxed);
    if (ctx->duplicate_status) {
        int dfd = dup((int)st_fd);
        atomic_store_explicit(&ctx->dup_fd, dfd, memory_order_release);
    }
    atomic_store_explicit(&ctx->ready, 1, memory_order_release);

    size_t payload[3] = { SIZE_MAX, (size_t)ctx->stack_base, ctx->stack_size };
    size_t rc = redox_sys_call_v0(
        st_fd,
        (uint8_t *)payload,
        sizeof(payload),
        CALL_FLAG_WRITE | CALL_FLAG_CONSUME,
        NULL,
        0
    );
    int err = is_raw_err(rc) ? raw_errno(rc) : 0;
    int open_now = (fcntl((int)st_fd, F_GETFL) >= 0);
    atomic_store_explicit(&ctx->ret_errno, err, memory_order_relaxed);
    atomic_store_explicit(&ctx->still_open, open_now, memory_order_relaxed);
    atomic_store_explicit(&ctx->returned, 1, memory_order_release);
    if (open_now) {
        (void)redox_close_v1(st_fd);
    }
    return NULL;
}

static int spawn_status_exit_worker(status_exit_ctx_t *ctx, int duplicate_status)
{
    memset(ctx, 0, sizeof(*ctx));
    ctx->duplicate_status = duplicate_status;
    ctx->stack_size = CUSTOM_STACK_SIZE;
    ctx->stack_base = mmap(NULL, CUSTOM_STACK_SIZE, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ctx->stack_base == MAP_FAILED) {
        return -errno;
    }
    atomic_store_explicit(&ctx->dup_fd, -1, memory_order_relaxed);

    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) {
        (void)munmap(ctx->stack_base, CUSTOM_STACK_SIZE);
        return -EINVAL;
    }
    int rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (rc == 0) {
        rc = pthread_attr_setstack(&attr, ctx->stack_base, CUSTOM_STACK_SIZE);
    }
    pthread_t tid;
    if (rc == 0) {
        rc = pthread_create(&tid, &attr, status_exit_worker, ctx);
    }
    (void)pthread_attr_destroy(&attr);
    if (rc != 0) {
        (void)munmap(ctx->stack_base, CUSTOM_STACK_SIZE);
        return -rc;
    }
    atomic_store_explicit(&ctx->go, 1, memory_order_release);
    for (int i = 0; i < MAX_WAIT_POLLS; i++) {
        if (atomic_load_explicit(&ctx->ready, memory_order_acquire) != 0) {
            break;
        }
        sleep_ns(POLL_STEP_NS);
    }
    if (wait_for_single_thread() != 0) {
        return -ETIMEDOUT;
    }
    return 0;
}

static int run_consume_status_exit(void)
{
    if (wait_for_single_thread() != 0) {
        printf("thread-exit-handles-probe: FAIL consume-status-exit wait_before\n");
        return 0;
    }
    handle_counts_t before;
    if (count_handles(&before) != 0) {
        printf("thread-exit-handles-probe: FAIL consume-status-exit count_before\n");
        return 0;
    }

    int returned_count = 0;
    int last_err = 0;
    int spawn_err = 0;
    for (int i = 0; i < STATUS_EXIT_ITERS; i++) {
        status_exit_ctx_t ctx;
        int src = spawn_status_exit_worker(&ctx, 0);
        if (src != 0) {
            spawn_err = -src;
            break;
        }
        if (atomic_load_explicit(&ctx.returned, memory_order_acquire) != 0) {
            returned_count++;
            last_err = atomic_load_explicit(&ctx.ret_errno, memory_order_relaxed);
        }
    }

    handle_counts_t after;
    int count_rc = count_handles(&after);
    long delta_kproc = (long)after.all_kproc - (long)before.all_kproc;
    printf("thread-exit-handles-probe: consume-status-exit iters=%d returned=%d last_err=%d spawn_err=%d kproc_before=%zu kproc_after=%zu delta_kproc=%ld\n",
        STATUS_EXIT_ITERS, returned_count, last_err, spawn_err,
        before.all_kproc, after.all_kproc, delta_kproc);

    if (spawn_err == 0 && count_rc == 0 && returned_count == 0 && delta_kproc == 0) {
        printf("thread-exit-handles-probe: pass consume-status-exit\n");
        return 1;
    }
    printf("thread-exit-handles-probe: FAIL consume-status-exit\n");
    return 0;
}

static int run_consume_status_shared(void)
{
    if (wait_for_single_thread() != 0) {
        printf("thread-exit-handles-probe: FAIL consume-status-shared wait_before\n");
        return 0;
    }
    handle_counts_t before;
    if (count_handles(&before) != 0) {
        printf("thread-exit-handles-probe: FAIL consume-status-shared count_before\n");
        return 0;
    }

    status_exit_ctx_t ctx;
    int src = spawn_status_exit_worker(&ctx, 1);
    int returned = atomic_load_explicit(&ctx.returned, memory_order_acquire);
    int ret_err = atomic_load_explicit(&ctx.ret_errno, memory_order_relaxed);
    int dup_fd = atomic_load_explicit(&ctx.dup_fd, memory_order_acquire);
    size_t st_fd = atomic_load_explicit(&ctx.status_fd, memory_order_relaxed);

    int st_gone = (fcntl((int)st_fd, F_GETFL) < 0 && errno == EBADF);
    size_t status_word = SIZE_MAX;
    ssize_t read_n = -1;
    int read_err = 0;
    if (dup_fd >= 0) {
        read_n = read(dup_fd, &status_word, sizeof(status_word));
        read_err = (read_n < 0) ? errno : 0;
        (void)close(dup_fd);
    }

    handle_counts_t after;
    int count_rc = count_handles(&after);
    long delta_kproc = (long)after.all_kproc - (long)before.all_kproc;
    printf("thread-exit-handles-probe: consume-status-shared spawn_err=%d returned=%d ret_err=%d st_gone=%d dup_read=%zd dup_err=%d status_word=%zu delta_kproc=%ld\n",
        -src, returned, ret_err, st_gone, read_n, read_err, status_word, delta_kproc);

    if (src == 0 && count_rc == 0 && returned == 0 && st_gone
            && read_n == (ssize_t)sizeof(status_word) && delta_kproc == 0) {
        printf("thread-exit-handles-probe: pass consume-status-shared\n");
        return 1;
    }
    printf("thread-exit-handles-probe: FAIL consume-status-shared\n");
    return 0;
}

static void *noop_join_worker(void *arg)
{
    return arg;
}

static int run_pthread_join(void)
{
    static const int batches[3] = {1, 10, 100};
    int ok = 1;
    for (size_t b = 0; b < 3; b++) {
        int n = batches[b];
        assert(n <= MAX_PTHREAD_BATCH);
        if (wait_for_single_thread() != 0) {
            printf("thread-exit-handles-probe: pthread-join n=%d wait_before failed\n", n);
            ok = 0;
            continue;
        }
        handle_counts_t before;
        if (count_handles(&before) != 0) {
            ok = 0;
            continue;
        }
        uint64_t t0 = monotonic_us();
        for (int i = 0; i < n; i++) {
            pthread_t tid;
            int crc = pthread_create(&tid, NULL, noop_join_worker, (void *)(uintptr_t)(i + 1));
            if (crc != 0) {
                printf("thread-exit-handles-probe: pthread-join n=%d create i=%d err=%d\n", n, i, crc);
                ok = 0;
                break;
            }
            void *rv = NULL;
            int jrc = pthread_join(tid, &rv);
            if (jrc != 0 || rv != (void *)(uintptr_t)(i + 1)) {
                printf("thread-exit-handles-probe: pthread-join n=%d join i=%d err=%d\n", n, i, jrc);
                ok = 0;
                break;
            }
        }
        uint64_t elapsed_us = monotonic_us() - t0;
        if (wait_for_single_thread() != 0) {
            printf("thread-exit-handles-probe: pthread-join n=%d wait_after failed\n", n);
            ok = 0;
            continue;
        }
        handle_counts_t after;
        if (count_handles(&after) != 0) {
            ok = 0;
            continue;
        }
        long dk = (long)after.upper_kproc - (long)before.upper_kproc;
        long dp = (long)after.upper_proc - (long)before.upper_proc;
        long dt = (long)after.upper_total - (long)before.upper_total;
        printf("thread-exit-handles-probe: pthread-join n=%d us=%llu kproc=%zu->%zu(%+ld) proc=%zu->%zu(%+ld) total=%zu->%zu(%+ld) max_slot=%zu->%zu\n",
            n, (unsigned long long)elapsed_us,
            before.upper_kproc, after.upper_kproc, dk,
            before.upper_proc, after.upper_proc, dp,
            before.upper_total, after.upper_total, dt,
            before.max_upper_slot, after.max_upper_slot);
        if (dk != 0 || dp != 0 || dt != 0 || after.max_upper_slot > before.max_upper_slot + 32) {
            ok = 0;
        }
    }
    if (ok) {
        printf("thread-exit-handles-probe: pass pthread-join\n");
    } else {
        printf("thread-exit-handles-probe: FAIL pthread-join\n");
    }
    return ok;
}

static atomic_int g_detached_go = 0;
static atomic_int g_detached_done = 0;

static void *detached_worker(void *arg)
{
    (void)arg;
    for (int i = 0; i < MAX_WAIT_POLLS; i++) {
        if (atomic_load_explicit(&g_detached_go, memory_order_acquire) != 0) {
            break;
        }
        sleep_ns(1000000L);
    }
    atomic_fetch_add_explicit(&g_detached_done, 1, memory_order_release);
    return NULL;
}

static int run_pthread_detached(void)
{
    static const int batches[3] = {1, 10, 100};
    int ok = 1;
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) {
        printf("thread-exit-handles-probe: FAIL pthread-detached attr_init\n");
        return 0;
    }
    if (pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) != 0) {
        (void)pthread_attr_destroy(&attr);
        printf("thread-exit-handles-probe: FAIL pthread-detached setdetachstate\n");
        return 0;
    }

    for (size_t b = 0; b < 3; b++) {
        int n = batches[b];
        assert(n <= MAX_PTHREAD_BATCH);
        if (wait_for_single_thread() != 0) {
            printf("thread-exit-handles-probe: pthread-detached n=%d wait_before failed\n", n);
            ok = 0;
            continue;
        }
        handle_counts_t before;
        if (count_handles(&before) != 0) {
            ok = 0;
            continue;
        }
        atomic_store_explicit(&g_detached_go, 0, memory_order_relaxed);
        atomic_store_explicit(&g_detached_done, 0, memory_order_relaxed);
        for (int i = 0; i < n; i++) {
            pthread_t tid;
            int crc = pthread_create(&tid, &attr, detached_worker, NULL);
            if (crc != 0) {
                printf("thread-exit-handles-probe: pthread-detached n=%d create i=%d err=%d\n", n, i, crc);
                ok = 0;
                break;
            }
        }
        atomic_store_explicit(&g_detached_go, 1, memory_order_release);
        int done_ok = 0;
        for (int p = 0; p < MAX_WAIT_POLLS; p++) {
            if (atomic_load_explicit(&g_detached_done, memory_order_acquire) == n) {
                done_ok = 1;
                break;
            }
            sleep_ns(POLL_STEP_NS);
        }
        if (!done_ok || wait_for_single_thread() != 0) {
            printf("thread-exit-handles-probe: pthread-detached n=%d wait_after failed done=%d\n",
                n, atomic_load_explicit(&g_detached_done, memory_order_acquire));
            ok = 0;
            continue;
        }
        handle_counts_t after;
        if (count_handles(&after) != 0) {
            ok = 0;
            continue;
        }
        long dk = (long)after.upper_kproc - (long)before.upper_kproc;
        long dp = (long)after.upper_proc - (long)before.upper_proc;
        long dt = (long)after.upper_total - (long)before.upper_total;
        printf("thread-exit-handles-probe: pthread-detached n=%d kproc=%zu->%zu(%+ld) proc=%zu->%zu(%+ld) total=%zu->%zu(%+ld) max_slot=%zu->%zu\n",
            n, before.upper_kproc, after.upper_kproc, dk,
            before.upper_proc, after.upper_proc, dp,
            before.upper_total, after.upper_total, dt,
            before.max_upper_slot, after.max_upper_slot);
        if (dk != 0 || dp != 0 || dt != 0 || after.max_upper_slot > before.max_upper_slot + 32) {
            ok = 0;
        }
    }

    (void)pthread_attr_destroy(&attr);
    if (ok) {
        printf("thread-exit-handles-probe: pass pthread-detached\n");
    } else {
        printf("thread-exit-handles-probe: FAIL pthread-detached\n");
    }
    return ok;
}

static atomic_int g_race_started = 0;

static void *race_exit_worker(void *arg)
{
    (void)arg;
    atomic_fetch_add_explicit(&g_race_started, 1, memory_order_release);
    return NULL;
}

static int run_process_exit_race(void)
{
    int ok = 1;
    for (int round = 0; round < RACE_ROUNDS; round++) {
        pid_t pid = fork();
        if (pid < 0) {
            printf("thread-exit-handles-probe: process-exit-race round=%d fork err=%d\n", round, errno);
            ok = 0;
            break;
        }
        if (pid == 0) {
            pthread_attr_t attr;
            if (pthread_attr_init(&attr) == 0) {
                (void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
                atomic_store_explicit(&g_race_started, 0, memory_order_relaxed);
                for (int t = 0; t < RACE_THREADS; t++) {
                    pthread_t tid;
                    (void)pthread_create(&tid, &attr, race_exit_worker, NULL);
                }
                for (int w = 0; w < 50; w++) {
                    if (atomic_load_explicit(&g_race_started, memory_order_acquire) >= RACE_THREADS / 2) {
                        break;
                    }
                    sleep_ns(1000000L);
                }
            }
            _exit(0);
        }
        int status = 0;
        pid_t wrc = waitpid(pid, &status, 0);
        if (wrc != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            printf("thread-exit-handles-probe: process-exit-race round=%d waitpid=%ld status=0x%x\n",
                round, (long)wrc, status);
            ok = 0;
        }
    }
    if (ok) {
        printf("thread-exit-handles-probe: pass process-exit-race\n");
    } else {
        printf("thread-exit-handles-probe: FAIL process-exit-race\n");
    }
    return ok;
}

static void *immediate_detached_worker(void *arg)
{
    (void)arg;
    return NULL;
}

static int run_detached_exit(void)
{
    int exited_ok = 0;
    int sigsegv = 0;
    int other_fail = 0;

    for (int round = 0; round < DETACHED_EXIT_ROUNDS; round++) {
        pid_t pid = fork();
        if (pid < 0) {
            printf("thread-exit-handles-probe: detached-exit round=%d fork err=%d\n", round, errno);
            other_fail++;
            break;
        }
        if (pid == 0) {
            pthread_attr_t attr;
            if (pthread_attr_init(&attr) != 0) {
                _exit(2);
            }
            if (pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) != 0) {
                _exit(3);
            }
            for (int t = 0; t < DETACHED_EXIT_THREADS; t++) {
                pthread_t tid;
                int crc = pthread_create(&tid, &attr, immediate_detached_worker, NULL);
                if (crc != 0) {
                    _exit(4);
                }
            }
            (void)pthread_attr_destroy(&attr);
            exit(0);
        }
        int status = 0;
        pid_t wrc = waitpid(pid, &status, 0);
        if (wrc != pid) {
            other_fail++;
        } else if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
            exited_ok++;
        } else if (WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV) {
            sigsegv++;
        } else if (WIFEXITED(status) && WEXITSTATUS(status) == 139) {
            sigsegv++;
        } else {
            printf("thread-exit-handles-probe: detached-exit round=%d status=0x%x\n", round, status);
            other_fail++;
        }
    }

    printf("thread-exit-handles-probe: detached-exit rounds=%d threads=%d ok=%d sigsegv=%d other=%d\n",
        DETACHED_EXIT_ROUNDS, DETACHED_EXIT_THREADS, exited_ok, sigsegv, other_fail);
    if (sigsegv == 0 && other_fail == 0 && exited_ok == DETACHED_EXIT_ROUNDS) {
        printf("thread-exit-handles-probe: pass detached-exit\n");
        return 1;
    }
    printf("thread-exit-handles-probe: FAIL detached-exit\n");
    return 0;
}

static volatile sig_atomic_t g_fork_usr1_hits = 0;
static atomic_int g_fork_sib_ready = 0;
static atomic_int g_fork_sib_stop = 0;
static atomic_int g_fork_sib_exited = 0;

static void on_fork_sigusr1(int sig)
{
    (void)sig;
    g_fork_usr1_hits++;
}

static void *fork_sibling_worker(void *arg)
{
    (void)arg;
    int old_type = 0;
    (void)pthread_setcanceltype(PTHREAD_CANCEL_ASYNCHRONOUS, &old_type);
    atomic_fetch_add_explicit(&g_fork_sib_ready, 1, memory_order_release);
    for (int i = 0; i < MAX_SIBLING_LOOPS; i++) {
        if (atomic_load_explicit(&g_fork_sib_stop, memory_order_acquire) != 0) {
            break;
        }
        sleep_ns(5000000L);
    }
    atomic_fetch_add_explicit(&g_fork_sib_exited, 1, memory_order_release);
    return (void *)(uintptr_t)0x1234;
}

static int run_fork_child_checks(const char *label)
{
    int ok = 1;
    sig_atomic_t before_hits = g_fork_usr1_hits;

    int pk_st = -1;
    pid_t p1 = fork();
    if (p1 == 0) {
        g_fork_usr1_hits = 0;
        int rc = pthread_kill(pthread_self(), SIGUSR1);
        if (rc != 0) {
            _exit(10 + (rc & 0x7f));
        }
        if (g_fork_usr1_hits != 1) {
            _exit(2);
        }
        _exit(0);
    } else if (p1 > 0) {
        if (waitpid(p1, &pk_st, 0) != p1 || !WIFEXITED(pk_st) || WEXITSTATUS(pk_st) != 0) {
            ok = 0;
        }
    } else {
        ok = 0;
    }

    int raise_st = -1;
    pid_t p2 = fork();
    if (p2 == 0) {
        g_fork_usr1_hits = 0;
        int rc = raise(SIGUSR1);
        if (rc != 0) {
            _exit(3);
        }
        if (g_fork_usr1_hits != 1) {
            _exit(4);
        }
        _exit(0);
    } else if (p2 > 0) {
        if (waitpid(p2, &raise_st, 0) != p2 || !WIFEXITED(raise_st) || WEXITSTATUS(raise_st) != 0) {
            ok = 0;
        }
    } else {
        ok = 0;
    }

    int abort_st = -1;
    pid_t p3 = fork();
    if (p3 == 0) {
        abort();
        _exit(99);
    } else if (p3 > 0) {
        if (waitpid(p3, &abort_st, 0) != p3 || !WIFSIGNALED(abort_st) || WTERMSIG(abort_st) != SIGABRT) {
            ok = 0;
        }
    } else {
        ok = 0;
    }

    int exit_st = -1;
    pid_t p4 = fork();
    if (p4 == 0) {
        exit(0);
    } else if (p4 > 0) {
        if (waitpid(p4, &exit_st, 0) != p4 || !WIFEXITED(exit_st) || WEXITSTATUS(exit_st) != 0) {
            ok = 0;
        }
    } else {
        ok = 0;
    }

    int parent_delta = (int)(g_fork_usr1_hits - before_hits);
    if (parent_delta != 0) {
        ok = 0;
    }
    printf("thread-exit-handles-probe: fork-self-signal label=%s pk=0x%x raise=0x%x abort=0x%x exit=0x%x parent_usr1=%d ok=%d\n",
        label, pk_st, raise_st, abort_st, exit_st, parent_delta, ok);
    return ok;
}

typedef struct {
    const char *label;
    atomic_int done;
    atomic_int ok;
} nonmain_fork_ctx_t;

static void *nonmain_fork_worker(void *arg)
{
    nonmain_fork_ctx_t *ctx = (nonmain_fork_ctx_t *)arg;
    int res = run_fork_child_checks(ctx->label);
    atomic_store_explicit(&ctx->ok, res, memory_order_relaxed);
    atomic_store_explicit(&ctx->done, 1, memory_order_release);
    return NULL;
}

static int run_fork_self_signal(void)
{
    struct sigaction sa;
    struct sigaction old_sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_fork_sigusr1;
    sa.sa_flags = SA_RESTART;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR1, &sa, &old_sa) != 0) {
        printf("thread-exit-handles-probe: FAIL fork-self-signal sigaction err=%d\n", errno);
        return 0;
    }
    g_fork_usr1_hits = 0;

    int ok = 1;
    ok &= run_fork_child_checks("main-single");

    atomic_store_explicit(&g_fork_sib_ready, 0, memory_order_relaxed);
    atomic_store_explicit(&g_fork_sib_stop, 0, memory_order_relaxed);
    atomic_store_explicit(&g_fork_sib_exited, 0, memory_order_relaxed);

    pthread_t sibs[FORK_SIBLING_COUNT];
    int sib_created = 0;
    for (int i = 0; i < FORK_SIBLING_COUNT; i++) {
        if (pthread_create(&sibs[i], NULL, fork_sibling_worker, NULL) != 0) {
            ok = 0;
            break;
        }
        sib_created++;
    }
    int sib_ready_ok = 0;
    for (int p = 0; p < MAX_WAIT_POLLS; p++) {
        if (atomic_load_explicit(&g_fork_sib_ready, memory_order_acquire) == sib_created) {
            sib_ready_ok = 1;
            break;
        }
        sleep_ns(POLL_STEP_NS);
    }
    if (!sib_ready_ok || sib_created != FORK_SIBLING_COUNT) {
        ok = 0;
    }

    if (sib_ready_ok) {
        ok &= run_fork_child_checks("main-multi");

        nonmain_fork_ctx_t jctx;
        jctx.label = "nonmain-joinable";
        atomic_store_explicit(&jctx.done, 0, memory_order_relaxed);
        atomic_store_explicit(&jctx.ok, 0, memory_order_relaxed);
        pthread_t jtid;
        if (pthread_create(&jtid, NULL, nonmain_fork_worker, &jctx) != 0) {
            ok = 0;
        } else {
            (void)pthread_join(jtid, NULL);
            ok &= atomic_load_explicit(&jctx.ok, memory_order_acquire);
        }

        nonmain_fork_ctx_t dctx;
        dctx.label = "nonmain-detached";
        atomic_store_explicit(&dctx.done, 0, memory_order_relaxed);
        atomic_store_explicit(&dctx.ok, 0, memory_order_relaxed);
        pthread_attr_t dattr;
        if (pthread_attr_init(&dattr) == 0
                && pthread_attr_setdetachstate(&dattr, PTHREAD_CREATE_DETACHED) == 0) {
            pthread_t dtid;
            if (pthread_create(&dtid, &dattr, nonmain_fork_worker, &dctx) != 0) {
                ok = 0;
            } else {
                int d_done = 0;
                for (int p = 0; p < MAX_WAIT_POLLS; p++) {
                    if (atomic_load_explicit(&dctx.done, memory_order_acquire) != 0) {
                        d_done = 1;
                        break;
                    }
                    sleep_ns(POLL_STEP_NS);
                }
                if (!d_done) {
                    ok = 0;
                } else {
                    ok &= atomic_load_explicit(&dctx.ok, memory_order_acquire);
                }
            }
            (void)pthread_attr_destroy(&dattr);
        } else {
            ok = 0;
        }
    }

    int exited_early = atomic_load_explicit(&g_fork_sib_exited, memory_order_acquire);
    if (exited_early != 0) {
        printf("thread-exit-handles-probe: fork-self-signal siblings exited early=%d\n", exited_early);
        ok = 0;
    }
    atomic_store_explicit(&g_fork_sib_stop, 1, memory_order_release);
    for (int i = 0; i < sib_created; i++) {
        void *rv = NULL;
        int jrc = pthread_join(sibs[i], &rv);
        if (jrc != 0 || rv != (void *)(uintptr_t)0x1234) {
            printf("thread-exit-handles-probe: fork-self-signal sibling %d jrc=%d rv=%p\n", i, jrc, rv);
            ok = 0;
        }
    }
    (void)sigaction(SIGUSR1, &old_sa, NULL);

    if (ok) {
        printf("thread-exit-handles-probe: pass fork-self-signal\n");
    } else {
        printf("thread-exit-handles-probe: FAIL fork-self-signal\n");
    }
    return ok;
}

typedef struct {
    _Atomic(sem_t *) target;
    atomic_int seq;
    atomic_int done;
    atomic_int stop;
} futex_sem_ctx_t;

static void *futex_sem_poster(void *arg)
{
    futex_sem_ctx_t *ctx = (futex_sem_ctx_t *)arg;
    int expected = 1;
    while (expected <= FUTEX_SEM_ITERS) {
        int seen = 0;
        for (int spin = 0; spin < FUTEX_FAST_SPINS; spin++) {
            if (atomic_load_explicit(&ctx->stop, memory_order_acquire) != 0) {
                return NULL;
            }
            if (atomic_load_explicit(&ctx->seq, memory_order_acquire) >= expected) {
                seen = 1;
                break;
            }
        }
        for (int ms = 0; !seen && ms < FUTEX_SLOW_WAIT_MS; ms++) {
            if (atomic_load_explicit(&ctx->stop, memory_order_acquire) != 0) {
                return NULL;
            }
            if (atomic_load_explicit(&ctx->seq, memory_order_acquire) >= expected) {
                seen = 1;
                break;
            }
            sleep_ns(1000000L);
        }
        if (!seen) {
            return NULL;
        }
        sem_t *s = atomic_load_explicit(&ctx->target, memory_order_acquire);
        if (s == NULL) {
            return NULL;
        }
        (void)sem_post(s);
        atomic_store_explicit(&ctx->done, expected, memory_order_release);
        expected++;
    }
    return NULL;
}

static int run_futex_sem_child(void)
{
    long ps = sysconf(_SC_PAGESIZE);
    size_t page_size = (ps > 0) ? (size_t)ps : 4096U;
    futex_sem_ctx_t ctx;
    atomic_store_explicit(&ctx.target, NULL, memory_order_relaxed);
    atomic_store_explicit(&ctx.seq, 0, memory_order_relaxed);
    atomic_store_explicit(&ctx.done, 0, memory_order_relaxed);
    atomic_store_explicit(&ctx.stop, 0, memory_order_relaxed);

    pthread_t poster;
    if (pthread_create(&poster, NULL, futex_sem_poster, &ctx) != 0) {
        return 2;
    }

    int rc = 0;
    int poster_joined = 0;
    for (int i = 1; i <= FUTEX_SEM_ITERS; i++) {
        void *page = mmap(NULL, page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (page == MAP_FAILED) {
            rc = 3;
            break;
        }
        sem_t *s = (sem_t *)page;
        if (sem_init(s, 0, 0) != 0) {
            (void)munmap(page, page_size);
            rc = 4;
            break;
        }
        atomic_store_explicit(&ctx.target, s, memory_order_release);
        atomic_store_explicit(&ctx.seq, i, memory_order_release);

        int got = 0;
        for (int spin = 0; spin < FUTEX_FAST_SPINS; spin++) {
            if (sem_trywait(s) == 0) {
                got = 1;
                break;
            }
        }
        for (int ms = 0; !got && ms < FUTEX_SLOW_WAIT_MS; ms++) {
            if (sem_trywait(s) == 0) {
                got = 1;
                break;
            }
            sleep_ns(1000000L);
        }
        if (!got) {
            atomic_store_explicit(&ctx.stop, 1, memory_order_release);
            (void)pthread_join(poster, NULL);
            poster_joined = 1;
            (void)sem_destroy(s);
            (void)munmap(page, page_size);
            rc = 5;
            break;
        }
        (void)sem_destroy(s);
        (void)munmap(page, page_size);

        int poster_done = 0;
        for (int spin = 0; spin < FUTEX_FAST_SPINS; spin++) {
            if (atomic_load_explicit(&ctx.done, memory_order_acquire) >= i) {
                poster_done = 1;
                break;
            }
        }
        for (int ms = 0; !poster_done && ms < FUTEX_SLOW_WAIT_MS; ms++) {
            if (atomic_load_explicit(&ctx.done, memory_order_acquire) >= i) {
                poster_done = 1;
                break;
            }
            sleep_ns(1000000L);
        }
        if (!poster_done) {
            rc = 6;
            break;
        }
    }

    if (!poster_joined) {
        atomic_store_explicit(&ctx.stop, 1, memory_order_release);
        (void)pthread_join(poster, NULL);
    }
    return rc;
}

static void *futex_join_worker(void *arg)
{
    int *fail = (int *)arg;
    for (int i = 0; i < FUTEX_JOIN_ITERS; i++) {
        pthread_t tid;
        if (pthread_create(&tid, NULL, immediate_detached_worker, NULL) != 0) {
            *fail = 1;
            return NULL;
        }
        if (pthread_join(tid, NULL) != 0) {
            *fail = 2;
            return NULL;
        }
    }
    return NULL;
}

static int run_futex_join_child(void)
{
    pthread_t workers[FUTEX_JOIN_WORKERS];
    int fails[FUTEX_JOIN_WORKERS];
    int created = 0;
    for (int i = 0; i < FUTEX_JOIN_WORKERS; i++) {
        fails[i] = 0;
        if (pthread_create(&workers[i], NULL, futex_join_worker, &fails[i]) != 0) {
            break;
        }
        created++;
    }
    int rc = (created == FUTEX_JOIN_WORKERS) ? 0 : 2;
    for (int i = 0; i < created; i++) {
        if (pthread_join(workers[i], NULL) != 0) {
            rc = 3;
        }
        if (fails[i] != 0) {
            rc = 4;
        }
    }
    return rc;
}

static int run_futex_child_round(int (*child_fn)(void), int *out_status, char *err_buf, size_t err_cap)
{
    assert(err_cap >= 2);
    err_buf[0] = '\0';
    int pfd[2];
    if (pipe(pfd) != 0) {
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        (void)close(pfd[0]);
        (void)close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        (void)close(pfd[0]);
        (void)dup2(pfd[1], STDERR_FILENO);
        (void)close(pfd[1]);
        _exit(child_fn());
    }
    (void)close(pfd[1]);
    size_t used = 0;
    for (int r = 0; r < FUTEX_ERR_READ_LIMIT && used + 1 < err_cap; r++) {
        ssize_t n = read(pfd[0], err_buf + used, err_cap - 1 - used);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        used += (size_t)n;
    }
    (void)close(pfd[0]);
    err_buf[used] = '\0';
    for (size_t i = 0; i < used; i++) {
        if (err_buf[i] == '\n' || err_buf[i] == '\r') {
            err_buf[i] = ' ';
        }
    }
    int status = 0;
    pid_t wrc = waitpid(pid, &status, 0);
    if (wrc != pid) {
        return -1;
    }
    *out_status = status;
    return 0;
}

static int run_futex_wake_exit(void)
{
    int sem_ok = 0;
    int sem_panic = 0;
    int sem_other = 0;
    char sample_err[FUTEX_ERR_BUF_SIZE];
    sample_err[0] = '\0';

    for (int round = 0; round < FUTEX_SEM_ROUNDS; round++) {
        int status = 0;
        char err_buf[FUTEX_ERR_BUF_SIZE];
        if (run_futex_child_round(run_futex_sem_child, &status, err_buf, sizeof(err_buf)) != 0) {
            sem_other++;
            continue;
        }
        if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
            sem_ok++;
        } else {
            int is_panic = (strstr(err_buf, "RELIBC PANIC") != NULL)
                || (WIFSIGNALED(status) && (WTERMSIG(status) == SIGILL || WTERMSIG(status) == SIGABRT));
            if (is_panic) {
                sem_panic++;
            } else {
                sem_other++;
            }
            if (sample_err[0] == '\0' && err_buf[0] != '\0') {
                snprintf(sample_err, sizeof(sample_err), "%s", err_buf);
            }
            printf("thread-exit-handles-probe: futex-wake-exit sem round=%d status=0x%x stderr=%s\n",
                round, status, err_buf[0] ? err_buf : "<empty>");
        }
    }

    int join_ok = 0;
    int join_panic = 0;
    int join_other = 0;
    for (int round = 0; round < FUTEX_JOIN_ROUNDS; round++) {
        int status = 0;
        char err_buf[FUTEX_ERR_BUF_SIZE];
        if (run_futex_child_round(run_futex_join_child, &status, err_buf, sizeof(err_buf)) != 0) {
            join_other++;
            continue;
        }
        if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
            join_ok++;
        } else {
            int is_panic = (strstr(err_buf, "RELIBC PANIC") != NULL)
                || (WIFSIGNALED(status) && (WTERMSIG(status) == SIGILL || WTERMSIG(status) == SIGABRT));
            if (is_panic) {
                join_panic++;
            } else {
                join_other++;
            }
            if (sample_err[0] == '\0' && err_buf[0] != '\0') {
                snprintf(sample_err, sizeof(sample_err), "%s", err_buf);
            }
            printf("thread-exit-handles-probe: futex-wake-exit join round=%d status=0x%x stderr=%s\n",
                round, status, err_buf[0] ? err_buf : "<empty>");
        }
    }

    printf("thread-exit-handles-probe: futex-wake-exit sem=%d/%d(panic=%d other=%d) join=%d/%d(panic=%d other=%d)\n",
        sem_ok, FUTEX_SEM_ROUNDS, sem_panic, sem_other,
        join_ok, FUTEX_JOIN_ROUNDS, join_panic, join_other);
    if (sem_ok == FUTEX_SEM_ROUNDS && sem_panic == 0 && sem_other == 0
            && join_ok == FUTEX_JOIN_ROUNDS && join_panic == 0 && join_other == 0) {
        printf("thread-exit-handles-probe: pass futex-wake-exit\n");
        return 1;
    }
    printf("thread-exit-handles-probe: FAIL futex-wake-exit\n");
    return 0;
}

typedef struct {
    int ok;
    handle_counts_t hc;
} fork_handles_res_t;

static int measure_fork_child_handles(handle_counts_t *out)
{
    int pfd[2];
    if (pipe(pfd) != 0) {
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        (void)close(pfd[0]);
        (void)close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        (void)close(pfd[0]);
        handle_counts_t hc;
        int rc = count_handles(&hc);
        if (rc != 0) {
            (void)close(pfd[1]);
            _exit(2);
        }
        const uint8_t *src = (const uint8_t *)&hc;
        size_t sent = 0;
        for (int tries = 0; tries < 64 && sent < sizeof(hc); tries++) {
            ssize_t w = write(pfd[1], src + sent, sizeof(hc) - sent);
            if (w < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            if (w == 0) {
                break;
            }
            sent += (size_t)w;
        }
        (void)close(pfd[1]);
        _exit(sent == sizeof(hc) ? 0 : 3);
    }
    (void)close(pfd[1]);
    uint8_t *dst = (uint8_t *)out;
    size_t got = 0;
    for (int tries = 0; tries < 64 && got < sizeof(*out); tries++) {
        ssize_t r = read(pfd[0], dst + got, sizeof(*out) - got);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (r == 0) {
            break;
        }
        got += (size_t)r;
    }
    (void)close(pfd[0]);
    int status = 0;
    pid_t wrc = waitpid(pid, &status, 0);
    if (wrc != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0 || got != sizeof(*out)) {
        return -1;
    }
    return 0;
}

static void *nonmain_handles_worker(void *arg)
{
    fork_handles_res_t *res = (fork_handles_res_t *)arg;
    res->ok = (measure_fork_child_handles(&res->hc) == 0) ? 1 : 0;
    return NULL;
}

static void *nested_nonmain_worker(void *arg)
{
    fork_handles_res_t *res = (fork_handles_res_t *)arg;
    int pfd[2];
    if (pipe(pfd) != 0) {
        res->ok = 0;
        return NULL;
    }
    pid_t pid = fork();
    if (pid < 0) {
        (void)close(pfd[0]);
        (void)close(pfd[1]);
        res->ok = 0;
        return NULL;
    }
    if (pid == 0) {
        (void)close(pfd[0]);
        fork_handles_res_t inner;
        memset(&inner, 0, sizeof(inner));
        pthread_t tid;
        if (pthread_create(&tid, NULL, nonmain_handles_worker, &inner) != 0) {
            (void)close(pfd[1]);
            _exit(2);
        }
        if (pthread_join(tid, NULL) != 0 || !inner.ok) {
            (void)close(pfd[1]);
            _exit(3);
        }
        const uint8_t *src = (const uint8_t *)&inner.hc;
        size_t sent = 0;
        for (int tries = 0; tries < 64 && sent < sizeof(inner.hc); tries++) {
            ssize_t w = write(pfd[1], src + sent, sizeof(inner.hc) - sent);
            if (w < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            if (w == 0) {
                break;
            }
            sent += (size_t)w;
        }
        (void)close(pfd[1]);
        _exit(sent == sizeof(inner.hc) ? 0 : 4);
    }
    (void)close(pfd[1]);
    uint8_t *dst = (uint8_t *)&res->hc;
    size_t got = 0;
    for (int tries = 0; tries < 64 && got < sizeof(res->hc); tries++) {
        ssize_t r = read(pfd[0], dst + got, sizeof(res->hc) - got);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (r == 0) {
            break;
        }
        got += (size_t)r;
    }
    (void)close(pfd[0]);
    int status = 0;
    pid_t wrc = waitpid(pid, &status, 0);
    res->ok = (wrc == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0 && got == sizeof(res->hc)) ? 1 : 0;
    return NULL;
}

static int run_fork_nonmain_handles(void)
{
    int ok = 1;
    atomic_store_explicit(&g_fork_sib_ready, 0, memory_order_relaxed);
    atomic_store_explicit(&g_fork_sib_stop, 0, memory_order_relaxed);
    atomic_store_explicit(&g_fork_sib_exited, 0, memory_order_relaxed);

    pthread_t sibs[FORK_SIBLING_COUNT];
    int sib_created = 0;
    for (int i = 0; i < FORK_SIBLING_COUNT; i++) {
        if (pthread_create(&sibs[i], NULL, fork_sibling_worker, NULL) != 0) {
            ok = 0;
            break;
        }
        sib_created++;
    }
    int sib_ready_ok = 0;
    for (int p = 0; p < MAX_WAIT_POLLS; p++) {
        if (atomic_load_explicit(&g_fork_sib_ready, memory_order_acquire) == sib_created) {
            sib_ready_ok = 1;
            break;
        }
        sleep_ns(POLL_STEP_NS);
    }
    if (!sib_ready_ok || sib_created != FORK_SIBLING_COUNT) {
        ok = 0;
    }

    handle_counts_t main_hc;
    fork_handles_res_t nonmain_res;
    fork_handles_res_t nested_res;
    memset(&main_hc, 0, sizeof(main_hc));
    memset(&nonmain_res, 0, sizeof(nonmain_res));
    memset(&nested_res, 0, sizeof(nested_res));

    if (ok) {
        if (measure_fork_child_handles(&main_hc) != 0) {
            ok = 0;
        }
        pthread_t w1;
        if (pthread_create(&w1, NULL, nonmain_handles_worker, &nonmain_res) != 0) {
            ok = 0;
        } else {
            (void)pthread_join(w1, NULL);
            if (!nonmain_res.ok) {
                ok = 0;
            }
        }
        pthread_t w2;
        if (pthread_create(&w2, NULL, nested_nonmain_worker, &nested_res) != 0) {
            ok = 0;
        } else {
            (void)pthread_join(w2, NULL);
            if (!nested_res.ok) {
                ok = 0;
            }
        }
    }

    atomic_store_explicit(&g_fork_sib_stop, 1, memory_order_release);
    for (int i = 0; i < sib_created; i++) {
        (void)pthread_join(sibs[i], NULL);
    }

    if (ok) {
        long d_proc = (long)nonmain_res.hc.upper_proc - (long)main_hc.upper_proc;
        long d_kproc = (long)nonmain_res.hc.upper_kproc - (long)main_hc.upper_kproc;
        long d_total = (long)nonmain_res.hc.upper_total - (long)main_hc.upper_total;
        long n_proc = (long)nested_res.hc.upper_proc - (long)main_hc.upper_proc;
        long n_total = (long)nested_res.hc.upper_total - (long)main_hc.upper_total;
        printf("thread-exit-handles-probe: fork-nonmain-handles main(kproc=%zu proc=%zu total=%zu) nonmain(kproc=%zu proc=%zu total=%zu delta=%+ld/%+ld/%+ld) nested(proc=%zu total=%zu delta=%+ld/%+ld)\n",
            main_hc.upper_kproc, main_hc.upper_proc, main_hc.upper_total,
            nonmain_res.hc.upper_kproc, nonmain_res.hc.upper_proc, nonmain_res.hc.upper_total,
            d_kproc, d_proc, d_total,
            nested_res.hc.upper_proc, nested_res.hc.upper_total,
            n_proc, n_total);
        if (d_proc != 0 || d_kproc != 0 || d_total != 0 || n_proc != 0 || n_total != 0) {
            ok = 0;
        }
    }

    if (ok) {
        printf("thread-exit-handles-probe: pass fork-nonmain-handles\n");
    } else {
        printf("thread-exit-handles-probe: FAIL fork-nonmain-handles\n");
    }
    return ok;
}

typedef struct {
    const char *mode;
    const char *go_path;
    int rc;
} hold_fork_ctx_t;

static int do_hold_fork(const char *mode, const char *go_path)
{
    pid_t pid = fork();
    if (pid < 0) {
        return 2;
    }
    if (pid == 0) {
        printf("FORK_HOLD_READY mode=%s child_pid=%ld\n", mode, (long)getpid());
        fflush(stdout);
        for (int i = 0; i < HOLD_WAIT_POLLS; i++) {
            if (access(go_path, F_OK) == 0) {
                break;
            }
            sleep_ns(POLL_STEP_NS);
        }
        _exit(0);
    }
    int status = 0;
    pid_t wrc = waitpid(pid, &status, 0);
    if (wrc != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return 3;
    }
    return 0;
}

static void *hold_fork_worker(void *arg)
{
    hold_fork_ctx_t *ctx = (hold_fork_ctx_t *)arg;
    ctx->rc = do_hold_fork(ctx->mode, ctx->go_path);
    return NULL;
}

static int run_hold_fork_handles(const char *mode, const char *go_path)
{
    atomic_store_explicit(&g_fork_sib_ready, 0, memory_order_relaxed);
    atomic_store_explicit(&g_fork_sib_stop, 0, memory_order_relaxed);
    atomic_store_explicit(&g_fork_sib_exited, 0, memory_order_relaxed);

    pthread_t sibs[FORK_SIBLING_COUNT];
    int sib_created = 0;
    for (int i = 0; i < FORK_SIBLING_COUNT; i++) {
        if (pthread_create(&sibs[i], NULL, fork_sibling_worker, NULL) != 0) {
            break;
        }
        sib_created++;
    }
    int sib_ready_ok = 0;
    for (int p = 0; p < MAX_WAIT_POLLS; p++) {
        if (atomic_load_explicit(&g_fork_sib_ready, memory_order_acquire) == sib_created) {
            sib_ready_ok = 1;
            break;
        }
        sleep_ns(POLL_STEP_NS);
    }

    int rc = 1;
    if (sib_ready_ok && sib_created == FORK_SIBLING_COUNT) {
        if (strcmp(mode, "main") == 0) {
            rc = do_hold_fork(mode, go_path);
        } else if (strcmp(mode, "nonmain") == 0) {
            hold_fork_ctx_t ctx;
            ctx.mode = mode;
            ctx.go_path = go_path;
            ctx.rc = 1;
            pthread_t worker;
            if (pthread_create(&worker, NULL, hold_fork_worker, &ctx) == 0) {
                (void)pthread_join(worker, NULL);
                rc = ctx.rc;
            }
        }
    }

    atomic_store_explicit(&g_fork_sib_stop, 1, memory_order_release);
    for (int i = 0; i < sib_created; i++) {
        (void)pthread_join(sibs[i], NULL);
    }
    return rc;
}

int main(int argc, char **argv)
{
    if (argc == 4 && strcmp(argv[1], "--hold-consume-multi") == 0) {
        return run_hold_consume_multi(argv[2], argv[3]);
    }
    if (argc == 4 && strcmp(argv[1], "--hold-fork-handles") == 0) {
        return run_hold_fork_handles(argv[2], argv[3]);
    }

    int all_ok = 1;
    all_ok &= run_consume_multi_fd();
    all_ok &= run_consume_status_exit();
    all_ok &= run_consume_status_shared();
    all_ok &= run_pthread_join();
    all_ok &= run_pthread_detached();
    all_ok &= run_process_exit_race();
    all_ok &= run_detached_exit();
    all_ok &= run_fork_self_signal();
    all_ok &= run_futex_wake_exit();
    all_ok &= run_fork_nonmain_handles();

    if (all_ok) {
        printf("thread-exit-handles-probe: PASS\n");
        return 0;
    }
    printf("thread-exit-handles-probe: FAIL\n");
    return 1;
}
