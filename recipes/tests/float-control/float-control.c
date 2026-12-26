#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>


#define ERRNO_CUTOFF ((size_t)-4096)
#define THREAD_CALL_DISCARD_UNSTARTED 0x46450005ULL
#define FCW_DEFAULT 0x037FU
#define FX_SIZE 416
#define MXCSR_OFFSET 24
#define MXCSR_DEFAULT 0x1F80U
#define MXCSR_VALID 0x7F80U
#define MXCSR_FLAGS 0x3FU
#define BUSY_TRIES 100

extern size_t redox_dup_v1(size_t fd, const uint8_t *buf, size_t len);
extern size_t redox_read_v1(size_t fd, uint8_t *buf, size_t len);
extern size_t redox_write_v1(size_t fd, const uint8_t *buf, size_t len);
extern size_t redox_close_v1(size_t fd);
extern size_t redox_cur_thrfd_v0(void);
extern size_t redox_cur_procfd_v0(void);
extern size_t redox_sys_call_v0(size_t, uint8_t *, size_t, size_t, const uint64_t *, size_t);

static const uint32_t BAD[] = {0xFFFFFFFFU, MXCSR_DEFAULT | 0x80000000U};

static atomic_int g_ready;
static atomic_int g_stop;
static atomic_size_t g_thrfd;
static atomic_uint g_seen;
static int g_pipe[2];

static int is_err(size_t r)
{
    return r >= ERRNO_CUTOFF;
}

static int err_of(size_t r)
{
    return (int)(-(intptr_t)r);
}

static void nap(long ns)
{
    struct timespec ts = {ns / 1000000000L, ns % 1000000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

static uint32_t read_mxcsr(void)
{
    uint32_t mx;
    __asm__ __volatile__("stmxcsr %0" : "=m"(mx));
    return mx;
}

static void *blocked_main(void *arg)
{
    (void)arg;
    atomic_store(&g_thrfd, redox_cur_thrfd_v0());
    atomic_store(&g_ready, 1);
    char c;
    for (;;) {
        ssize_t n = read(g_pipe[0], &c, 1);
        if (n == 1 || (n < 0 && errno != EINTR) || n == 0) {
            break;
        }
    }
    atomic_store(&g_seen, read_mxcsr());
    return NULL;
}

static void *spinner_main(void *arg)
{
    (void)arg;
    atomic_store(&g_thrfd, redox_cur_thrfd_v0());
    atomic_store(&g_ready, 1);
    while (!atomic_load_explicit(&g_stop, memory_order_relaxed)) {
        __asm__ __volatile__("pause");
    }
    atomic_store(&g_seen, read_mxcsr());
    return NULL;
}

static int write_mxcsr_of_thread(const char *name, uint32_t mxcsr)
{
    size_t fd = redox_dup_v1(atomic_load(&g_thrfd), (const uint8_t *)"regs/float", 10);
    if (is_err(fd)) {
        printf("float-control: SETUP %s dup regs/float errno=%d\n", name, err_of(fd));
        return -1;
    }
    uint8_t fx[FX_SIZE];
    size_t r = redox_read_v1(fd, fx, FX_SIZE);
    if (is_err(r) || r != FX_SIZE) {
        (void)redox_close_v1(fd);
        printf("float-control: SETUP %s read regs/float r=%zd\n", name, (ssize_t)r);
        return -1;
    }
    memcpy(fx + MXCSR_OFFSET, &mxcsr, sizeof mxcsr);
    for (int i = 0; i < BUSY_TRIES; i++) {
        r = redox_write_v1(fd, fx, FX_SIZE);
        if (!is_err(r) || err_of(r) != EAGAIN) {
            break;
        }
        nap(10000000L);
    }
    (void)redox_close_v1(fd);
    if (is_err(r)) {
        return err_of(r);
    }
    if (r != FX_SIZE) {
        printf("float-control: SETUP %s short write r=%zu\n", name, r);
        return -1;
    }
    return 0;
}

static int start_thread(pthread_t *t, void *(*fn)(void *))
{
    atomic_store(&g_ready, 0);
    atomic_store(&g_stop, 0);
    atomic_store(&g_seen, 0);
    int e = pthread_create(t, NULL, fn, NULL);
    if (e != 0) {
        printf("float-control: SETUP pthread_create=%d\n", e);
        return -1;
    }
    while (!atomic_load(&g_ready)) {
        nap(1000000L);
    }
    nap(100000000L);
    return 0;
}

static int wake_blocked(pthread_t t)
{
    char c = 'g';
    if (write(g_pipe[1], &c, 1) != 1) {
        printf("float-control: SETUP pipe write errno=%d\n", errno);
        return -1;
    }
    (void)pthread_join(t, NULL);
    return 0;
}

static int case_initial(void)
{
    const uint64_t discard = THREAD_CALL_DISCARD_UNSTARTED;
    size_t thread = redox_dup_v1(redox_cur_procfd_v0(), (const uint8_t *)"new-thread", 10);
    if (is_err(thread)) {
        printf("float-control: SETUP new-thread errno=%d\n", err_of(thread));
        return 2;
    }
    uint8_t fx[FX_SIZE];
    size_t fd = redox_dup_v1(thread, (const uint8_t *)"regs/float", 10);
    size_t n = fd;
    if (!is_err(fd)) {
        n = redox_read_v1(fd, fx, sizeof fx);
        (void)redox_close_v1(fd);
    }
    size_t r = redox_sys_call_v0(thread, NULL, 0, 0, &discard, 1);
    (void)redox_close_v1(thread);
    if (n != sizeof fx || is_err(r)) {
        printf("float-control: SETUP initial read=%zd discard=%zd\n", (ssize_t)n, (ssize_t)r);
        return 2;
    }
    uint16_t cw;
    uint32_t mx;
    memcpy(&cw, fx, sizeof cw);
    memcpy(&mx, fx + MXCSR_OFFSET, sizeof mx);
    printf("float-control: initial fcw=0x%x mxcsr=0x%x\n", (unsigned)cw, (unsigned)mx);
    if (cw != FCW_DEFAULT || mx != MXCSR_DEFAULT) {
        printf("float-control: FAIL initial\n");
        return 1;
    }
    printf("float-control: pass initial\n");
    return 0;
}

static int case_valid(void)
{
    pthread_t t;
    if (start_thread(&t, blocked_main) != 0) {
        return 2;
    }
    int w = write_mxcsr_of_thread("valid", MXCSR_VALID);
    if (wake_blocked(t) != 0 || w < 0) {
        return 2;
    }
    unsigned seen = atomic_load(&g_seen) & ~MXCSR_FLAGS;
    if (w != 0) {
        printf("float-control: FAIL valid refused errno=%d\n", w);
        return 1;
    }
    if (seen != MXCSR_VALID) {
        printf("float-control: FAIL valid thread saw mxcsr=0x%x\n", seen);
        return 1;
    }
    printf("float-control: pass valid\n");
    return 0;
}

static int case_blocked(void)
{
    pthread_t t;
    if (start_thread(&t, blocked_main) != 0) {
        return 2;
    }
    printf("float-control: arming blocked\n");
    int accepted = 0;
    int wrong = 0;
    for (size_t i = 0; i < sizeof BAD / sizeof BAD[0]; i++) {
        int w = write_mxcsr_of_thread("blocked", BAD[i]);
        if (w < 0) {
            (void)wake_blocked(t);
            return 2;
        }
        if (w == 0) {
            accepted = 1;
        } else if (w != EINVAL) {
            wrong = w;
        }
    }
    if (wake_blocked(t) != 0) {
        return 2;
    }
    unsigned seen = atomic_load(&g_seen) & ~MXCSR_FLAGS;
    if (accepted) {
        printf("float-control: FAIL blocked accepted reserved mxcsr\n");
        return 1;
    }
    if (wrong != 0) {
        printf("float-control: FAIL blocked errno=%d\n", wrong);
        return 1;
    }
    if (seen != MXCSR_DEFAULT) {
        printf("float-control: FAIL blocked thread saw mxcsr=0x%x\n", seen);
        return 1;
    }
    printf("float-control: pass blocked\n");
    return 0;
}

static int case_preempted(void)
{
    pthread_t t;
    if (start_thread(&t, spinner_main) != 0) {
        return 2;
    }
    printf("float-control: arming preempted\n");
    int accepted = 0;
    int wrong = 0;
    for (size_t i = 0; i < sizeof BAD / sizeof BAD[0]; i++) {
        int w = write_mxcsr_of_thread("preempted", BAD[i]);
        if (w < 0) {
            atomic_store(&g_stop, 1);
            (void)pthread_join(t, NULL);
            return 2;
        }
        if (w == 0) {
            accepted = 1;
        } else if (w != EINVAL) {
            wrong = w;
        }
        nap(100000000L);
    }
    atomic_store(&g_stop, 1);
    (void)pthread_join(t, NULL);
    unsigned seen = atomic_load(&g_seen) & ~MXCSR_FLAGS;
    if (accepted) {
        printf("float-control: FAIL preempted accepted reserved mxcsr\n");
        return 1;
    }
    if (wrong != 0) {
        printf("float-control: FAIL preempted errno=%d\n", wrong);
        return 1;
    }
    if (seen != MXCSR_DEFAULT) {
        printf("float-control: FAIL preempted thread saw mxcsr=0x%x\n", seen);
        return 1;
    }
    printf("float-control: pass preempted\n");
    return 0;
}

static const struct {
    const char *name;
    int (*run)(void);
} CASES[] = {
    {"initial", case_initial},
    {"valid", case_valid},
    {"blocked", case_blocked},
    {"preempted", case_preempted},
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
            printf("float-control: SETUP unknown case %s\n", only);
            return 2;
        }
    }
    printf("float-control: uid=%d\n", (int)getuid());
    if (getuid() == 0) {
        printf("float-control: SETUP uid=0\n");
        return 2;
    }
    if (pipe(g_pipe) != 0) {
        printf("float-control: SETUP pipe errno=%d\n", errno);
        return 2;
    }
    int rc = 0;
    for (size_t i = 0; i < ncases && rc == 0; i++) {
        if (only == NULL || strcmp(only, CASES[i].name) == 0) {
            rc = CASES[i].run();
        }
    }
    if (rc == 0) {
        printf("float-control: PASS\n");
    }
    return rc;
}
