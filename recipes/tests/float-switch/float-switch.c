#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>


#define ROUNDS 64
#define PREEMPT_ROUNDS 8
#define EXIT_ROUNDS 4
#define MIN_HELPERS 4
#define MAX_HELPERS 32
#define HEARTBEAT_TICKS 1000
#define HEARTBEAT_NS 200000000L
#define SPIN_TSC 400000000ULL
#define FCW_TEST 0x0F7FU
#define MXCSR_TEST 0x7F80U
#define MXCSR_FLAGS 0x3FU

static pid_t helpers[MAX_HELPERS];
static int nhelpers;
static pid_t heart = -1;

static void arm_pending(void)
{
    unsigned short cw = 0x037E;
    __asm__ __volatile__(
        "fnclex\n\t"
        "fldcw %0\n\t"
        "fldz\n\t"
        "fdiv %%st(0), %%st(0)\n\t"
        :
        : "m"(cw)
        : "st");
}

static void fp_reset(void)
{
    __asm__ __volatile__("fnclex\n\tfninit\n\t");
}

static unsigned short read_fcw(void)
{
    unsigned short cw;
    __asm__ __volatile__("fnstcw %0" : "=m"(cw));
    return cw;
}

static uint32_t read_mxcsr(void)
{
    uint32_t mx;
    __asm__ __volatile__("stmxcsr %0" : "=m"(mx));
    return mx;
}

static void write_fcw(unsigned short cw)
{
    __asm__ __volatile__("fnclex\n\tfldcw %0" : : "m"(cw));
}

static void write_mxcsr(uint32_t mx)
{
    __asm__ __volatile__("ldmxcsr %0" : : "m"(mx));
}

static uint64_t tsc(void)
{
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static void nap(long ns)
{
    struct timespec ts = {ns / 1000000000L, ns % 1000000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

static void stop_children(void)
{
    if (heart > 0) {
        kill(heart, SIGKILL);
        (void)waitpid(heart, NULL, 0);
        heart = -1;
    }
    for (int i = 0; i < nhelpers; i++) {
        kill(helpers[i], SIGKILL);
        (void)waitpid(helpers[i], NULL, 0);
    }
    nhelpers = 0;
}

static int start_children(void)
{
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    int want = cpus > 0 ? (int)(2 * cpus) : MIN_HELPERS;
    if (want < MIN_HELPERS) {
        want = MIN_HELPERS;
    }
    if (want > MAX_HELPERS) {
        want = MAX_HELPERS;
    }
    heart = fork();
    if (heart < 0) {
        return -1;
    }
    if (heart == 0) {
        for (int i = 0; i < HEARTBEAT_TICKS; i++) {
            nap(HEARTBEAT_NS);
            printf("float-switch: tick %d\n", i);
        }
        _exit(0);
    }
    for (int i = 0; i < want; i++) {
        pid_t pid = fork();
        if (pid < 0) {
            return -1;
        }
        if (pid == 0) {
            for (;;) {
                sched_yield();
            }
        }
        helpers[nhelpers++] = pid;
    }
    printf("float-switch: cpus=%ld helpers=%d\n", cpus, nhelpers);
    return 0;
}

static int case_control(void)
{
    unsigned short old_cw = read_fcw();
    uint32_t old_mx = read_mxcsr();
    write_fcw(FCW_TEST);
    write_mxcsr(MXCSR_TEST);
    for (int i = 0; i < ROUNDS; i++) {
        sched_yield();
        nap(1000000L);
        unsigned short cw = read_fcw();
        uint32_t mx = read_mxcsr() & ~MXCSR_FLAGS;
        if (cw != FCW_TEST || mx != MXCSR_TEST) {
            write_fcw(old_cw);
            write_mxcsr(old_mx);
            printf("float-switch: FAIL control round=%d fcw=0x%x mxcsr=0x%x\n", i, cw, (unsigned)mx);
            return 1;
        }
    }
    write_fcw(old_cw);
    write_mxcsr(old_mx);
    printf("float-switch: pass control\n");
    return 0;
}

static int case_fork(void)
{
    unsigned short old_cw = read_fcw();
    uint32_t old_mx = read_mxcsr();
    write_fcw(FCW_TEST);
    write_mxcsr(MXCSR_TEST);
    pid_t pid = fork();
    unsigned short cw = read_fcw();
    uint32_t mx = read_mxcsr() & ~MXCSR_FLAGS;
    write_fcw(old_cw);
    write_mxcsr(old_mx);
    if (pid < 0) {
        printf("float-switch: SETUP fork errno=%d\n", errno);
        return 2;
    }
    if (pid == 0) {
        printf("float-switch: child fcw=0x%x mxcsr=0x%x\n", (unsigned)cw, (unsigned)mx);
        _exit(cw != FCW_TEST || mx != MXCSR_TEST);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0 ||
        cw != FCW_TEST || mx != MXCSR_TEST) {
        printf("float-switch: FAIL fork status=0x%x parent fcw=0x%x mxcsr=0x%x\n",
               (unsigned)status, (unsigned)cw, (unsigned)mx);
        return 1;
    }
    printf("float-switch: pass fork\n");
    return 0;
}

static int case_switch(void)
{
    printf("float-switch: arming switch\n");
    for (int i = 0; i < ROUNDS; i++) {
        arm_pending();
        sched_yield();
        arm_pending();
        nap(1000000L);
        fp_reset();
    }
    printf("float-switch: pass switch\n");
    return 0;
}

static int case_preempt(void)
{
    printf("float-switch: arming preempt\n");
    for (int i = 0; i < PREEMPT_ROUNDS; i++) {
        arm_pending();
        uint64_t start = tsc();
        while (tsc() - start < SPIN_TSC) {
            __asm__ __volatile__("pause");
        }
        fp_reset();
    }
    printf("float-switch: pass preempt\n");
    return 0;
}

static int case_exit(void)
{
    printf("float-switch: arming exit\n");
    for (int i = 0; i < EXIT_ROUNDS; i++) {
        pid_t pid = fork();
        if (pid < 0) {
            printf("float-switch: SETUP fork=%d\n", errno);
            return 2;
        }
        if (pid == 0) {
            arm_pending();
            __asm__ __volatile__("fwait");
            _exit(0);
        }
        int status = 0;
        if (waitpid(pid, &status, 0) != pid) {
            printf("float-switch: FAIL exit waitpid errno=%d\n", errno);
            return 1;
        }
        if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
            printf("float-switch: FAIL exit child ran past the exception\n");
            return 1;
        }
        if (i == 0) {
            printf("float-switch: exit status=0x%x\n", (unsigned)status);
        }
    }
    printf("float-switch: pass exit\n");
    return 0;
}

static const struct {
    const char *name;
    int (*run)(void);
} CASES[] = {
    {"control", case_control},
    {"fork", case_fork},
    {"switch", case_switch},
    {"preempt", case_preempt},
    {"exit", case_exit},
};

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    const char *only = argc > 1 ? argv[1] : NULL;
    size_t ncases = sizeof CASES / sizeof CASES[0];
    if (only != NULL) {
        size_t i = 0;
        while (i < ncases && strcmp(only, CASES[i].name) != 0) {
            i++;
        }
        if (i == ncases) {
            printf("float-switch: SETUP unknown case %s\n", only);
            return 2;
        }
    }
    printf("float-switch: uid=%d\n", (int)getuid());
    if (getuid() == 0) {
        printf("float-switch: SETUP uid=0\n");
        return 2;
    }
    if (start_children() != 0) {
        printf("float-switch: SETUP fork=%d\n", errno);
        stop_children();
        return 2;
    }
    nap(HEARTBEAT_NS);
    int rc = 0;
    for (size_t i = 0; i < ncases && rc == 0; i++) {
        if (only == NULL || strcmp(only, CASES[i].name) == 0) {
            rc = CASES[i].run();
        }
    }
    stop_children();
    if (rc == 0) {
        printf("float-switch: PASS\n");
    }
    return rc;
}
