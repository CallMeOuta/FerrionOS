#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define SYS_CALL_NUM 0x2300CA11UL
#define ERRNO_CUTOFF ((size_t)-4096)
#define CALL_WRITE (1UL << 9)
#define CALL_READ (1UL << 10)
#define CALL_STD_FS (1UL << 16)
#define PROC_SIGDEQ 11ULL
#define PROC_RLIMIT 19ULL
#define RLIMIT_NOFILE_NUM 7ULL
#define STDFS_GETDENTS 3ULL
#define STDFS_FSTAT 4ULL
#define DIRENT_HEADER_SIZE 19ULL
#define STAT_WIRE_SIZE 104U
#define TTY_TERMIOS 0ULL
#define TTY_REQ_READ 0ULL
#define PAGE_BYTES 4096U
#define OVERSIZE_BYTES (96U * 1024U)
#define POOL_BYTES (32U * PAGE_BYTES)
#define MAX_SIG_LOG 16
#define MAX_DRAIN_STEPS 16
#define WANT_ERROR (-1L)
#define WANT_BYTES (-2L)

extern size_t redox_cur_procfd_v0(void);

static volatile sig_atomic_t g_sig_count = 0;
static volatile sig_atomic_t g_sig_num[MAX_SIG_LOG];
static volatile sig_atomic_t g_sig_val[MAX_SIG_LOG];

static int is_raw_err(size_t ret)
{
    return ret >= ERRNO_CUTOFF;
}

static int raw_errno(size_t ret)
{
    return (int)(-(intptr_t)ret);
}

static size_t raw_sys_call(
    size_t fd,
    void *payload,
    size_t payload_len,
    size_t flags,
    const uint64_t *meta,
    size_t meta_len)
{
    size_t ret = 0;
    size_t arg4 = (meta_len & 0xFFUL) | flags;
#if defined(__x86_64__)
    register size_t r10 __asm__("r10") = arg4;
    register const uint64_t *r8 __asm__("r8") = meta;
    __asm__ volatile(
        "syscall"
        : "=a"(ret)
        : "0"((size_t)SYS_CALL_NUM), "D"(fd), "S"(payload), "d"(payload_len), "r"(r10), "r"(r8)
        : "rcx", "r11", "memory");
#elif defined(__aarch64__)
    register size_t x8 __asm__("x8") = SYS_CALL_NUM;
    register size_t x0 __asm__("x0") = fd;
    register void *x1 __asm__("x1") = payload;
    register size_t x2 __asm__("x2") = payload_len;
    register size_t x3 __asm__("x3") = arg4;
    register const uint64_t *x4 __asm__("x4") = meta;
    __asm__ volatile(
        "svc #0"
        : "+r"(x0)
        : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4)
        : "memory");
    ret = x0;
#elif defined(__riscv)
    register size_t a7 __asm__("a7") = SYS_CALL_NUM;
    register size_t a0 __asm__("a0") = fd;
    register void *a1 __asm__("a1") = payload;
    register size_t a2 __asm__("a2") = payload_len;
    register size_t a3 __asm__("a3") = arg4;
    register const uint64_t *a4 __asm__("a4") = meta;
    __asm__ volatile(
        "ecall"
        : "+r"(a0)
        : "r"(a7), "r"(a1), "r"(a2), "r"(a3), "r"(a4)
        : "memory");
    ret = a0;
#else
    (void)fd;
    (void)payload;
    (void)payload_len;
    (void)arg4;
    (void)meta;
    ret = (size_t)-ENOSYS;
#endif
    return ret;
}

static void rt_handler(int sig, siginfo_t *info, void *uctx)
{
    (void)uctx;
    int idx = g_sig_count;
    if (idx >= 0 && idx < MAX_SIG_LOG) {
        g_sig_num[idx] = sig;
        g_sig_val[idx] = info ? info->si_value.sival_int : -1;
        g_sig_count = idx + 1;
    }
}

static void fill_pattern(uint8_t *buf, size_t len, uint8_t seed)
{
    for (size_t i = 0; i < len; i++) {
        buf[i] = (uint8_t)(seed ^ (uint8_t)((i * 37U + 13U) & 0xFFU));
    }
}

static int verify_unchanged(
    const uint8_t *buf,
    const uint8_t *ref,
    size_t len,
    const char *label)
{
    for (size_t i = 0; i < len; i++) {
        if (buf[i] != ref[i]) {
            fprintf(
                stderr,
                "FAIL %s: modified at offset %zu (got 0x%02x expected 0x%02x)\n",
                label,
                i,
                buf[i],
                ref[i]);
            return 0;
        }
    }
    return 1;
}

static int drain_rt_signal(int sig)
{
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, sig);
    struct timespec zero = { 0, 0 };
    for (int i = 0; i < MAX_DRAIN_STEPS; i++) {
        siginfo_t info;
        if (sigtimedwait(&set, &info, &zero) < 0) {
            if (errno == EAGAIN || errno == EINTR) {
                return 1;
            }
            return 0;
        }
    }
    return 1;
}

static int case_rt_queue(const char *name, int base_val)
{
    int lo = SIGRTMIN;
    int hi = SIGRTMIN + 1;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = rt_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    if (sigaction(lo, &sa, NULL) != 0 || sigaction(hi, &sa, NULL) != 0) {
        fprintf(stderr, "CASE %s FAIL sigaction errno=%d\n", name, errno);
        return 0;
    }

    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, lo);
    sigaddset(&set, hi);
    if (sigprocmask(SIG_BLOCK, &set, NULL) != 0) {
        fprintf(stderr, "CASE %s FAIL sigprocmask block errno=%d\n", name, errno);
        return 0;
    }

    g_sig_count = 0;
    pid_t self = getpid();
    const int send_sig[5] = { hi, lo, hi, lo, lo };
    const int send_val[5] = {
        base_val + 10,
        base_val + 1,
        base_val + 11,
        base_val + 2,
        base_val + 3,
    };
    for (int i = 0; i < 5; i++) {
        union sigval sv;
        memset(&sv, 0, sizeof(sv));
        sv.sival_int = send_val[i];
        if (sigqueue(self, send_sig[i], sv) != 0) {
            sigprocmask(SIG_UNBLOCK, &set, NULL);
            fprintf(stderr, "CASE %s FAIL sigqueue[%d] errno=%d\n", name, i, errno);
            return 0;
        }
    }

    if (sigprocmask(SIG_UNBLOCK, &set, NULL) != 0) {
        fprintf(stderr, "CASE %s FAIL sigprocmask unblock errno=%d\n", name, errno);
        return 0;
    }

    const int exp_sig[5] = { lo, lo, lo, hi, hi };
    const int exp_val[5] = {
        base_val + 1,
        base_val + 2,
        base_val + 3,
        base_val + 10,
        base_val + 11,
    };
    int got = g_sig_count;
    if (got != 5) {
        fprintf(stderr, "CASE %s FAIL count=%d expected=5\n", name, got);
        return 0;
    }
    for (int i = 0; i < 5; i++) {
        if (g_sig_num[i] != exp_sig[i] || g_sig_val[i] != exp_val[i]) {
            fprintf(
                stderr,
                "CASE %s FAIL idx=%d got=(%d,%d) expected=(%d,%d)\n",
                name,
                i,
                (int)g_sig_num[i],
                (int)g_sig_val[i],
                exp_sig[i],
                exp_val[i]);
            return 0;
        }
    }
    printf("CASE %s PASS\n", name);
    return 1;
}

typedef struct {
    const char *label;
    size_t offset;
    size_t len;
    long want;
} shape_t;

static int check_reply(const char *name, const shape_t *shape, size_t ret)
{
    int ok;
    if (shape->want == WANT_ERROR) {
        ok = is_raw_err(ret);
    } else if (shape->want == WANT_BYTES) {
        ok = !is_raw_err(ret) && ret > 0 && ret <= shape->len;
    } else {
        ok = ret == (size_t)shape->want;
    }
    if (!ok) {
        fprintf(
            stderr,
            "CASE %s FAIL %s want=%ld got=%zd\n",
            name,
            shape->label,
            shape->want,
            (ssize_t)ret);
    }
    return ok;
}

static int case_sigdeq_ro(size_t proc_fd, uint8_t *pool, uint8_t *ref)
{
    int sig = SIGRTMIN;
    uint32_t rt_idx = (uint32_t)(sig - 33);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, sig);
    if (sigprocmask(SIG_BLOCK, &set, NULL) != 0) {
        fprintf(stderr, "CASE sigdeq-ro FAIL block errno=%d\n", errno);
        return 0;
    }

    const shape_t shapes[] = {
        { "sigdeq-small", 0, 32, 0 },
        { "sigdeq-page", 0, PAGE_BYTES, WANT_ERROR },
        { "sigdeq-2page", 0, 2U * PAGE_BYTES, WANT_ERROR },
        { "sigdeq-border", PAGE_BYTES - 16U, PAGE_BYTES + 32U, WANT_ERROR },
        { "sigdeq-oversize", 0, OVERSIZE_BYTES, WANT_ERROR },
    };
    const size_t flag_sets[2] = { 0, CALL_WRITE };
    const uint64_t meta[1] = { PROC_SIGDEQ };
    int ok = 1;

    for (size_t s = 0; s < sizeof(shapes) / sizeof(shapes[0]); s++) {
        for (size_t f = 0; f < 2; f++) {
            union sigval sv;
            memset(&sv, 0, sizeof(sv));
            sv.sival_int = 700 + (int)(s * 2 + f);
            if (sigqueue(getpid(), sig, sv) != 0) {
                fprintf(stderr, "CASE sigdeq-ro FAIL sigqueue errno=%d\n", errno);
                ok = 0;
                break;
            }
            uint8_t *buf = pool + shapes[s].offset;
            uint8_t *exp = ref + shapes[s].offset;
            fill_pattern(buf, shapes[s].len, (uint8_t)(0x41U + s * 3U + f));
            memcpy(buf, &rt_idx, sizeof(rt_idx));
            memcpy(exp, buf, shapes[s].len);

            size_t ret = raw_sys_call(proc_fd, buf, shapes[s].len, flag_sets[f], meta, 1);
            if (!check_reply("sigdeq-ro", &shapes[s], ret)) {
                ok = 0;
            }
            if (!verify_unchanged(buf, exp, shapes[s].len, shapes[s].label)) {
                ok = 0;
            }
            if (!drain_rt_signal(sig)) {
                fprintf(stderr, "CASE sigdeq-ro FAIL drain\n");
                ok = 0;
            }
        }
    }

    union sigval sv_ro;
    memset(&sv_ro, 0, sizeof(sv_ro));
    sv_ro.sival_int = 999;
    if (sigqueue(getpid(), sig, sv_ro) == 0) {
        uint8_t *buf = pool;
        fill_pattern(buf, 32, 0x55);
        memcpy(buf, &rt_idx, sizeof(rt_idx));
        (void)raw_sys_call(proc_fd, buf, 32, CALL_READ, meta, 1);
        (void)drain_rt_signal(sig);
    } else {
        ok = 0;
    }

    sigprocmask(SIG_UNBLOCK, &set, NULL);
    if (ok) {
        printf("CASE sigdeq-ro PASS\n");
    }
    return ok;
}

static int case_rlimit_meta_ro(size_t proc_fd, uint8_t *pool, uint8_t *ref)
{
    const shape_t shapes[] = {
        { "rlimit-small", 0, 16, 0 },
        { "rlimit-page", 0, PAGE_BYTES, WANT_ERROR },
        { "rlimit-2page", 0, 2U * PAGE_BYTES, WANT_ERROR },
        { "rlimit-border", PAGE_BYTES - 8U, PAGE_BYTES + 16U, WANT_ERROR },
        { "rlimit-oversize", 0, OVERSIZE_BYTES, WANT_ERROR },
    };
    const size_t flag_sets[2] = { 0, CALL_WRITE };
    const uint64_t meta[3] = { PROC_RLIMIT, RLIMIT_NOFILE_NUM, (uint64_t)CALL_READ };
    int ok = 1;

    for (size_t s = 0; s < sizeof(shapes) / sizeof(shapes[0]); s++) {
        for (size_t f = 0; f < 2; f++) {
            uint8_t *buf = pool + shapes[s].offset;
            uint8_t *exp = ref + shapes[s].offset;
            fill_pattern(buf, shapes[s].len, (uint8_t)(0x61U + s * 3U + f));
            memcpy(exp, buf, shapes[s].len);

            size_t ret = raw_sys_call(proc_fd, buf, shapes[s].len, flag_sets[f], meta, 3);
            if (!check_reply("rlimit-meta-ro", &shapes[s], ret)) {
                ok = 0;
            }
            if (!verify_unchanged(buf, exp, shapes[s].len, shapes[s].label)) {
                ok = 0;
            }
        }
    }

    if (ok) {
        printf("CASE rlimit-meta-ro PASS\n");
    }
    return ok;
}

static int case_procmgr_stdfs_ro(uint8_t *pool, uint8_t *ref)
{
    int ok = 1;
    int dir_fd = open("/scheme/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd < 0) {
        fprintf(stderr, "CASE procmgr-stdfs-ro FAIL open /scheme/proc errno=%d\n", errno);
        return 0;
    }
    const size_t flag_sets[2] = { CALL_STD_FS, CALL_STD_FS | CALL_WRITE };
    const uint64_t fstat_meta[3] = { STDFS_FSTAT, 0, 0 };
    const shape_t fstat_shapes[] = {
        { "proc-fstat-exact", 0, STAT_WIRE_SIZE, 0 },
        { "proc-fstat-border", PAGE_BYTES - 8U, STAT_WIRE_SIZE, 0 },
        { "proc-fstat-page", 0, PAGE_BYTES, WANT_ERROR },
        { "proc-fstat-oversize", 0, OVERSIZE_BYTES, WANT_ERROR },
    };

    for (size_t s = 0; s < sizeof(fstat_shapes) / sizeof(fstat_shapes[0]); s++) {
        for (size_t f = 0; f < 2; f++) {
            uint8_t *buf = pool + fstat_shapes[s].offset;
            uint8_t *exp = ref + fstat_shapes[s].offset;
            fill_pattern(buf, fstat_shapes[s].len, (uint8_t)(0x81U + s * 3U + f));
            memcpy(exp, buf, fstat_shapes[s].len);

            size_t ret = raw_sys_call((size_t)dir_fd, buf, fstat_shapes[s].len, flag_sets[f], fstat_meta, 3);
            if (!check_reply("procmgr-stdfs-ro", &fstat_shapes[s], ret)) {
                ok = 0;
            }
            if (!verify_unchanged(buf, exp, fstat_shapes[s].len, fstat_shapes[s].label)) {
                ok = 0;
            }
        }
    }

    const uint64_t dents_meta[3] = { STDFS_GETDENTS, 0, DIRENT_HEADER_SIZE };
    const shape_t dents_shapes[] = {
        { "proc-getdents-small", 0, 256, WANT_BYTES },
        { "proc-getdents-page", 0, PAGE_BYTES, WANT_BYTES },
        { "proc-getdents-2page", 0, 2U * PAGE_BYTES, WANT_BYTES },
        { "proc-getdents-border", PAGE_BYTES - 16U, PAGE_BYTES + 32U, WANT_BYTES },
        { "proc-getdents-oversize", 0, OVERSIZE_BYTES, WANT_ERROR },
    };

    for (size_t s = 0; s < sizeof(dents_shapes) / sizeof(dents_shapes[0]); s++) {
        for (size_t f = 0; f < 2; f++) {
            uint8_t *buf = pool + dents_shapes[s].offset;
            uint8_t *exp = ref + dents_shapes[s].offset;
            fill_pattern(buf, dents_shapes[s].len, (uint8_t)(0xA1U + s * 3U + f));
            memcpy(exp, buf, dents_shapes[s].len);

            size_t ret = raw_sys_call(
                (size_t)dir_fd,
                buf,
                dents_shapes[s].len,
                flag_sets[f],
                dents_meta,
                3);
            if (!check_reply("procmgr-stdfs-ro", &dents_shapes[s], ret)) {
                ok = 0;
            }
            if (!verify_unchanged(buf, exp, dents_shapes[s].len, dents_shapes[s].label)) {
                ok = 0;
            }
        }
    }

    close(dir_fd);
    if (ok) {
        printf("CASE procmgr-stdfs-ro PASS\n");
    }
    return ok;
}

static int case_pty_ro(uint8_t *pool, uint8_t *ref)
{
    int pty_fd = open("/scheme/pty/ptmx", O_RDWR | O_CLOEXEC);
    if (pty_fd < 0) {
        fprintf(stderr, "CASE pty-ro FAIL open ptmx errno=%d\n", errno);
        return 0;
    }

    int ok = 1;
    const size_t flag_sets[2] = { 0, CALL_WRITE };
    const uint64_t tty_meta[2] = { TTY_TERMIOS, TTY_REQ_READ };
    const shape_t tty_shapes[] = {
        { "pty-termios-small", 0, sizeof(struct termios), sizeof(struct termios) },
        { "pty-termios-page", 0, PAGE_BYTES, sizeof(struct termios) },
        { "pty-termios-2page", 0, 2U * PAGE_BYTES, sizeof(struct termios) },
        { "pty-termios-border", PAGE_BYTES - 16U, PAGE_BYTES + 32U, sizeof(struct termios) },
        { "pty-termios-oversize", 0, OVERSIZE_BYTES, WANT_ERROR },
    };

    for (size_t s = 0; s < sizeof(tty_shapes) / sizeof(tty_shapes[0]); s++) {
        for (size_t f = 0; f < 2; f++) {
            uint8_t *buf = pool + tty_shapes[s].offset;
            uint8_t *exp = ref + tty_shapes[s].offset;
            fill_pattern(buf, tty_shapes[s].len, (uint8_t)(0xC1U + s * 3U + f));
            memcpy(exp, buf, tty_shapes[s].len);

            size_t ret = raw_sys_call(
                (size_t)pty_fd,
                buf,
                tty_shapes[s].len,
                flag_sets[f],
                tty_meta,
                2);
            if (!check_reply("pty-ro", &tty_shapes[s], ret)) {
                ok = 0;
            }
            if (tty_shapes[s].want == WANT_ERROR && raw_errno(ret) != EMSGSIZE) {
                fprintf(stderr, "CASE pty-ro FAIL %s errno=%d\n", tty_shapes[s].label, raw_errno(ret));
                ok = 0;
            }
            if (!verify_unchanged(buf, exp, tty_shapes[s].len, tty_shapes[s].label)) {
                ok = 0;
            }
        }
    }

    const size_t stdfs_flags[2] = { CALL_STD_FS, CALL_STD_FS | CALL_WRITE };
    const uint64_t fstat_meta[3] = { STDFS_FSTAT, 0, 0 };
    const shape_t fstat_shapes[] = {
        { "pty-fstat-exact", 0, STAT_WIRE_SIZE, 0 },
        { "pty-fstat-border", PAGE_BYTES - 8U, STAT_WIRE_SIZE, 0 },
    };
    for (size_t s = 0; s < sizeof(fstat_shapes) / sizeof(fstat_shapes[0]); s++) {
        for (size_t f = 0; f < 2; f++) {
            uint8_t *buf = pool + fstat_shapes[s].offset;
            uint8_t *exp = ref + fstat_shapes[s].offset;
            fill_pattern(buf, fstat_shapes[s].len, (uint8_t)(0xE1U + s * 3U + f));
            memcpy(exp, buf, fstat_shapes[s].len);

            size_t ret = raw_sys_call(
                (size_t)pty_fd,
                buf,
                fstat_shapes[s].len,
                stdfs_flags[f],
                fstat_meta,
                3);
            if (!check_reply("pty-ro", &fstat_shapes[s], ret)) {
                ok = 0;
            }
            if (!verify_unchanged(buf, exp, fstat_shapes[s].len, fstat_shapes[s].label)) {
                ok = 0;
            }
        }
    }

    struct termios t;
    struct stat st;
    if (tcgetattr(pty_fd, &t) != 0) {
        fprintf(stderr, "CASE pty-ro FAIL post tcgetattr errno=%d\n", errno);
        ok = 0;
    }
    if (fstat(pty_fd, &st) != 0) {
        fprintf(stderr, "CASE pty-ro FAIL post fstat errno=%d\n", errno);
        ok = 0;
    }

    close(pty_fd);
    if (ok) {
        printf("CASE pty-ro PASS\n");
    }
    return ok;
}

static int case_spawn_after(void)
{
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "CASE spawn-after FAIL fork errno=%d\n", errno);
        return 0;
    }
    if (pid == 0) {
        execl("/usr/bin/true", "true", (char *)NULL);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid) {
        fprintf(stderr, "CASE spawn-after FAIL waitpid errno=%d\n", errno);
        return 0;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "CASE spawn-after FAIL status=0x%x\n", status);
        return 0;
    }
    printf("CASE spawn-after PASS\n");
    return 1;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    uint8_t *pool = mmap(
        NULL,
        POOL_BYTES,
        PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS,
        -1,
        0);
    uint8_t *ref = mmap(
        NULL,
        POOL_BYTES,
        PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS,
        -1,
        0);
    if (pool == MAP_FAILED || ref == MAP_FAILED) {
        fprintf(stderr, "call-rights: FAIL mmap errno=%d\n", errno);
        return 1;
    }

    size_t proc_fd = redox_cur_procfd_v0();
    int passed = 0;
    const int total = 7;

    passed += case_rt_queue("rt-queue-before", 100);
    passed += case_sigdeq_ro(proc_fd, pool, ref);
    passed += case_rlimit_meta_ro(proc_fd, pool, ref);
    passed += case_procmgr_stdfs_ro(pool, ref);
    passed += case_pty_ro(pool, ref);
    passed += case_rt_queue("rt-queue-after", 300);
    passed += case_spawn_after();

    munmap(pool, POOL_BYTES);
    munmap(ref, POOL_BYTES);

    if (passed == total) {
        printf("call-rights: PASS %d/%d\n", passed, total);
        return 0;
    }
    printf("call-rights: FAIL %d/%d\n", passed, total);
    return 1;
}
