#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PROBE "syscall-flags-probe"

extern uintptr_t redox_cur_thrfd_v0(void);
extern uintptr_t redox_dup_v1(uintptr_t fd, const char *buf, uintptr_t len);
extern uintptr_t redox_read_v1(uintptr_t fd, void *buf, uintptr_t len);
extern uintptr_t redox_write_v1(uintptr_t fd, const void *buf, uintptr_t len);
extern uintptr_t redox_close_v1(uintptr_t fd);

#define BIT14 ((uint64_t)1 << 14)
#define ROUNDS 50

static int ok_ordinary;
static int ok_kernel_up;
static int setup_fail;
static int the_cpu = -1;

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

static uint64_t read_flags(void) {
    uint64_t f;
    __asm__ volatile("pushfq\n\tpop %0" : "=r"(f) : : "memory");
    return f;
}

static void set_bit14(void) {
    __asm__ volatile("pushfq\n\torq %0, (%%rsp)\n\tpopfq" : : "i"(BIT14) : "cc", "memory");
}

static void clear_bit14(void) {
    uint64_t m = ~BIT14;
    __asm__ volatile("pushfq\n\tandq %0, (%%rsp)\n\tpopfq" : : "r"(m) : "cc", "memory");
}

static void ordinary(void) {
    struct timespec ts;
    set_bit14();
    int rc = clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t flags = read_flags();
    clear_bit14();
    ok_ordinary = rc == 0 && (flags & BIT14);
}

static atomic_int busy_ready;
static atomic_int busy_stop;
static volatile uint64_t busy_count;

static void *busy(void *arg) {
    (void)arg;
    if (pin_self(the_cpu) != 0) {
        atomic_store(&busy_ready, -1);
        return NULL;
    }
    atomic_store(&busy_ready, 1);
    while (!atomic_load(&busy_stop)) {
        busy_count++;
    }
    return NULL;
}

static void kernel_up(void) {
    pthread_t t;
    atomic_store(&busy_ready, 0);
    atomic_store(&busy_stop, 0);
    the_cpu = last_cpu();
    if (the_cpu < 0 || pin_self(the_cpu) != 0) {
        setup_fail = 1;
        return;
    }
    if (pthread_create(&t, NULL, busy, NULL) != 0) {
        setup_fail = 1;
        return;
    }
    for (int i = 0; i < 2000 && atomic_load(&busy_ready) == 0; i++) {
        struct timespec ts = { .tv_nsec = 1000000L };
        nanosleep(&ts, NULL);
    }
    if (atomic_load(&busy_ready) != 1 || colocated(&busy_count) != 0) {
        atomic_store(&busy_stop, 1);
        if (atomic_load(&busy_ready) != 0) {
            pthread_join(t, NULL);
        }
        setup_fail = 1;
        return;
    }
    sched_yield();
    sched_yield();
    set_bit14();
    for (int i = 0; i < ROUNDS; i++) {
        struct timespec ts = { .tv_nsec = 200000L };
        nanosleep(&ts, NULL);
        sched_yield();
    }
    clear_bit14();
    atomic_store(&busy_stop, 1);
    pthread_join(t, NULL);
    ok_kernel_up = 1;
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("syscall-flags-probe: uid=%d\n", (int)getuid());
    fflush(stdout);
    if (getuid() == 0) {
        printf("syscall-flags-probe: FAIL setup: root\n");
        return 1;
    }
    pthread_t dog;
    if (pthread_create(&dog, NULL, watchdog, NULL) != 0) {
        printf("syscall-flags-probe: FAIL setup: watchdog\n");
        return 1;
    }
    ordinary();
    kernel_up();
    if (setup_fail) {
        printf("syscall-flags-probe: FAIL setup\n");
        return 1;
    }
    if (!ok_ordinary) {
        printf("syscall-flags-probe: FAIL ordinary\n");
        return 1;
    }
    if (!ok_kernel_up) {
        printf("syscall-flags-probe: FAIL kernel-up\n");
        return 1;
    }
    printf("syscall-flags-probe: pass ordinary\n");
    printf("syscall-flags-probe: pass kernel-up\n");
    printf("syscall-flags-probe: PASS\n");
    fflush(stdout);
    return 0;
}
