#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define WAIT_TIMEOUT_MS 5000L
#define PROMPT_EXIT_MS 1000L
#define WAIT_POLL_STEP_MS 10L
#define MAX_WAIT_POLLS (WAIT_TIMEOUT_MS / WAIT_POLL_STEP_MS)
#define KILL_REAP_POLLS 100
#define SIGCHLD_WAIT_POLLS 50

static volatile sig_atomic_t g_sigchld_count = 0;

static void sigchld_handler(int sig)
{
    (void)sig;
    g_sigchld_count++;
}

static long monotonic_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (long)ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void sleep_ms(long ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000L;
    ts.tv_nsec = (ms % 1000L) * 1000000L;
    (void)nanosleep(&ts, NULL);
}

static int wait_child_bounded(pid_t pid, int *status_out, int *hung_out, long *elapsed_ms_out)
{
    long start_ms = monotonic_ms();
    *status_out = 0;
    *hung_out = 0;

    for (long i = 0; i < MAX_WAIT_POLLS; i++) {
        int st = 0;
        pid_t w = waitpid(pid, &st, WNOHANG);
        if (w == pid) {
            *status_out = st;
            *elapsed_ms_out = monotonic_ms() - start_ms;
            return 0;
        }
        if (w < 0 && errno != EINTR) {
            *elapsed_ms_out = monotonic_ms() - start_ms;
            return -errno;
        }
        sleep_ms(WAIT_POLL_STEP_MS);
    }

    *hung_out = 1;
    *elapsed_ms_out = monotonic_ms() - start_ms;
    (void)kill(pid, SIGKILL);
    for (int i = 0; i < KILL_REAP_POLLS; i++) {
        int st = 0;
        pid_t w = waitpid(pid, &st, WNOHANG);
        if (w == pid) {
            *status_out = st;
            return 0;
        }
        if (w < 0 && errno != EINTR) {
            return -errno;
        }
        sleep_ms(WAIT_POLL_STEP_MS);
    }
    return -ETIMEDOUT;
}

static uintptr_t obtain_unmapped_addr(size_t page_size)
{
    void *p = mmap(NULL, page_size * 2U, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        _exit(91);
    }
    uintptr_t addr = (uintptr_t)p + page_size;
    if (munmap(p, page_size * 2U) != 0) {
        _exit(92);
    }
    return addr;
}

__attribute__((noreturn, noinline))
static void fault_on_unmapped_stack(uintptr_t bad_rsp)
{
#if defined(__x86_64__)
    __asm__ volatile(
        "movq %0, %%rsp\n\t"
        "pushq $0\n\t"
        "ud2\n\t"
        :
        : "r"(bad_rsp)
        : "memory"
    );
#else
    volatile int *ptr = (volatile int *)bad_rsp;
    *ptr = 1;
#endif
    __builtin_unreachable();
}

static void *unmapped_stack_worker(void *raw)
{
    size_t page_size = *(size_t *)raw;
    uintptr_t bad_rsp = obtain_unmapped_addr(page_size);
    fault_on_unmapped_stack(bad_rsp);
}

static int run_case(const char *label, void (*child_fn)(size_t), size_t page_size)
{
    g_sigchld_count = 0;
    fflush(stdout);

    pid_t pid = fork();
    if (pid < 0) {
        printf("unhandled-excp-probe: FAIL %s fork err=%d\n", label, errno);
        return 0;
    }
    if (pid == 0) {
        child_fn(page_size);
        _exit(99);
    }

    int st = 0;
    int hung = 0;
    long elapsed_ms = 0;
    int werr = wait_child_bounded(pid, &st, &hung, &elapsed_ms);
    for (int i = 0; i < SIGCHLD_WAIT_POLLS && g_sigchld_count == 0; i++) {
        sleep_ms(WAIT_POLL_STEP_MS);
    }
    int sigchld = (int)g_sigchld_count;

    int wifexited = (!hung && werr == 0 && WIFEXITED(st)) ? 1 : 0;
    int exitcode = wifexited ? WEXITSTATUS(st) : -1;
    int wifsignaled = (!hung && werr == 0 && WIFSIGNALED(st)) ? 1 : 0;
    int termsig = wifsignaled ? WTERMSIG(st) : 0;

    int ok = (werr == 0 && !hung && wifsignaled && termsig == SIGSEGV &&
              elapsed_ms <= PROMPT_EXIT_MS && sigchld >= 1);

    printf("unhandled-excp-probe: %s hung=%d werr=%d wifexited=%d exitcode=%d "
           "wifsignaled=%d termsig=%d elapsed_ms=%ld sigchld=%d\n",
           label, hung, werr, wifexited, exitcode, wifsignaled, termsig,
           elapsed_ms, sigchld);
    fflush(stdout);
    if (ok) {
        printf("unhandled-excp-probe: pass %s\n", label);
        return 1;
    }
    printf("unhandled-excp-probe: FAIL %s\n", label);
    return 0;
}

static void child_null_deref(size_t page_size)
{
    (void)page_size;
    volatile int *ptr = NULL;
    volatile int val = *ptr;
    (void)val;
    _exit(93);
}

static void child_single_thread_unhandled(size_t page_size)
{
    uintptr_t bad_rsp = obtain_unmapped_addr(page_size);
    fault_on_unmapped_stack(bad_rsp);
}

static void child_multi_thread_unhandled(size_t page_size)
{
    pthread_t thr;
    if (pthread_create(&thr, NULL, unmapped_stack_worker, &page_size) != 0) {
        _exit(94);
    }
    (void)pthread_join(thr, NULL);
    _exit(95);
}

int main(void)
{
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) {
        printf("unhandled-excp-probe: FAIL sysconf pagesize\n");
        return 1;
    }
    size_t page_size = (size_t)ps;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigchld_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    if (sigaction(SIGCHLD, &sa, NULL) != 0) {
        printf("unhandled-excp-probe: FAIL sigaction SIGCHLD err=%d\n", errno);
        return 1;
    }

    int passed = 0;
    const int total = 3;
    passed += run_case("null-deref-control", child_null_deref, page_size);
    passed += run_case("single-thread-unhandled", child_single_thread_unhandled, page_size);
    passed += run_case("multi-thread-unhandled", child_multi_thread_unhandled, page_size);

    if (passed == total) {
        printf("unhandled-excp-probe: RESULT PASS %d/%d\n", passed, total);
        return 0;
    }
    printf("unhandled-excp-probe: RESULT FAIL %d/%d\n", passed, total);
    return 1;
}
