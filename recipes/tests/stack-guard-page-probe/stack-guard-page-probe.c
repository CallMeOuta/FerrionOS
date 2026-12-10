#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ERRNO_CUTOFF ((size_t)-4096)
#define MAX_GRANT_READS 1024
#define GRANT_CHUNK 16
#define MAX_OVERFLOW_DEPTH 8192
#define OVERFLOW_FRAME_BYTES 256
#define ALTSTACK_SIZE (64U * 1024U)
#define UNMAP_JOIN_COUNT 1000
#define UNMAP_DETACHED_BATCHES 20
#define UNMAP_DETACHED_PER_BATCH 50
#define MAX_WAIT_POLLS 500
#define POLL_STEP_NS 10000000L
#define CHILD_WAIT_TIMEOUT_MS 5000L
#define CHILD_WAIT_POLLS (CHILD_WAIT_TIMEOUT_MS / 10L)
#define CHILD_KILL_REAP_POLLS 100
#define GRANT_RWX_WRITE_EXEC 0x6U
#define MAX_NONSTACK_BYTES_PER_THREAD 16384U
#define PS_BUF_SIZE 65536
#define PS_MAX_READS 256
#define PS_MAX_LINES 4096

extern size_t redox_cur_thrfd_v0(void);
extern size_t redox_dup_v1(size_t fd, const uint8_t *buf, size_t len);
extern size_t redox_read_v1(size_t fd, uint8_t *buf, size_t len);
extern size_t redox_close_v1(size_t fd);

typedef struct {
    size_t base;
    size_t size;
    size_t flags;
    uint64_t offset;
} grant_desc_t;

typedef struct {
    size_t grants;
    size_t bytes;
    size_t ro_none_grants;
    size_t ro_none_bytes;
} grant_snapshot_t;

typedef struct {
    volatile uintptr_t fault_addr;
    volatile int fault_seen;
    volatile int depth_reached;
    volatile int sentinel_overwritten;
} shared_probe_t;

static shared_probe_t *g_shared = NULL;

static int is_raw_err(size_t ret)
{
    return ret >= ERRNO_CUTOFF;
}

static int raw_errno(size_t ret)
{
    return (int)(-(intptr_t)ret);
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
    int fd = open("/scheme/sys/context", O_RDONLY);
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
        ssize_t r = read(fd, buf + total, PS_BUF_SIZE - 1 - total);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (r == 0) {
            break;
        }
        total += (size_t)r;
    }
    (void)close(fd);
    buf[total] = '\0';

    long my_pid = (long)getpid();
    int count = 0;
    char *p = buf;
    for (int line = 0; line < PS_MAX_LINES && *p != '\0'; line++) {
        char *nl = strchr(p, '\n');
        if (nl) {
            *nl = '\0';
        }
        char *end = NULL;
        long pid = strtol(p, &end, 10);
        if (end != p && pid == my_pid) {
            count++;
        }
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
    free(buf);
    return count;
}

static int wait_for_single_thread(void)
{
    for (int i = 0; i < MAX_WAIT_POLLS; i++) {
        if (read_self_nthrd() == 1) {
            return 0;
        }
        sleep_ns(POLL_STEP_NS);
    }
    return -1;
}

static int read_grants(grant_snapshot_t *out)
{
    memset(out, 0, sizeof(*out));
    size_t thr_fd = redox_cur_thrfd_v0();
    static const uint8_t as_name[] = "addrspace";
    size_t as_fd = redox_dup_v1(thr_fd, as_name, sizeof(as_name) - 1);
    if (is_raw_err(as_fd)) {
        return -raw_errno(as_fd);
    }
    grant_desc_t buf[GRANT_CHUNK];
    for (int iter = 0; iter < MAX_GRANT_READS; iter++) {
        size_t r = redox_read_v1(as_fd, (uint8_t *)buf, sizeof(buf));
        if (is_raw_err(r)) {
            int err = raw_errno(r);
            if (err == EINTR) {
                continue;
            }
            (void)redox_close_v1(as_fd);
            return -err;
        }
        if (r == 0) {
            (void)redox_close_v1(as_fd);
            return 0;
        }
        size_t n = r / sizeof(grant_desc_t);
        for (size_t i = 0; i < n; i++) {
            out->grants++;
            out->bytes += buf[i].size;
            if ((buf[i].flags & GRANT_RWX_WRITE_EXEC) == 0) {
                out->ro_none_grants++;
                out->ro_none_bytes += buf[i].size;
            }
        }
    }
    (void)redox_close_v1(as_fd);
    return -E2BIG;
}

static void segv_record_handler(int sig, siginfo_t *si, void *uc)
{
    (void)uc;
    if (g_shared != NULL) {
        g_shared->fault_addr = (uintptr_t)si->si_addr;
        g_shared->fault_seen = 1;
    }
    signal(sig, SIG_DFL);
}

static int install_segv_altstack(void **alt_out)
{
    void *alt = mmap(NULL, ALTSTACK_SIZE, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (alt == MAP_FAILED) {
        return -1;
    }
    stack_t ss;
    ss.ss_sp = alt;
    ss.ss_size = ALTSTACK_SIZE;
    ss.ss_flags = 0;
    if (sigaltstack(&ss, NULL) != 0) {
        (void)munmap(alt, ALTSTACK_SIZE);
        return -1;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = segv_record_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    if (sigaction(SIGSEGV, &sa, NULL) != 0) {
        (void)munmap(alt, ALTSTACK_SIZE);
        return -1;
    }
    *alt_out = alt;
    return 0;
}

static int probe_noreplace_eexist(uintptr_t addr, size_t page_size)
{
    void *p = mmap((void *)addr, page_size, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) {
        return errno == EEXIST ? 1 : -errno;
    }
    (void)munmap(p, page_size);
    return 0;
}

static int wait_child_status(pid_t pid, int *status_out, int *hung_out)
{
    *status_out = 0;
    *hung_out = 0;
    for (long i = 0; i < CHILD_WAIT_POLLS; i++) {
        int st = 0;
        pid_t w = waitpid(pid, &st, WNOHANG);
        if (w == pid) {
            *status_out = st;
            return 0;
        }
        if (w < 0 && errno != EINTR) {
            return -errno;
        }
        sleep_ns(POLL_STEP_NS);
    }
    *hung_out = 1;
    (void)kill(pid, SIGKILL);
    for (int i = 0; i < CHILD_KILL_REAP_POLLS; i++) {
        int st = 0;
        pid_t w = waitpid(pid, &st, WNOHANG);
        if (w == pid) {
            *status_out = st;
            return 0;
        }
        if (w < 0 && errno != EINTR) {
            return -errno;
        }
        sleep_ns(POLL_STEP_NS);
    }
    return -ETIMEDOUT;
}

static int check_guard_rows(const char *label, uintptr_t base, size_t size, size_t guardsize,
                            size_t page_size, size_t expected_min_guard)
{
    int eexist_before = probe_noreplace_eexist(base - page_size, page_size);
    shared_probe_t *sh = mmap(NULL, page_size, PROT_READ | PROT_WRITE,
                              MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (sh == MAP_FAILED) {
        printf("stack-guard-page-probe: FAIL %s shared mmap err=%d\n", label, errno);
        return 0;
    }
    memset(sh, 0, sizeof(*sh));

    pid_t pid = fork();
    if (pid < 0) {
        (void)munmap(sh, page_size);
        printf("stack-guard-page-probe: FAIL %s fork err=%d\n", label, errno);
        return 0;
    }
    if (pid == 0) {
        g_shared = sh;
        void *alt = NULL;
        if (install_segv_altstack(&alt) != 0) {
            _exit(90);
        }
        volatile unsigned char v = *((volatile unsigned char *)(base - 1));
        (void)v;
        _exit(0);
    }

    int st = 0;
    int hung = 0;
    int werr = wait_child_status(pid, &st, &hung);
    int eexist_after = probe_noreplace_eexist(base - page_size, page_size);
    uintptr_t si_addr = sh->fault_addr;
    int fault_seen = sh->fault_seen;
    (void)munmap(sh, page_size);

    int died_segv = (!hung && werr == 0 && WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);
    int addr_in_page = (fault_seen && si_addr >= base - page_size && si_addr < base);
    int guard_ok = (guardsize >= expected_min_guard);
    int ok = (eexist_before == 1 && eexist_after == 1 && died_segv && addr_in_page && guard_ok);

    printf("stack-guard-page-probe: %s base=0x%" PRIxPTR " size=0x%zx guardsize=0x%zx "
           "eexist_before=%d eexist_after=%d hung=%d died_segv=%d status=0x%x si_addr=0x%" PRIxPTR "\n",
           label, base, size, guardsize, eexist_before, eexist_after, hung, died_segv, st, si_addr);
    fflush(stdout);
    if (ok) {
        printf("stack-guard-page-probe: pass %s\n", label);
        return 1;
    }
    printf("stack-guard-page-probe: FAIL %s\n", label);
    return 0;
}

__attribute__((noinline))
static unsigned char overflow_recurse(int depth, uintptr_t stop_below, shared_probe_t *sh)
{
    volatile unsigned char frame[OVERFLOW_FRAME_BYTES];
    frame[0] = (unsigned char)(depth & 0xff);
    frame[OVERFLOW_FRAME_BYTES - 1] = (unsigned char)((depth ^ 0x5a) & 0xff);
    sh->depth_reached = depth;
    uintptr_t sp_here = (uintptr_t)&frame[0];
    if (depth >= MAX_OVERFLOW_DEPTH) {
        return frame[0] ^ frame[OVERFLOW_FRAME_BYTES - 1];
    }
    if (stop_below != 0 && sp_here < stop_below) {
        return frame[0] ^ frame[OVERFLOW_FRAME_BYTES - 1];
    }
    unsigned char sub = overflow_recurse(depth + 1, stop_below, sh);
    return (unsigned char)(frame[0] ^ frame[OVERFLOW_FRAME_BYTES - 1] ^ sub);
}

static int run_overflow_in_current_stack(uintptr_t base, size_t page_size, shared_probe_t *sh,
                                         int install_handler)
{
    if (install_handler) {
        g_shared = sh;
        void *alt = NULL;
        if (install_segv_altstack(&alt) != 0) {
            return 91;
        }
    }
    void *below = mmap((void *)(base - page_size), page_size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (below != MAP_FAILED) {
        memset(below, 0xa5, page_size);
        volatile unsigned char sink = overflow_recurse(1, base - page_size + 512, sh);
        (void)sink;
        unsigned char *bytes = (unsigned char *)below;
        for (size_t i = 0; i < page_size; i++) {
            if (bytes[i] != 0xa5) {
                sh->sentinel_overwritten = 1;
                break;
            }
        }
        return 0;
    }
    if (errno != EEXIST) {
        return 92;
    }
    volatile unsigned char sink = overflow_recurse(1, 0, sh);
    (void)sink;
    return 0;
}

static int check_main_overflow(const char *label, uintptr_t base, size_t guardsize,
                               size_t page_size, int install_handler)
{
    shared_probe_t *sh = mmap(NULL, page_size, PROT_READ | PROT_WRITE,
                              MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (sh == MAP_FAILED) {
        printf("stack-guard-page-probe: FAIL %s shared mmap err=%d\n", label, errno);
        return 0;
    }
    memset(sh, 0, sizeof(*sh));

    pid_t pid = fork();
    if (pid < 0) {
        (void)munmap(sh, page_size);
        printf("stack-guard-page-probe: FAIL %s fork err=%d\n", label, errno);
        return 0;
    }
    if (pid == 0) {
        int rc = run_overflow_in_current_stack(base, page_size, sh, install_handler);
        _exit(rc);
    }

    int st = 0;
    int hung = 0;
    int werr = wait_child_status(pid, &st, &hung);
    uintptr_t si_addr = sh->fault_addr;
    int fault_seen = sh->fault_seen;
    int depth = sh->depth_reached;
    int overwritten = sh->sentinel_overwritten;
    (void)munmap(sh, page_size);

    size_t check_guard = guardsize >= page_size ? guardsize : page_size;
    int died_segv = (!hung && werr == 0 && WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);
    int addr_ok = install_handler
        ? (fault_seen && si_addr >= base - check_guard && si_addr < base)
        : 1;
    int ok = (died_segv && addr_ok && !overwritten && depth > 0);

    printf("stack-guard-page-probe: %s hung=%d died_segv=%d status=0x%x depth=%d "
           "overwritten=%d si_addr=0x%" PRIxPTR " guard=[0x%" PRIxPTR ",0x%" PRIxPTR ")\n",
           label, hung, died_segv, st, depth, overwritten, si_addr, base - check_guard, base);
    fflush(stdout);
    if (ok) {
        printf("stack-guard-page-probe: pass %s\n", label);
        return 1;
    }
    printf("stack-guard-page-probe: FAIL %s\n", label);
    return 0;
}

typedef struct {
    size_t page_size;
    size_t expected_min_guard;
    const char *label;
    int ok;
} pthread_guard_arg_t;

static void *pthread_guard_worker(void *raw)
{
    pthread_guard_arg_t *arg = (pthread_guard_arg_t *)raw;
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) != 0) {
        arg->ok = 0;
        return NULL;
    }
    void *stack_addr = NULL;
    size_t stack_size = 0;
    size_t guard_size = 0;
    (void)pthread_attr_getstack(&attr, &stack_addr, &stack_size);
    (void)pthread_attr_getguardsize(&attr, &guard_size);
    (void)pthread_attr_destroy(&attr);

    arg->ok = check_guard_rows(arg->label, (uintptr_t)stack_addr, stack_size, guard_size,
                               arg->page_size, arg->expected_min_guard);
    return NULL;
}

static int run_pthread_guard(size_t page_size)
{
    pthread_guard_arg_t arg;
    arg.page_size = page_size;
    arg.expected_min_guard = page_size;
    arg.label = "pthread-guard";
    arg.ok = 0;

    pthread_t thr;
    if (pthread_create(&thr, NULL, pthread_guard_worker, &arg) != 0) {
        printf("stack-guard-page-probe: FAIL pthread-guard create err=%d\n", errno);
        return 0;
    }
    (void)pthread_join(thr, NULL);
    return arg.ok;
}

typedef struct {
    size_t page_size;
    shared_probe_t *sh;
    volatile uintptr_t *meta;
    int install_handler;
    int rc;
} pthread_overflow_arg_t;

static void *pthread_overflow_worker(void *raw)
{
    pthread_overflow_arg_t *arg = (pthread_overflow_arg_t *)raw;
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) != 0) {
        arg->rc = 93;
        return NULL;
    }
    void *stack_addr = NULL;
    size_t stack_size = 0;
    size_t guard_size = 0;
    (void)pthread_attr_getstack(&attr, &stack_addr, &stack_size);
    (void)pthread_attr_getguardsize(&attr, &guard_size);
    (void)pthread_attr_destroy(&attr);

    arg->meta[0] = (uintptr_t)stack_addr;
    arg->meta[1] = guard_size;
    arg->rc = run_overflow_in_current_stack((uintptr_t)stack_addr, arg->page_size, arg->sh,
                                            arg->install_handler);
    return NULL;
}

static int run_pthread_overflow(const char *label, size_t page_size, int install_handler)
{
    shared_probe_t *sh = mmap(NULL, page_size, PROT_READ | PROT_WRITE,
                              MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (sh == MAP_FAILED) {
        printf("stack-guard-page-probe: FAIL %s shared mmap err=%d\n", label, errno);
        return 0;
    }
    memset(sh, 0, sizeof(*sh));
    volatile uintptr_t *meta = mmap(NULL, page_size, PROT_READ | PROT_WRITE,
                                    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (meta == MAP_FAILED) {
        (void)munmap(sh, page_size);
        printf("stack-guard-page-probe: FAIL %s meta mmap err=%d\n", label, errno);
        return 0;
    }
    meta[0] = 0;
    meta[1] = 0;

    pid_t pid = fork();
    if (pid < 0) {
        (void)munmap((void *)meta, page_size);
        (void)munmap(sh, page_size);
        printf("stack-guard-page-probe: FAIL %s fork err=%d\n", label, errno);
        return 0;
    }
    if (pid == 0) {
        pthread_overflow_arg_t arg;
        arg.page_size = page_size;
        arg.sh = sh;
        arg.meta = meta;
        arg.install_handler = install_handler;
        arg.rc = 0;
        pthread_t thr;
        if (pthread_create(&thr, NULL, pthread_overflow_worker, &arg) != 0) {
            _exit(94);
        }
        (void)pthread_join(thr, NULL);
        _exit(arg.rc);
    }

    int st = 0;
    int hung = 0;
    int werr = wait_child_status(pid, &st, &hung);
    uintptr_t si_addr = sh->fault_addr;
    int fault_seen = sh->fault_seen;
    int depth = sh->depth_reached;
    int overwritten = sh->sentinel_overwritten;
    uintptr_t base = meta[0];
    size_t guardsize = (size_t)meta[1];
    (void)munmap((void *)meta, page_size);
    (void)munmap(sh, page_size);

    size_t check_guard = guardsize >= page_size ? guardsize : page_size;
    int died_segv = (!hung && werr == 0 && WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);
    int addr_ok = install_handler
        ? (fault_seen && base != 0 && si_addr >= base - check_guard && si_addr < base)
        : 1;
    int ok = (died_segv && addr_ok && !overwritten && depth > 0);
    printf("stack-guard-page-probe: %s hung=%d died_segv=%d status=0x%x depth=%d "
           "overwritten=%d si_addr=0x%" PRIxPTR " guard=[0x%" PRIxPTR ",0x%" PRIxPTR ")\n",
           label, hung, died_segv, st, depth, overwritten, si_addr, base - check_guard, base);
    fflush(stdout);
    if (ok) {
        printf("stack-guard-page-probe: pass %s\n", label);
        return 1;
    }
    printf("stack-guard-page-probe: FAIL %s\n", label);
    return 0;
}

typedef struct {
    size_t page_size;
    size_t expected_guard;
    int ok;
} custom_guard_arg_t;

static void *custom_guard_worker(void *raw)
{
    custom_guard_arg_t *arg = (custom_guard_arg_t *)raw;
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) != 0) {
        arg->ok = 0;
        return NULL;
    }
    void *stack_addr = NULL;
    size_t stack_size = 0;
    size_t guard_size = 0;
    (void)pthread_attr_getstack(&attr, &stack_addr, &stack_size);
    (void)pthread_attr_getguardsize(&attr, &guard_size);
    (void)pthread_attr_destroy(&attr);

    uintptr_t base = (uintptr_t)stack_addr;
    int ok = (guard_size == arg->expected_guard);
    if (arg->expected_guard >= 2 * arg->page_size) {
        int e1 = probe_noreplace_eexist(base - arg->page_size, arg->page_size);
        int e2 = probe_noreplace_eexist(base - 2 * arg->page_size, arg->page_size);
        ok = ok && (e1 == 1) && (e2 == 1);
    }
    arg->ok = ok;
    return NULL;
}

static int run_pthread_guard_custom(size_t page_size)
{
    pthread_attr_t attr2;
    (void)pthread_attr_init(&attr2);
    (void)pthread_attr_setguardsize(&attr2, 2 * page_size);
    custom_guard_arg_t arg2 = { page_size, 2 * page_size, 0 };
    pthread_t t2;
    int ok2 = 0;
    if (pthread_create(&t2, &attr2, custom_guard_worker, &arg2) == 0) {
        (void)pthread_join(t2, NULL);
        ok2 = arg2.ok;
    }
    (void)pthread_attr_destroy(&attr2);

    pthread_attr_t attr0;
    (void)pthread_attr_init(&attr0);
    (void)pthread_attr_setguardsize(&attr0, 0);
    custom_guard_arg_t arg0 = { page_size, 0, 0 };
    pthread_t t0;
    int ok0 = 0;
    if (pthread_create(&t0, &attr0, custom_guard_worker, &arg0) == 0) {
        (void)pthread_join(t0, NULL);
        ok0 = arg0.ok;
    }
    (void)pthread_attr_destroy(&attr0);

    printf("stack-guard-page-probe: pthread-guard-custom two_page=%d zero_guard=%d\n", ok2, ok0);
    fflush(stdout);
    if (ok2 && ok0) {
        printf("stack-guard-page-probe: pass pthread-guard-custom\n");
        return 1;
    }
    printf("stack-guard-page-probe: FAIL pthread-guard-custom\n");
    return 0;
}

static void *noop_worker(void *raw)
{
    atomic_int *done = (atomic_int *)raw;
    if (done != NULL) {
        atomic_fetch_add_explicit(done, 1, memory_order_release);
    }
    return NULL;
}

typedef struct {
    uintptr_t stack_base;
    size_t guard_size;
    atomic_int done;
} record_stack_arg_t;

static void *record_stack_worker(void *raw)
{
    record_stack_arg_t *arg = (record_stack_arg_t *)raw;
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        void *base = NULL;
        size_t sz = 0;
        size_t gsz = 0;
        (void)pthread_attr_getstack(&attr, &base, &sz);
        (void)pthread_attr_getguardsize(&attr, &gsz);
        (void)pthread_attr_destroy(&attr);
        arg->stack_base = (uintptr_t)base;
        arg->guard_size = gsz;
    }
    atomic_store_explicit(&arg->done, 1, memory_order_release);
    return NULL;
}

static int run_pthread_unmap_grants(size_t page_size)
{
    for (int i = 0; i < 4; i++) {
        pthread_t t;
        if (pthread_create(&t, NULL, noop_worker, NULL) != 0) {
            printf("stack-guard-page-probe: FAIL pthread-unmap-grants warmup err=%d\n", errno);
            return 0;
        }
        (void)pthread_join(t, NULL);
    }
    if (wait_for_single_thread() != 0) {
        printf("stack-guard-page-probe: FAIL pthread-unmap-grants warmup nthrd\n");
        return 0;
    }

    int join_unmapped = 0;
    {
        record_stack_arg_t rec;
        rec.stack_base = 0;
        rec.guard_size = 0;
        atomic_init(&rec.done, 0);
        pthread_t t;
        if (pthread_create(&t, NULL, record_stack_worker, &rec) == 0) {
            (void)pthread_join(t, NULL);
            if (wait_for_single_thread() == 0 && rec.stack_base != 0 && rec.guard_size >= page_size) {
                int g_exists = probe_noreplace_eexist(rec.stack_base - page_size, page_size);
                int s_exists = probe_noreplace_eexist(rec.stack_base, page_size);
                join_unmapped = (g_exists == 0 && s_exists == 0);
            }
        }
    }

    int det_unmapped = 0;
    {
        record_stack_arg_t rec;
        rec.stack_base = 0;
        rec.guard_size = 0;
        atomic_init(&rec.done, 0);
        pthread_attr_t da;
        (void)pthread_attr_init(&da);
        (void)pthread_attr_setdetachstate(&da, PTHREAD_CREATE_DETACHED);
        pthread_t t;
        if (pthread_create(&t, &da, record_stack_worker, &rec) == 0) {
            for (int p = 0; p < MAX_WAIT_POLLS; p++) {
                if (atomic_load_explicit(&rec.done, memory_order_acquire) != 0) {
                    break;
                }
                sleep_ns(POLL_STEP_NS);
            }
            if (wait_for_single_thread() == 0 && rec.stack_base != 0 && rec.guard_size >= page_size) {
                int g_exists = probe_noreplace_eexist(rec.stack_base - page_size, page_size);
                int s_exists = probe_noreplace_eexist(rec.stack_base, page_size);
                det_unmapped = (g_exists == 0 && s_exists == 0);
            }
        }
        (void)pthread_attr_destroy(&da);
    }

    grant_snapshot_t before;
    if (read_grants(&before) != 0) {
        printf("stack-guard-page-probe: FAIL pthread-unmap-grants read before\n");
        return 0;
    }

    for (int i = 0; i < UNMAP_JOIN_COUNT; i++) {
        pthread_t t;
        if (pthread_create(&t, NULL, noop_worker, NULL) != 0) {
            printf("stack-guard-page-probe: FAIL pthread-unmap-grants join i=%d err=%d\n", i, errno);
            return 0;
        }
        (void)pthread_join(t, NULL);
    }
    if (wait_for_single_thread() != 0) {
        printf("stack-guard-page-probe: FAIL pthread-unmap-grants after join nthrd\n");
        return 0;
    }

    grant_snapshot_t after_join;
    if (read_grants(&after_join) != 0) {
        printf("stack-guard-page-probe: FAIL pthread-unmap-grants read after join\n");
        return 0;
    }

    pthread_attr_t det_attr;
    (void)pthread_attr_init(&det_attr);
    (void)pthread_attr_setdetachstate(&det_attr, PTHREAD_CREATE_DETACHED);
    for (int b = 0; b < UNMAP_DETACHED_BATCHES; b++) {
        atomic_int done;
        atomic_init(&done, 0);
        for (int i = 0; i < UNMAP_DETACHED_PER_BATCH; i++) {
            pthread_t t;
            if (pthread_create(&t, &det_attr, noop_worker, &done) != 0) {
                (void)pthread_attr_destroy(&det_attr);
                printf("stack-guard-page-probe: FAIL pthread-unmap-grants detached b=%d i=%d err=%d\n",
                       b, i, errno);
                return 0;
            }
        }
        for (int p = 0; p < MAX_WAIT_POLLS; p++) {
            if (atomic_load_explicit(&done, memory_order_acquire) == UNMAP_DETACHED_PER_BATCH) {
                break;
            }
            sleep_ns(POLL_STEP_NS);
        }
        if (wait_for_single_thread() != 0) {
            (void)pthread_attr_destroy(&det_attr);
            printf("stack-guard-page-probe: FAIL pthread-unmap-grants detached batch=%d nthrd\n", b);
            return 0;
        }
    }
    (void)pthread_attr_destroy(&det_attr);

    grant_snapshot_t after_det;
    if (read_grants(&after_det) != 0) {
        printf("stack-guard-page-probe: FAIL pthread-unmap-grants read after detached\n");
        return 0;
    }

    size_t join_delta = after_join.bytes >= before.bytes ? after_join.bytes - before.bytes : 0;
    size_t det_delta = after_det.bytes >= after_join.bytes ? after_det.bytes - after_join.bytes : 0;
    size_t max_nonstack = (size_t)UNMAP_JOIN_COUNT * MAX_NONSTACK_BYTES_PER_THREAD;
    int none_ok = (after_join.ro_none_grants == before.ro_none_grants
                   && after_join.ro_none_bytes == before.ro_none_bytes
                   && after_det.ro_none_grants == before.ro_none_grants
                   && after_det.ro_none_bytes == before.ro_none_bytes);
    int stack_ok = (join_delta <= max_nonstack && det_delta <= max_nonstack);
    int ok = (join_unmapped && det_unmapped && none_ok && stack_ok);
    printf("stack-guard-page-probe: pthread-unmap-grants join_unmapped=%d det_unmapped=%d "
           "ro_none=%zu/%zu->%zu/%zu->%zu/%zu total=%zu/%zu->%zu/%zu->%zu/%zu "
           "deltas=%zu/%zu\n",
           join_unmapped, det_unmapped,
           before.ro_none_grants, before.ro_none_bytes,
           after_join.ro_none_grants, after_join.ro_none_bytes,
           after_det.ro_none_grants, after_det.ro_none_bytes,
           before.grants, before.bytes,
           after_join.grants, after_join.bytes,
           after_det.grants, after_det.bytes,
           join_delta, det_delta);
    fflush(stdout);
    if (ok) {
        printf("stack-guard-page-probe: pass pthread-unmap-grants\n");
        return 1;
    }
    printf("stack-guard-page-probe: FAIL pthread-unmap-grants\n");
    return 0;
}

int main(void)
{
    long ps = sysconf(_SC_PAGESIZE);
    assert(ps > 0);
    size_t page_size = (size_t)ps;

    pthread_attr_t attr;
    assert(pthread_getattr_np(pthread_self(), &attr) == 0);
    void *main_base_ptr = NULL;
    size_t main_size = 0;
    size_t main_guard = 0;
    (void)pthread_attr_getstack(&attr, &main_base_ptr, &main_size);
    (void)pthread_attr_getguardsize(&attr, &main_guard);
    (void)pthread_attr_destroy(&attr);

    int all_ok = 1;
    all_ok &= check_guard_rows("main-guard", (uintptr_t)main_base_ptr, main_size, main_guard,
                               page_size, page_size);
    all_ok &= check_main_overflow("main-overflow", (uintptr_t)main_base_ptr, main_guard,
                                  page_size, 1);
    all_ok &= check_main_overflow("main-overflow-dfl", (uintptr_t)main_base_ptr, main_guard,
                                  page_size, 0);
    all_ok &= run_pthread_guard(page_size);
    all_ok &= run_pthread_overflow("pthread-overflow", page_size, 1);
    all_ok &= run_pthread_overflow("pthread-overflow-dfl", page_size, 0);
    all_ok &= run_pthread_guard_custom(page_size);
    all_ok &= run_pthread_unmap_grants(page_size);

    if (all_ok) {
        printf("stack-guard-page-probe: PASS\n");
        return 0;
    }
    printf("stack-guard-page-probe: FAIL\n");
    return 1;
}
