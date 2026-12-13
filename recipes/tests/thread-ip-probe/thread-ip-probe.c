#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern uintptr_t redox_cur_thrfd_v0(void);
extern uintptr_t redox_dup_v1(uintptr_t fd, const char *buf, uintptr_t len);
extern uintptr_t redox_read_v1(uintptr_t fd, void *buf, uintptr_t len);
extern uintptr_t redox_write_v1(uintptr_t fd, const void *buf, uintptr_t len);
extern uintptr_t redox_close_v1(uintptr_t fd);

#define USER_END ((uintptr_t)1 << 47)
#define SYS_YIELD 158

typedef struct {
    uint64_t r15, r14, r13, r12, rbp, rbx, r11, r10, r9, r8;
    uint64_t rax, rcx, rdx, rsi, rdi, rip, cs, rflags, rsp, ss;
} int_regs;

static int is_err(uintptr_t r) { return r > (uintptr_t)-4096; }
static long errno_of(uintptr_t r) { return -(long)r; }

static int wait_blocked(uintptr_t thr) {
    uintptr_t st = redox_dup_v1(thr, "status", 6);
    if (is_err(st)) {
        return -1;
    }
    int ok = -1;
    for (int i = 0; i < 2000 && ok != 0; i++) {
        uintptr_t v = 0;
        if (redox_read_v1(st, &v, sizeof v) == sizeof v && v == 1) {
            ok = 0;
        } else {
            struct timespec ts = { .tv_nsec = 1000000L };
            nanosleep(&ts, NULL);
        }
    }
    redox_close_v1(st);
    return ok;
}

static uintptr_t regs_io(uintptr_t h, int_regs *r, int write) {
    uintptr_t n = (uintptr_t)-11;
    for (int i = 0; i < 500 && is_err(n) && errno_of(n) == 11; i++) {
        if (i > 0) {
            struct timespec ts = { .tv_nsec = 10000000L };
            nanosleep(&ts, NULL);
        }
        n = write ? redox_write_v1(h, r, sizeof *r) : redox_read_v1(h, r, sizeof *r);
    }
    return n;
}

static int ok_regs_refused, ok_regs_valid, ok_addrspace_refused, ok_addrspace_valid, ok_end;
static int ran_regs, ran_addrspace, ran_end;

static int rpipe[2];
static atomic_uintptr_t rfd;
static atomic_int rready;
static atomic_int rdone;

static void *reader(void *arg) {
    (void)arg;
    atomic_store(&rfd, redox_cur_thrfd_v0());
    atomic_store(&rready, 1);
    char c;
    ssize_t n = read(rpipe[0], &c, 1);
    atomic_store(&rdone, (int)n);
    return NULL;
}

static uintptr_t start_reader(pthread_t *t) {
    if (pipe(rpipe) != 0) {
        return (uintptr_t)-1;
    }
    atomic_store(&rfd, 0);
    atomic_store(&rready, 0);
    atomic_store(&rdone, -2);
    if (pthread_create(t, NULL, reader, NULL) != 0) {
        return (uintptr_t)-1;
    }
    for (int i = 0; i < 2000 && !atomic_load(&rready); i++) {
        struct timespec ts = { .tv_nsec = 1000000L };
        nanosleep(&ts, NULL);
    }
    if (!atomic_load(&rready) || wait_blocked(atomic_load(&rfd)) != 0) {
        return (uintptr_t)-1;
    }
    return atomic_load(&rfd);
}

static void wake_reader(pthread_t t) {
    (void)write(rpipe[1], "x", 1);
    pthread_join(t, NULL);
    close(rpipe[0]);
    close(rpipe[1]);
}

static void sleep_s(int s) {
    struct timespec ts = { .tv_sec = s };
    nanosleep(&ts, NULL);
}

static void regs_refused(void) {
    pthread_t t;
    uintptr_t fd = start_reader(&t);
    if (is_err(fd)) {
        printf("thread-ip-probe: FAIL regs-refused: setup\n");
        return;
    }
    uintptr_t h = redox_dup_v1(fd, "regs/int", 8);
    if (is_err(h)) {
        printf("thread-ip-probe: FAIL regs-refused: open %ld\n", errno_of(h));
        wake_reader(t);
        return;
    }
    int_regs r;
    memset(&r, 0, sizeof r);
    uintptr_t n = regs_io(h, &r, 0);
    if (n != sizeof r) {
        printf("thread-ip-probe: FAIL regs-refused: read %ld\n", (long)n);
        redox_close_v1(h);
        wake_reader(t);
        return;
    }
    r.rip = USER_END;
    r.rflags |= 0x100;
    uintptr_t w = regs_io(h, &r, 1);
    redox_close_v1(h);
    if (is_err(w) && errno_of(w) == 22) {
        ok_regs_refused = 1;
        wake_reader(t);
        return;
    }
    (void)write(rpipe[1], "x", 1);
    sleep_s(2);
    printf("thread-ip-probe: FAIL regs-refused: accepted\n");
    fflush(stdout);
    _exit(1);
}

static void regs_valid(void) {
    pthread_t t;
    uintptr_t fd = start_reader(&t);
    if (is_err(fd)) {
        printf("thread-ip-probe: FAIL regs-valid: setup\n");
        return;
    }
    uintptr_t h = redox_dup_v1(fd, "regs/int", 8);
    if (is_err(h)) {
        printf("thread-ip-probe: FAIL regs-valid: open %ld\n", errno_of(h));
        wake_reader(t);
        return;
    }
    int_regs r;
    memset(&r, 0, sizeof r);
    uintptr_t n = regs_io(h, &r, 0);
    if (n != sizeof r) {
        printf("thread-ip-probe: FAIL regs-valid: read %ld\n", (long)n);
        redox_close_v1(h);
        wake_reader(t);
        return;
    }
    uintptr_t w = regs_io(h, &r, 1);
    redox_close_v1(h);
    wake_reader(t);
    if (is_err(w)) {
        printf("thread-ip-probe: FAIL regs-valid: %ld\n", errno_of(w));
        return;
    }
    if (w != sizeof r) {
        printf("thread-ip-probe: FAIL regs-valid: short %ld\n", (long)w);
        return;
    }
    if (atomic_load(&rdone) != 1) {
        printf("thread-ip-probe: FAIL regs-valid: reader %d\n", atomic_load(&rdone));
        return;
    }
    ok_regs_valid = 1;
}

static atomic_uintptr_t sfd;
static atomic_int sready;
static atomic_int sstop;

static void *spinner(void *arg) {
    (void)arg;
    atomic_store(&sfd, redox_cur_thrfd_v0());
    atomic_store(&sready, 1);
    while (!atomic_load(&sstop)) {
    }
    return NULL;
}

static uintptr_t start_spinner(pthread_t *t) {
    atomic_store(&sfd, 0);
    atomic_store(&sready, 0);
    atomic_store(&sstop, 0);
    if (pthread_create(t, NULL, spinner, NULL) != 0) {
        return (uintptr_t)-1;
    }
    for (int i = 0; i < 2000 && !atomic_load(&sready); i++) {
        struct timespec ts = { .tv_nsec = 1000000L };
        nanosleep(&ts, NULL);
    }
    if (!atomic_load(&sready)) {
        return (uintptr_t)-1;
    }
    struct timespec ts = { .tv_nsec = 50000000L };
    nanosleep(&ts, NULL);
    return atomic_load(&sfd);
}

static void stop_spinner(pthread_t t) {
    atomic_store(&sstop, 1);
    pthread_join(t, NULL);
}

static uintptr_t open_space(uintptr_t sib) {
    return redox_dup_v1(sib, "addrspace", 9);
}

static _Alignas(16) unsigned char spare_stack[4096];

static uintptr_t spare_sp(void) {
    return (uintptr_t)(spare_stack + sizeof spare_stack) - 8;
}

static int wait_gone(uintptr_t st) {
    for (int i = 0; i < 2000; i++) {
        uintptr_t v = 0;
        if (redox_read_v1(st, &v, sizeof v) == sizeof v && (v == 3 || v == 4)) {
            return 0;
        }
        struct timespec ts = { .tv_nsec = 1000000L };
        nanosleep(&ts, NULL);
    }
    return -1;
}

static void addrspace_refused(void) {
    pthread_t t;
    uintptr_t fd = start_spinner(&t);
    if (is_err(fd)) {
        printf("thread-ip-probe: FAIL addrspace-refused: setup\n");
        return;
    }
    uintptr_t c = (uintptr_t)-11;
    for (int i = 0; i < 500 && is_err(c) && errno_of(c) == 11; i++) {
        if (i > 0) {
            struct timespec ts = { .tv_nsec = 10000000L };
            nanosleep(&ts, NULL);
        }
        uintptr_t space = open_space(fd);
        if (is_err(space)) {
            printf("thread-ip-probe: FAIL addrspace-refused: space %ld\n", errno_of(space));
            stop_spinner(t);
            return;
        }
        uintptr_t cur = redox_dup_v1(fd, "current-addrspace", 17);
        if (is_err(cur)) {
            printf("thread-ip-probe: FAIL addrspace-refused: cur %ld\n", errno_of(cur));
            redox_close_v1(space);
            stop_spinner(t);
            return;
        }
        uintptr_t words[3] = { space, spare_sp(), USER_END };
        uintptr_t w = redox_write_v1(cur, words, sizeof words);
        if (is_err(w)) {
            redox_close_v1(cur);
            redox_close_v1(space);
            if (errno_of(w) == 22) {
                ok_addrspace_refused = 1;
            } else {
                printf("thread-ip-probe: FAIL addrspace-refused: write %ld\n", errno_of(w));
            }
            stop_spinner(t);
            return;
        }
        c = redox_close_v1(cur);
        redox_close_v1(space);
    }
    sleep_s(2);
    printf("thread-ip-probe: FAIL addrspace-refused: accepted, close %ld\n", (long)c);
    fflush(stdout);
    _exit(1);
}

static void addrspace_valid(void) {
    pthread_t t;
    uintptr_t fd = start_spinner(&t);
    if (is_err(fd)) {
        printf("thread-ip-probe: FAIL addrspace-valid: setup\n");
        return;
    }
    uintptr_t st = redox_dup_v1(fd, "status", 6);
    if (is_err(st)) {
        printf("thread-ip-probe: FAIL addrspace-valid: status %ld\n", errno_of(st));
        stop_spinner(t);
        return;
    }
    uintptr_t space = open_space(fd);
    if (is_err(space)) {
        printf("thread-ip-probe: FAIL addrspace-valid: space %ld\n", errno_of(space));
        redox_close_v1(st);
        stop_spinner(t);
        return;
    }
    uintptr_t cur = redox_dup_v1(fd, "current-addrspace", 17);
    if (is_err(cur)) {
        printf("thread-ip-probe: FAIL addrspace-valid: cur %ld\n", errno_of(cur));
        redox_close_v1(space);
        redox_close_v1(st);
        stop_spinner(t);
        return;
    }
    uintptr_t words[3] = { space, spare_sp(), (uintptr_t)spinner };
    uintptr_t w = redox_write_v1(cur, words, sizeof words);
    redox_close_v1(space);
    stop_spinner(t);
    int gone = wait_gone(st);
    redox_close_v1(st);
    if (gone != 0) {
        printf("thread-ip-probe: FAIL addrspace-valid: spinner still alive\n");
        return;
    }
    redox_close_v1(cur);
    if (is_err(w)) {
        printf("thread-ip-probe: FAIL addrspace-valid: %ld\n", errno_of(w));
        return;
    }
    if (w != sizeof words) {
        printf("thread-ip-probe: FAIL addrspace-valid: short %ld\n", (long)w);
        return;
    }
    ok_addrspace_valid = 1;
}

static int build_page(unsigned char **out) {
    unsigned char *page = mmap((void *)(USER_END - 4096), 4096, PROT_READ | PROT_WRITE,
                               MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED || page != (unsigned char *)(USER_END - 4096)) {
        return -1;
    }
    page[0] = 0x0F;
    page[1] = 0x05;
    page[2] = 0xC3;
    page[0xFFD] = 0x9D;
    page[0xFFE] = 0x0F;
    page[0xFFF] = 0x05;
    if (mprotect(page, 4096, PROT_READ | PROT_EXEC) != 0) {
        return -1;
    }
    *out = page;
    return 0;
}

static void end_case(void) {
    unsigned char *page;
    if (build_page(&page) != 0) {
        printf("thread-ip-probe: FAIL end: page\n");
        return;
    }
    uint64_t rc;
    __asm__ volatile("movl $" "158" ", %%eax\n\tcall *%1\n\tmovq %%rax, %0"
                     : "=r"(rc) : "r"((void *)page) : "eax", "rcx", "r11", "memory");
    if (rc != 0) {
        printf("thread-ip-probe: FAIL end: control %llu\n", (unsigned long long)rc);
        return;
    }
    fflush(stdout);
    pid_t child = fork();
    if (child < 0) {
        printf("thread-ip-probe: FAIL end: fork\n");
        return;
    }
    if (child == 0) {
        void *tgt = (void *)(USER_END - 3);
        __asm__ volatile("movl $" "158" ", %%eax\n\tpushfq\n\torq $0x100, (%%rsp)\n\tjmp *%0"
                         : : "r"(tgt) : "eax", "memory");
        _exit(99);
    }
    printf("thread-ip-probe: end child pid=%d\n", (int)child);
    fflush(stdout);
    int status = 0;
    if (waitpid(child, &status, 0) != child) {
        printf("thread-ip-probe: FAIL end: wait\n");
        return;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        printf("thread-ip-probe: FAIL end: child exited 0\n");
        return;
    }
    ok_end = 1;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("thread-ip-probe: uid=%d\n", (int)getuid());
    fflush(stdout);
    if (getuid() == 0) {
        printf("thread-ip-probe: FAIL setup: root\n");
        return 1;
    }
    const char *only = argc == 2 ? argv[1] : NULL;
    if (!only || strcmp(only, "regs") == 0) {
        ran_regs = 1;
        regs_refused();
        regs_valid();
    }
    if (!only || strcmp(only, "addrspace") == 0) {
        ran_addrspace = 1;
        addrspace_refused();
        addrspace_valid();
    }
    if (!only || strcmp(only, "end") == 0) {
        ran_end = 1;
        end_case();
    }
    int failed = 0;
    if (ran_regs && (!ok_regs_refused || !ok_regs_valid)) failed = 1;
    if (ran_addrspace && (!ok_addrspace_refused || !ok_addrspace_valid)) failed = 1;
    if (ran_end && !ok_end) failed = 1;
    if (failed) {
        printf("thread-ip-probe: FAILED\n");
        fflush(stdout);
        return 1;
    }
    if (ran_regs) {
        printf("thread-ip-probe: pass regs-refused\n");
        printf("thread-ip-probe: pass regs-valid\n");
    }
    if (ran_addrspace) {
        printf("thread-ip-probe: pass addrspace-refused\n");
        printf("thread-ip-probe: pass addrspace-valid\n");
    }
    if (ran_end) {
        printf("thread-ip-probe: pass end\n");
    }
    printf("thread-ip-probe: PASS\n");
    fflush(stdout);
    return 0;
}
