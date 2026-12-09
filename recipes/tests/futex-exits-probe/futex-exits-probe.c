#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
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

extern size_t redox_futex_wait_v0(uint32_t *addr, uint32_t val, const struct timespec *deadline);
extern size_t redox_futex_wake_v0(uint32_t *addr, uint32_t num);

enum {
    MAX_WAITERS_PER_KEY = 1024,
    POLL_STEPS = 200,
    POLL_STEP_MS = 10,
    SETUP_POLL_STEPS = 800,
    SETUP_STEP_MS = 10,
    WAKE_POLL_STEPS = 400,
    WAKE_STEP_MS = 5,
    SIGNAL_POLL_STEPS = 100,
    SIGNAL_STEP_MS = 20,
    WAIT_STACK_BYTES = 65536,
    FRESH_DEADLINE_MS = 3000,
    TIMEOUT_DEADLINE_MS = 50,
    SIGKILL_DEADLINE_MS = 10000,
    ENOMEM_DEADLINE_MS = 20000,
    STAT_BUF_BYTES = 4096,
    PAGE_BYTES = 4096,
};

struct futex_stat {
    long regs;
    long subs;
};

struct waker_arg {
    uint32_t *word;
    atomic_int stop;
};

struct signal_arg {
    pthread_t target;
    atomic_int ready;
    atomic_int stop;
};

struct enomem_arg {
    uint32_t *word;
    struct timespec deadline;
    atomic_int started;
};

static atomic_int sigusr1_seen;

static void on_sigusr1(int sig) {
    (void)sig;
    atomic_fetch_add(&sigusr1_seen, 1);
}

static void sleep_ms(long ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    for (int i = 0; i < 64; i++) {
        if (nanosleep(&ts, &ts) == 0 || errno != EINTR) {
            break;
        }
    }
}

static struct timespec mono_after_ms(long ms) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        fprintf(stderr, "futex-exits-probe: FAIL clock_gettime errno=%d\n", errno);
        exit(1);
    }
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    return ts;
}

static long parse_stat_field(const char *buf, const char *name) {
    const char *p = strstr(buf, name);
    if (!p) {
        return -1;
    }
    p = strchr(p, ':');
    if (!p) {
        return -1;
    }
    char *end = NULL;
    long v = strtol(p + 1, &end, 10);
    if (end == p + 1) {
        return -1;
    }
    return v;
}

static int read_futex_stat(struct futex_stat *out) {
    int fd = open("/scheme/sys/stat", O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    char buf[STAT_BUF_BYTES];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        return -1;
    }
    buf[n] = '\0';
    long regs = parse_stat_field(buf, "futex_registries:");
    long subs = parse_stat_field(buf, "futex_subcribers:");
    if (subs < 0) {
        subs = parse_stat_field(buf, "futex_subscribers:");
    }
    if (regs < 0 || subs < 0) {
        return -1;
    }
    out->regs = regs;
    out->subs = subs;
    return 0;
}

static int poll_stat_le(
    struct futex_stat target,
    struct futex_stat *first_out,
    struct futex_stat *last_out
) {
    struct futex_stat cur = {-1, -1};
    for (int i = 0; i < POLL_STEPS; i++) {
        if (read_futex_stat(&cur) == 0) {
            if (i == 0) {
                *first_out = cur;
            }
            *last_out = cur;
            if (cur.regs <= target.regs && cur.subs <= target.subs) {
                return 1;
            }
        }
        sleep_ms(POLL_STEP_MS);
    }
    if (read_futex_stat(&cur) == 0) {
        *last_out = cur;
        if (cur.regs <= target.regs && cur.subs <= target.subs) {
            return 1;
        }
    }
    return 0;
}

static void *waker_thread(void *raw) {
    struct waker_arg *arg = (struct waker_arg *)raw;
    for (int i = 0; i < WAKE_POLL_STEPS; i++) {
        if (atomic_load(&arg->stop)) {
            return NULL;
        }
        ssize_t woken = (ssize_t)redox_futex_wake_v0(arg->word, 1);
        if (woken >= 1) {
            return NULL;
        }
        sleep_ms(WAKE_STEP_MS);
    }
    return NULL;
}

static int run_fresh_wait(uint32_t *word, const char *case_name) {
    struct futex_stat base = {-1, -1};
    if (read_futex_stat(&base) != 0) {
        printf("futex-exits-probe: FAIL %s fresh_stat_before\n", case_name);
        return 0;
    }
    *word = 7;
    struct waker_arg warg;
    warg.word = word;
    atomic_init(&warg.stop, 0);
    pthread_t th;
    int prc = pthread_create(&th, NULL, waker_thread, &warg);
    if (prc != 0) {
        printf("futex-exits-probe: FAIL %s fresh_pthread_create=%d\n", case_name, prc);
        return 0;
    }
    struct timespec dl = mono_after_ms(FRESH_DEADLINE_MS);
    ssize_t rc = (ssize_t)redox_futex_wait_v0(word, 7, &dl);
    atomic_store(&warg.stop, 1);
    pthread_join(th, NULL);
    struct futex_stat first = {-1, -1};
    struct futex_stat last = {-1, -1};
    int ok_stat = poll_stat_le(base, &first, &last);
    if (rc != 0 || !ok_stat) {
        printf(
            "futex-exits-probe: FAIL %s fresh_wait rc=%zd regs=%ld->%ld/%ld subs=%ld->%ld/%ld\n",
            case_name,
            rc,
            base.regs,
            first.regs,
            last.regs,
            base.subs,
            first.subs,
            last.subs
        );
        return 0;
    }
    return 1;
}

static int finish_case(
    const char *name,
    int case_ok,
    const char *err_detail,
    struct futex_stat base,
    uint32_t *fresh_word
) {
    struct futex_stat first = {-1, -1};
    struct futex_stat last = {-1, -1};
    int stat_ok = poll_stat_le(base, &first, &last);
    if (!case_ok) {
        printf(
            "futex-exits-probe: FAIL %s %s regs=%ld->%ld/%ld subs=%ld->%ld/%ld\n",
            name,
            err_detail,
            base.regs,
            first.regs,
            last.regs,
            base.subs,
            first.subs,
            last.subs
        );
        return 0;
    }
    if (!stat_ok) {
        printf(
            "futex-exits-probe: FAIL %s stat_not_baseline regs=%ld->%ld/%ld subs=%ld->%ld/%ld\n",
            name,
            base.regs,
            first.regs,
            last.regs,
            base.subs,
            first.subs,
            last.subs
        );
        return 0;
    }
    if (!run_fresh_wait(fresh_word, name)) {
        return 0;
    }
    printf(
        "futex-exits-probe: pass %s regs=%ld->%ld subs=%ld->%ld\n",
        name,
        base.regs,
        last.regs,
        base.subs,
        last.subs
    );
    return 1;
}

static int case_woken(uint32_t *word, uint32_t *fresh_word) {
    struct futex_stat base = {-1, -1};
    if (read_futex_stat(&base) != 0) {
        printf("futex-exits-probe: FAIL woken stat_before\n");
        return 0;
    }
    *word = 11;
    struct waker_arg warg;
    warg.word = word;
    atomic_init(&warg.stop, 0);
    pthread_t th;
    int prc = pthread_create(&th, NULL, waker_thread, &warg);
    if (prc != 0) {
        printf("futex-exits-probe: FAIL woken pthread_create=%d\n", prc);
        return 0;
    }
    struct timespec dl = mono_after_ms(FRESH_DEADLINE_MS);
    ssize_t rc = (ssize_t)redox_futex_wait_v0(word, 11, &dl);
    atomic_store(&warg.stop, 1);
    pthread_join(th, NULL);
    char detail[64];
    snprintf(detail, sizeof(detail), "rc=%zd", rc);
    return finish_case("woken", rc == 0, detail, base, fresh_word);
}

static int case_etimedout(uint32_t *word, uint32_t *fresh_word) {
    struct futex_stat base = {-1, -1};
    if (read_futex_stat(&base) != 0) {
        printf("futex-exits-probe: FAIL etimedout stat_before\n");
        return 0;
    }
    *word = 22;
    struct timespec dl = mono_after_ms(TIMEOUT_DEADLINE_MS);
    ssize_t rc = (ssize_t)redox_futex_wait_v0(word, 22, &dl);
    char detail[64];
    snprintf(detail, sizeof(detail), "rc=%zd", rc);
    return finish_case("etimedout", rc == -ETIMEDOUT, detail, base, fresh_word);
}

static void *signal_thread(void *raw) {
    struct signal_arg *arg = (struct signal_arg *)raw;
    for (int i = 0; i < WAKE_POLL_STEPS; i++) {
        if (atomic_load(&arg->ready)) {
            break;
        }
        sleep_ms(WAKE_STEP_MS);
    }
    sleep_ms(20);
    for (int i = 0; i < SIGNAL_POLL_STEPS; i++) {
        if (atomic_load(&arg->stop)) {
            return NULL;
        }
        pthread_kill(arg->target, SIGUSR1);
        sleep_ms(SIGNAL_STEP_MS);
    }
    return NULL;
}

static int case_eintr(uint32_t *word, uint32_t *fresh_word) {
    struct futex_stat base = {-1, -1};
    if (read_futex_stat(&base) != 0) {
        printf("futex-exits-probe: FAIL eintr stat_before\n");
        return 0;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sigusr1;
    sa.sa_flags = 0;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR1, &sa, NULL) != 0) {
        printf("futex-exits-probe: FAIL eintr sigaction=%d\n", errno);
        return 0;
    }
    atomic_store(&sigusr1_seen, 0);
    *word = 33;
    struct signal_arg sarg;
    sarg.target = pthread_self();
    atomic_init(&sarg.ready, 0);
    atomic_init(&sarg.stop, 0);
    pthread_t th;
    int prc = pthread_create(&th, NULL, signal_thread, &sarg);
    if (prc != 0) {
        printf("futex-exits-probe: FAIL eintr pthread_create=%d\n", prc);
        return 0;
    }
    struct timespec dl = mono_after_ms(FRESH_DEADLINE_MS);
    atomic_store(&sarg.ready, 1);
    ssize_t rc = (ssize_t)redox_futex_wait_v0(word, 33, &dl);
    atomic_store(&sarg.stop, 1);
    pthread_join(th, NULL);
    int seen = atomic_load(&sigusr1_seen);
    char detail[64];
    snprintf(detail, sizeof(detail), "rc=%zd sigusr1=%d", rc, seen);
    return finish_case("eintr", rc == -EINTR && seen >= 1, detail, base, fresh_word);
}

static int case_sigkill(uint32_t *word, uint32_t *fresh_word) {
    struct futex_stat base = {-1, -1};
    if (read_futex_stat(&base) != 0) {
        printf("futex-exits-probe: FAIL sigkill stat_before\n");
        return 0;
    }
    int pfd[2];
    if (pipe(pfd) != 0) {
        printf("futex-exits-probe: FAIL sigkill pipe=%d\n", errno);
        return 0;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        printf("futex-exits-probe: FAIL sigkill fork=%d\n", errno);
        return 0;
    }
    if (pid == 0) {
        close(pfd[0]);
        *word = 44;
        char b = 1;
        ssize_t wn = write(pfd[1], &b, 1);
        (void)wn;
        close(pfd[1]);
        struct timespec dl = mono_after_ms(SIGKILL_DEADLINE_MS);
        (void)redox_futex_wait_v0(word, 44, &dl);
        _exit(0);
    }
    close(pfd[1]);
    char b = 0;
    ssize_t rn = read(pfd[0], &b, 1);
    close(pfd[0]);
    int entered = 0;
    for (int i = 0; i < POLL_STEPS; i++) {
        struct futex_stat cur = {-1, -1};
        if (read_futex_stat(&cur) == 0 && cur.regs > base.regs && cur.subs > base.subs) {
            entered = 1;
            break;
        }
        sleep_ms(POLL_STEP_MS);
    }
    int krc = kill(pid, SIGKILL);
    int status = 0;
    pid_t wp = waitpid(pid, &status, 0);
    int ok = (rn == 1) && entered && (krc == 0) && (wp == pid) && WIFSIGNALED(status) && (WTERMSIG(status) == SIGKILL);
    char detail[96];
    snprintf(detail, sizeof(detail), "rn=%zd entered=%d krc=%d wp=%d status=0x%x", rn, entered, krc, (int)wp, status);
    return finish_case("sigkill", ok, detail, base, fresh_word);
}

static int case_eagain(uint32_t *word, uint32_t *fresh_word) {
    struct futex_stat base = {-1, -1};
    if (read_futex_stat(&base) != 0) {
        printf("futex-exits-probe: FAIL eagain stat_before\n");
        return 0;
    }
    *word = 55;
    struct timespec dl = mono_after_ms(FRESH_DEADLINE_MS);
    ssize_t rc = (ssize_t)redox_futex_wait_v0(word, 56, &dl);
    char detail[64];
    snprintf(detail, sizeof(detail), "rc=%zd", rc);
    return finish_case("eagain", rc == -EAGAIN, detail, base, fresh_word);
}

static void *enomem_waiter(void *raw) {
    struct enomem_arg *arg = (struct enomem_arg *)raw;
    atomic_fetch_add(&arg->started, 1);
    (void)redox_futex_wait_v0(arg->word, 66, &arg->deadline);
    return NULL;
}

static int case_enomem(uint32_t *word, uint32_t *fresh_word) {
    struct futex_stat base = {-1, -1};
    if (read_futex_stat(&base) != 0) {
        printf("futex-exits-probe: FAIL enomem stat_before\n");
        return 0;
    }
    *word = 66;
    pthread_t *threads = (pthread_t *)calloc(MAX_WAITERS_PER_KEY, sizeof(pthread_t));
    if (!threads) {
        printf("futex-exits-probe: FAIL enomem calloc\n");
        return 0;
    }
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) {
        free(threads);
        printf("futex-exits-probe: FAIL enomem attr_init\n");
        return 0;
    }
    int src = pthread_attr_setstacksize(&attr, WAIT_STACK_BYTES);
    if (src != 0) {
        pthread_attr_destroy(&attr);
        free(threads);
        printf("futex-exits-probe: FAIL enomem setstacksize=%d\n", src);
        return 0;
    }
    struct enomem_arg earg;
    earg.word = word;
    earg.deadline = mono_after_ms(ENOMEM_DEADLINE_MS);
    atomic_init(&earg.started, 0);
    int created = 0;
    int create_err = 0;
    for (int i = 0; i < MAX_WAITERS_PER_KEY; i++) {
        int rc = pthread_create(&threads[i], &attr, enomem_waiter, &earg);
        if (rc != 0) {
            create_err = rc;
            break;
        }
        created = i + 1;
    }
    pthread_attr_destroy(&attr);
    int filled = 0;
    struct futex_stat peak = {-1, -1};
    ssize_t overflow_rc = 0;
    if (created == MAX_WAITERS_PER_KEY) {
        for (int i = 0; i < SETUP_POLL_STEPS; i++) {
            if (read_futex_stat(&peak) == 0 && peak.subs >= base.subs + MAX_WAITERS_PER_KEY) {
                filled = 1;
                break;
            }
            sleep_ms(SETUP_STEP_MS);
        }
        if (filled) {
            struct timespec dl = mono_after_ms(FRESH_DEADLINE_MS);
            overflow_rc = (ssize_t)redox_futex_wait_v0(word, 66, &dl);
        }
    }
    int woken_total = 0;
    for (int i = 0; i < POLL_STEPS && woken_total < created; i++) {
        ssize_t w = (ssize_t)redox_futex_wake_v0(word, (uint32_t)MAX_WAITERS_PER_KEY);
        if (w > 0) {
            woken_total += (int)w;
        }
        if (woken_total < created) {
            sleep_ms(POLL_STEP_MS);
        }
    }
    for (int i = 0; i < created; i++) {
        pthread_join(threads[i], NULL);
    }
    free(threads);
    int ok = (created == MAX_WAITERS_PER_KEY) && filled && (overflow_rc == -ENOMEM);
    char detail[128];
    snprintf(
        detail,
        sizeof(detail),
        "created=%d/%d create_err=%d filled=%d peak_subs=%ld/%ld rc=%zd",
        created,
        MAX_WAITERS_PER_KEY,
        create_err,
        filled,
        peak.subs,
        base.subs + MAX_WAITERS_PER_KEY,
        overflow_rc
    );
    return finish_case("enomem", ok, detail, base, fresh_word);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    uint32_t *words = (uint32_t *)mmap(
        NULL,
        PAGE_BYTES,
        PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS,
        -1,
        0
    );
    if (words == MAP_FAILED) {
        printf("futex-exits-probe: FAIL mmap errno=%d\n", errno);
        return 1;
    }
    int failures = 0;
    if (!case_woken(&words[0], &words[16])) {
        failures++;
    }
    if (!case_etimedout(&words[1], &words[17])) {
        failures++;
    }
    if (!case_eintr(&words[2], &words[18])) {
        failures++;
    }
    if (!case_sigkill(&words[3], &words[19])) {
        failures++;
    }
    if (!case_eagain(&words[4], &words[20])) {
        failures++;
    }
    if (!case_enomem(&words[5], &words[21])) {
        failures++;
    }
    munmap(words, PAGE_BYTES);
    if (failures != 0) {
        printf("futex-exits-probe: FAIL failures=%d\n", failures);
        return 1;
    }
    printf("futex-exits-probe: PASS\n");
    return 0;
}
