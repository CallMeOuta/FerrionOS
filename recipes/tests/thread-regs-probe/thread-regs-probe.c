#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PROBE "thread-regs-probe"

extern uintptr_t redox_cur_thrfd_v0(void);
extern uintptr_t redox_dup_v1(uintptr_t fd, const char *buf, uintptr_t len);
extern uintptr_t redox_read_v1(uintptr_t fd, void *buf, uintptr_t len);
extern uintptr_t redox_write_v1(uintptr_t fd, const void *buf, uintptr_t len);
extern uintptr_t redox_close_v1(uintptr_t fd);

extern void regs_spin(volatile int *stop, uint64_t *out, volatile uint64_t *count);
extern const char regs_spin_loop[];
extern const char regs_spin_end[];

__asm__(".text\n.globl regs_spin\n.type regs_spin,@function\n"
        ".globl regs_spin_loop\n.globl regs_spin_end\nregs_spin:\n"
        "pushq %rbx\npushq %rbp\npushq %r12\npushq %r13\npushq %r14\npushq %r15\n"
        "movabsq $0x1111111111111111,%rbx\nmovabsq $0x2222222222222222,%rbp\n"
        "movabsq $0x3333333333333333,%r12\nmovabsq $0x4444444444444444,%r13\n"
        "movabsq $0x5555555555555555,%r14\nmovabsq $0x6666666666666666,%r15\n"
        "regs_spin_loop:\nincq (%rdx)\ncmpl $0,(%rdi)\nje regs_spin_loop\nregs_spin_end:\n"
        "movq %rbx,0(%rsi)\nmovq %rbp,8(%rsi)\nmovq %r12,16(%rsi)\n"
        "movq %r13,24(%rsi)\nmovq %r14,32(%rsi)\nmovq %r15,40(%rsi)\n"
        "popq %r15\npopq %r14\npopq %r13\npopq %r12\npopq %rbp\npopq %rbx\nret\n");

typedef struct {
    uint64_t r15, r14, r13, r12, rbp, rbx, r11, r10, r9, r8;
    uint64_t rax, rcx, rdx, rsi, rdi, rip, cs, rflags, rsp, ss;
} int_regs;

static void *watchdog(void *arg) {
    (void)arg;
    struct timespec ts = { .tv_sec = 60 };
    while (nanosleep(&ts, &ts) != 0) {
    }
    printf("%s: FAIL setup: stuck\n", PROBE);
    fflush(stdout);
    _exit(1);
    return NULL;
}

static int last_cpu(void) {
    FILE *f = fopen("/scheme/sys/cpu", "r");
    int n = 0;
    if (f == NULL) {
        return -1;
    }
    if (fscanf(f, "CPUs: %d", &n) != 1) {
        n = 0;
    }
    fclose(f);
    return n > 0 ? n - 1 : -1;
}

static int pin_self(int cpu) {
    uintptr_t aff = redox_dup_v1(redox_cur_thrfd_v0(), "sched-affinity", 14);
    if (aff > (uintptr_t)-4096) {
        return -1;
    }
    unsigned char set[64];
    unsigned char back[64];
    uintptr_t n = redox_read_v1(aff, set, sizeof set);
    int ok = n > 0 && n <= sizeof set && cpu >= 0 && (uintptr_t)cpu < n * 8;
    if (ok) {
        memset(set, 0, n);
        set[cpu / 8] = (unsigned char)(1u << (cpu % 8));
        ok = redox_write_v1(aff, set, n) == n
            && redox_read_v1(aff, back, sizeof back) == n
            && memcmp(set, back, n) == 0;
    }
    redox_close_v1(aff);
    struct timespec ts = { .tv_nsec = 5000000L };
    nanosleep(&ts, NULL);
    return ok ? 0 : -1;
}

static int colocated(volatile uint64_t *count) {
    for (int i = 0; i < 2000 && *count == 0; i++) {
        struct timespec ts = { .tv_nsec = 1000000L };
        nanosleep(&ts, NULL);
    }
    int quiet = 0;
    for (int i = 0; i < 20; i++) {
        struct timespec ts = { .tv_nsec = 2000000L };
        uint64_t a = *count;
        nanosleep(&ts, NULL);
        uint64_t b = *count;
        for (volatile int k = 0; k < 20000; k++) {
        }
        if (b != a && *count == b) {
            quiet++;
        }
    }
    return quiet >= 15 ? 0 : -1;
}

static int the_cpu = -1;
static volatile int stop;
static uint64_t out[6];
static volatile uint64_t spins;
static atomic_uintptr_t sib_fd;
static atomic_int sib_ready;

static void *sibling(void *arg) {
    (void)arg;
    atomic_store(&sib_fd, redox_cur_thrfd_v0());
    if (pin_self(the_cpu) != 0) {
        atomic_store(&sib_ready, -1);
        return NULL;
    }
    atomic_store(&sib_ready, 1);
    regs_spin(&stop, out, &spins);
    return NULL;
}

static const uint64_t WANT[6] = {
    0x1111111111111111ull, 0x2222222222222222ull, 0x3333333333333333ull,
    0x4444444444444444ull, 0x5555555555555555ull, 0x6666666666666666ull,
};
static const uint64_t PUT[6] = {
    0x7777777777777777ull, 0x8888888888888888ull, 0x9999999999999999ull,
    0xAAAAAAAAAAAAAAAAull, 0xBBBBBBBBBBBBBBBBull, 0xCCCCCCCCCCCCCCCCull,
};

static void load_preserved(int_regs *r, const uint64_t v[6]) {
    r->rbx = v[0];
    r->rbp = v[1];
    r->r12 = v[2];
    r->r13 = v[3];
    r->r14 = v[4];
    r->r15 = v[5];
}

static int matches(const int_regs *r, const uint64_t v[6]) {
    return r->rbx == v[0] && r->rbp == v[1] && r->r12 == v[2]
        && r->r13 == v[3] && r->r14 == v[4] && r->r15 == v[5];
}

static int in_loop(const int_regs *r) {
    return r->rip >= (uintptr_t)regs_spin_loop && r->rip < (uintptr_t)regs_spin_end
        && (r->cs & 3) == 3;
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("thread-regs-probe: uid=%d\n", (int)getuid());
    fflush(stdout);
    if (getuid() == 0) {
        printf("thread-regs-probe: FAIL setup: root\n");
        return 1;
    }
    pthread_t dog;
    if (pthread_create(&dog, NULL, watchdog, NULL) != 0) {
        printf("thread-regs-probe: FAIL setup: watchdog\n");
        return 1;
    }
    the_cpu = last_cpu();
    if (the_cpu < 1) {
        printf("thread-regs-probe: FAIL setup: cpus %d\n", the_cpu + 1);
        return 1;
    }
    if (pin_self(the_cpu) != 0) {
        printf("thread-regs-probe: FAIL setup: pin\n");
        return 1;
    }
    pthread_t t;
    if (pthread_create(&t, NULL, sibling, NULL) != 0) {
        printf("thread-regs-probe: FAIL setup: thread\n");
        return 1;
    }
    for (int i = 0; i < 2000 && atomic_load(&sib_ready) == 0; i++) {
        struct timespec ts = { .tv_nsec = 1000000L };
        nanosleep(&ts, NULL);
    }
    if (atomic_load(&sib_ready) != 1) {
        printf("thread-regs-probe: FAIL setup: ready %d\n", atomic_load(&sib_ready));
        return 1;
    }
    if (colocated(&spins) != 0) {
        stop = 1;
        pthread_join(t, NULL);
        printf("thread-regs-probe: FAIL setup: one cpu\n");
        return 1;
    }
    uintptr_t fd = atomic_load(&sib_fd);
    uintptr_t h = redox_dup_v1(fd, "regs/int", 8);
    if (h > (uintptr_t)-4096) {
        stop = 1;
        pthread_join(t, NULL);
        printf("thread-regs-probe: FAIL setup: open\n");
        return 1;
    }
    int_regs r;
    int bad = 0;
    for (int i = 0; i < 20 && !bad; i++) {
        memset(&r, 0, sizeof r);
        uintptr_t n = redox_read_v1(h, &r, sizeof r);
        if (n != sizeof r) {
            printf("thread-regs-probe: FAIL setup: read n=%ld\n", (long)n);
            bad = 1;
        } else if (!in_loop(&r)) {
            printf("thread-regs-probe: FAIL setup: stopped at rip=%016llx cs=%llx\n",
                   (unsigned long long)r.rip, (unsigned long long)r.cs);
            bad = 1;
        } else if (!matches(&r, WANT)) {
            printf("thread-regs-probe: FAIL read: rbx=%016llx rbp=%016llx r15=%016llx\n",
                   (unsigned long long)r.rbx, (unsigned long long)r.rbp, (unsigned long long)r.r15);
            bad = 1;
        } else {
            struct timespec ts = { .tv_nsec = 20000000L };
            nanosleep(&ts, NULL);
        }
    }
    if (bad) {
        redox_close_v1(h);
        stop = 1;
        pthread_join(t, NULL);
        return 1;
    }
    memset(&r, 0, sizeof r);
    if (redox_read_v1(h, &r, sizeof r) != sizeof r || !in_loop(&r)) {
        redox_close_v1(h);
        stop = 1;
        pthread_join(t, NULL);
        printf("thread-regs-probe: FAIL setup: reread\n");
        return 1;
    }
    load_preserved(&r, PUT);
    uintptr_t w = redox_write_v1(h, &r, sizeof r);
    redox_close_v1(h);
    stop = 1;
    pthread_join(t, NULL);
    if (w != sizeof r) {
        printf("thread-regs-probe: FAIL write: n=%ld\n", (long)w);
        return 1;
    }
    for (int i = 0; i < 6; i++) {
        if (out[i] != PUT[i]) {
            printf("thread-regs-probe: FAIL applied: out[%d]=%016llx\n", i, (unsigned long long)out[i]);
            return 1;
        }
    }
    printf("thread-regs-probe: pass read\n");
    printf("thread-regs-probe: pass write\n");
    printf("thread-regs-probe: PASS\n");
    fflush(stdout);
    return 0;
}
