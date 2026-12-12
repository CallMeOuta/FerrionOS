#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#define ERRNO_CUTOFF ((size_t)-4096)
#define MAX_ATTEMPTS 4200
#define MIN_EXPECTED_CAP 3000
#define MAX_EXPECTED_CAP 4096
#define TARGET_NOFILE 8192
#define RED_EXIT_CODE 100

extern size_t redox_cur_thrfd_v0(void);
extern size_t redox_dup_v1(size_t fd, const uint8_t *buf, size_t len);
extern size_t redox_close_v1(size_t fd);

typedef struct {
    int32_t opened;
    int32_t err;
    int32_t stage;
} holder_report_t;

static int is_raw_err(size_t ret)
{
    return ret >= ERRNO_CUTOFF;
}

static int raw_errno(size_t ret)
{
    return (int)(-(intptr_t)ret);
}

static int write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, p + done, len - done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

static int read_all(int fd, void *buf, size_t len)
{
    uint8_t *p = (uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = read(fd, p + done, len - done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

static void *thread_worker(void *arg)
{
    int *flag = (int *)arg;
    *flag = 1;
    return NULL;
}

static int wait_child_status(pid_t pid, int *status_out)
{
    for (;;) {
        pid_t got = waitpid(pid, status_out, 0);
        if (got == pid) {
            return 0;
        }
        if (got < 0 && errno == EINTR) {
            continue;
        }
        return -1;
    }
}

static void run_holder_child(int report_fd, int release_fd)
{
    static const uint8_t status_name[] = "status";
    holder_report_t rep = {0, 0, 0};
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
        rep.stage = 1;
        rep.err = errno;
        (void)write_all(report_fd, &rep, sizeof(rep));
        _exit(1);
    }
    if (rl.rlim_cur < TARGET_NOFILE) {
        rl.rlim_cur = rl.rlim_max < TARGET_NOFILE ? rl.rlim_max : TARGET_NOFILE;
        if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
            rep.stage = 2;
            rep.err = errno;
            (void)write_all(report_fd, &rep, sizeof(rep));
            _exit(2);
        }
    }
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0 || rl.rlim_cur < MAX_EXPECTED_CAP + 64) {
        rep.stage = 2;
        rep.err = EMFILE;
        (void)write_all(report_fd, &rep, sizeof(rep));
        _exit(2);
    }

    size_t *fds = (size_t *)calloc(MAX_ATTEMPTS, sizeof(size_t));
    if (fds == NULL) {
        rep.stage = 3;
        rep.err = ENOMEM;
        (void)write_all(report_fd, &rep, sizeof(rep));
        _exit(3);
    }

    size_t thrfd = redox_cur_thrfd_v0();
    int opened = 0;
    int stop_err = 0;
    for (int i = 0; i < MAX_ATTEMPTS; i++) {
        size_t fd = redox_dup_v1(thrfd, status_name, sizeof(status_name) - 1);
        if (is_raw_err(fd)) {
            stop_err = raw_errno(fd);
            break;
        }
        fds[opened++] = fd;
    }

    rep.opened = opened;
    rep.err = stop_err;
    rep.stage = 0;
    (void)write_all(report_fd, &rep, sizeof(rep));

    char cmd = 0;
    (void)read_all(release_fd, &cmd, 1);

    for (int i = 0; i < opened; i++) {
        (void)redox_close_v1(fds[i]);
    }
    free(fds);

    size_t reopened = redox_dup_v1(thrfd, status_name, sizeof(status_name) - 1);
    if (is_raw_err(reopened)) {
        _exit(4);
    }
    (void)redox_close_v1(reopened);
    _exit(0);
}

static void run_exec_child(int go_fd)
{
    char cmd = 0;
    if (read_all(go_fd, &cmd, 1) != 0 || cmd != 'G') {
        _exit(11);
    }
    (void)close(go_fd);

    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
        (void)dup2(devnull, STDOUT_FILENO);
        (void)dup2(devnull, STDERR_FILENO);
        if (devnull > STDERR_FILENO) {
            (void)close(devnull);
        }
    }

    execl("/usr/bin/file", "file", "--version", (char *)NULL);
    if (errno == EMFILE) {
        _exit(RED_EXIT_CODE);
    }
    _exit(12);
}

int main(void)
{
    int a_report[2];
    int a_release[2];
    int b_exec_go[2];
    if (pipe(a_report) != 0 || pipe(a_release) != 0 || pipe(b_exec_go) != 0) {
        printf("handle-charge: FAIL setup pipe errno=%d\n", errno);
        return 1;
    }

    pid_t exec_pid = fork();
    if (exec_pid < 0) {
        printf("handle-charge: FAIL setup fork-exec errno=%d\n", errno);
        return 1;
    }
    if (exec_pid == 0) {
        (void)close(a_report[0]);
        (void)close(a_report[1]);
        (void)close(a_release[0]);
        (void)close(a_release[1]);
        (void)close(b_exec_go[1]);
        run_exec_child(b_exec_go[0]);
    }
    (void)close(b_exec_go[0]);

    pid_t holder_pid = fork();
    if (holder_pid < 0) {
        printf("handle-charge: FAIL setup fork-holder errno=%d\n", errno);
        (void)close(b_exec_go[1]);
        int st = 0;
        (void)wait_child_status(exec_pid, &st);
        return 1;
    }
    if (holder_pid == 0) {
        (void)close(a_report[0]);
        (void)close(a_release[1]);
        (void)close(b_exec_go[1]);
        run_holder_child(a_report[1], a_release[0]);
    }
    (void)close(a_report[1]);
    (void)close(a_release[0]);

    int red_fail = 0;
    int other_fail = 0;
    holder_report_t rep = {0, 0, -1};
    if (read_all(a_report[0], &rep, sizeof(rep)) != 0) {
        printf("handle-charge: FAIL fill-self-cap short-report\n");
        other_fail = 1;
    } else if (rep.stage != 0) {
        printf("handle-charge: FAIL fill-self-cap stage=%d errno=%d\n", rep.stage, rep.err);
        other_fail = 1;
    } else if (rep.err != EMFILE || rep.opened < MIN_EXPECTED_CAP || rep.opened > MAX_EXPECTED_CAP) {
        printf("handle-charge: FAIL fill-self-cap opened=%d errno=%d\n", rep.opened, rep.err);
        other_fail = 1;
    } else {
        printf("handle-charge: pass fill-self-cap opened=%d\n", rep.opened);
    }
    (void)close(a_report[0]);

    {
        static const uint8_t status_name[] = "status";
        size_t thrfd = redox_cur_thrfd_v0();
        size_t fd = redox_dup_v1(thrfd, status_name, sizeof(status_name) - 1);
        if (is_raw_err(fd)) {
            int err = raw_errno(fd);
            printf("handle-charge: FAIL other-status-dup errno=%d\n", err);
            if (err == EMFILE) {
                red_fail = 1;
            } else {
                other_fail = 1;
            }
        } else {
            (void)redox_close_v1(fd);
            printf("handle-charge: pass other-status-dup\n");
        }
    }

    {
        pid_t child = fork();
        if (child < 0) {
            int err = errno;
            printf("handle-charge: FAIL other-fork errno=%d\n", err);
            if (err == EMFILE) {
                red_fail = 1;
            } else {
                other_fail = 1;
            }
        } else if (child == 0) {
            _exit(0);
        } else {
            int st = 0;
            if (wait_child_status(child, &st) != 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
                printf("handle-charge: FAIL other-fork status=0x%x\n", st);
                other_fail = 1;
            } else {
                printf("handle-charge: pass other-fork\n");
            }
        }
    }

    {
        char go = 'G';
        int st = 0;
        if (write_all(b_exec_go[1], &go, 1) != 0) {
            printf("handle-charge: FAIL other-exec signal\n");
            other_fail = 1;
        }
        (void)close(b_exec_go[1]);
        if (wait_child_status(exec_pid, &st) != 0) {
            printf("handle-charge: FAIL other-exec wait\n");
            other_fail = 1;
        } else if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
            printf("handle-charge: pass other-exec\n");
        } else {
            printf("handle-charge: FAIL other-exec status=0x%x\n", st);
            if (WIFEXITED(st) && WEXITSTATUS(st) == RED_EXIT_CODE) {
                red_fail = 1;
            } else {
                other_fail = 1;
            }
        }
    }

    {
        pthread_t tid;
        int flag = 0;
        int perr = pthread_create(&tid, NULL, thread_worker, &flag);
        if (perr != 0) {
            printf("handle-charge: FAIL other-thread-start err=%d\n", perr);
            if (perr == EAGAIN || perr == EMFILE) {
                red_fail = 1;
            } else {
                other_fail = 1;
            }
        } else {
            int jerr = pthread_join(tid, NULL);
            if (jerr != 0 || flag != 1) {
                printf("handle-charge: FAIL other-thread-start join=%d flag=%d\n", jerr, flag);
                other_fail = 1;
            } else {
                printf("handle-charge: pass other-thread-start\n");
            }
        }
    }

    {
        char quit = 'Q';
        (void)write_all(a_release[1], &quit, 1);
        (void)close(a_release[1]);
        int st = 0;
        if (wait_child_status(holder_pid, &st) != 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            printf("handle-charge: FAIL release-after-close status=0x%x\n", st);
            other_fail = 1;
        } else {
            printf("handle-charge: pass release-after-close\n");
        }
    }

    if (other_fail != 0) {
        return 1;
    }
    if (red_fail != 0) {
        return RED_EXIT_CODE;
    }
    printf("handle-charge: PASS\n");
    return 0;
}
