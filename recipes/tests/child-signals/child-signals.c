#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_sig_ticks = 0;

static void sig_handler(int sig) {
    (void)sig;
    g_sig_ticks++;
}

static double mono_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return -1.0;
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static int install_handler(int sig, int *out_err) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sig_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    errno = 0;
    int rc = sigaction(sig, &sa, NULL);
    if (out_err) *out_err = (rc == 0) ? 0 : errno;
    return rc;
}

static void spin_until(double max_ms, int stop_ticks) {
    double end = mono_ms() + (stop_ticks > 0 ? 10.0 * max_ms : max_ms);
    volatile uint64_t sink = 0;
    while (mono_ms() < end) {
        if (stop_ticks > 0 && g_sig_ticks >= stop_ticks) break;
        for (int i = 0; i < 1000; i++) sink += (uint64_t)i;
    }
    (void)sink;
}

static int wait_child_limit(pid_t pid, double limit_ms, int *out_status, int *out_timed_out) {
    double end = mono_ms() + 10.0 * limit_ms;
    *out_timed_out = 0;
    *out_status = 0;
    while (1) {
        int st = 0;
        pid_t w = waitpid(pid, &st, WNOHANG);
        if (w == pid) {
            *out_status = st;
            return 0;
        }
        if (w < 0 && errno != EINTR) return -1;
        if (mono_ms() >= end) {
            *out_timed_out = 1;
            kill(pid, SIGKILL);
            while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
            *out_status = st;
            return 0;
        }
        struct timespec req = {0, 2000000};
        nanosleep(&req, NULL);
    }
}

static int read_all_limit(int fd, void *buf, size_t n, double limit_ms) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    double end = mono_ms() + limit_ms;
    while (got < n && mono_ms() < end) {
        ssize_t r = read(fd, p + got, n - got);
        if (r > 0) {
            got += (size_t)r;
        } else if (r == 0) {
            break;
        } else if (errno != EINTR) {
            break;
        }
    }
    return got == n ? 0 : -1;
}

static int write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < n) {
        ssize_t w = write(fd, p + sent, n - sent);
        if (w > 0) {
            sent += (size_t)w;
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else {
            return -1;
        }
    }
    return 0;
}

static int case_sigterm_default(void) {
    int ready[2];
    if (pipe(ready) != 0) {
        printf("child-signals: FAIL sigterm-default pipe_err=%d\n", errno);
        return 1;
    }
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        int e = errno;
        close(ready[0]);
        close(ready[1]);
        printf("child-signals: FAIL sigterm-default fork_err=%d\n", e);
        return 1;
    }
    if (pid == 0) {
        close(ready[0]);
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = SIG_DFL;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGTERM, &sa, NULL);
        char c = 'R';
        (void)write_all(ready[1], &c, 1);
        close(ready[1]);
        spin_until(15000.0, 0);
        _exit(77);
    }
    close(ready[1]);
    char c = 0;
    int r_rc = read_all_limit(ready[0], &c, 1, 1000.0);
    close(ready[0]);
    errno = 0;
    int k_rc = kill(pid, SIGTERM);
    int k_err = (k_rc == 0) ? 0 : errno;
    int st = 0, to = 0;
    wait_child_limit(pid, 2000.0, &st, &to);
    int sig_ok = (!to && WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM);
    if (r_rc == 0 && k_rc == 0 && sig_ok) {
        printf("child-signals: pass sigterm-default kill=0/0 termsig=%d\n", WTERMSIG(st));
        return 0;
    }
    printf("child-signals: FAIL sigterm-default r=%d kill=%d/%d to=%d status=0x%x\n",
           r_rc, k_rc, k_err, to, st);
    return 1;
}

static int case_sigterm_handler(void) {
    int ready[2], res[2];
    if (pipe(ready) != 0 || pipe(res) != 0) {
        printf("child-signals: FAIL sigterm-handler pipe_err=%d\n", errno);
        return 1;
    }
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        printf("child-signals: FAIL sigterm-handler fork_err=%d\n", errno);
        return 1;
    }
    if (pid == 0) {
        close(ready[0]);
        close(res[0]);
        g_sig_ticks = 0;
        int sa_err = 0;
        int sa_rc = install_handler(SIGTERM, &sa_err);
        char c = 'R';
        (void)write_all(ready[1], &c, 1);
        close(ready[1]);
        spin_until(1000.0, 1);
        int out[3] = {sa_rc, sa_err, (int)g_sig_ticks};
        (void)write_all(res[1], out, sizeof(out));
        close(res[1]);
        _exit(g_sig_ticks >= 1 ? 0 : 1);
    }
    close(ready[1]);
    close(res[1]);
    char c = 0;
    int r_rc = read_all_limit(ready[0], &c, 1, 1000.0);
    close(ready[0]);
    errno = 0;
    int k_rc = kill(pid, SIGTERM);
    int k_err = (k_rc == 0) ? 0 : errno;
    int st = 0, to = 0;
    wait_child_limit(pid, 2000.0, &st, &to);
    int out[3] = {-1, 0, 0};
    int p_rc = read_all_limit(res[0], out, sizeof(out), 200.0);
    close(res[0]);
    if (r_rc == 0 && k_rc == 0 && p_rc == 0 && !to && WIFEXITED(st) && WEXITSTATUS(st) == 0 && out[2] >= 1) {
        printf("child-signals: pass sigterm-handler kill=0/0 ticks=%d\n", out[2]);
        return 0;
    }
    printf("child-signals: FAIL sigterm-handler r=%d kill=%d/%d sa=%d/%d ticks=%d to=%d status=0x%x\n",
           r_rc, k_rc, k_err, out[0], out[1], out[2], to, st);
    return 1;
}

static int case_timer_create(void) {
    int res[2];
    if (pipe(res) != 0) {
        printf("child-signals: FAIL timer-create pipe_err=%d\n", errno);
        return 1;
    }
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        printf("child-signals: FAIL timer-create fork_err=%d\n", errno);
        return 1;
    }
    if (pid == 0) {
        close(res[0]);
        g_sig_ticks = 0;
        int sa_err = 0;
        int sa_rc = install_handler(SIGALRM, &sa_err);
        struct sigevent sev;
        memset(&sev, 0, sizeof(sev));
        sev.sigev_notify = SIGEV_SIGNAL;
        sev.sigev_signo = SIGALRM;
        timer_t tid = 0;
        errno = 0;
        int tc_rc = timer_create(CLOCK_MONOTONIC, &sev, &tid);
        int tc_err = (tc_rc == 0) ? 0 : errno;
        struct itimerspec its = {{0, 1000000}, {0, 1000000}};
        int ts_rc = -2, ts_err = 0;
        if (tc_rc == 0) {
            errno = 0;
            ts_rc = timer_settime(tid, 0, &its, NULL);
            ts_err = (ts_rc == 0) ? 0 : errno;
        }
        spin_until(400.0, 3);
        int ticks = (int)g_sig_ticks;
        int td_rc = -2, td_err = 0;
        if (tc_rc == 0) {
            errno = 0;
            td_rc = timer_delete(tid);
            td_err = (td_rc == 0) ? 0 : errno;
        }
        int out[9] = {sa_rc, sa_err, tc_rc, tc_err, ts_rc, ts_err, td_rc, td_err, ticks};
        (void)write_all(res[1], out, sizeof(out));
        close(res[1]);
        _exit(tc_rc == 0 && ts_rc == 0 && td_rc == 0 && ticks >= 1 ? 0 : 1);
    }
    close(res[1]);
    int st = 0, to = 0;
    wait_child_limit(pid, 2500.0, &st, &to);
    int out[9] = {-1, 0, -1, 0, -1, 0, -1, 0, 0};
    int p_rc = read_all_limit(res[0], out, sizeof(out), 200.0);
    close(res[0]);
    if (p_rc == 0 && !to && WIFEXITED(st) && WEXITSTATUS(st) == 0 && out[8] >= 1) {
        printf("child-signals: pass timer-create tc=0/0 ts=0/0 td=0/0 ticks=%d\n", out[8]);
        return 0;
    }
    printf("child-signals: FAIL timer-create tc=%d/%d ts=%d/%d td=%d/%d ticks=%d to=%d status=0x%x\n",
           out[2], out[3], out[4], out[5], out[6], out[7], out[8], to, st);
    return 1;
}

static int case_alarm(void) {
    int res[2];
    if (pipe(res) != 0) {
        printf("child-signals: FAIL alarm pipe_err=%d\n", errno);
        return 1;
    }
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        printf("child-signals: FAIL alarm fork_err=%d\n", errno);
        return 1;
    }
    if (pid == 0) {
        close(res[0]);
        g_sig_ticks = 0;
        int sa_err = 0;
        int sa_rc = install_handler(SIGALRM, &sa_err);
        unsigned int a1 = alarm(1);
        spin_until(2000.0, 1);
        int ticks = (int)g_sig_ticks;
        unsigned int a0 = alarm(0);
        int out[5] = {sa_rc, sa_err, (int)a1, (int)a0, ticks};
        (void)write_all(res[1], out, sizeof(out));
        close(res[1]);
        _exit(ticks >= 1 ? 0 : 1);
    }
    close(res[1]);
    int st = 0, to = 0;
    wait_child_limit(pid, 3500.0, &st, &to);
    int out[5] = {-1, 0, -1, -1, 0};
    int p_rc = read_all_limit(res[0], out, sizeof(out), 200.0);
    close(res[0]);
    if (p_rc == 0 && !to && WIFEXITED(st) && WEXITSTATUS(st) == 0 && out[4] >= 1) {
        printf("child-signals: pass alarm a1=%d a0=%d ticks=%d\n", out[2], out[3], out[4]);
        return 0;
    }
    printf("child-signals: FAIL alarm a1=%d a0=%d ticks=%d to=%d status=0x%x\n",
           out[2], out[3], out[4], to, st);
    return 1;
}

struct sq_arg {
    pid_t pid;
    int mask_rc;
    int sq_rc;
    int sq_err;
};

static void *sq_thread(void *vp) {
    struct sq_arg *a = (struct sq_arg *)vp;
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGALRM);
    a->mask_rc = pthread_sigmask(SIG_BLOCK, &mask, NULL);
    union sigval sv;
    sv.sival_int = 7;
    errno = 0;
    a->sq_rc = sigqueue(a->pid, SIGALRM, sv);
    a->sq_err = (a->sq_rc == 0) ? 0 : errno;
    return NULL;
}

static int case_thread_sigqueue(void) {
    int res[2];
    if (pipe(res) != 0) {
        printf("child-signals: FAIL thread-sigqueue pipe_err=%d\n", errno);
        return 1;
    }
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        printf("child-signals: FAIL thread-sigqueue fork_err=%d\n", errno);
        return 1;
    }
    if (pid == 0) {
        close(res[0]);
        g_sig_ticks = 0;
        int sa_err = 0;
        int sa_rc = install_handler(SIGALRM, &sa_err);
        struct sq_arg a = {getpid(), -2, -2, 0};
        pthread_t th;
        int ptc_rc = pthread_create(&th, NULL, sq_thread, &a);
        int ptj_rc = (ptc_rc == 0) ? pthread_join(th, NULL) : -2;
        spin_until(300.0, 1);
        int out[7] = {sa_rc, sa_err, ptc_rc, ptj_rc, a.sq_rc, a.sq_err, (int)g_sig_ticks};
        (void)write_all(res[1], out, sizeof(out));
        close(res[1]);
        _exit(ptc_rc == 0 && ptj_rc == 0 && a.sq_rc == 0 && g_sig_ticks >= 1 ? 0 : 1);
    }
    close(res[1]);
    int st = 0, to = 0;
    wait_child_limit(pid, 2500.0, &st, &to);
    int out[7] = {-1, 0, -1, -1, -1, 0, 0};
    int p_rc = read_all_limit(res[0], out, sizeof(out), 200.0);
    close(res[0]);
    if (p_rc == 0 && !to && WIFEXITED(st) && WEXITSTATUS(st) == 0 && out[6] >= 1) {
        printf("child-signals: pass thread-sigqueue ptc=0 ptj=0 sq=0/0 ticks=%d\n", out[6]);
        return 0;
    }
    printf("child-signals: FAIL thread-sigqueue ptc=%d ptj=%d sq=%d/%d ticks=%d to=%d status=0x%x\n",
           out[2], out[3], out[4], out[5], out[6], to, st);
    return 1;
}

static int case_prefork_timer(void) {
    int res[2];
    if (pipe(res) != 0) {
        printf("child-signals: FAIL prefork-timer pipe_err=%d\n", errno);
        return 1;
    }
    int sa_err = 0;
    install_handler(SIGALRM, &sa_err);
    g_sig_ticks = 0;
    struct sigevent sev;
    memset(&sev, 0, sizeof(sev));
    sev.sigev_notify = SIGEV_SIGNAL;
    sev.sigev_signo = SIGALRM;
    timer_t pre_tid = 0;
    errno = 0;
    int ptc_rc = timer_create(CLOCK_MONOTONIC, &sev, &pre_tid);
    int ptc_err = (ptc_rc == 0) ? 0 : errno;
    if (ptc_rc != 0) {
        close(res[0]);
        close(res[1]);
        printf("child-signals: FAIL prefork-timer pre_tc=%d/%d\n", ptc_rc, ptc_err);
        return 1;
    }
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        timer_delete(pre_tid);
        printf("child-signals: FAIL prefork-timer fork_err=%d\n", errno);
        return 1;
    }
    if (pid == 0) {
        close(res[0]);
        struct itimerspec cur;
        memset(&cur, 0, sizeof(cur));
        errno = 0;
        int tg_rc = timer_gettime(pre_tid, &cur);
        int tg_err = (tg_rc == 0) ? 0 : errno;
        struct itimerspec its = {{0, 1000000}, {0, 1000000}};
        errno = 0;
        int ts_rc = timer_settime(pre_tid, 0, &its, NULL);
        int ts_err = (ts_rc == 0) ? 0 : errno;
        if (ts_rc == 0) spin_until(150.0, 0);
        errno = 0;
        int td_rc = timer_delete(pre_tid);
        int td_err = (td_rc == 0) ? 0 : errno;
        int out[6] = {tg_rc, tg_err, ts_rc, ts_err, td_rc, td_err};
        (void)write_all(res[1], out, sizeof(out));
        close(res[1]);
        int ok = (tg_rc == -1 && tg_err == EINVAL && ts_rc == -1 && ts_err == EINVAL && td_rc == -1 && td_err == EINVAL);
        _exit(ok ? 0 : 1);
    }
    close(res[1]);
    int st = 0, to = 0;
    wait_child_limit(pid, 2500.0, &st, &to);
    int stray = (int)g_sig_ticks;
    timer_delete(pre_tid);
    int out[6] = {0, 0, 0, 0, 0, 0};
    int p_rc = read_all_limit(res[0], out, sizeof(out), 200.0);
    close(res[0]);
    if (p_rc == 0 && !to && WIFEXITED(st) && WEXITSTATUS(st) == 0 && stray == 0) {
        printf("child-signals: pass prefork-timer tg=-1/%d ts=-1/%d td=-1/%d stray=0\n",
               out[1], out[3], out[5]);
        return 0;
    }
    printf("child-signals: FAIL prefork-timer tg=%d/%d ts=%d/%d td=%d/%d stray=%d to=%d status=0x%x\n",
           out[0], out[1], out[2], out[3], out[4], out[5], stray, to, st);
    return 1;
}

static int case_grandchild(void) {
    int res[2];
    if (pipe(res) != 0) {
        printf("child-signals: FAIL grandchild pipe_err=%d\n", errno);
        return 1;
    }
    fflush(stdout);
    pid_t cpid = fork();
    if (cpid < 0) {
        printf("child-signals: FAIL grandchild fork_err=%d\n", errno);
        return 1;
    }
    if (cpid == 0) {
        close(res[0]);
        int ready[2], gres[2];
        if (pipe(ready) != 0 || pipe(gres) != 0) _exit(2);
        pid_t gpid = fork();
        if (gpid < 0) _exit(3);
        if (gpid == 0) {
            close(res[1]);
            close(ready[0]);
            close(gres[0]);
            g_sig_ticks = 0;
            install_handler(SIGUSR1, NULL);
            char c = 'R';
            (void)write_all(ready[1], &c, 1);
            close(ready[1]);
            spin_until(1000.0, 1);
            int gt = (int)g_sig_ticks;
            (void)write_all(gres[1], &gt, sizeof(gt));
            close(gres[1]);
            _exit(gt >= 1 ? 0 : 1);
        }
        close(ready[1]);
        close(gres[1]);
        char c = 0;
        int r_rc = read_all_limit(ready[0], &c, 1, 1000.0);
        close(ready[0]);
        errno = 0;
        int k_rc = kill(gpid, SIGUSR1);
        int k_err = (k_rc == 0) ? 0 : errno;
        int gst = 0, gto = 0;
        wait_child_limit(gpid, 2000.0, &gst, &gto);
        int gt = 0;
        (void)read_all_limit(gres[0], &gt, sizeof(gt), 200.0);
        close(gres[0]);
        int out[5] = {r_rc, k_rc, k_err, gt, gto};
        (void)write_all(res[1], out, sizeof(out));
        close(res[1]);
        _exit(r_rc == 0 && k_rc == 0 && !gto && WIFEXITED(gst) && WEXITSTATUS(gst) == 0 && gt >= 1 ? 0 : 1);
    }
    close(res[1]);
    int st = 0, to = 0;
    wait_child_limit(cpid, 3000.0, &st, &to);
    int out[5] = {-1, -1, 0, 0, 0};
    int p_rc = read_all_limit(res[0], out, sizeof(out), 200.0);
    close(res[0]);
    if (p_rc == 0 && !to && WIFEXITED(st) && WEXITSTATUS(st) == 0 && out[3] >= 1) {
        printf("child-signals: pass grandchild kill=0/0 ticks=%d\n", out[3]);
        return 0;
    }
    printf("child-signals: FAIL grandchild r=%d kill=%d/%d ticks=%d gto=%d to=%d status=0x%x\n",
           out[0], out[1], out[2], out[3], out[4], to, st);
    return 1;
}

static pid_t g_owner;
static volatile sig_atomic_t g_foreign_alarms = 0;

static void owner_alarm_handler(int sig) {
    (void)sig;
    if (getpid() != g_owner) g_foreign_alarms++;
}

static int case_fifty_forks(void) {
    int ok = 0;
    double deadline = mono_ms() + 60000.0;
    int attempted = 0;
    g_owner = getpid();
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = owner_alarm_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    struct sigevent sev;
    memset(&sev, 0, sizeof(sev));
    sev.sigev_notify = SIGEV_SIGNAL;
    sev.sigev_signo = SIGALRM;
    struct itimerspec its = {{0, 1000000}, {0, 1000000}};
    timer_t tid = 0;
    if (sigaction(SIGALRM, &sa, NULL) != 0 || timer_create(CLOCK_MONOTONIC, &sev, &tid) != 0 ||
        timer_settime(tid, 0, &its, NULL) != 0) {
        printf("child-signals: FAIL fifty-forks timer_err=%d\n", errno);
        return 1;
    }
    for (int i = 0; i < 50; i++) {
        if (mono_ms() >= deadline) break;
        attempted++;
        int ready[2];
        if (pipe(ready) != 0) break;
        fflush(stdout);
        pid_t pid = fork();
        if (pid < 0) {
            close(ready[0]);
            close(ready[1]);
            break;
        }
        if (pid == 0) {
            close(ready[0]);
            g_sig_ticks = 0;
            install_handler(SIGUSR1, NULL);
            char c = 'R';
            (void)write_all(ready[1], &c, 1);
            close(ready[1]);
            spin_until(250.0, 1);
            _exit(g_sig_ticks >= 1 && g_foreign_alarms == 0 ? 0 : 1);
        }
        close(ready[1]);
        char c = 0;
        int r_rc = read_all_limit(ready[0], &c, 1, 500.0);
        close(ready[0]);
        int k_rc = (r_rc == 0) ? kill(pid, SIGUSR1) : -1;
        int st = 0, to = 0;
        wait_child_limit(pid, 1000.0, &st, &to);
        if (r_rc != 0 || k_rc != 0 || to || !WIFEXITED(st) || WEXITSTATUS(st) != 0) break;
        ok++;
    }
    timer_delete(tid);
    if (ok == 50) {
        printf("child-signals: pass fifty-forks ok=50/50\n");
        return 0;
    }
    printf("child-signals: FAIL fifty-forks ok=%d/%d attempted=%d\n", ok, 50, attempted);
    return 1;
}

static int case_pending_empty(void) {
    int res[2];
    if (pipe(res) != 0) {
        printf("child-signals: FAIL pending-empty pipe_err=%d\n", errno);
        return 1;
    }
    install_handler(SIGUSR1, NULL);
    install_handler(SIGRTMIN, NULL);
    g_sig_ticks = 0;
    sigset_t both, old, pend;
    sigemptyset(&both);
    sigaddset(&both, SIGUSR1);
    sigaddset(&both, SIGRTMIN);
    sigprocmask(SIG_BLOCK, &both, &old);
    union sigval sv;
    sv.sival_int = 7;
    int k_rc = kill(getpid(), SIGUSR1);
    int q_rc = sigqueue(getpid(), SIGRTMIN, sv);
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        printf("child-signals: FAIL pending-empty fork_err=%d\n", errno);
        return 1;
    }
    if (pid == 0) {
        close(res[0]);
        sigemptyset(&pend);
        sigpending(&pend);
        int seen = sigismember(&pend, SIGUSR1) + 2 * sigismember(&pend, SIGRTMIN);
        (void)write_all(res[1], &seen, sizeof(seen));
        close(res[1]);
        sigprocmask(SIG_SETMASK, &old, NULL);
        spin_until(100.0, 0);
        _exit(seen == 0 && g_sig_ticks == 0 ? 0 : 1);
    }
    close(res[1]);
    int st = 0, to = 0;
    wait_child_limit(pid, 500.0, &st, &to);
    int seen = -1;
    (void)read_all_limit(res[0], &seen, sizeof(seen), 200.0);
    close(res[0]);
    int early = (int)g_sig_ticks;
    sigprocmask(SIG_SETMASK, &old, NULL);
    spin_until(1000.0, 2);
    int own = (int)g_sig_ticks;
    if (k_rc == 0 && q_rc == 0 && seen == 0 && !to && WIFEXITED(st) && WEXITSTATUS(st) == 0 && early == 0 && own == 2) {
        printf("child-signals: pass pending-empty child=0 parent=2\n");
        return 0;
    }
    printf("child-signals: FAIL pending-empty kill=%d sq=%d child=%d parent=%d/%d to=%d status=0x%x\n",
           k_rc, q_rc, seen, early, own, to, st);
    return 1;
}

static int case_prefork_alarm(void) {
    install_handler(SIGALRM, NULL);
    g_sig_ticks = 0;
    alarm(2);
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        printf("child-signals: FAIL prefork-alarm fork_err=%d\n", errno);
        return 1;
    }
    if (pid == 0) _exit((int)alarm(0));
    int st = 0, to = 0;
    wait_child_limit(pid, 1000.0, &st, &to);
    spin_until(1000.0, 1);
    int ticks = (int)g_sig_ticks;
    if (!to && WIFEXITED(st) && WEXITSTATUS(st) == 0 && ticks == 1) {
        printf("child-signals: pass prefork-alarm child=0 parent=1\n");
        return 0;
    }
    printf("child-signals: FAIL prefork-alarm parent=%d to=%d status=0x%x\n", ticks, to, st);
    return 1;
}

static timer_t g_first_timer;
static volatile sig_atomic_t g_replaced = 0;

static void count_callback(union sigval sv) {
    (void)sv;
    g_sig_ticks++;
}

static int start_callback_timer(void (*fn)(union sigval), timer_t *tid) {
    struct sigevent sev;
    memset(&sev, 0, sizeof(sev));
    sev.sigev_notify = SIGEV_THREAD;
    sev.sigev_notify_function = fn;
    struct itimerspec its = {{0, 20000000}, {0, 20000000}};
    if (timer_create(CLOCK_MONOTONIC, &sev, tid) != 0) return -1;
    return timer_settime(*tid, 0, &its, NULL);
}

static void replace_callback(union sigval sv) {
    (void)sv;
    if (g_replaced) return;
    g_replaced = 1;
    pid_t pid = fork();
    if (pid == 0) _exit(0);
    while (pid > 0 && waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
    timer_t next;
    if (pid < 0 || timer_delete(g_first_timer) != 0 || start_callback_timer(count_callback, &next) != 0) _exit(3);
}

static int case_timer_callback(void) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        printf("child-signals: FAIL timer-callback fork_err=%d\n", errno);
        return 1;
    }
    if (pid == 0) {
        g_sig_ticks = 0;
        if (start_callback_timer(replace_callback, &g_first_timer) != 0) _exit(2);
        spin_until(1000.0, 5);
        _exit(g_sig_ticks >= 5 ? 0 : 1);
    }
    int st = 0, to = 0;
    wait_child_limit(pid, 2000.0, &st, &to);
    if (!to && WIFEXITED(st) && WEXITSTATUS(st) == 0) {
        printf("child-signals: pass timer-callback\n");
        return 0;
    }
    printf("child-signals: FAIL timer-callback to=%d status=0x%x\n", to, st);
    return 1;
}

int main(void) {
    int failed = 0;
    failed += case_sigterm_default();
    failed += case_sigterm_handler();
    failed += case_timer_create();
    failed += case_alarm();
    failed += case_thread_sigqueue();
    failed += case_prefork_timer();
    failed += case_grandchild();
    failed += case_fifty_forks();
    failed += case_pending_empty();
    failed += case_prefork_alarm();
    failed += case_timer_callback();
    if (failed == 0) {
        printf("child-signals: PASS\n");
        return 0;
    }
    printf("child-signals: FAIL failed=%d\n", failed);
    return 1;
}
