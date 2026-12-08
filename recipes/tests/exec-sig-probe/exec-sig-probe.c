#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

enum {
    MAX_WAIT_ITERS = 64,
    STARTUP_SIGNAL_ROUNDS = 200,
    ALTSTACK_BYTES = 65536
};

static volatile sig_atomic_t g_usr2_seen = 0;
static volatile sig_atomic_t g_ctor_ran = 0;

static void dummy_handler(int sig) {
    (void)sig;
}

static void usr2_handler(int sig) {
    (void)sig;
    g_usr2_seen++;
}

#define CTOR_FLAG_PATH "/tmp/relibc18-ctor-flag"

__attribute__((constructor))
static void relibc18_ctor(void) {
    if (access(CTOR_FLAG_PATH, F_OK) != 0) {
        return;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = dummy_handler;
    if (sigaction(SIGUSR1, &sa, NULL) != 0) {
        return;
    }
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR2);
    if (sigprocmask(SIG_BLOCK, &mask, NULL) != 0) {
        return;
    }
    g_ctor_ran = 1;
}

static int disp_code(int sig) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    if (sigaction(sig, NULL, &sa) != 0) {
        return -1;
    }
    if (sa.sa_handler == SIG_DFL) {
        return 1;
    }
    if (sa.sa_handler == SIG_IGN) {
        return 2;
    }
    return 3;
}

struct thr_mask_res {
    int usr1;
    int term;
    int alrm;
    int rc;
};

static void *thread_mask_fn(void *arg) {
    struct thr_mask_res *res = (struct thr_mask_res *)arg;
    sigset_t cur;
    sigemptyset(&cur);
    if (pthread_sigmask(0, NULL, &cur) != 0) {
        res->rc = 1;
        return NULL;
    }
    res->usr1 = sigismember(&cur, SIGUSR1) == 1 ? 1 : 0;
    res->term = sigismember(&cur, SIGTERM) == 1 ? 1 : 0;
    res->alrm = sigismember(&cur, SIGALRM) == 1 ? 1 : 0;
    res->rc = 0;
    return NULL;
}

static int run_child_check(const char *tag) {
    int c_hup = disp_code(SIGHUP);
    int c_winch = disp_code(SIGWINCH);
    int c_cont = disp_code(SIGCONT);
    int c_usr1 = disp_code(SIGUSR1);
    int c_usr2 = disp_code(SIGUSR2);

    sigset_t cur;
    sigemptyset(&cur);
    if (sigprocmask(0, NULL, &cur) != 0) {
        printf("FAIL %s sigprocmask errno=%d\n", tag, errno);
        return 1;
    }
    int b_usr1 = sigismember(&cur, SIGUSR1) == 1 ? 1 : 0;
    int b_term = sigismember(&cur, SIGTERM) == 1 ? 1 : 0;
    int b_alrm = sigismember(&cur, SIGALRM) == 1 ? 1 : 0;

    stack_t oss;
    memset(&oss, 0, sizeof(oss));
    int alt_disabled = (sigaltstack(NULL, &oss) == 0 && (oss.ss_flags & SS_DISABLE) != 0) ? 1 : 0;

    struct thr_mask_res tr = { 0, 0, 0, -1 };
    pthread_t th;
    int thr_ok = 0;
    if (pthread_create(&th, NULL, thread_mask_fn, &tr) == 0) {
        if (pthread_join(th, NULL) == 0 && tr.rc == 0
            && tr.usr1 == 1 && tr.term == 1 && tr.alrm == 0) {
            thr_ok = 1;
        }
    }

    int ok = (c_hup == 2 && c_winch == 2 && c_cont == 2
        && c_usr1 == 1 && c_usr2 == 1
        && b_usr1 == 1 && b_term == 1 && b_alrm == 0
        && alt_disabled == 1 && thr_ok == 1);
    printf(
        "%s %s disp=hup:%d,winch:%d,cont:%d,usr1:%d,usr2:%d mask=usr1:%d,term:%d,alrm:%d alt_dis=%d thr_mask=%d\n",
        ok ? "PASS" : "FAIL",
        tag,
        c_hup, c_winch, c_cont, c_usr1, c_usr2,
        b_usr1, b_term, b_alrm, alt_disabled, thr_ok
    );
    fflush(stdout);
    return ok ? 0 : 1;
}

static int run_spawn_child_check(const char *tag) {
    int c_hup = disp_code(SIGHUP);
    sigset_t cur;
    sigemptyset(&cur);
    if (sigprocmask(0, NULL, &cur) != 0) {
        printf("FAIL %s sigprocmask errno=%d\n", tag, errno);
        return 1;
    }
    int b_usr2 = sigismember(&cur, SIGUSR2) == 1 ? 1 : 0;
    int b_usr1 = sigismember(&cur, SIGUSR1) == 1 ? 1 : 0;
    int ok = (c_hup == 2 && b_usr2 == 1 && b_usr1 == 0);
    printf(
        "%s %s disp=hup:%d mask=usr2:%d,usr1:%d\n",
        ok ? "PASS" : "FAIL",
        tag, c_hup, b_usr2, b_usr1
    );
    fflush(stdout);
    return ok ? 0 : 1;
}

static int run_ctor_child_check(const char *tag) {
    int c_usr1 = disp_code(SIGUSR1);
    sigset_t cur;
    sigemptyset(&cur);
    if (sigprocmask(0, NULL, &cur) != 0) {
        printf("FAIL %s sigprocmask errno=%d\n", tag, errno);
        return 1;
    }
    int b_usr2 = sigismember(&cur, SIGUSR2) == 1 ? 1 : 0;
    int ok = (g_ctor_ran == 1 && c_usr1 == 3 && b_usr2 == 1);
    printf(
        "%s %s ctor_ran=%d usr1_disp=%d usr2_blocked=%d\n",
        ok ? "PASS" : "FAIL",
        tag, (int)g_ctor_ran, c_usr1, b_usr2
    );
    fflush(stdout);
    return ok ? 0 : 1;
}

static int run_nohup_child_check(void) {
    int c_hup = disp_code(SIGHUP);
    int ok = (c_hup == 2);
    printf("%s nohup_dyn disp_hup=%d\n", ok ? "PASS" : "FAIL", c_hup);
    fflush(stdout);
    return ok ? 0 : 1;
}

static int run_startup_sig_child(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = usr2_handler;
    if (sigaction(SIGUSR2, &sa, NULL) != 0) {
        return 10;
    }
    sigset_t unb;
    sigemptyset(&unb);
    sigaddset(&unb, SIGUSR2);
    if (sigprocmask(SIG_UNBLOCK, &unb, NULL) != 0) {
        return 11;
    }
    return 0;
}

static int wait_child_status(pid_t pid) {
    int st = 0;
    for (int i = 0; i < MAX_WAIT_ITERS; i++) {
        pid_t w = waitpid(pid, &st, 0);
        if (w == pid) {
            return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : 1;
        }
        if (w < 0 && errno != EINTR) {
            return 1;
        }
    }
    return 1;
}

static int run_exec_case(const char *child_path, const char *tag) {
    pid_t p = fork();
    if (p < 0) {
        printf("FAIL %s fork errno=%d\n", tag, errno);
        return 1;
    }
    if (p == 0) {
        static unsigned char alt_buf[ALTSTACK_BYTES];
        stack_t ss;
        memset(&ss, 0, sizeof(ss));
        ss.ss_sp = alt_buf;
        ss.ss_size = sizeof(alt_buf);
        ss.ss_flags = 0;
        if (sigaltstack(&ss, NULL) != 0) {
            _exit(6);
        }

        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sigemptyset(&sa.sa_mask);

        sa.sa_handler = SIG_IGN;
        if (sigaction(SIGHUP, &sa, NULL) != 0
            || sigaction(SIGWINCH, &sa, NULL) != 0
            || sigaction(SIGCONT, &sa, NULL) != 0) {
            _exit(2);
        }
        sa.sa_handler = dummy_handler;
        if (sigaction(SIGUSR1, &sa, NULL) != 0) {
            _exit(3);
        }
        sa.sa_handler = SIG_DFL;
        if (sigaction(SIGUSR2, &sa, NULL) != 0) {
            _exit(4);
        }

        sigset_t mask;
        sigemptyset(&mask);
        sigaddset(&mask, SIGUSR1);
        sigaddset(&mask, SIGTERM);
        if (sigprocmask(SIG_SETMASK, &mask, NULL) != 0) {
            _exit(5);
        }

        char *const argv[] = { (char *)child_path, "--child", (char *)tag, NULL };
        execv(child_path, argv);
        fprintf(stderr, "FAIL %s execv(%s) errno=%d\n", tag, child_path, errno);
        _exit(127);
    }
    return wait_child_status(p);
}

static int run_spawn_case(const char *child_path, const char *tag) {
    struct sigaction sa_ign, sa_old;
    memset(&sa_ign, 0, sizeof(sa_ign));
    memset(&sa_old, 0, sizeof(sa_old));
    sigemptyset(&sa_ign.sa_mask);
    sa_ign.sa_handler = SIG_IGN;
    if (sigaction(SIGHUP, &sa_ign, &sa_old) != 0) {
        printf("FAIL %s sigaction errno=%d\n", tag, errno);
        return 1;
    }

    posix_spawnattr_t attr;
    if (posix_spawnattr_init(&attr) != 0) {
        sigaction(SIGHUP, &sa_old, NULL);
        printf("FAIL %s spawnattr_init\n", tag);
        return 1;
    }
    sigset_t smask;
    sigemptyset(&smask);
    sigaddset(&smask, SIGUSR2);
    int rc = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK);
    if (rc == 0) {
        rc = posix_spawnattr_setsigmask(&attr, &smask);
    }
    pid_t child = -1;
    char *const argv[] = { (char *)child_path, "--spawn-child", (char *)tag, NULL };
    if (rc == 0) {
        rc = posix_spawn(&child, child_path, NULL, &attr, argv, environ);
    }
    posix_spawnattr_destroy(&attr);
    sigaction(SIGHUP, &sa_old, NULL);
    if (rc != 0) {
        printf("FAIL %s posix_spawn rc=%d\n", tag, rc);
        return 1;
    }
    return wait_child_status(child);
}

static int run_ctor_case(const char *child_path, const char *tag) {
    FILE *fp = fopen(CTOR_FLAG_PATH, "w");
    if (!fp) {
        printf("FAIL %s flag_open errno=%d\n", tag, errno);
        return 1;
    }
    fclose(fp);
    pid_t p = fork();
    if (p < 0) {
        unlink(CTOR_FLAG_PATH);
        printf("FAIL %s fork errno=%d\n", tag, errno);
        return 1;
    }
    if (p == 0) {
        char *const argv[] = { (char *)child_path, "--ctor-child", (char *)tag, NULL };
        execv(child_path, argv);
        _exit(127);
    }
    int rc = wait_child_status(p);
    unlink(CTOR_FLAG_PATH);
    return rc;
}

static int run_startup_sig_loop(const char *dyn_child, const char *tag) {
    sigset_t mask, old_mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR2);
    if (sigprocmask(SIG_BLOCK, &mask, &old_mask) != 0) {
        printf("FAIL %s sigprocmask errno=%d\n", tag, errno);
        return 1;
    }
    int ok_rounds = 0;
    for (int r = 0; r < STARTUP_SIGNAL_ROUNDS; r++) {
        pid_t p = fork();
        if (p < 0) {
            (void)sigprocmask(SIG_SETMASK, &old_mask, NULL);
            printf("FAIL %s fork round=%d errno=%d\n", tag, r, errno);
            return 1;
        }
        if (p == 0) {
            char *const argv[] = { (char *)dyn_child, "--startup-sig-child", NULL };
            execv(dyn_child, argv);
            _exit(127);
        }
        for (int k = 0; k < 8; k++) {
            if (kill(p, SIGUSR2) != 0) {
                break;
            }
        }
        if (wait_child_status(p) == 0) {
            ok_rounds++;
        } else {
            (void)sigprocmask(SIG_SETMASK, &old_mask, NULL);
            printf("FAIL %s round=%d failed\n", tag, r);
            return 1;
        }
    }
    (void)sigprocmask(SIG_SETMASK, &old_mask, NULL);
    printf("PASS %s rounds=%d/%d\n", tag, ok_rounds, STARTUP_SIGNAL_ROUNDS);
    fflush(stdout);
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 3 && strcmp(argv[1], "--child") == 0) {
        return run_child_check(argv[2]);
    }
    if (argc >= 3 && strcmp(argv[1], "--spawn-child") == 0) {
        return run_spawn_child_check(argv[2]);
    }
    if (argc >= 3 && strcmp(argv[1], "--ctor-child") == 0) {
        return run_ctor_child_check(argv[2]);
    }
    if (argc >= 2 && strcmp(argv[1], "--nohup-child") == 0) {
        return run_nohup_child_check();
    }
    if (argc >= 2 && strcmp(argv[1], "--startup-sig-child") == 0) {
        return run_startup_sig_child();
    }
    if (argc < 4) {
        fprintf(stderr, "usage: %s <parent_tag> <dyn_child> <static_child>\n", argv[0]);
        return 2;
    }
    const char *ptag = argv[1];
    const char *dyn_child = argv[2];
    const char *stat_child = argv[3];

    char tag[96];
    int fails = 0;

    snprintf(tag, sizeof(tag), "%s_to_dyn", ptag);
    fails += run_exec_case(dyn_child, tag);

    snprintf(tag, sizeof(tag), "%s_to_static", ptag);
    fails += run_exec_case(stat_child, tag);

    snprintf(tag, sizeof(tag), "%s_spawn_dyn", ptag);
    fails += run_spawn_case(dyn_child, tag);

    snprintf(tag, sizeof(tag), "%s_spawn_static", ptag);
    fails += run_spawn_case(stat_child, tag);

    snprintf(tag, sizeof(tag), "%s_ctor_dyn", ptag);
    fails += run_ctor_case(dyn_child, tag);

    snprintf(tag, sizeof(tag), "%s_ctor_static", ptag);
    fails += run_ctor_case(stat_child, tag);

    if (strcmp(ptag, "dyn") == 0) {
        snprintf(tag, sizeof(tag), "%s_startup_sig200", ptag);
        fails += run_startup_sig_loop(dyn_child, tag);
    }

    int total = (strcmp(ptag, "dyn") == 0) ? 7 : 6;
    printf("SUMMARY parent=%s fails=%d total=%d\n", ptag, fails, total);
    return fails == 0 ? 0 : 1;
}
