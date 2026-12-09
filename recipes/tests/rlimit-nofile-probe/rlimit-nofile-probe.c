#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

enum {
    MAX_OPEN_TEST = 128,
    LIMIT_LOW = 32,
    LIMIT_BELOW_OPEN = 24,
    LIMIT_RUNTIME = 16,
    HIGH_FD = 40,
    UNPRIV_UID = 1000,
    MAGIC_WORKER = 0x524c3238,
    REDOX_DEFAULT_SOFT = 1024,
    REDOX_MAX_FILES = 65536,
};

static _Atomic int usr1_hits = 0;

static void usr1_handler(int sig)
{
    (void)sig;
    atomic_fetch_add_explicit(&usr1_hits, 1, memory_order_relaxed);
}

static void *simple_worker(void *arg)
{
    (void)arg;
    return (void *)(uintptr_t)MAGIC_WORKER;
}

static int run_in_child(int (*fn)(const char *), const char *arg)
{
    pid_t pid = fork();
    int st = 0;
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        int rc = fn(arg);
        fflush(stdout);
        _exit(rc == 0 ? 0 : 1);
    }
    if (waitpid(pid, &st, 0) != pid) {
        return -1;
    }
    if (!WIFEXITED(st)) {
        return -1;
    }
    return WEXITSTATUS(st);
}

static int check_emfile_at_limit(int limit, int *out_opened, int *out_max_fd, int *out_err)
{
    int fds[MAX_OPEN_TEST];
    int n = 0;
    int max_fd = -1;
    int last_err = 0;
    int null_fd = open("/dev/null", O_RDONLY);
    int i;
    int ok = 1;

    if (null_fd < 0) {
        *out_opened = 0;
        *out_max_fd = -1;
        *out_err = errno;
        return 0;
    }
    fds[n++] = null_fd;
    max_fd = null_fd;

    for (i = 0; i < MAX_OPEN_TEST - 1; i++) {
        int fd = dup(null_fd);
        if (fd < 0) {
            last_err = errno;
            break;
        }
        fds[n++] = fd;
        if (fd > max_fd) {
            max_fd = fd;
        }
    }

    if (last_err != EMFILE || max_fd >= limit) {
        ok = 0;
    } else {
        int p[2] = {-1, -1};
        int o_rc = open("/dev/null", O_RDONLY);
        int o_err = (o_rc < 0) ? errno : 0;
        int p_rc = pipe(p);
        int p_err = (p_rc < 0) ? errno : 0;
        if (o_rc >= 0) {
            close(o_rc);
        }
        if (p_rc == 0) {
            close(p[0]);
            close(p[1]);
        }
        if (o_rc != -1 || o_err != EMFILE || p_rc != -1 || p_err != EMFILE) {
            ok = 0;
        }
    }

    for (i = 0; i < n; i++) {
        close(fds[i]);
    }
    *out_opened = n;
    *out_max_fd = max_fd;
    *out_err = last_err;
    return ok;
}

static int child_check_exec(int expected_limit)
{
    struct rlimit rl;
    long sc;
    int opened = 0, max_fd = -1, err = 0;
    pthread_t th;
    void *ret = NULL;

    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
        return 1;
    }
    sc = sysconf(_SC_OPEN_MAX);
    if ((int)rl.rlim_cur != expected_limit || (int)rl.rlim_max != expected_limit) {
        return 2;
    }
    if (sc != (long)expected_limit) {
        return 3;
    }
    if (!check_emfile_at_limit(expected_limit, &opened, &max_fd, &err)) {
        return 4;
    }
    if (pthread_create(&th, NULL, simple_worker, NULL) != 0) {
        return 5;
    }
    if (pthread_join(th, &ret) != 0 || (uintptr_t)ret != (uintptr_t)MAGIC_WORKER) {
        return 6;
    }
    return 0;
}

static int test_row1(const char *label)
{
    struct rlimit rl;
    long sc;
    int ok;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
        printf("FAIL %s_row1_initial_sysconf getrlimit_err=%d\n", label, errno);
        return 1;
    }
    sc = sysconf(_SC_OPEN_MAX);
#ifdef __redox__
    ok = (rl.rlim_cur == REDOX_DEFAULT_SOFT && rl.rlim_max == REDOX_MAX_FILES &&
          sc == REDOX_DEFAULT_SOFT);
#else
    ok = (rl.rlim_cur > 0 && rl.rlim_cur <= rl.rlim_max && rl.rlim_cur != RLIM_INFINITY &&
          sc == (long)rl.rlim_cur);
#endif
    printf(
        "%s %s_row1_initial_sysconf cur=%llu max=%llu sc=%ld\n",
        ok ? "PASS" : "FAIL",
        label,
        (unsigned long long)rl.rlim_cur,
        (unsigned long long)rl.rlim_max,
        sc
    );
    return ok ? 0 : 1;
}

static int test_row2(const char *label)
{
    struct rlimit orig, rl, got;
    long sc_low, sc_up;
    int opened = 0, max_fd = -1, err = 0;
    int emfile_ok = 0;
    int ok = 1;

    if (getrlimit(RLIMIT_NOFILE, &orig) != 0) {
        printf("FAIL %s_row2_lower_emfile getrlimit_err=%d\n", label, errno);
        return 1;
    }
    rl.rlim_cur = LIMIT_LOW;
    rl.rlim_max = orig.rlim_max;
    if (rl.rlim_max < rl.rlim_cur) {
        rl.rlim_max = rl.rlim_cur;
    }
    if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
        printf("FAIL %s_row2_lower_emfile setrlimit_err=%d\n", label, errno);
        return 1;
    }
    sc_low = sysconf(_SC_OPEN_MAX);
    if (getrlimit(RLIMIT_NOFILE, &got) != 0 || got.rlim_cur != LIMIT_LOW || sc_low != LIMIT_LOW) {
        ok = 0;
    }
    emfile_ok = check_emfile_at_limit(LIMIT_LOW, &opened, &max_fd, &err);
    if (!emfile_ok) {
        ok = 0;
    }

    rl.rlim_cur = LIMIT_LOW * 2;
    if (rl.rlim_cur > got.rlim_max) {
        rl.rlim_cur = got.rlim_max;
    }
    rl.rlim_max = got.rlim_max;
    if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
        ok = 0;
    }
    sc_up = sysconf(_SC_OPEN_MAX);
    if (sc_up != (long)rl.rlim_cur) {
        ok = 0;
    }

    printf(
        "%s %s_row2_lower_emfile sc_low=%ld opened=%d max_fd=%d err=%d sc_up=%ld\n",
        ok ? "PASS" : "FAIL",
        label,
        sc_low,
        opened,
        max_fd,
        err,
        sc_up
    );
    return ok ? 0 : 1;
}

static int test_row3(const char *label)
{
    struct rlimit orig, rl;
    int null_fd;
    int d32, d32_err, d100, d100_err;
    int f32, f32_err, fc32, fc32_err;
    int f20, fc25, fc25_flags;
    int fill[16];
    int filled = 0;
    int ffull, ffull_err;
    int i;
    int ok = 1;

    if (getrlimit(RLIMIT_NOFILE, &orig) != 0) {
        return 1;
    }
    rl.rlim_cur = LIMIT_LOW;
    rl.rlim_max = orig.rlim_max;
    if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
        return 1;
    }
    null_fd = open("/dev/null", O_RDONLY);
    if (null_fd < 0) {
        return 1;
    }

    d32 = dup2(null_fd, LIMIT_LOW);
    d32_err = (d32 < 0) ? errno : 0;
    if (d32 >= 0) {
        close(d32);
    }

    d100 = dup2(null_fd, 100);
    d100_err = (d100 < 0) ? errno : 0;
    if (d100 >= 0) {
        close(d100);
    }

    f32 = fcntl(null_fd, F_DUPFD, LIMIT_LOW);
    f32_err = (f32 < 0) ? errno : 0;
    if (f32 >= 0) {
        close(f32);
    }

    fc32 = fcntl(null_fd, F_DUPFD_CLOEXEC, LIMIT_LOW);
    fc32_err = (fc32 < 0) ? errno : 0;
    if (fc32 >= 0) {
        close(fc32);
    }

    f20 = fcntl(null_fd, F_DUPFD, 20);
    fc25 = fcntl(null_fd, F_DUPFD_CLOEXEC, 25);
    fc25_flags = (fc25 >= 0) ? fcntl(fc25, F_GETFD) : -1;

    for (i = 20; i < LIMIT_LOW; i++) {
        if (i == f20 || i == fc25) {
            continue;
        }
        int r = dup2(null_fd, i);
        if (r >= 0) {
            fill[filled++] = r;
        }
    }
    ffull = fcntl(null_fd, F_DUPFD, 20);
    ffull_err = (ffull < 0) ? errno : 0;
    if (ffull >= 0) {
        close(ffull);
    }

    for (i = 0; i < filled; i++) {
        close(fill[i]);
    }
    if (f20 >= 0) {
        close(f20);
    }
    if (fc25 >= 0) {
        close(fc25);
    }
    close(null_fd);

    if (d32 != -1 || d32_err != EBADF || d100 != -1 || d100_err != EBADF ||
        f32 != -1 || f32_err != EINVAL || fc32 != -1 || fc32_err != EINVAL ||
        f20 != 20 || fc25 != 25 || (fc25_flags & FD_CLOEXEC) == 0 ||
        ffull != -1 || ffull_err != EMFILE) {
        ok = 0;
    }

    printf(
        "%s %s_row3_dup2_fdupfd d32=%d/%d d100=%d/%d f32=%d/%d fc32=%d/%d f20=%d fc25=%d/%d ffull=%d/%d\n",
        ok ? "PASS" : "FAIL",
        label,
        d32, d32_err,
        d100, d100_err,
        f32, f32_err,
        fc32, fc32_err,
        f20, fc25, fc25_flags,
        ffull, ffull_err
    );
    return ok ? 0 : 1;
}

static int test_row4(const char *label)
{
    struct rlimit orig, rl;
    int null_fd, hi_fd;
    char buf[4];
    ssize_t r_after;
    int d_over, d_over_err;
    int d_same, d_same_err;
    int opened = 0, max_fd = -1, err = 0;
    int emfile_ok;
    int ok = 1;

    if (getrlimit(RLIMIT_NOFILE, &orig) != 0) {
        return 1;
    }
    null_fd = open("/dev/null", O_RDONLY);
    if (null_fd < 0) {
        return 1;
    }
    hi_fd = dup2(null_fd, HIGH_FD);
    if (hi_fd != HIGH_FD) {
        close(null_fd);
        printf("FAIL %s_row4_lower_below_open dup2_setup=%d err=%d\n", label, hi_fd, errno);
        return 1;
    }

    rl.rlim_cur = LIMIT_BELOW_OPEN;
    rl.rlim_max = orig.rlim_max;
    if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
        close(hi_fd);
        close(null_fd);
        return 1;
    }

    r_after = read(hi_fd, buf, sizeof(buf));
    d_over = dup2(null_fd, hi_fd);
    d_over_err = (d_over < 0) ? errno : 0;
    d_same = dup2(hi_fd, hi_fd);
    d_same_err = (d_same < 0) ? errno : 0;
    emfile_ok = check_emfile_at_limit(LIMIT_BELOW_OPEN, &opened, &max_fd, &err);

    if (r_after != 0 || d_over != -1 || d_over_err != EBADF ||
        d_same != hi_fd || !emfile_ok || fcntl(hi_fd, F_GETFD) < 0) {
        ok = 0;
    }

    close(hi_fd);
    close(null_fd);

    printf(
        "%s %s_row4_lower_below_open r_after=%ld d_over=%d/%d d_same=%d/%d emfile=%d max_fd=%d err=%d\n",
        ok ? "PASS" : "FAIL",
        label,
        (long)r_after,
        d_over, d_over_err,
        d_same, d_same_err,
        emfile_ok,
        max_fd,
        err
    );
    return ok ? 0 : 1;
}

static int test_row5(const char *label)
{
    struct rlimit rl, got;
    int bad_rc, bad_err;
    int lower_rc, raise_rc, raise_err, sub_rc, up_rc;
    int ok = 1;

    if (getuid() == 0 && geteuid() == 0) {
        if (setgid(UNPRIV_UID) != 0 || setuid(UNPRIV_UID) != 0) {
            printf("FAIL %s_row5_setrlimit_rules setuid_err=%d\n", label, errno);
            return 1;
        }
    }

    rl.rlim_cur = 40;
    rl.rlim_max = 20;
    bad_rc = setrlimit(RLIMIT_NOFILE, &rl);
    bad_err = (bad_rc < 0) ? errno : 0;

    rl.rlim_cur = LIMIT_LOW;
    rl.rlim_max = LIMIT_LOW;
    lower_rc = setrlimit(RLIMIT_NOFILE, &rl);

    rl.rlim_cur = LIMIT_LOW;
    rl.rlim_max = LIMIT_LOW + 16;
    raise_rc = setrlimit(RLIMIT_NOFILE, &rl);
    raise_err = (raise_rc < 0) ? errno : 0;

    rl.rlim_cur = LIMIT_RUNTIME;
    rl.rlim_max = LIMIT_LOW;
    sub_rc = setrlimit(RLIMIT_NOFILE, &rl);

    rl.rlim_cur = LIMIT_LOW;
    rl.rlim_max = LIMIT_LOW;
    up_rc = setrlimit(RLIMIT_NOFILE, &rl);

    if (getrlimit(RLIMIT_NOFILE, &got) != 0) {
        ok = 0;
    }

    if (bad_rc != -1 || bad_err != EINVAL || lower_rc != 0 ||
        raise_rc != -1 || raise_err != EPERM || sub_rc != 0 || up_rc != 0 ||
        got.rlim_cur != LIMIT_LOW || got.rlim_max != LIMIT_LOW) {
        ok = 0;
    }

    printf(
        "%s %s_row5_setrlimit_rules bad=%d/%d lower=%d raise=%d/%d sub=%d up=%d cur=%llu max=%llu\n",
        ok ? "PASS" : "FAIL",
        label,
        bad_rc, bad_err,
        lower_rc,
        raise_rc, raise_err,
        sub_rc, up_rc,
        (unsigned long long)got.rlim_cur,
        (unsigned long long)got.rlim_max
    );
    return ok ? 0 : 1;
}

static const char *g_self_path = NULL;

static int test_row6(const char *label)
{
    struct rlimit rl;
    pthread_t th;
    void *ret = NULL;
    struct sigaction sa;
    int thr_ok = 0, sig_ok = 0, fork_rc = -1, exec_rc = -1, spawn_rc = -1;
    int fails = 0;

    rl.rlim_cur = LIMIT_RUNTIME;
    rl.rlim_max = LIMIT_RUNTIME;
    if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
        printf("FAIL %s_row6a_runtime_at_16 setrlimit_err=%d\n", label, errno);
        printf("FAIL %s_row6b_fork_inherit_16 setrlimit_err=%d\n", label, errno);
        printf("FAIL %s_row6c_exec_inherit_16 setrlimit_err=%d\n", label, errno);
        printf("FAIL %s_row6d_spawn_inherit_16 setrlimit_err=%d\n", label, errno);
        return 1;
    }

    if (pthread_create(&th, NULL, simple_worker, NULL) == 0 &&
        pthread_join(th, &ret) == 0 && (uintptr_t)ret == (uintptr_t)MAGIC_WORKER) {
        thr_ok = 1;
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = usr1_handler;
    sigemptyset(&sa.sa_mask);
    atomic_store_explicit(&usr1_hits, 0, memory_order_release);
    if (sigaction(SIGUSR1, &sa, NULL) == 0 && raise(SIGUSR1) == 0 &&
        atomic_load_explicit(&usr1_hits, memory_order_acquire) == 1) {
        sig_ok = 1;
    }
    if (!thr_ok || !sig_ok) {
        fails++;
    }
    printf(
        "%s %s_row6a_runtime_at_16 thr=%d sig=%d\n",
        (thr_ok && sig_ok) ? "PASS" : "FAIL",
        label,
        thr_ok,
        sig_ok
    );

    {
        pid_t p = fork();
        if (p == 0) {
            _exit(child_check_exec(LIMIT_RUNTIME));
        }
        if (p > 0) {
            int st = 0;
            if (waitpid(p, &st, 0) == p && WIFEXITED(st)) {
                fork_rc = WEXITSTATUS(st);
            }
        }
    }
    if (fork_rc != 0) {
        fails++;
    }
    printf("%s %s_row6b_fork_inherit_16 rc=%d\n", fork_rc == 0 ? "PASS" : "FAIL", label, fork_rc);

    {
        pid_t p = fork();
        if (p == 0) {
            char *argv[] = {(char *)g_self_path, "--child-check", "16", NULL};
            execv(g_self_path, argv);
            _exit(127);
        }
        if (p > 0) {
            int st = 0;
            if (waitpid(p, &st, 0) == p && WIFEXITED(st)) {
                exec_rc = WEXITSTATUS(st);
            }
        }
    }
    if (exec_rc != 0) {
        fails++;
    }
    printf("%s %s_row6c_exec_inherit_16 rc=%d\n", exec_rc == 0 ? "PASS" : "FAIL", label, exec_rc);

    {
        pid_t p = -1;
        char *argv[] = {(char *)g_self_path, "--child-check", "16", NULL};
        int src = posix_spawn(&p, g_self_path, NULL, NULL, argv, environ);
        if (src == 0 && p > 0) {
            int st = 0;
            if (waitpid(p, &st, 0) == p && WIFEXITED(st)) {
                spawn_rc = WEXITSTATUS(st);
            }
        }
    }
    if (spawn_rc != 0) {
        fails++;
    }
    printf(
        "%s %s_row6d_spawn_inherit_16 rc=%d\n",
        spawn_rc == 0 ? "PASS" : "FAIL",
        label,
        spawn_rc
    );

    return fails == 0 ? 0 : 1;
}

static int test_row7(const char *label)
{
    struct rlimit rl, got;
    int low_rc, up_rc, inf_rc;
    long sc;
    int ok = 1;

    rl.rlim_cur = LIMIT_LOW;
    rl.rlim_max = LIMIT_LOW;
    low_rc = setrlimit(RLIMIT_NOFILE, &rl);

    rl.rlim_cur = LIMIT_LOW * 2;
    rl.rlim_max = LIMIT_LOW * 2;
    up_rc = setrlimit(RLIMIT_NOFILE, &rl);

    rl.rlim_cur = RLIM_INFINITY;
    rl.rlim_max = RLIM_INFINITY;
    inf_rc = setrlimit(RLIMIT_NOFILE, &rl);

    memset(&got, 0, sizeof(got));
    if (getrlimit(RLIMIT_NOFILE, &got) != 0) {
        ok = 0;
    }
    sc = sysconf(_SC_OPEN_MAX);

    if (low_rc != 0 || up_rc != 0 || inf_rc != 0 ||
        got.rlim_cur != REDOX_MAX_FILES || got.rlim_max != REDOX_MAX_FILES ||
        sc != REDOX_MAX_FILES) {
        ok = 0;
    }

    printf(
        "%s %s_row7_root_raise_clamp low=%d up=%d inf=%d cur=%llu max=%llu sc=%ld\n",
        ok ? "PASS" : "FAIL",
        label,
        low_rc,
        up_rc,
        inf_rc,
        (unsigned long long)got.rlim_cur,
        (unsigned long long)got.rlim_max,
        sc
    );
    return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
    const char *label;
    int fails = 0;

    g_self_path = argv[0];
    setvbuf(stdout, NULL, _IOLBF, 0);

    if (argc == 3 && strcmp(argv[1], "--child-check") == 0) {
        int expected = atoi(argv[2]);
        return child_check_exec(expected);
    }

    label = (argc >= 2) ? argv[1] : "run";

    if (run_in_child(test_row1, label) != 0) {
        fails++;
    }
    if (run_in_child(test_row2, label) != 0) {
        fails++;
    }
    if (run_in_child(test_row3, label) != 0) {
        fails++;
    }
    if (run_in_child(test_row4, label) != 0) {
        fails++;
    }
    if (run_in_child(test_row5, label) != 0) {
        fails++;
    }
    if (run_in_child(test_row6, label) != 0) {
        fails++;
    }
    if (geteuid() == 0 && run_in_child(test_row7, label) != 0) {
        fails++;
    }

    return fails == 0 ? 0 : 1;
}
