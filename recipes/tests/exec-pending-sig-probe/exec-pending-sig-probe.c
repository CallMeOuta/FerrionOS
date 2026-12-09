#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CONTROL_ROUNDS 50
#define MAX_WAIT_ITERS 200
#define MAX_SIBLING_WAIT 200

static volatile sig_atomic_t g_usr1_deliveries = 0;

static void usr1_count_handler(int sig) {
    (void)sig;
    g_usr1_deliveries++;
}

static void noop_handler(int sig) {
    (void)sig;
}

static int run_child_unblock_dfl_ign(const char *tag, int sig) {
    sigset_t unblock;
    sigemptyset(&unblock);
    sigaddset(&unblock, sig);
    if (sigprocmask(SIG_UNBLOCK, &unblock, NULL) != 0) {
        printf("FAIL %s unblock_err=%d\n", tag, errno);
        return 10;
    }
    struct timespec ts = {0, 20 * 1000 * 1000};
    (void)nanosleep(&ts, NULL);
    printf("PASS %s sig=%d survived=1\n", tag, sig);
    return 0;
}

static int run_child_cont_ppoll(const char *tag) {
    int pfd[2];
    if (pipe(pfd) != 0) {
        printf("FAIL %s pipe_err=%d\n", tag, errno);
        return 10;
    }
    struct pollfd pf;
    pf.fd = pfd[0];
    pf.events = POLLIN;
    pf.revents = 0;
    struct timespec ts = {0, 200 * 1000 * 1000};
    sigset_t empty;
    sigemptyset(&empty);
    errno = 0;
    int r = ppoll(&pf, 1, &ts, &empty);
    int err = errno;
    close(pfd[0]);
    close(pfd[1]);
    if (r == 0) {
        printf("PASS %s ppoll_rc=0 errno=0\n", tag);
        return 0;
    }
    printf("FAIL %s ppoll_rc=%d errno=%d\n", tag, r, err);
    return 11;
}

static int run_child_unblock_usr1(const char *tag) {
    sigset_t pend;
    sigset_t mask;
    sigemptyset(&pend);
    sigemptyset(&mask);
    if (sigpending(&pend) != 0 || sigprocmask(SIG_SETMASK, NULL, &mask) != 0) {
        printf("FAIL %s child_query_err=%d\n", tag, errno);
        return 10;
    }
    int p1 = sigismember(&pend, SIGUSR1) == 1 ? 1 : 0;
    int m1 = sigismember(&mask, SIGUSR1) == 1 ? 1 : 0;
    int m2 = sigismember(&mask, SIGUSR2) == 1 ? 1 : 0;
    if (!p1 || !m1 || !m2) {
        printf("FAIL %s after_exec pending_usr1=%d mask_usr1=%d mask_usr2=%d\n", tag, p1, m1, m2);
        return 11;
    }
    sigset_t unblock;
    sigemptyset(&unblock);
    sigaddset(&unblock, SIGUSR1);
    (void)sigprocmask(SIG_UNBLOCK, &unblock, NULL);
    struct timespec ts = {0, 20 * 1000 * 1000};
    (void)nanosleep(&ts, NULL);
    printf("FAIL %s survived_unblock pending_usr1=%d\n", tag, p1);
    return 12;
}

static int run_child_single_delivery(const char *tag) {
    sigset_t pend;
    sigset_t mask;
    sigemptyset(&pend);
    sigemptyset(&mask);
    if (sigpending(&pend) != 0 || sigprocmask(SIG_SETMASK, NULL, &mask) != 0) {
        printf("FAIL %s query_err=%d\n", tag, errno);
        return 1;
    }
    int p1 = sigismember(&pend, SIGUSR1) == 1 ? 1 : 0;
    int m1 = sigismember(&mask, SIGUSR1) == 1 ? 1 : 0;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = usr1_count_handler;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR1, &sa, NULL) != 0) {
        printf("FAIL %s sigaction_err=%d\n", tag, errno);
        return 1;
    }
    sigset_t unblock;
    sigemptyset(&unblock);
    sigaddset(&unblock, SIGUSR1);
    if (sigprocmask(SIG_UNBLOCK, &unblock, NULL) != 0) {
        printf("FAIL %s unblock_err=%d\n", tag, errno);
        return 1;
    }
    struct timespec ts = {0, 20 * 1000 * 1000};
    (void)nanosleep(&ts, NULL);
    int count = (int)g_usr1_deliveries;
    int ok = (p1 == 1 && m1 == 1 && count == 1);
    printf("%s %s pending_usr1=%d mask_usr1=%d deliveries=%d\n", ok ? "PASS" : "FAIL", tag, p1, m1, count);
    return ok ? 0 : 1;
}

static int run_child_ign_and_cont(const char *tag) {
    sigset_t pend;
    sigset_t mask;
    sigemptyset(&pend);
    sigemptyset(&mask);
    if (sigpending(&pend) != 0 || sigprocmask(SIG_SETMASK, NULL, &mask) != 0) {
        printf("FAIL %s query_err=%d\n", tag, errno);
        return 1;
    }
    int m_hup = sigismember(&mask, SIGHUP) == 1 ? 1 : 0;
    int m_cont = sigismember(&mask, SIGCONT) == 1 ? 1 : 0;
    struct sigaction sa_hup;
    struct sigaction sa_cont;
    memset(&sa_hup, 0, sizeof(sa_hup));
    memset(&sa_cont, 0, sizeof(sa_cont));
    if (sigaction(SIGHUP, NULL, &sa_hup) != 0 || sigaction(SIGCONT, NULL, &sa_cont) != 0) {
        printf("FAIL %s sigaction_query_err=%d\n", tag, errno);
        return 1;
    }
    int hup_ign = sa_hup.sa_handler == SIG_IGN ? 1 : 0;
    int cont_dfl = sa_cont.sa_handler == SIG_DFL ? 1 : 0;
    sigset_t unblock;
    sigemptyset(&unblock);
    sigaddset(&unblock, SIGHUP);
    sigaddset(&unblock, SIGCONT);
    (void)sigprocmask(SIG_UNBLOCK, &unblock, NULL);
    struct timespec ts = {0, 10 * 1000 * 1000};
    (void)nanosleep(&ts, NULL);
    sigset_t pend_after;
    sigemptyset(&pend_after);
    (void)sigpending(&pend_after);
    int p_hup_after = sigismember(&pend_after, SIGHUP) == 1 ? 1 : 0;
    int p_cont_after = sigismember(&pend_after, SIGCONT) == 1 ? 1 : 0;
    int ok = (hup_ign == 1 && cont_dfl == 1 && m_hup == 1 && m_cont == 1 && p_hup_after == 0 && p_cont_after == 0);
    printf(
        "%s %s hup_ign=%d cont_dfl=%d mask=%d,%d pend_after=%d,%d\n",
        ok ? "PASS" : "FAIL",
        tag,
        hup_ign,
        cont_dfl,
        m_hup,
        m_cont,
        p_hup_after,
        p_cont_after
    );
    return ok ? 0 : 1;
}

static int run_child_proc_vs_sibling(const char *tag) {
    sigset_t pend;
    sigset_t mask;
    sigemptyset(&pend);
    sigemptyset(&mask);
    if (sigpending(&pend) != 0 || sigprocmask(SIG_SETMASK, NULL, &mask) != 0) {
        printf("FAIL %s query_err=%d\n", tag, errno);
        return 1;
    }
    int p_usr1 = sigismember(&pend, SIGUSR1) == 1 ? 1 : 0;
    int p_usr2 = sigismember(&pend, SIGUSR2) == 1 ? 1 : 0;
    int m_usr1 = sigismember(&mask, SIGUSR1) == 1 ? 1 : 0;
    int m_usr2 = sigismember(&mask, SIGUSR2) == 1 ? 1 : 0;
    int ok = (p_usr1 == 1 && p_usr2 == 0 && m_usr1 == 1 && m_usr2 == 1);
    printf(
        "%s %s proc_usr1=%d sibling_usr2=%d mask=%d,%d\n",
        ok ? "PASS" : "FAIL",
        tag,
        p_usr1,
        p_usr2,
        m_usr1,
        m_usr2
    );
    return ok ? 0 : 1;
}

static int run_child_ctrl_sleep(void) {
    struct timespec ts = {0, 40 * 1000 * 1000};
    (void)nanosleep(&ts, NULL);
    return 0;
}

struct sibling_sync {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int ready;
    int saw_pending;
};

static void *sibling_thread_fn(void *arg) {
    struct sibling_sync *sync = (struct sibling_sync *)arg;
    sigset_t block;
    sigemptyset(&block);
    sigaddset(&block, SIGUSR1);
    sigaddset(&block, SIGUSR2);
    (void)pthread_sigmask(SIG_BLOCK, &block, NULL);
    (void)pthread_kill(pthread_self(), SIGUSR2);
    sigset_t pend;
    sigemptyset(&pend);
    (void)sigpending(&pend);
    int saw = sigismember(&pend, SIGUSR2) == 1 ? 1 : 0;
    pthread_mutex_lock(&sync->mu);
    sync->saw_pending = saw;
    sync->ready = 1;
    pthread_cond_signal(&sync->cv);
    pthread_mutex_unlock(&sync->mu);
    for (int i = 0; i < MAX_SIBLING_WAIT; i++) {
        struct timespec ts = {0, 10 * 1000 * 1000};
        (void)nanosleep(&ts, NULL);
    }
    return NULL;
}

static int test_pending_usr1_kill(const char *tag, const char *child_bin) {
    pid_t pid = fork();
    if (pid < 0) {
        printf("FAIL %s fork_err=%d\n", tag, errno);
        return 1;
    }
    if (pid == 0) {
        sigset_t block;
        sigemptyset(&block);
        sigaddset(&block, SIGUSR1);
        sigaddset(&block, SIGUSR2);
        if (sigprocmask(SIG_BLOCK, &block, NULL) != 0) {
            _exit(20);
        }
        if (kill(getpid(), SIGUSR1) != 0) {
            _exit(21);
        }
        sigset_t pend;
        sigemptyset(&pend);
        if (sigpending(&pend) != 0 || sigismember(&pend, SIGUSR1) != 1) {
            _exit(22);
        }
        char *argv[] = {(char *)child_bin, "--child-unblock-usr1", (char *)tag, NULL};
        execv(child_bin, argv);
        _exit(23);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) {
        printf("FAIL %s waitpid_err=%d\n", tag, errno);
        return 1;
    }
    int ok = (WIFSIGNALED(st) && WTERMSIG(st) == SIGUSR1);
    printf(
        "%s %s signaled=%d termsig=%d exited=%d code=%d\n",
        ok ? "PASS" : "FAIL",
        tag,
        WIFSIGNALED(st) ? 1 : 0,
        WIFSIGNALED(st) ? WTERMSIG(st) : 0,
        WIFEXITED(st) ? 1 : 0,
        WIFEXITED(st) ? WEXITSTATUS(st) : -1
    );
    return ok ? 0 : 1;
}

static int test_single_delivery(const char *tag, const char *child_bin) {
    pid_t pid = fork();
    if (pid < 0) {
        printf("FAIL %s fork_err=%d\n", tag, errno);
        return 1;
    }
    if (pid == 0) {
        sigset_t block;
        sigemptyset(&block);
        sigaddset(&block, SIGUSR1);
        if (sigprocmask(SIG_BLOCK, &block, NULL) != 0) {
            _exit(20);
        }
        if (raise(SIGUSR1) != 0) {
            _exit(21);
        }
        char *argv[] = {(char *)child_bin, "--child-single-delivery", (char *)tag, NULL};
        execv(child_bin, argv);
        _exit(22);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) {
        printf("FAIL %s waitpid_err=%d\n", tag, errno);
        return 1;
    }
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : 1;
}

static int test_ign_and_cont(const char *tag, const char *child_bin) {
    pid_t pid = fork();
    if (pid < 0) {
        printf("FAIL %s fork_err=%d\n", tag, errno);
        return 1;
    }
    if (pid == 0) {
        sigset_t block;
        sigemptyset(&block);
        sigaddset(&block, SIGHUP);
        sigaddset(&block, SIGCONT);
        if (sigprocmask(SIG_BLOCK, &block, NULL) != 0) {
            _exit(20);
        }
        struct sigaction sa_ign;
        memset(&sa_ign, 0, sizeof(sa_ign));
        sa_ign.sa_handler = SIG_IGN;
        sigemptyset(&sa_ign.sa_mask);
        if (sigaction(SIGHUP, &sa_ign, NULL) != 0) {
            _exit(21);
        }
        (void)kill(getpid(), SIGHUP);
        (void)kill(getpid(), SIGCONT);
        char *argv[] = {(char *)child_bin, "--child-ign-cont", (char *)tag, NULL};
        execv(child_bin, argv);
        _exit(22);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) {
        printf("FAIL %s waitpid_err=%d\n", tag, errno);
        return 1;
    }
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : 1;
}

static int test_proc_vs_sibling(const char *tag, const char *child_bin) {
    pid_t pid = fork();
    if (pid < 0) {
        printf("FAIL %s fork_err=%d\n", tag, errno);
        return 1;
    }
    if (pid == 0) {
        sigset_t block;
        sigemptyset(&block);
        sigaddset(&block, SIGUSR1);
        sigaddset(&block, SIGUSR2);
        if (sigprocmask(SIG_BLOCK, &block, NULL) != 0) {
            _exit(20);
        }
        struct sibling_sync sync;
        memset(&sync, 0, sizeof(sync));
        pthread_mutex_init(&sync.mu, NULL);
        pthread_cond_init(&sync.cv, NULL);
        pthread_t th;
        if (pthread_create(&th, NULL, sibling_thread_fn, &sync) != 0) {
            _exit(21);
        }
        pthread_mutex_lock(&sync.mu);
        for (int i = 0; i < MAX_SIBLING_WAIT && !sync.ready; i++) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 10 * 1000 * 1000;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec += 1;
                ts.tv_nsec -= 1000000000L;
            }
            (void)pthread_cond_timedwait(&sync.cv, &sync.mu, &ts);
        }
        int saw = sync.saw_pending;
        pthread_mutex_unlock(&sync.mu);
        if (!saw) {
            _exit(22);
        }
        if (kill(getpid(), SIGUSR1) != 0) {
            _exit(23);
        }
        char *argv[] = {(char *)child_bin, "--child-proc-vs-sibling", (char *)tag, NULL};
        execv(child_bin, argv);
        _exit(24);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) {
        printf("FAIL %s waitpid_err=%d\n", tag, errno);
        return 1;
    }
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : 1;
}

static int test_sigkill_control(const char *child_bin) {
    int killed = 0;
    for (int i = 0; i < CONTROL_ROUNDS; i++) {
        int pfd[2];
        if (pipe(pfd) != 0) {
            printf("FAIL sigkill_ctrl pipe_err=%d\n", errno);
            return 1;
        }
        pid_t pid = fork();
        if (pid < 0) {
            close(pfd[0]);
            close(pfd[1]);
            printf("FAIL sigkill_ctrl fork_err=%d\n", errno);
            return 1;
        }
        if (pid == 0) {
            close(pfd[0]);
            char b = 'g';
            (void)write(pfd[1], &b, 1);
            close(pfd[1]);
            char *argv[] = {(char *)child_bin, "--child-ctrl-sleep", NULL};
            execv(child_bin, argv);
            _exit(99);
        }
        close(pfd[1]);
        char b = 0;
        (void)read(pfd[0], &b, 1);
        close(pfd[0]);
        (void)kill(pid, SIGKILL);
        int st = 0;
        if (waitpid(pid, &st, 0) > 0 && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL) {
            killed++;
        }
    }
    int ok = (killed == CONTROL_ROUNDS);
    printf("%s sigkill_ctrl killed=%d/%d\n", ok ? "PASS" : "FAIL", killed, CONTROL_ROUNDS);
    return ok ? 0 : 1;
}

static int test_sigstop_control(const char *child_bin) {
    int stopped_cont = 0;
    for (int i = 0; i < CONTROL_ROUNDS; i++) {
        int pfd[2];
        if (pipe(pfd) != 0) {
            printf("FAIL sigstop_ctrl pipe_err=%d\n", errno);
            return 1;
        }
        pid_t pid = fork();
        if (pid < 0) {
            close(pfd[0]);
            close(pfd[1]);
            printf("FAIL sigstop_ctrl fork_err=%d\n", errno);
            return 1;
        }
        if (pid == 0) {
            close(pfd[0]);
            char b = 'g';
            (void)write(pfd[1], &b, 1);
            close(pfd[1]);
            char *argv[] = {(char *)child_bin, "--child-ctrl-sleep", NULL};
            execv(child_bin, argv);
            _exit(99);
        }
        close(pfd[1]);
        char b = 0;
        (void)read(pfd[0], &b, 1);
        close(pfd[0]);
        (void)kill(pid, SIGSTOP);
        int st = 0;
        int got_stop = 0;
        for (int j = 0; j < MAX_WAIT_ITERS; j++) {
            pid_t r = waitpid(pid, &st, WUNTRACED | WNOHANG);
            if (r == pid) {
                if (WIFSTOPPED(st)) {
                    got_stop = 1;
                }
                break;
            }
            struct timespec ts = {0, 1000 * 1000};
            (void)nanosleep(&ts, NULL);
        }
        if (got_stop) {
            (void)kill(pid, SIGCONT);
            int st2 = 0;
            if (waitpid(pid, &st2, 0) == pid && WIFEXITED(st2) && WEXITSTATUS(st2) == 0) {
                stopped_cont++;
            }
        } else {
            (void)kill(pid, SIGKILL);
            (void)waitpid(pid, &st, 0);
        }
    }
    int ok = (stopped_cont == CONTROL_ROUNDS);
    printf("%s sigstop_ctrl ok=%d/%d\n", ok ? "PASS" : "FAIL", stopped_cont, CONTROL_ROUNDS);
    return ok ? 0 : 1;
}

static int test_dfl_ign_handled_exec(const char *tag, const char *child_bin, int sig) {
    pid_t pid = fork();
    if (pid < 0) {
        printf("FAIL %s fork_err=%d\n", tag, errno);
        return 1;
    }
    if (pid == 0) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = noop_handler;
        sigemptyset(&sa.sa_mask);
        if (sigaction(sig, &sa, NULL) != 0) {
            _exit(20);
        }
        sigset_t block;
        sigemptyset(&block);
        sigaddset(&block, sig);
        if (sigprocmask(SIG_BLOCK, &block, NULL) != 0) {
            _exit(21);
        }
        if (kill(getpid(), sig) != 0) {
            _exit(22);
        }
        if (pthread_kill(pthread_self(), sig) != 0) {
            _exit(23);
        }
        char sig_buf[16];
        snprintf(sig_buf, sizeof(sig_buf), "%d", sig);
        char *argv[] = {(char *)child_bin, "--child-unblock-dfl-ign", (char *)tag, sig_buf, NULL};
        execv(child_bin, argv);
        _exit(24);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) {
        printf("FAIL %s waitpid_err=%d\n", tag, errno);
        return 1;
    }
    if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
        return 0;
    }
    printf(
        "FAIL %s signaled=%d termsig=%d exited=%d code=%d\n",
        tag,
        WIFSIGNALED(st) ? 1 : 0,
        WIFSIGNALED(st) ? WTERMSIG(st) : 0,
        WIFEXITED(st) ? 1 : 0,
        WIFEXITED(st) ? WEXITSTATUS(st) : -1
    );
    return 1;
}

static int test_dfl_ign_cont_ppoll(const char *tag, const char *child_bin) {
    pid_t pid = fork();
    if (pid < 0) {
        printf("FAIL %s fork_err=%d\n", tag, errno);
        return 1;
    }
    if (pid == 0) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = noop_handler;
        sigemptyset(&sa.sa_mask);
        if (sigaction(SIGCONT, &sa, NULL) != 0) {
            _exit(20);
        }
        sigset_t block;
        sigemptyset(&block);
        sigaddset(&block, SIGCONT);
        if (sigprocmask(SIG_BLOCK, &block, NULL) != 0) {
            _exit(21);
        }
        if (kill(getpid(), SIGCONT) != 0) {
            _exit(22);
        }
        if (pthread_kill(pthread_self(), SIGCONT) != 0) {
            _exit(23);
        }
        char *argv[] = {(char *)child_bin, "--child-cont-ppoll", (char *)tag, NULL};
        execv(child_bin, argv);
        _exit(24);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) {
        printf("FAIL %s waitpid_err=%d\n", tag, errno);
        return 1;
    }
    if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
        return 0;
    }
    if (WIFSIGNALED(st)) {
        printf("FAIL %s signaled=1 termsig=%d\n", tag, WTERMSIG(st));
    }
    return 1;
}

int main(int argc, char **argv) {
    if (argc >= 3 && strcmp(argv[1], "--child-unblock-usr1") == 0) {
        return run_child_unblock_usr1(argv[2]);
    }
    if (argc >= 3 && strcmp(argv[1], "--child-single-delivery") == 0) {
        return run_child_single_delivery(argv[2]);
    }
    if (argc >= 3 && strcmp(argv[1], "--child-ign-cont") == 0) {
        return run_child_ign_and_cont(argv[2]);
    }
    if (argc >= 3 && strcmp(argv[1], "--child-proc-vs-sibling") == 0) {
        return run_child_proc_vs_sibling(argv[2]);
    }
    if (argc >= 4 && strcmp(argv[1], "--child-unblock-dfl-ign") == 0) {
        return run_child_unblock_dfl_ign(argv[2], atoi(argv[3]));
    }
    if (argc >= 3 && strcmp(argv[1], "--child-cont-ppoll") == 0) {
        return run_child_cont_ppoll(argv[2]);
    }
    if (argc >= 2 && strcmp(argv[1], "--child-ctrl-sleep") == 0) {
        return run_child_ctrl_sleep();
    }
    if (argc < 3) {
        fprintf(stderr, "usage: %s <dyn_bin> <static_bin> [--with-controls]\n", argv[0]);
        return 2;
    }
    const char *dyn_bin = argv[1];
    const char *static_bin = argv[2];
    int with_controls = (argc >= 4 && strcmp(argv[3], "--with-controls") == 0);
    int fails = 0;
    fails += test_pending_usr1_kill("row1_static_usr1_pending", static_bin);
    fails += test_pending_usr1_kill("row2_dyn_usr1_pending", dyn_bin);
    fails += test_single_delivery("row2b_dyn_single_delivery", dyn_bin);
    fails += test_ign_and_cont("row3_static_ign_cont", static_bin);
    fails += test_ign_and_cont("row3_dyn_ign_cont", dyn_bin);
    fails += test_proc_vs_sibling("row4_static_proc_vs_sibling", static_bin);
    fails += test_proc_vs_sibling("row4_dyn_proc_vs_sibling", dyn_bin);
    fails += test_dfl_ign_handled_exec("row5a_static_dfl_ign_chld", static_bin, SIGCHLD);
    fails += test_dfl_ign_handled_exec("row5a_dyn_dfl_ign_chld", dyn_bin, SIGCHLD);
    fails += test_dfl_ign_handled_exec("row5b_static_dfl_ign_winch", static_bin, SIGWINCH);
    fails += test_dfl_ign_handled_exec("row5b_dyn_dfl_ign_winch", dyn_bin, SIGWINCH);
    fails += test_dfl_ign_cont_ppoll("row6_static_dfl_ign_cont_ppoll", static_bin);
    fails += test_dfl_ign_cont_ppoll("row6_dyn_dfl_ign_cont_ppoll", dyn_bin);
    if (with_controls) {
        fails += test_sigkill_control(static_bin);
        fails += test_sigstop_control(static_bin);
    }
    printf("SUMMARY fails=%d\n", fails);
    return fails == 0 ? 0 : 1;
}
