#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum {
    READERS = 2,
    ROUNDS = 2048,
    MAX_SEND_TRIES = 4096,
    MAX_POLLS = 10000,
    MAX_WINDOWS = 1000000,
    PAUSES = 4096,
    DEADLINE_SEC = 120,
    CODES = 10,
};

_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "signal counters must be lock-free");

extern unsigned hold_registers(unsigned pauses);

static sigset_t watched;
static atomic_uint ready, done, standard, realtime;
static const struct timespec delay = {.tv_nsec = 1000000};

struct sample {
    int after_exception;
    unsigned windows;
    unsigned changes[CODES];
};

static void count_signal(int sig)
{
    atomic_fetch_add_explicit(sig == SIGUSR1 ? &standard : &realtime, 1, memory_order_relaxed);
}

static _Thread_local sigjmp_buf resume;

static void leave_exception(int sig)
{
    (void)sig;
    siglongjmp(resume, 1);
}

static void *reader(void *arg)
{
    struct sample *result = arg;
    if (result->after_exception && sigsetjmp(resume, 1) == 0) {
        __asm__ volatile("ud2");
    }
    if (pthread_sigmask(SIG_UNBLOCK, &watched, NULL) != 0) {
        return NULL;
    }
    atomic_fetch_add(&ready, 1);
    for (unsigned i = 0; i < MAX_WINDOWS; i++) {
        unsigned change = hold_registers(PAUSES);
        result->windows++;
        if (change >= CODES) {
            return NULL;
        }
        result->changes[change]++;
        if (atomic_load(&done)) {
            return result;
        }
    }
    return NULL;
}

static int send_signals(pid_t pid, int gate)
{
    char c;
    if (read(gate, &c, 1) != 1) {
        return 2;
    }
    for (int n = 0; n < ROUNDS; n++) {
        if (kill(pid, SIGUSR1) != 0) {
            return 3;
        }
        union sigval value = {.sival_int = n};
        int attempt;
        for (attempt = 0; attempt < MAX_SEND_TRIES; attempt++) {
            if (sigqueue(pid, SIGRTMIN, value) == 0) {
                break;
            }
            if (errno != EAGAIN && errno != EINTR) {
                return 4;
            }
            nanosleep(&delay, NULL);
        }
        if (attempt == MAX_SEND_TRIES) {
            return 5;
        }
    }
    return 0;
}

int main(void)
{
    struct sigaction action = {.sa_handler = count_signal, .sa_flags = SA_RESTART};
    pthread_t workers[READERS];
    struct sigaction illegal = {.sa_handler = leave_exception};
    struct sample results[READERS] = {{.after_exception = 0}, {.after_exception = 1}};
    int gate[2];
    if (sigemptyset(&watched) || sigaddset(&watched, SIGUSR1) || sigaddset(&watched, SIGRTMIN) ||
        pthread_sigmask(SIG_BLOCK, &watched, NULL) || sigemptyset(&action.sa_mask) ||
        sigaction(SIGUSR1, &action, NULL) || sigaction(SIGRTMIN, &action, NULL) ||
        sigemptyset(&illegal.sa_mask) || sigaction(SIGILL, &illegal, NULL) || pipe(gate)) {
        return 2;
    }
    pid_t pid = getpid();
    pid_t sender = fork();
    if (sender < 0) {
        return 2;
    }
    alarm(DEADLINE_SEC);
    if (sender == 0) {
        close(gate[1]);
        _exit(send_signals(pid, gate[0]));
    }
    close(gate[0]);
    int started = 0;
    for (; started < READERS; started++) {
        if (pthread_create(&workers[started], NULL, reader, &results[started]) != 0) {
            break;
        }
    }
    for (int i = 0; i < MAX_POLLS && started == READERS && atomic_load(&ready) != READERS; i++) {
        nanosleep(&delay, NULL);
    }
    int setup = atomic_load(&ready) != READERS || write(gate[1], "s", 1) != 1;
    close(gate[1]);
    int status = 0;
    if (waitpid(sender, &status, 0) != sender || !WIFEXITED(status) || WEXITSTATUS(status)) {
        setup = 1;
    }
    for (int i = 0; i < MAX_POLLS && !setup && atomic_load(&realtime) < ROUNDS; i++) {
        nanosleep(&delay, NULL);
    }
    atomic_store(&done, 1);
    unsigned changes = 0;
    for (int i = 0; i < started; i++) {
        void *ret = NULL;
        if (pthread_join(workers[i], &ret) || ret != &results[i]) {
            setup = 1;
            continue;
        }
        printf("signal-registers: reader=%d windows=%u", i, results[i].windows);
        for (int code = 1; code < CODES; code++) {
            printf(" c%d=%u", code, results[i].changes[code]);
            changes += results[i].changes[code];
        }
        putchar('\n');
    }
    printf("signal-registers: rounds=%d status=%d standard=%u realtime=%u\n",
           ROUNDS, status, atomic_load(&standard), atomic_load(&realtime));
    if (setup || !atomic_load(&standard) || atomic_load(&realtime) != ROUNDS) {
        puts("signal-registers: SETUP incomplete delivery");
        return 2;
    }
    if (changes) {
        puts("signal-registers: FAIL register changed");
        return 1;
    }
    puts("signal-registers: pass registers");
    puts("signal-registers: pass flags");
    puts("signal-registers: PASS");
    return 0;
}
