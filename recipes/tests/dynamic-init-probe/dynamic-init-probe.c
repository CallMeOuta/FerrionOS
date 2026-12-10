#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum {
    CHILD_OUT_CAP = 4096,
    WAIT_MAX_POLLS = 500,
    POLL_SLEEP_NS = 10000000L,
    READ_MAX_ITERS = 256,
};

struct case_spec {
    const char *name;
    const char *path;
    int expect_dep;
    int expect_export;
    int expect_so;
    const char *expect_order;
};

static size_t drain_nonblock(int fd, char *buf, size_t len, size_t cap) {
    for (size_t i = 0; i < READ_MAX_ITERS && len + 1 < cap; i++) {
        ssize_t r = read(fd, buf + len, cap - 1 - len);
        if (r > 0) {
            len += (size_t)r;
            continue;
        }
        if (r < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
    buf[len] = '\0';
    return len;
}

static int count_prefix_lines(const char *buf, const char *prefix) {
    int count = 0;
    size_t plen = strlen(prefix);
    const char *p = buf;
    for (size_t i = 0; i < CHILD_OUT_CAP && *p != '\0'; i++) {
        if (strncmp(p, prefix, plen) == 0) {
            count++;
        }
        const char *nl = strchr(p, '\n');
        if (nl == NULL) {
            break;
        }
        p = nl + 1;
    }
    return count;
}

static int run_case(const struct case_spec *spec) {
    int pipefd[2];
    if (pipe(pipefd) != 0) {
        printf("dynamic-init-probe: FAIL %s pipe_err=%d\n", spec->name, errno);
        return 0;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        printf("dynamic-init-probe: FAIL %s fork_err=%d\n", spec->name, errno);
        return 0;
    }

    if (pid == 0) {
        close(pipefd[0]);
        if (dup2(pipefd[1], STDOUT_FILENO) < 0 || dup2(pipefd[1], STDERR_FILENO) < 0) {
            _exit(126);
        }
        close(pipefd[1]);
        char *argv[2] = {(char *)spec->path, NULL};
        execv(spec->path, argv);
        _exit(127);
    }

    close(pipefd[1]);
    int flags = fcntl(pipefd[0], F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);
    }

    char out[CHILD_OUT_CAP];
    size_t out_len = 0;
    out[0] = '\0';

    int status = 0;
    int reaped = 0;
    int elapsed_ms = 0;
    struct timespec ts = {0, POLL_SLEEP_NS};
    for (int i = 0; i < WAIT_MAX_POLLS; i++) {
        out_len = drain_nonblock(pipefd[0], out, out_len, sizeof(out));
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            reaped = 1;
            elapsed_ms = i * 10;
            break;
        }
        if (w < 0 && errno != EINTR) {
            break;
        }
        (void)nanosleep(&ts, NULL);
    }

    int hung = 0;
    if (!reaped) {
        hung = 1;
        (void)kill(pid, SIGKILL);
        (void)waitpid(pid, &status, 0);
        out_len = drain_nonblock(pipefd[0], out, out_len, sizeof(out));
        elapsed_ms = WAIT_MAX_POLLS * 10;
    } else {
        out_len = drain_nonblock(pipefd[0], out, out_len, sizeof(out));
    }
    close(pipefd[0]);

    int exit_ok = !hung && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    int preinit_runs = -1;
    int preinit_pthread_ok = -1;
    int preinit_env_ok = -1;
    int dep_init_runs = -1;
    int main_init_runs = -1;
    int export_ok = -1;
    int so_needed_preinit = -1;
    int so_needed_init = -1;
    int so_dlopen_ok = -1;
    int so_dlopen_preinit = -1;
    int so_dlopen_init = -1;
    char order[256];
    order[0] = '\0';

    const char *sum = strstr(out, "summary ");
    if (sum != NULL) {
        (void)sscanf(
            sum,
            "summary preinit_runs=%d preinit_pthread_ok=%d preinit_env_ok=%d "
            "dep_init_runs=%d main_init_runs=%d export_ok=%d "
            "so_needed_preinit=%d so_needed_init=%d "
            "so_dlopen_ok=%d so_dlopen_preinit=%d so_dlopen_init=%d order=%255s",
            &preinit_runs,
            &preinit_pthread_ok,
            &preinit_env_ok,
            &dep_init_runs,
            &main_init_runs,
            &export_ok,
            &so_needed_preinit,
            &so_needed_init,
            &so_dlopen_ok,
            &so_dlopen_preinit,
            &so_dlopen_init,
            order);
    }

    int main_fini_runs = count_prefix_lines(out, "main_fini_run=");
    int dep_fini_runs = count_prefix_lines(out, "dep_fini_run=");

    int ok = exit_ok &&
        preinit_runs == 1 &&
        preinit_pthread_ok == 1 &&
        preinit_env_ok == 1 &&
        dep_init_runs == spec->expect_dep &&
        dep_fini_runs == spec->expect_dep &&
        main_init_runs == 1 &&
        main_fini_runs == 1 &&
        export_ok == spec->expect_export &&
        so_needed_preinit == 0 &&
        so_needed_init == spec->expect_so &&
        so_dlopen_ok == spec->expect_so &&
        so_dlopen_preinit == 0 &&
        so_dlopen_init == spec->expect_so &&
        strcmp(order, spec->expect_order) == 0;

    printf(
        "dynamic-init-probe: %s %s hung=%d exit_ok=%d status=0x%x ms=%d "
        "preinit=%d preinit_pth=%d preinit_env=%d dep_init=%d dep_fini=%d "
        "main_init=%d main_fini=%d export_ok=%d "
        "so_need=%d/%d so_dl=%d/%d/%d order=%s\n",
        ok ? "pass" : "FAIL",
        spec->name,
        hung,
        exit_ok,
        status,
        elapsed_ms,
        preinit_runs,
        preinit_pthread_ok,
        preinit_env_ok,
        dep_init_runs,
        dep_fini_runs,
        main_init_runs,
        main_fini_runs,
        export_ok,
        so_needed_preinit,
        so_needed_init,
        so_dlopen_ok,
        so_dlopen_preinit,
        so_dlopen_init,
        order[0] ? order : "(none)");
    return ok;
}

int main(void) {
    if (setenv("DYNAMIC_INIT_ENV", "ok", 1) != 0) {
        printf("dynamic-init-probe: FAIL setenv err=%d\n", errno);
        return 1;
    }

    const struct case_spec cases[] = {
        {
            "bfd-ctor-dtor",
            "/usr/libexec/dynamic-init-probe/worker-bfd",
            1,
            0,
            1,
            "main_preinit,dep_init,so_needed_init,main_init",
        },
        {
            "lld-ctor-dtor",
            "/usr/libexec/dynamic-init-probe/worker-lld",
            1,
            0,
            1,
            "main_preinit,dep_init,so_needed_init,main_init",
        },
        {
            "lld-export-ctor-dtor",
            "/usr/libexec/dynamic-init-probe/worker-lld-export",
            1,
            1,
            1,
            "main_preinit,dep_init,so_needed_init,main_init",
        },
        {
            "static-ctor-dtor",
            "/usr/libexec/dynamic-init-probe/worker-static",
            0,
            0,
            0,
            "main_preinit,main_init",
        },
    };
    const size_t total = sizeof(cases) / sizeof(cases[0]);
    size_t passed = 0;

    for (size_t i = 0; i < total; i++) {
        passed += (size_t)run_case(&cases[i]);
    }

    if (passed == total) {
        printf("dynamic-init-probe: PASS\n");
        return 0;
    }
    printf("dynamic-init-probe: FAIL summary passed=%zu/%zu\n", passed, total);
    return 1;
}
