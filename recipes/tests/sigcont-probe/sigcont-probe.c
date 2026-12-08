#define _GNU_SOURCE
#include <signal.h>
#include <stddef.h>

static int exec_readback_helper(void) {
    struct sigaction sa_cont;
    struct sigaction sa_winch;
    int cont_code = 0;
    int winch_code = 0;

    if (sigaction(SIGCONT, NULL, &sa_cont) != 0) {
        return 91;
    }
    if (sigaction(SIGWINCH, NULL, &sa_winch) != 0) {
        return 92;
    }
    if (sa_cont.sa_handler == SIG_DFL) {
        cont_code = 1;
    } else if (sa_cont.sa_handler == SIG_IGN) {
        cont_code = 2;
    } else {
        cont_code = 3;
    }
    if (sa_winch.sa_handler == SIG_DFL) {
        winch_code = 1;
    } else if (sa_winch.sa_handler == SIG_IGN) {
        winch_code = 2;
    } else {
        winch_code = 3;
    }
    return cont_code * 10 + winch_code;
}

static int initial_readback_check(void) {
    static const int sigs[4] = {SIGCONT, SIGWINCH, SIGCHLD, SIGURG};
    int i;
    for (i = 0; i < 4; i++) {
        struct sigaction sa;
        if (sigaction(sigs[i], NULL, &sa) != 0) {
            return 10 + i;
        }
        if (sa.sa_handler != SIG_DFL) {
            return 20 + i;
        }
    }
    return 0;
}

#ifdef SIGCONT_EXEC_HELPER_ONLY

#include <string.h>

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "--initial") == 0) {
        return initial_readback_check();
    }
    return exec_readback_helper();
}

#else

#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum {
    MAX_ROUNDS = 32,
    STRESS_ROUNDS = 200,
    STRESS_TIMEOUT_MS = 20,
    STRESS_SEND_PERIOD_MS = 10,
    STRESS_SIBLING_POLL_MS = 50,
    STRAY_ROUNDS = 40,
    DEFAULT_TIMEOUT_MS = 1000,
    SIG_DELAY_MS = 250,
    USR1_AFTER_CONT_MS = 350,
    STOP_DELAY_MS = 200,
    CONT_AFTER_STOP_MS = 200,
    USR1_AFTER_STOP_CONT_MS = 300,
    WATCHDOG_MS = 1200,
    MAX_PIPE_POLL_LOOPS = 64,
    MAX_WAIT_LOOPS = 120
};

static volatile sig_atomic_t g_handler_calls = 0;
static volatile sig_atomic_t g_last_sig = 0;

static void handler_fn(int sig) {
    g_handler_calls++;
    g_last_sig = sig;
}

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void sleep_ms(int ms) {
    struct timespec req;
    struct timespec rem;
    int i;
    req.tv_sec = ms / 1000;
    req.tv_nsec = (long)(ms % 1000) * 1000000L;
    for (i = 0; i < MAX_WAIT_LOOPS; i++) {
        rem.tv_sec = 0;
        rem.tv_nsec = 0;
        if (nanosleep(&req, &rem) == 0) {
            return;
        }
        if (errno != EINTR) {
            return;
        }
        req = rem;
    }
}

static const char *err_name(int e) {
    switch (e) {
        case 0: return "OK";
        case EINTR: return "EINTR";
        case EAGAIN: return "EAGAIN";
        case ETIMEDOUT: return "ETIMEDOUT";
        default: return "OTHER";
    }
}

static void set_sig_disp(int sig, void (*fn)(int), int flags) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = fn;
    sa.sa_flags = flags;
    if (sigaction(sig, &sa, NULL) != 0) {
        _exit(90);
    }
}

typedef struct {
    int rc;
    int err;
    int h;
    int last_sig;
    int extra;
    double elapsed_ms;
} probe_result_t;

static int read_exact(int fd, void *buf, size_t len) {
    unsigned char *p = (unsigned char *)buf;
    size_t got = 0;
    int tries = 0;
    while (got < len && tries < MAX_WAIT_LOOPS) {
        ssize_t n = read(fd, p + got, len - got);
        if (n > 0) {
            got += (size_t)n;
        } else if (n == 0) {
            return -1;
        } else if (errno == EINTR) {
            tries++;
        } else {
            return -1;
        }
    }
    return got == len ? 0 : -1;
}

static int write_exact(int fd, const void *buf, size_t len) {
    const unsigned char *p = (const unsigned char *)buf;
    size_t sent = 0;
    int tries = 0;
    while (sent < len && tries < MAX_WAIT_LOOPS) {
        ssize_t n = write(fd, p + sent, len - sent);
        if (n > 0) {
            sent += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            tries++;
        } else {
            return -1;
        }
    }
    return sent == len ? 0 : -1;
}

static int wait_child_bounded(pid_t pid, int timeout_ms, int *status_out) {
    int elapsed = 0;
    while (elapsed < timeout_ms) {
        int st = 0;
        pid_t w = waitpid(pid, &st, WNOHANG);
        if (w == pid) {
            if (status_out) {
                *status_out = st;
            }
            return 0;
        }
        sleep_ms(20);
        elapsed += 20;
    }
    kill(pid, SIGKILL);
    waitpid(pid, status_out, 0);
    return -1;
}

typedef void (*child_op_fn)(int timeout_ms, int sig, int disp_mode, probe_result_t *res);

static void op_recv(int timeout_ms, int sig, int disp_mode, probe_result_t *res) {
    int s;
    struct sockaddr_in sa;
    struct timeval tv;
    char buf[64];
    double t0;

    if (disp_mode == 1) {
        set_sig_disp(sig, handler_fn, 0);
    } else if (disp_mode == 2) {
        set_sig_disp(sig, handler_fn, SA_RESTART);
    }

    s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        res->rc = -2;
        res->err = errno;
        return;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    if (bind(s, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        res->rc = -3;
        res->err = errno;
        close(s);
        return;
    }
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    if (setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) {
        res->rc = -4;
        res->err = errno;
        close(s);
        return;
    }
    t0 = now_ms();
    errno = 0;
    res->rc = (int)recv(s, buf, sizeof(buf), 0);
    res->err = res->rc < 0 ? errno : 0;
    res->elapsed_ms = now_ms() - t0;
    res->h = (int)g_handler_calls;
    res->last_sig = (int)g_last_sig;
    close(s);
}

static void op_pipe_read(int timeout_ms, int sig, int disp_mode, probe_result_t *res) {
    int pfd[2];
    pid_t w;
    char buf[16];
    double t0;

    (void)sig;
    (void)disp_mode;
    if (pipe(pfd) != 0) {
        res->rc = -2;
        res->err = errno;
        return;
    }
    w = fork();
    if (w == 0) {
        close(pfd[0]);
        sleep_ms(timeout_ms);
        close(pfd[1]);
        _exit(0);
    }
    close(pfd[1]);
    t0 = now_ms();
    errno = 0;
    res->rc = (int)read(pfd[0], buf, sizeof(buf));
    res->err = res->rc < 0 ? errno : 0;
    res->elapsed_ms = now_ms() - t0;
    res->h = (int)g_handler_calls;
    res->last_sig = (int)g_last_sig;
    close(pfd[0]);
    wait_child_bounded(w, timeout_ms + 1000, NULL);
}

static void op_poll(int timeout_ms, int sig, int disp_mode, probe_result_t *res) {
    int pfd[2];
    struct pollfd fds;
    double t0;

    if (disp_mode == 1) {
        set_sig_disp(sig, handler_fn, 0);
    } else if (disp_mode == 2) {
        set_sig_disp(sig, handler_fn, SA_RESTART);
    }
    if (pipe(pfd) != 0) {
        res->rc = -2;
        res->err = errno;
        return;
    }
    fds.fd = pfd[0];
    fds.events = POLLIN;
    fds.revents = 0;
    t0 = now_ms();
    errno = 0;
    res->rc = poll(&fds, 1, timeout_ms);
    res->err = res->rc < 0 ? errno : 0;
    res->elapsed_ms = now_ms() - t0;
    res->h = (int)g_handler_calls;
    res->last_sig = (int)g_last_sig;
    close(pfd[0]);
    close(pfd[1]);
}

static void op_epoll_wait(int timeout_ms, int sig, int disp_mode, probe_result_t *res) {
    int pfd[2];
    int ep;
    struct epoll_event ev;
    struct epoll_event out;
    double t0;

    (void)sig;
    (void)disp_mode;
    if (pipe(pfd) != 0) {
        res->rc = -2;
        res->err = errno;
        return;
    }
    ep = epoll_create1(0);
    if (ep < 0) {
        res->rc = -3;
        res->err = errno;
        close(pfd[0]);
        close(pfd[1]);
        return;
    }
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.fd = pfd[0];
    epoll_ctl(ep, EPOLL_CTL_ADD, pfd[0], &ev);
    t0 = now_ms();
    errno = 0;
    res->rc = epoll_wait(ep, &out, 1, timeout_ms);
    res->err = res->rc < 0 ? errno : 0;
    res->elapsed_ms = now_ms() - t0;
    res->h = (int)g_handler_calls;
    res->last_sig = (int)g_last_sig;
    close(ep);
    close(pfd[0]);
    close(pfd[1]);
}

static void op_nanosleep(int timeout_ms, int sig, int disp_mode, probe_result_t *res) {
    struct timespec req;
    struct timespec rem;
    double t0;

    (void)sig;
    (void)disp_mode;
    req.tv_sec = timeout_ms / 1000;
    req.tv_nsec = (long)(timeout_ms % 1000) * 1000000L;
    rem.tv_sec = 0;
    rem.tv_nsec = 0;
    t0 = now_ms();
    errno = 0;
    res->rc = nanosleep(&req, &rem);
    res->err = res->rc < 0 ? errno : 0;
    res->elapsed_ms = now_ms() - t0;
    res->h = (int)g_handler_calls;
    res->last_sig = (int)g_last_sig;
}

static void op_pause(int timeout_ms, int sig, int disp_mode, probe_result_t *res) {
    double t0;

    (void)timeout_ms;
    (void)sig;
    (void)disp_mode;
    set_sig_disp(SIGUSR1, handler_fn, 0);
    t0 = now_ms();
    errno = 0;
    res->rc = pause();
    res->err = res->rc < 0 ? errno : 0;
    res->elapsed_ms = now_ms() - t0;
    res->h = (int)g_handler_calls;
    res->last_sig = (int)g_last_sig;
}

static void op_sigsuspend(int timeout_ms, int sig, int disp_mode, probe_result_t *res) {
    sigset_t mask;
    double t0;

    (void)timeout_ms;
    (void)sig;
    (void)disp_mode;
    set_sig_disp(SIGUSR1, handler_fn, 0);
    sigemptyset(&mask);
    t0 = now_ms();
    errno = 0;
    res->rc = sigsuspend(&mask);
    res->err = res->rc < 0 ? errno : 0;
    res->elapsed_ms = now_ms() - t0;
    res->h = (int)g_handler_calls;
    res->last_sig = (int)g_last_sig;
}

static void op_sigtimedwait(int timeout_ms, int sig, int disp_mode, probe_result_t *res) {
    sigset_t set;
    struct timespec ts;
    siginfo_t info;
    double t0;

    if (disp_mode == 3) {
        set_sig_disp(sig, SIG_IGN, 0);
    }
    sigemptyset(&set);
    sigaddset(&set, sig);
    sigprocmask(SIG_BLOCK, &set, NULL);
    ts.tv_sec = timeout_ms / 1000;
    ts.tv_nsec = (long)(timeout_ms % 1000) * 1000000L;
    t0 = now_ms();
    errno = 0;
    res->rc = sigtimedwait(&set, &info, &ts);
    res->err = res->rc < 0 ? errno : 0;
    res->elapsed_ms = now_ms() - t0;
    res->h = (int)g_handler_calls;
    res->last_sig = (int)g_last_sig;
}

static void op_sigwait(int timeout_ms, int sig, int disp_mode, probe_result_t *res) {
    sigset_t set;
    int got = 0;
    double t0;

    (void)timeout_ms;
    (void)disp_mode;
    sigemptyset(&set);
    sigaddset(&set, sig);
    sigprocmask(SIG_BLOCK, &set, NULL);
    t0 = now_ms();
    errno = 0;
    res->err = sigwait(&set, &got);
    res->rc = res->err == 0 ? got : -1;
    res->elapsed_ms = now_ms() - t0;
    res->h = (int)g_handler_calls;
    res->last_sig = (int)g_last_sig;
}

static void op_sigwaitinfo(int timeout_ms, int sig, int disp_mode, probe_result_t *res) {
    sigset_t set;
    siginfo_t info;
    double t0;

    (void)timeout_ms;
    (void)disp_mode;
    sigemptyset(&set);
    sigaddset(&set, sig);
    sigprocmask(SIG_BLOCK, &set, NULL);
    t0 = now_ms();
    errno = 0;
    res->rc = sigwaitinfo(&set, &info);
    res->err = res->rc < 0 ? errno : 0;
    res->elapsed_ms = now_ms() - t0;
    res->h = (int)g_handler_calls;
    res->last_sig = (int)g_last_sig;
}

static void op_sigpending(int timeout_ms, int sig, int disp_mode, probe_result_t *res) {
    sigset_t set;
    sigset_t pend;
    double t0;

    (void)timeout_ms;
    (void)disp_mode;
    sigemptyset(&set);
    sigaddset(&set, sig);
    sigprocmask(SIG_BLOCK, &set, NULL);
    t0 = now_ms();
    sleep_ms(SIG_DELAY_MS + 150);
    sigemptyset(&pend);
    res->rc = sigpending(&pend);
    res->err = res->rc < 0 ? errno : 0;
    res->extra = sigismember(&pend, sig) == 1 ? 1 : 0;
    res->elapsed_ms = now_ms() - t0;
    res->h = (int)g_handler_calls;
    res->last_sig = (int)g_last_sig;
}

enum {
    SEND_SINGLE = 0,
    SEND_STOP_CONT = 1,
    SEND_CONT_THEN_USR1 = 2,
    SEND_STOP_CONT_THEN_USR1 = 3
};

static int run_forked_case(
    child_op_fn fn,
    int timeout_ms,
    int sig,
    int disp_mode,
    int send_mode,
    int bounded_watchdog,
    probe_result_t *out
) {
    int pfd[2];
    pid_t pid;
    int st = 0;
    int killed_wd = 0;

    memset(out, 0, sizeof(*out));
    if (pipe(pfd) != 0) {
        return -1;
    }
    pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        probe_result_t r;
        memset(&r, 0, sizeof(r));
        close(pfd[0]);
        fn(timeout_ms, sig, disp_mode, &r);
        (void)write_exact(pfd[1], &r, sizeof(r));
        close(pfd[1]);
        _exit(0);
    }
    close(pfd[1]);

    if (send_mode == SEND_SINGLE) {
        sleep_ms(SIG_DELAY_MS);
        kill(pid, sig);
    } else if (send_mode == SEND_STOP_CONT) {
        sleep_ms(STOP_DELAY_MS);
        kill(pid, SIGSTOP);
        sleep_ms(CONT_AFTER_STOP_MS);
        kill(pid, SIGCONT);
    } else if (send_mode == SEND_CONT_THEN_USR1) {
        sleep_ms(SIG_DELAY_MS);
        kill(pid, SIGCONT);
        sleep_ms(USR1_AFTER_CONT_MS);
        kill(pid, SIGUSR1);
    } else if (send_mode == SEND_STOP_CONT_THEN_USR1) {
        sleep_ms(STOP_DELAY_MS);
        kill(pid, SIGSTOP);
        sleep_ms(CONT_AFTER_STOP_MS);
        kill(pid, SIGCONT);
        sleep_ms(USR1_AFTER_STOP_CONT_MS);
        kill(pid, SIGUSR1);
    }

    if (wait_child_bounded(pid, bounded_watchdog ? WATCHDOG_MS : timeout_ms + 3000, &st) != 0) {
        killed_wd = 1;
    }
    if (killed_wd || read_exact(pfd[0], out, sizeof(*out)) != 0) {
        out->rc = -99;
        out->err = ETIMEDOUT;
        out->elapsed_ms = (double)(bounded_watchdog ? WATCHDOG_MS : timeout_ms + 3000);
    }
    close(pfd[0]);
    return killed_wd ? -1 : 0;
}

static int run_repeated(
    const char *name,
    int gated,
    int rounds,
    child_op_fn fn,
    int timeout_ms,
    int sig,
    int disp_mode,
    int send_mode,
    int bounded_watchdog,
    int (*check_fn)(const probe_result_t *r)
) {
    int i;
    int passed = 0;
    int eintr_cnt = 0;
    int wd_cnt = 0;
    double min_ms = 1e9;
    double max_ms = 0.0;
    probe_result_t sample;

    memset(&sample, 0, sizeof(sample));
    if (rounds > MAX_ROUNDS) {
        rounds = MAX_ROUNDS;
    }
    for (i = 0; i < rounds; i++) {
        probe_result_t r;
        int wrc = run_forked_case(fn, timeout_ms, sig, disp_mode, send_mode, bounded_watchdog, &r);
        if (i == 0) {
            sample = r;
        }
        if (wrc != 0) {
            wd_cnt++;
        }
        if (r.err == EINTR) {
            eintr_cnt++;
        }
        if (r.elapsed_ms < min_ms) {
            min_ms = r.elapsed_ms;
        }
        if (r.elapsed_ms > max_ms) {
            max_ms = r.elapsed_ms;
        }
        if (check_fn(&r)) {
            passed++;
        }
    }
    if (rounds == 0) {
        min_ms = 0.0;
    }
    printf(
        "SIGCONT-CASE {\"name\":\"%s\",\"gated\":%s,\"rounds\":%d,\"passed\":%d,"
        "\"eintr\":%d,\"watchdog\":%d,\"sample_rc\":%d,\"sample_err\":\"%s\","
        "\"sample_h\":%d,\"sample_last_sig\":%d,\"sample_extra\":%d,"
        "\"min_ms\":%.1f,\"max_ms\":%.1f,\"ok\":%s}\n",
        name,
        gated ? "true" : "false",
        rounds,
        passed,
        eintr_cnt,
        wd_cnt,
        sample.rc,
        err_name(sample.err),
        sample.h,
        sample.last_sig,
        sample.extra,
        min_ms,
        max_ms,
        passed == rounds ? "true" : "false"
    );
    fflush(stdout);
    return (passed == rounds) ? 1 : 0;
}

static int chk_recv_timeout(const probe_result_t *r) {
    return r->rc == -1 && (r->err == EAGAIN || r->err == ETIMEDOUT) && r->h == 0 && r->elapsed_ms >= 750.0;
}

static int chk_pipe_eof(const probe_result_t *r) {
    return r->rc == 0 && r->err == 0 && r->h == 0 && r->elapsed_ms >= 750.0;
}

static int chk_poll_timeout(const probe_result_t *r) {
    return r->rc == 0 && r->err == 0 && r->h == 0 && r->elapsed_ms >= 750.0;
}

static int chk_nanosleep_ok(const probe_result_t *r) {
    return r->rc == 0 && r->err == 0 && r->h == 0 && r->elapsed_ms >= 750.0;
}

static int chk_pause_usr1(const probe_result_t *r) {
    return r->rc == -1 && r->err == EINTR && r->h == 1 && r->last_sig == SIGUSR1 && r->elapsed_ms >= 450.0;
}

static int chk_handled_eintr_cont(const probe_result_t *r) {
    return r->rc == -1 && r->err == EINTR && r->h == 1 && r->last_sig == SIGCONT && r->elapsed_ms < 750.0;
}

static int chk_handled_restart_cont(const probe_result_t *r) {
    return r->h == 1 && r->last_sig == SIGCONT;
}

static int chk_handled_eintr_usr1(const probe_result_t *r) {
    return r->rc == -1 && r->err == EINTR && r->h == 1 && r->last_sig == SIGUSR1 && r->elapsed_ms < 750.0;
}

static int chk_handled_restart_usr1(const probe_result_t *r) {
    return r->h == 1 && r->last_sig == SIGUSR1;
}

static int chk_sigwait_cont(const probe_result_t *r) {
    return r->rc == SIGCONT && r->err == 0;
}

static int chk_sigwait_chld(const probe_result_t *r) {
    return r->rc == SIGCHLD && r->err == 0;
}

static int chk_sigwait_winch(const probe_result_t *r) {
    return r->rc == SIGWINCH && r->err == 0;
}

static int chk_sigpending_yes(const probe_result_t *r) {
    return r->rc == 0 && r->extra == 1;
}

static int run_wcontinued_case(void) {
    int i;
    int passed = 0;
    for (i = 0; i < 3; i++) {
        pid_t c = fork();
        if (c == 0) {
            sleep_ms(5000);
            _exit(0);
        }
        sleep_ms(120);
        kill(c, SIGSTOP);
        int st1 = 0;
        pid_t w1 = waitpid(c, &st1, WUNTRACED);
        kill(c, SIGCONT);
        int st2 = 0;
        pid_t w2 = waitpid(c, &st2, WCONTINUED);
        kill(c, SIGKILL);
        waitpid(c, NULL, 0);
        if (w1 == c && WIFSTOPPED(st1) && w2 == c && WIFCONTINUED(st2)) {
            passed++;
        }
    }
    printf(
        "SIGCONT-CASE {\"name\":\"wcontinued\",\"gated\":true,\"rounds\":3,\"passed\":%d,\"ok\":%s}\n",
        passed,
        passed == 3 ? "true" : "false"
    );
    fflush(stdout);
    return passed == 3 ? 1 : 0;
}

static int run_sigaction_dfl_discard(void) {
    int pfd[2];
    int ok = 0;
    pid_t c;
    int buf[3] = {0, 0, 0};

    if (pipe(pfd) != 0) {
        return 0;
    }
    c = fork();
    if (c == 0) {
        sigset_t set;
        sigset_t pend1;
        sigset_t pend2;
        close(pfd[0]);
        set_sig_disp(SIGCONT, handler_fn, 0);
        sigemptyset(&set);
        sigaddset(&set, SIGCONT);
        sigprocmask(SIG_BLOCK, &set, NULL);
        kill(getpid(), SIGCONT);
        sigemptyset(&pend1);
        sigpending(&pend1);
        buf[0] = sigismember(&pend1, SIGCONT) == 1 ? 1 : 0;
        set_sig_disp(SIGCONT, SIG_DFL, 0);
        sigemptyset(&pend2);
        sigpending(&pend2);
        buf[1] = sigismember(&pend2, SIGCONT) == 1 ? 1 : 0;
        sigprocmask(SIG_UNBLOCK, &set, NULL);
        buf[2] = (int)g_handler_calls;
        (void)write_exact(pfd[1], buf, sizeof(buf));
        close(pfd[1]);
        _exit(0);
    }
    close(pfd[1]);
    if (wait_child_bounded(c, 3000, NULL) == 0 && read_exact(pfd[0], buf, sizeof(buf)) == 0) {
        ok = (buf[0] == 1 && buf[1] == 0 && buf[2] == 0) ? 1 : 0;
    }
    close(pfd[0]);
    printf(
        "SIGCONT-CASE {\"name\":\"sigaction_dfl_discard_sigcont\",\"gated\":true,"
        "\"pending_before\":%d,\"pending_after\":%d,\"handler_calls\":%d,\"ok\":%s}\n",
        buf[0],
        buf[1],
        buf[2],
        ok ? "true" : "false"
    );
    fflush(stdout);
    return ok;
}

static int run_stopped_resumes_case(void) {
    int r;
    int passed = 0;
    for (r = 0; r < 3; r++) {
        int rdy[2];
        int go[2];
        int done[2];
        pid_t c;
        if (pipe(rdy) != 0) {
            continue;
        }
        if (pipe(go) != 0) {
            close(rdy[0]);
            close(rdy[1]);
            continue;
        }
        if (pipe(done) != 0) {
            close(rdy[0]);
            close(rdy[1]);
            close(go[0]);
            close(go[1]);
            continue;
        }
        c = fork();
        if (c == 0) {
            char ch = 'R';
            char gb = 0;
            int tries;
            close(rdy[0]);
            close(go[1]);
            close(done[0]);
            (void)write(rdy[1], &ch, 1);
            close(rdy[1]);
            for (tries = 0; tries < MAX_PIPE_POLL_LOOPS; tries++) {
                ssize_t n = read(go[0], &gb, 1);
                if (n == 1) {
                    break;
                }
                if (n < 0 && errno == EINTR) {
                    continue;
                }
                _exit(2);
            }
            close(go[0]);
            if (gb != 'G') {
                _exit(3);
            }
            ch = 'X';
            if (write(done[1], &ch, 1) != 1) {
                _exit(4);
            }
            close(done[1]);
            _exit(0);
        }
        close(rdy[1]);
        close(go[0]);
        close(done[1]);

        char rb = 0;
        int got_rdy = 0;
        int stopped = 0;
        int continued = 0;
        int got_done = 0;
        int exited_zero = 0;
        struct pollfd pfd;
        int i;

        pfd.fd = rdy[0];
        pfd.events = POLLIN;
        pfd.revents = 0;
        if (poll(&pfd, 1, 1000) > 0 && read(rdy[0], &rb, 1) == 1 && rb == 'R') {
            got_rdy = 1;
        }
        close(rdy[0]);

        if (got_rdy) {
            kill(c, SIGSTOP);
            for (i = 0; i < MAX_WAIT_LOOPS; i++) {
                int st = 0;
                pid_t wp = waitpid(c, &st, WNOHANG | WUNTRACED);
                if (wp == c && WIFSTOPPED(st)) {
                    stopped = 1;
                    break;
                }
                sleep_ms(10);
            }
        }

        if (stopped) {
            kill(c, SIGCONT);
            for (i = 0; i < MAX_WAIT_LOOPS; i++) {
                int st = 0;
                pid_t wp = waitpid(c, &st, WNOHANG | WCONTINUED);
                if (wp == c && WIFCONTINUED(st)) {
                    continued = 1;
                    break;
                }
                sleep_ms(10);
            }
        }

        if (continued) {
            char gb = 'G';
            char db = 0;
            (void)write(go[1], &gb, 1);
            close(go[1]);
            go[1] = -1;
            pfd.fd = done[0];
            pfd.events = POLLIN;
            pfd.revents = 0;
            if (poll(&pfd, 1, 1000) > 0 && read(done[0], &db, 1) == 1 && db == 'X') {
                got_done = 1;
            }
            for (i = 0; i < MAX_WAIT_LOOPS; i++) {
                int st = 0;
                pid_t wp = waitpid(c, &st, WNOHANG);
                if (wp == c && WIFEXITED(st)) {
                    if (WEXITSTATUS(st) == 0) {
                        exited_zero = 1;
                    }
                    break;
                }
                sleep_ms(10);
            }
        }

        if (go[1] >= 0) {
            close(go[1]);
        }
        close(done[0]);
        if (!exited_zero) {
            kill(c, SIGKILL);
            waitpid(c, NULL, 0);
        }
        if (stopped && continued && got_done && exited_zero) {
            passed++;
        }
    }
    int ok = (passed == 3) ? 1 : 0;
    printf(
        "SIGCONT-CASE {\"name\":\"stopped_resumes\",\"gated\":true,\"rounds\":3,\"passed\":%d,\"ok\":%s}\n",
        passed,
        ok ? "true" : "false"
    );
    fflush(stdout);
    return ok;
}

static int run_initial_readback_case(int dyn_rc, const char *static_helper) {
    pid_t c = fork();
    int st = 0;
    int static_rc = -1;
    if (c == 0) {
        char *argv_exec[3];
        argv_exec[0] = (char *)static_helper;
        argv_exec[1] = "--initial";
        argv_exec[2] = NULL;
        execvp(static_helper, argv_exec);
        _exit(99);
    }
    if (wait_child_bounded(c, 3000, &st) == 0 && WIFEXITED(st)) {
        static_rc = WEXITSTATUS(st);
    }
    int dyn_ok = (dyn_rc == 0) ? 1 : 0;
    int static_ok = (static_rc == 0) ? 1 : 0;
    int ok = (dyn_ok && static_ok) ? 1 : 0;
    printf(
        "SIGCONT-CASE {\"name\":\"initial_readback\",\"gated\":true,"
        "\"dynamic_rc\":%d,\"static_rc\":%d,\"dynamic_ok\":%s,\"static_ok\":%s,\"ok\":%s}\n",
        dyn_rc,
        static_rc,
        dyn_ok ? "true" : "false",
        static_ok ? "true" : "false",
        ok ? "true" : "false"
    );
    fflush(stdout);
    return ok;
}

static int run_sigaction_readback_case(void) {
    pid_t c = fork();
    int st = 0;
    int code = -1;
    if (c == 0) {
        int r_dfl = 0;
        int r_ign = 0;
        int r_hdl = 0;
        int r_back = 0;
        struct sigaction sa_c;
        struct sigaction sa_w;

        set_sig_disp(SIGCONT, SIG_DFL, 0);
        set_sig_disp(SIGWINCH, SIG_DFL, 0);
        r_dfl = exec_readback_helper();

        set_sig_disp(SIGCONT, SIG_IGN, 0);
        set_sig_disp(SIGWINCH, SIG_IGN, 0);
        r_ign = exec_readback_helper();

        set_sig_disp(SIGCONT, handler_fn, 0);
        set_sig_disp(SIGWINCH, handler_fn, 0);
        if (sigaction(SIGCONT, NULL, &sa_c) == 0 && sigaction(SIGWINCH, NULL, &sa_w) == 0 &&
            sa_c.sa_handler == handler_fn && sa_w.sa_handler == handler_fn) {
            r_hdl = 33;
        }

        set_sig_disp(SIGCONT, SIG_DFL, 0);
        set_sig_disp(SIGWINCH, SIG_DFL, 0);
        r_back = exec_readback_helper();

        if (r_dfl == 11 && r_ign == 22 && r_hdl == 33 && r_back == 11) {
            _exit(0);
        }
        _exit(1);
    }
    if (wait_child_bounded(c, 3000, &st) == 0 && WIFEXITED(st)) {
        code = WEXITSTATUS(st);
    }
    int ok = (code == 0) ? 1 : 0;
    printf(
        "SIGCONT-CASE {\"name\":\"sigaction_readback\",\"gated\":true,"
        "\"exit_code\":%d,\"ok\":%s}\n",
        code,
        ok ? "true" : "false"
    );
    fflush(stdout);
    return ok;
}

static int run_exec_readback_one(const char *exec_path, int pass_flag, int mode) {
    pid_t c = fork();
    int st = 0;
    if (c == 0) {
        char *argv_exec[3];
        if (mode == 1) {
            set_sig_disp(SIGCONT, SIG_IGN, 0);
            set_sig_disp(SIGWINCH, SIG_IGN, 0);
        } else if (mode == 2) {
            set_sig_disp(SIGCONT, SIG_DFL, 0);
            set_sig_disp(SIGWINCH, SIG_DFL, 0);
        } else {
            set_sig_disp(SIGCONT, handler_fn, 0);
            set_sig_disp(SIGWINCH, handler_fn, 0);
        }
        argv_exec[0] = (char *)exec_path;
        if (pass_flag) {
            argv_exec[1] = "--exec-check";
            argv_exec[2] = NULL;
        } else {
            argv_exec[1] = NULL;
            argv_exec[2] = NULL;
        }
        execvp(exec_path, argv_exec);
        _exit(99);
    }
    if (wait_child_bounded(c, 3000, &st) != 0 || !WIFEXITED(st)) {
        return -1;
    }
    return WEXITSTATUS(st);
}

static int run_exec_readback_case(const char *self_path, const char *static_helper) {
    int s_ign = run_exec_readback_one(static_helper, 0, 1);
    int s_dfl = run_exec_readback_one(static_helper, 0, 2);
    int s_hdl = run_exec_readback_one(static_helper, 0, 3);
    int s_ok = (s_ign == 22 && s_dfl == 11 && s_hdl == 11) ? 1 : 0;
    int d_ign = run_exec_readback_one(self_path, 1, 1);
    int d_dfl = run_exec_readback_one(self_path, 1, 2);
    int d_hdl = run_exec_readback_one(self_path, 1, 3);
    int d_ok = (d_ign == 22 && d_dfl == 11 && d_hdl == 11) ? 1 : 0;
    printf(
        "SIGCONT-CASE {\"name\":\"exec_readback\",\"gated\":true,"
        "\"child\":\"static\",\"ign_code\":%d,\"dfl_code\":%d,\"hdl_code\":%d,\"ok\":%s}\n",
        s_ign,
        s_dfl,
        s_hdl,
        s_ok ? "true" : "false"
    );
    printf(
        "SIGCONT-CASE {\"name\":\"exec_readback_dynamic\",\"gated\":true,"
        "\"child\":\"dynamic\",\"ign_code\":%d,\"dfl_code\":%d,\"hdl_code\":%d,\"ok\":%s}\n",
        d_ign,
        d_dfl,
        d_hdl,
        d_ok ? "true" : "false"
    );
    fflush(stdout);
    return (s_ok && d_ok) ? 1 : 0;
}

typedef struct {
    int sig;
    volatile int stop;
    int eintr_count;
    int poll_count;
} sibling_ctx_t;

static void *sibling_poll_thread(void *arg) {
    sibling_ctx_t *ctx = (sibling_ctx_t *)arg;
    int pfd[2];
    sigset_t unblk;
    int i;

    sigemptyset(&unblk);
    sigaddset(&unblk, ctx->sig);
    pthread_sigmask(SIG_UNBLOCK, &unblk, NULL);

    if (pipe(pfd) != 0) {
        return NULL;
    }
    for (i = 0; i < MAX_PIPE_POLL_LOOPS * 4 && !ctx->stop; i++) {
        struct pollfd fds;
        int rc;
        fds.fd = pfd[0];
        fds.events = POLLIN;
        fds.revents = 0;
        errno = 0;
        rc = poll(&fds, 1, STRESS_SIBLING_POLL_MS);
        ctx->poll_count++;
        if (rc < 0 && errno == EINTR) {
            ctx->eintr_count++;
        }
    }
    close(pfd[0]);
    close(pfd[1]);
    return NULL;
}

static void run_twothread_sigwait_sigchld(void) {
    int pfd[2];
    int out[2] = {-1, -1};
    pid_t c;

    if (pipe(pfd) != 0) {
        return;
    }
    c = fork();
    if (c == 0) {
        pthread_t th;
        sibling_ctx_t sctx;
        sigset_t set;
        struct timespec ts;
        siginfo_t info;
        int rc;

        close(pfd[0]);
        sigemptyset(&set);
        sigaddset(&set, SIGCHLD);
        pthread_sigmask(SIG_BLOCK, &set, NULL);

        memset(&sctx, 0, sizeof(sctx));
        sctx.sig = SIGCHLD;
        pthread_create(&th, NULL, sibling_poll_thread, &sctx);

        ts.tv_sec = 1;
        ts.tv_nsec = 0;
        errno = 0;
        rc = sigtimedwait(&set, &info, &ts);
        sctx.stop = 1;
        pthread_join(th, NULL);
        out[0] = rc;
        out[1] = sctx.eintr_count;
        (void)write_exact(pfd[1], out, sizeof(out));
        close(pfd[1]);
        _exit(0);
    }
    close(pfd[1]);
    sleep_ms(250);
    kill(c, SIGCHLD);
    if (wait_child_bounded(c, 4000, NULL) == 0) {
        (void)read_exact(pfd[0], out, sizeof(out));
    }
    close(pfd[0]);
    printf(
        "SIGCONT-CASE {\"name\":\"twothread_sigwait_sigchld\",\"gated\":false,"
        "\"waiter_rc\":%d,\"sibling_eintr\":%d,\"ok\":%s}\n",
        out[0],
        out[1],
        (out[0] == SIGCHLD && out[1] == 0) ? "true" : "false"
    );
    fflush(stdout);
}

typedef struct {
    int rc;
} thread_c_ctx_t;

static void *thread_c_waiter(void *arg) {
    thread_c_ctx_t *ctx = (thread_c_ctx_t *)arg;
    sigset_t set;
    struct timespec ts;
    siginfo_t info;

    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    pthread_sigmask(SIG_BLOCK, &set, NULL);
    ts.tv_sec = 0;
    ts.tv_nsec = 500000000L;
    ctx->rc = sigtimedwait(&set, &info, &ts);
    return NULL;
}

static void run_threethread_abc_sigchld(void) {
    int pfd[2];
    int out[2] = {-1, -1};
    pid_t c;

    if (pipe(pfd) != 0) {
        return;
    }
    c = fork();
    if (c == 0) {
        pthread_t th_b;
        pthread_t th_c;
        sibling_ctx_t bctx;
        thread_c_ctx_t cctx;
        sigset_t set;

        close(pfd[0]);
        sigemptyset(&set);
        sigaddset(&set, SIGCHLD);
        pthread_sigmask(SIG_BLOCK, &set, NULL);

        memset(&bctx, 0, sizeof(bctx));
        bctx.sig = SIGCHLD;
        pthread_create(&th_b, NULL, sibling_poll_thread, &bctx);

        sleep_ms(350);
        cctx.rc = -1;
        pthread_create(&th_c, NULL, thread_c_waiter, &cctx);
        pthread_join(th_c, NULL);

        bctx.stop = 1;
        pthread_join(th_b, NULL);
        out[0] = cctx.rc;
        out[1] = bctx.eintr_count;
        (void)write_exact(pfd[1], out, sizeof(out));
        close(pfd[1]);
        _exit(0);
    }
    close(pfd[1]);
    sleep_ms(180);
    kill(c, SIGCHLD);
    if (wait_child_bounded(c, 4000, NULL) == 0) {
        (void)read_exact(pfd[0], out, sizeof(out));
    }
    close(pfd[0]);
    printf(
        "SIGCONT-CASE {\"name\":\"threethread_abc_sigchld\",\"gated\":false,"
        "\"thread_c_rc\":%d,\"thread_b_eintr\":%d,\"ok\":%s}\n",
        out[0],
        out[1],
        (out[0] == SIGCHLD && out[1] == 0) ? "true" : "false"
    );
    fflush(stdout);
}

static int run_stress_case(const char *name, int sig, int gated_sibling) {
    int pfd[2];
    int out[4] = {0, 0, 0, 0};
    pid_t c;
    pid_t sender;
    int hung = 0;

    if (pipe(pfd) != 0) {
        return 0;
    }
    c = fork();
    if (c == 0) {
        pthread_t th;
        sibling_ctx_t sctx;
        sigset_t set;
        int i;
        int got = 0;
        int tmo = 0;

        close(pfd[0]);
        sigemptyset(&set);
        sigaddset(&set, sig);
        pthread_sigmask(SIG_BLOCK, &set, NULL);

        memset(&sctx, 0, sizeof(sctx));
        sctx.sig = sig;
        pthread_create(&th, NULL, sibling_poll_thread, &sctx);

        for (i = 0; i < STRESS_ROUNDS; i++) {
            struct timespec ts;
            siginfo_t info;
            int rc;
            ts.tv_sec = 0;
            ts.tv_nsec = (long)STRESS_TIMEOUT_MS * 1000000L;
            errno = 0;
            rc = sigtimedwait(&set, &info, &ts);
            if (rc == sig) {
                got++;
            } else {
                tmo++;
            }
        }
        sctx.stop = 1;
        pthread_join(th, NULL);
        out[0] = got;
        out[1] = tmo;
        out[2] = sctx.eintr_count;
        out[3] = sctx.poll_count;
        (void)write_exact(pfd[1], out, sizeof(out));
        close(pfd[1]);
        _exit(0);
    }
    close(pfd[1]);

    sender = fork();
    if (sender == 0) {
        int i;
        for (i = 0; i < STRESS_ROUNDS * 2; i++) {
            if (kill(c, sig) != 0) {
                break;
            }
            sleep_ms(STRESS_SEND_PERIOD_MS);
        }
        _exit(0);
    }

    if (wait_child_bounded(c, 15000, NULL) != 0) {
        hung = 1;
    }
    kill(sender, SIGKILL);
    waitpid(sender, NULL, 0);
    if (!hung) {
        (void)read_exact(pfd[0], out, sizeof(out));
    }
    close(pfd[0]);

    int ok = gated_sibling
        ? (!hung && out[2] == 0 && out[3] > 0)
        : (!hung && out[0] > 0 && out[2] == 0);
    printf(
        "SIGCONT-CASE {\"name\":\"%s\",\"gated\":%s,\"rounds\":%d,\"timeout_ms\":%d,"
        "\"waiter_received\":%d,\"waiter_timeouts\":%d,\"sibling_eintr\":%d,"
        "\"sibling_polls\":%d,\"hung\":%d,\"ok\":%s}\n",
        name,
        gated_sibling ? "true" : "false",
        STRESS_ROUNDS,
        STRESS_TIMEOUT_MS,
        out[0],
        out[1],
        out[2],
        out[3],
        hung,
        ok ? "true" : "false"
    );
    fflush(stdout);
    return ok ? 1 : 0;
}

static void run_stray_interrupt_case(void) {
    int pfd[2];
    int out[2] = {0, 0};
    pid_t c;
    pid_t sender;

    if (pipe(pfd) != 0) {
        return;
    }
    c = fork();
    if (c == 0) {
        sigset_t set;
        int i;
        int eintr_after = 0;
        int completed = 0;

        close(pfd[0]);
        sigemptyset(&set);
        sigaddset(&set, SIGCONT);
        sigprocmask(SIG_BLOCK, &set, NULL);

        for (i = 0; i < STRAY_ROUNDS; i++) {
            struct timespec ts;
            siginfo_t info;
            volatile uint64_t spin = 0;
            int k;
            int rpipe[2];
            pid_t w;
            char b[4];
            ssize_t n;

            ts.tv_sec = 0;
            ts.tv_nsec = 5000000L;
            (void)sigtimedwait(&set, &info, &ts);
            for (k = 0; k < 20000; k++) {
                spin += (uint64_t)k;
            }
            (void)spin;
            if (pipe(rpipe) != 0) {
                break;
            }
            w = fork();
            if (w == 0) {
                close(rpipe[0]);
                sleep_ms(30);
                close(rpipe[1]);
                _exit(0);
            }
            close(rpipe[1]);
            errno = 0;
            n = read(rpipe[0], b, sizeof(b));
            if (n < 0 && errno == EINTR) {
                eintr_after++;
            } else {
                completed++;
            }
            close(rpipe[0]);
            wait_child_bounded(w, 1000, NULL);
        }
        out[0] = completed;
        out[1] = eintr_after;
        (void)write_exact(pfd[1], out, sizeof(out));
        close(pfd[1]);
        _exit(0);
    }
    close(pfd[1]);

    sender = fork();
    if (sender == 0) {
        int i;
        for (i = 0; i < STRAY_ROUNDS * 6; i++) {
            if (kill(c, SIGCONT) != 0) {
                break;
            }
            sleep_ms(5);
        }
        _exit(0);
    }

    if (wait_child_bounded(c, 15000, NULL) == 0) {
        (void)read_exact(pfd[0], out, sizeof(out));
    }
    kill(sender, SIGKILL);
    waitpid(sender, NULL, 0);
    close(pfd[0]);
    printf(
        "SIGCONT-CASE {\"name\":\"stray_interrupt_after_sigwait\",\"gated\":false,"
        "\"sig\":%d,\"rounds\":%d,\"completed\":%d,\"eintr_after\":%d,\"ok\":%s}\n",
        SIGCONT,
        STRAY_ROUNDS,
        out[0],
        out[1],
        (out[0] == STRAY_ROUNDS && out[1] == 0) ? "true" : "false"
    );
    fflush(stdout);
}

static int run_udp_sink(int port_num, int duration_ms) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in sa;
    int reuse = 1;
    if (s < 0) {
        return 1;
    }
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons((uint16_t)port_num);
    if (bind(s, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(s);
        return 2;
    }
    printf("SIGCONT-SINK-READY port=%d\n", port_num);
    fflush(stdout);
    sleep_ms(duration_ms);
    close(s);
    return 0;
}

int main(int argc, char **argv) {
    int initial_dyn_rc = initial_readback_check();
    int all_ok = 1;
    const char *static_helper = "sigcont-exec-helper";

    if (argc >= 2 && strcmp(argv[1], "--exec-check") == 0) {
        return exec_readback_helper();
    }
    if (argc >= 4 && strcmp(argv[1], "--udp-sink") == 0) {
        return run_udp_sink(atoi(argv[2]), atoi(argv[3]));
    }
    if (argc >= 3 && strcmp(argv[1], "--exec-helper") == 0) {
        static_helper = argv[2];
    }

    all_ok &= run_initial_readback_case(initial_dyn_rc, static_helper);

    all_ok &= run_repeated("recv_sigcont_dfl", 1, 20, op_recv, DEFAULT_TIMEOUT_MS, SIGCONT, 0, SEND_SINGLE, 0, chk_recv_timeout);
    all_ok &= run_repeated("pipe_read_sigcont_dfl", 1, 3, op_pipe_read, DEFAULT_TIMEOUT_MS, SIGCONT, 0, SEND_SINGLE, 0, chk_pipe_eof);
    all_ok &= run_repeated("poll_sigcont_dfl", 1, 20, op_poll, DEFAULT_TIMEOUT_MS, SIGCONT, 0, SEND_SINGLE, 0, chk_poll_timeout);
    all_ok &= run_repeated("epoll_wait_sigcont_dfl", 1, 3, op_epoll_wait, DEFAULT_TIMEOUT_MS, SIGCONT, 0, SEND_SINGLE, 0, chk_poll_timeout);
    all_ok &= run_repeated("nanosleep_sigcont_dfl", 1, 3, op_nanosleep, DEFAULT_TIMEOUT_MS, SIGCONT, 0, SEND_SINGLE, 0, chk_nanosleep_ok);
    all_ok &= run_repeated("pause_sigcont_then_usr1", 1, 3, op_pause, DEFAULT_TIMEOUT_MS, SIGCONT, 0, SEND_CONT_THEN_USR1, 0, chk_pause_usr1);
    all_ok &= run_repeated("sigsuspend_sigcont_then_usr1", 1, 3, op_sigsuspend, DEFAULT_TIMEOUT_MS, SIGCONT, 0, SEND_CONT_THEN_USR1, 0, chk_pause_usr1);

    all_ok &= run_repeated("recv_sigcont_norestart", 1, 3, op_recv, DEFAULT_TIMEOUT_MS, SIGCONT, 1, SEND_SINGLE, 0, chk_handled_eintr_cont);
    all_ok &= run_repeated("recv_sigcont_restart", 1, 3, op_recv, DEFAULT_TIMEOUT_MS, SIGCONT, 2, SEND_SINGLE, 0, chk_handled_restart_cont);
    all_ok &= run_repeated("poll_sigcont_norestart", 1, 3, op_poll, DEFAULT_TIMEOUT_MS, SIGCONT, 1, SEND_SINGLE, 0, chk_handled_eintr_cont);
    all_ok &= run_repeated("poll_sigcont_restart", 1, 3, op_poll, DEFAULT_TIMEOUT_MS, SIGCONT, 2, SEND_SINGLE, 0, chk_handled_eintr_cont);

    all_ok &= run_wcontinued_case();
    all_ok &= run_stopped_resumes_case();

    all_ok &= run_repeated("recv_sigwinch_dfl", 1, 3, op_recv, DEFAULT_TIMEOUT_MS, SIGWINCH, 0, SEND_SINGLE, 0, chk_recv_timeout);
    all_ok &= run_repeated("poll_sigwinch_dfl", 1, 3, op_poll, DEFAULT_TIMEOUT_MS, SIGWINCH, 0, SEND_SINGLE, 0, chk_poll_timeout);
    all_ok &= run_repeated("recv_sigurg_dfl", 1, 3, op_recv, DEFAULT_TIMEOUT_MS, SIGURG, 0, SEND_SINGLE, 0, chk_recv_timeout);
    all_ok &= run_repeated("poll_sigurg_dfl", 1, 3, op_poll, DEFAULT_TIMEOUT_MS, SIGURG, 0, SEND_SINGLE, 0, chk_poll_timeout);
    all_ok &= run_repeated("recv_sigusr1_norestart", 1, 3, op_recv, DEFAULT_TIMEOUT_MS, SIGUSR1, 1, SEND_SINGLE, 0, chk_handled_eintr_usr1);
    all_ok &= run_repeated("poll_sigusr1_norestart", 1, 3, op_poll, DEFAULT_TIMEOUT_MS, SIGUSR1, 1, SEND_SINGLE, 0, chk_handled_eintr_usr1);
    all_ok &= run_repeated("recv_sigusr1_restart", 1, 3, op_recv, DEFAULT_TIMEOUT_MS, SIGUSR1, 2, SEND_SINGLE, 0, chk_handled_restart_usr1);
    all_ok &= run_repeated("poll_sigusr1_restart", 1, 3, op_poll, DEFAULT_TIMEOUT_MS, SIGUSR1, 2, SEND_SINGLE, 0, chk_handled_eintr_usr1);

    all_ok &= run_sigaction_dfl_discard();
    all_ok &= run_sigaction_readback_case();
    all_ok &= run_exec_readback_case(argv[0], static_helper);
    all_ok &= run_stress_case("stress_sigcont", SIGCONT, 1);

    (void)run_repeated("sigwait_sigcont_dfl", 0, 1, op_sigwait, DEFAULT_TIMEOUT_MS, SIGCONT, 0, SEND_SINGLE, 1, chk_sigwait_cont);
    (void)run_repeated("sigtimedwait_sigcont_dfl", 0, 1, op_sigtimedwait, DEFAULT_TIMEOUT_MS, SIGCONT, 0, SEND_SINGLE, 0, chk_sigwait_cont);
    (void)run_repeated("sigwaitinfo_sigcont_dfl", 0, 1, op_sigwaitinfo, DEFAULT_TIMEOUT_MS, SIGCONT, 0, SEND_SINGLE, 1, chk_sigwait_cont);
    (void)run_repeated("sigpending_sigcont_dfl", 0, 1, op_sigpending, DEFAULT_TIMEOUT_MS, SIGCONT, 0, SEND_SINGLE, 0, chk_sigpending_yes);
    (void)run_repeated("sigtimedwait_sigcont_ign", 0, 1, op_sigtimedwait, DEFAULT_TIMEOUT_MS, SIGCONT, 3, SEND_SINGLE, 0, chk_sigwait_cont);
    (void)run_repeated("sigtimedwait_sigchld_dfl", 0, 1, op_sigtimedwait, DEFAULT_TIMEOUT_MS, SIGCHLD, 0, SEND_SINGLE, 0, chk_sigwait_chld);
    (void)run_repeated("sigtimedwait_sigchld_ign", 0, 1, op_sigtimedwait, DEFAULT_TIMEOUT_MS, SIGCHLD, 3, SEND_SINGLE, 0, chk_sigwait_chld);
    (void)run_repeated("sigtimedwait_sigwinch_dfl", 0, 1, op_sigtimedwait, DEFAULT_TIMEOUT_MS, SIGWINCH, 0, SEND_SINGLE, 0, chk_sigwait_winch);
    (void)run_repeated("sigtimedwait_sigwinch_ign", 0, 1, op_sigtimedwait, DEFAULT_TIMEOUT_MS, SIGWINCH, 3, SEND_SINGLE, 0, chk_sigwait_winch);

    run_twothread_sigwait_sigchld();
    run_threethread_abc_sigchld();
    (void)run_stress_case("stress_sigchld", SIGCHLD, 0);
    run_stray_interrupt_case();

    all_ok &= run_repeated("recv_stop_cont", 1, 2, op_recv, DEFAULT_TIMEOUT_MS, SIGCONT, 0, SEND_STOP_CONT, 0, chk_recv_timeout);
    all_ok &= run_repeated("pipe_read_stop_cont", 1, 2, op_pipe_read, DEFAULT_TIMEOUT_MS, SIGCONT, 0, SEND_STOP_CONT, 0, chk_pipe_eof);
    all_ok &= run_repeated("poll_stop_cont", 1, 2, op_poll, DEFAULT_TIMEOUT_MS, SIGCONT, 0, SEND_STOP_CONT, 0, chk_poll_timeout);
    all_ok &= run_repeated("epoll_wait_stop_cont", 1, 2, op_epoll_wait, DEFAULT_TIMEOUT_MS, SIGCONT, 0, SEND_STOP_CONT, 0, chk_poll_timeout);
    all_ok &= run_repeated("nanosleep_stop_cont", 1, 2, op_nanosleep, DEFAULT_TIMEOUT_MS, SIGCONT, 0, SEND_STOP_CONT, 0, chk_nanosleep_ok);
    all_ok &= run_repeated("pause_stop_cont_then_usr1", 1, 2, op_pause, DEFAULT_TIMEOUT_MS, SIGCONT, 0, SEND_STOP_CONT_THEN_USR1, 0, chk_pause_usr1);
    all_ok &= run_repeated("sigsuspend_stop_cont_then_usr1", 1, 2, op_sigsuspend, DEFAULT_TIMEOUT_MS, SIGCONT, 0, SEND_STOP_CONT_THEN_USR1, 0, chk_pause_usr1);

    printf("SIGCONT-PROBE-DONE gated_ok=%d\n", all_ok);
    fflush(stdout);
    return all_ok ? 0 : 1;
}

#endif
