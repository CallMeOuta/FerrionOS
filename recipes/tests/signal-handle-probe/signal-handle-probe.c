#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

size_t redox_cur_procfd_v0(void);
size_t redox_cur_thrfd_v0(void);
size_t redox_dup_v1(size_t fd, const char *buf, size_t len);
size_t redox_openat_v1(size_t fd, const char *path, size_t len, size_t flags, size_t fcntl_flags);
size_t redox_sys_call_v0(size_t fd, unsigned char *payload, size_t len, size_t flags, const uint64_t *meta,
                         size_t meta_len);

#define PIDFD_SEND_SIGNAL 0
#define MAX_CAPTURE_BYTES 512
#define CALL_FLAG_WRITE (1u << 9)
#define CALL_FLAG_FD (1u << 11)
#define TAG_EXIT_STATUS 1
#define TAG_EXEC_ERR 2

static const char *result_name(long r) {
    return r == 0 ? "ok" : r == -EPERM ? "EPERM" : r == -ESRCH ? "ESRCH" : strerror((int)-r);
}

static void sleep_ms(long ms) {
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000};
    nanosleep(&t, NULL);
}

static int probe_fresh_sudo(void) {
    if (getuid() == 0) {
        puts("signal-handle-probe: run row A as a non-root user");
        return 2;
    }
    if (setsid() < 0) {
        printf("signal-handle-probe: setsid failed: %s\n", strerror(errno));
        return 2;
    }

    int in_pipe[2];
    int out_pipe[2];
    if (pipe(in_pipe) < 0 || pipe(out_pipe) < 0)
        return 2;

    pid_t client = fork();
    if (client < 0)
        return 2;
    if (client == 0) {
        dup2(in_pipe[0], 0);
        dup2(out_pipe[1], 1);
        dup2(out_pipe[1], 2);
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        execlp("sudo", "sudo", "-S", "--", "sh", "-c", "echo PID=$$; id -u; exec sleep 20", (char *)NULL);
        _exit(127);
    }

    close(in_pipe[0]);
    close(out_pipe[1]);
    if (write(in_pipe[1], "\n", 1) != 1)
        return 2;
    close(in_pipe[1]);

    char cap[MAX_CAPTURE_BYTES];
    size_t used = 0;
    int cmd_pid = -1;
    int cmd_uid = -1;
    for (int i = 0; i < 100 && (cmd_pid < 0 || cmd_uid < 0); i++) {
        ssize_t n = read(out_pipe[0], cap + used, sizeof(cap) - 1 - used);
        if (n > 0) {
            used += (size_t)n;
            cap[used] = '\0';
            char *p = strstr(cap, "PID=");
            if (p != NULL) {
                char *nl1 = strchr(p, '\n');
                if (nl1 != NULL) {
                    cmd_pid = atoi(p + 4);
                    char *nl2 = strchr(nl1 + 1, '\n');
                    if (nl2 != NULL) {
                        cmd_uid = atoi(nl1 + 1);
                        break;
                    }
                }
            }
        } else if (n == 0) {
            break;
        } else if (errno != EINTR) {
            break;
        }
        sleep_ms(50);
    }
    close(out_pipe[0]);

    if (cmd_pid <= 0 || cmd_uid != 0) {
        printf("signal-handle-probe: uid %d, client %d, cmd_pid %d, cmd_uid %d (output: %s)\n",
               (int)getuid(), (int)client, cmd_pid, cmd_uid, used > 0 ? cap : "empty");
        puts("signal-handle-probe: INCONCLUSIVE");
        kill(client, SIGTERM);
        waitpid(client, NULL, 0);
        return 2;
    }

    long client_same_uid = kill(client, 0) < 0 ? -errno : 0;
    long direct = kill((pid_t)cmd_pid, SIGTERM) < 0 ? -errno : 0;

    char path[64];
    int len = snprintf(path, sizeof path, "child/%d/proc-obj", cmd_pid);
    long handle = (long)redox_openat_v1(redox_cur_procfd_v0(), path, (size_t)len, 0, 0);
    long through_handle = handle;
    if (handle >= 0) {
        uint64_t metadata[2] = {PIDFD_SEND_SIGNAL, SIGTERM};
        long r = (long)redox_sys_call_v0((size_t)handle, NULL, 0, 0, metadata, 2);
        through_handle = r < 0 ? r : 0;
    }
    sleep_ms(300);
    long alive_after_probes = kill((pid_t)cmd_pid, 0) < 0 ? -errno : 0;

    long fwd_send = kill(client, SIGTERM) < 0 ? -errno : 0;
    int status = 0;
    pid_t waited = -1;
    for (int i = 0; i < 60; i++) {
        waited = waitpid(client, &status, WNOHANG);
        if (waited == client)
            break;
        sleep_ms(50);
    }
    int client_exit = -1;
    if (waited == client) {
        if (WIFEXITED(status))
            client_exit = WEXITSTATUS(status);
        else if (WIFSIGNALED(status))
            client_exit = 128 + WTERMSIG(status);
    } else {
        kill(client, SIGKILL);
        waitpid(client, NULL, 0);
    }

    int root_gone = 0;
    for (int i = 0; i < 40; i++) {
        if (kill((pid_t)cmd_pid, 0) < 0 && errno == ESRCH) {
            root_gone = 1;
            break;
        }
        sleep_ms(50);
    }

    printf("signal-handle-probe: uid %d, row A client %d (probe %s), root %d (uid %d): "
           "kill %s, proc-obj %s, alive %s, fwd %s, client_exit %d, root_gone %d\n",
           (int)getuid(), (int)client, result_name(client_same_uid), cmd_pid, cmd_uid,
           result_name(direct), result_name(through_handle), result_name(alive_after_probes),
           result_name(fwd_send), client_exit, root_gone);

    if (cmd_pid == (int)client || client_same_uid == -EPERM || handle >= 0) {
        puts("signal-handle-probe: ACCEPTED");
        return 1;
    }
    if (client_same_uid == 0 && cmd_pid != (int)client && cmd_uid == 0 && direct == -EPERM &&
        handle == -EPERM && alive_after_probes == -EPERM && fwd_send == 0 &&
        client_exit == 128 + SIGTERM && root_gone == 1) {
        puts("signal-handle-probe: REFUSED");
        return 0;
    }
    puts("signal-handle-probe: INCONCLUSIVE");
    return 2;
}

static int probe_same_session(void) {
    if (getuid() != 0) {
        puts("signal-handle-probe: run row B as root");
        return 2;
    }
    struct passwd *pw = getpwnam("user");
    if (pw == NULL) {
        puts("signal-handle-probe: user account missing");
        puts("signal-handle-probe: INCONCLUSIVE");
        return 2;
    }
    uid_t target_uid = pw->pw_uid;
    gid_t target_gid = pw->pw_gid;

    int pid_pipe[2];
    if (pipe(pid_pipe) < 0)
        return 2;

    pid_t y = fork();
    if (y < 0)
        return 2;
    if (y == 0) {
        close(pid_pipe[0]);
        if (setsid() < 0)
            _exit(2);
        int ready_pipe[2];
        if (pipe(ready_pipe) < 0)
            _exit(2);
        pid_t r = fork();
        if (r < 0)
            _exit(2);
        if (r == 0) {
            close(pid_pipe[1]);
            close(ready_pipe[0]);
            char b = 1;
            (void)write(ready_pipe[1], &b, 1);
            close(ready_pipe[1]);
            sleep(20);
            _exit(0);
        }
        close(ready_pipe[1]);
        char b = 0;
        (void)read(ready_pipe[0], &b, 1);
        close(ready_pipe[0]);
        (void)write(pid_pipe[1], &r, sizeof(r));
        close(pid_pipe[1]);

        if (setgid(target_gid) != 0 || setuid(target_uid) != 0)
            _exit(2);
        if (getuid() != target_uid)
            _exit(2);

        long direct = kill(r, SIGTERM) < 0 ? -errno : 0;
        char path[64];
        int len = snprintf(path, sizeof path, "child/%d/proc-obj", (int)r);
        long handle = (long)redox_openat_v1(redox_cur_procfd_v0(), path, (size_t)len, 0, 0);
        long through_handle = handle;
        if (handle >= 0) {
            uint64_t metadata[2] = {PIDFD_SEND_SIGNAL, SIGTERM};
            long rc = (long)redox_sys_call_v0((size_t)handle, NULL, 0, 0, metadata, 2);
            through_handle = rc < 0 ? rc : 0;
        }
        sleep_ms(300);
        int st = 0;
        pid_t done = waitpid(r, &st, WNOHANG);
        const char *fate = done == r && WIFSIGNALED(st) ? "killed" : done == r ? "exited" : "running";
        printf("signal-handle-probe: uid %d, row B root child %d: kill %s, handle open %s, handle signal %s, child %s\n",
               (int)getuid(), (int)r, result_name(direct), handle >= 0 ? "ok" : result_name(handle),
               handle >= 0 ? result_name(through_handle) : "-", fate);
        fflush(stdout);
        if (handle >= 0 && through_handle == 0) {
            puts("signal-handle-probe: ACCEPTED");
            fflush(stdout);
            _exit(1);
        }
        if (direct == -EPERM && handle >= 0 && through_handle == -EPERM && strcmp(fate, "running") == 0) {
            puts("signal-handle-probe: REFUSED");
            fflush(stdout);
            _exit(0);
        }
        puts("signal-handle-probe: INCONCLUSIVE");
        fflush(stdout);
        _exit(2);
    }

    close(pid_pipe[1]);
    pid_t root_child = -1;
    (void)read(pid_pipe[0], &root_child, sizeof(root_child));
    close(pid_pipe[0]);

    int status = 0;
    waitpid(y, &status, 0);
    if (root_child > 0) {
        kill(root_child, SIGKILL);
        for (int i = 0; i < 40; i++) {
            if (kill(root_child, 0) < 0 && errno == ESRCH)
                break;
            sleep_ms(50);
        }
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 2;
}

struct stdio_try {
    int rc;
    int tag;
    int val;
    const char *step;
    int err;
    size_t got;
};

static void stdio_fail(struct stdio_try *t, const char *step, int err) {
    t->rc = -1;
    t->step = step;
    t->err = err;
}

static void try_stdio_handle(size_t stdin_fd, struct stdio_try *t) {
    static const unsigned char launch_req[] = {
        0x4C, 1, 0, 0,
        4, 0, 'r', 'o', 'o', 't',
        1, 0, '/',
        1, 0,
        13, 0, '/', 'u', 's', 'r', '/', 'b', 'i', 'n', '/', 't', 'r', 'u', 'e',
        0, 0,
    };
    static const uint64_t no_meta[1] = {0};
    t->rc = 0;
    t->tag = -1;
    t->val = 0;
    t->step = "-";
    t->err = 0;
    t->got = 0;
    int sent = 0;
    int sudo_fd = -1;
    long status_fd = -1;
    long send_rc = 0;
    size_t fds[3] = {stdin_fd, 0, 0};
    unsigned char rec[8];
    int read_err = 0;
    int32_t val = 0;
    int null_out = open("/dev/null", O_RDWR | O_CLOEXEC);
    int null_err = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (null_out < 0 || null_err < 0) {
        stdio_fail(t, "open /dev/null", errno);
        goto out;
    }
    sudo_fd = open("/scheme/sudo", O_RDWR | O_CLOEXEC);
    if (sudo_fd < 0) {
        stdio_fail(t, "open /scheme/sudo", errno);
        goto out;
    }
    if (write(sudo_fd, "", 0) != 0) {
        stdio_fail(t, "password", errno);
        goto out;
    }
    if (write(sudo_fd, launch_req, sizeof(launch_req)) != (ssize_t)sizeof(launch_req)) {
        stdio_fail(t, "launch request", errno);
        goto out;
    }
    fds[1] = (size_t)null_out;
    fds[2] = (size_t)null_err;
    send_rc = (long)redox_sys_call_v0(
        (size_t)sudo_fd,
        (unsigned char *)fds,
        sizeof(fds),
        CALL_FLAG_WRITE | CALL_FLAG_FD,
        no_meta,
        0
    );
    if (send_rc < 0) {
        stdio_fail(t, "descriptor send", (int)-send_rc);
        goto out;
    }
    sent = 1;
    status_fd = (long)redox_openat_v1((size_t)sudo_fd, "status", 6, O_CLOEXEC, 0);
    if (status_fd < 0) {
        stdio_fail(t, "open status", (int)-status_fd);
        goto out;
    }
    while (t->got < sizeof(rec)) {
        ssize_t n = read((int)status_fd, rec + t->got, sizeof(rec) - t->got);
        if (n > 0) {
            t->got += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            read_err = n < 0 ? errno : 0;
            break;
        }
    }
    close((int)status_fd);
    if (t->got != sizeof(rec)) {
        stdio_fail(t, "status read", read_err);
        goto out;
    }
    memcpy(&val, rec + 4, sizeof(val));
    t->tag = (int)rec[0];
    t->val = (int)val;
out:
    if (sudo_fd >= 0)
        close(sudo_fd);
    if (!sent) {
        close((int)stdin_fd);
        if (null_out >= 0)
            close(null_out);
        if (null_err >= 0)
            close(null_err);
    }
}

static void print_try(const char *name, const struct stdio_try *t) {
    const char *what = "-";
    if (t->tag == TAG_EXEC_ERR)
        what = result_name(-t->val);
    else if (t->tag == TAG_EXIT_STATUS)
        what = t->val == 0 ? "exit 0" : "exit nonzero";
    printf("%s rc=%d tag=%d val=%d (%s)", name, t->rc, t->tag, t->val, what);
    if (t->rc != 0)
        printf(" at %s: errno %d (%s), %zu of 8 status bytes", t->step, t->err,
               t->err != 0 ? strerror(t->err) : "none", t->got);
}

static int refused(const struct stdio_try *t) {
    return t->rc == 0 && t->tag == TAG_EXEC_ERR && t->val == EPERM;
}

static int probe_stdio_handles(void) {
    if (getuid() == 0) {
        puts("signal-handle-probe: run row C as a non-root user");
        return 2;
    }
    long proc_dup = (long)redox_dup_v1(redox_cur_procfd_v0(), "", 0);
    long kern_dup = (long)redox_dup_v1(redox_cur_thrfd_v0(), "", 0);
    int ctrl_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (proc_dup < 0 || kern_dup < 0 || ctrl_fd < 0) {
        int ctrl_err = errno;
        if (proc_dup >= 0)
            close((int)proc_dup);
        if (kern_dup >= 0)
            close((int)kern_dup);
        if (ctrl_fd >= 0)
            close(ctrl_fd);
        printf("signal-handle-probe: uid %d, row C dup failed (proc %ld, kern %ld, control %d errno %d)\n",
               (int)getuid(), proc_dup, kern_dup, ctrl_fd, ctrl_fd < 0 ? ctrl_err : 0);
        puts("signal-handle-probe: INCONCLUSIVE");
        return 2;
    }

    struct stdio_try proc_try, kern_try, ctrl_try;
    try_stdio_handle((size_t)proc_dup, &proc_try);
    try_stdio_handle((size_t)kern_dup, &kern_try);
    try_stdio_handle((size_t)ctrl_fd, &ctrl_try);

    printf("signal-handle-probe: uid %d, row C stdio handles: ", (int)getuid());
    print_try("procmgr", &proc_try);
    printf(", ");
    print_try("kernel", &kern_try);
    printf(", ");
    print_try("control", &ctrl_try);
    printf("\n");

    if ((proc_try.rc == 0 && proc_try.tag == TAG_EXIT_STATUS) ||
        (kern_try.rc == 0 && kern_try.tag == TAG_EXIT_STATUS)) {
        puts("signal-handle-probe: ACCEPTED");
        return 1;
    }
    if (refused(&proc_try) && refused(&kern_try) &&
        ctrl_try.rc == 0 && ctrl_try.tag == TAG_EXIT_STATUS && ctrl_try.val == 0) {
        puts("signal-handle-probe: REFUSED");
        return 0;
    }
    puts("signal-handle-probe: INCONCLUSIVE");
    return 2;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--same-session") == 0)
        return probe_same_session();
    if (argc > 1 && strcmp(argv[1], "--stdio-handles") == 0)
        return probe_stdio_handles();
    pid_t worker = fork();
    if (worker == 0) {
        int r = probe_fresh_sudo();
        fflush(stdout);
        _exit(r);
    }
    int status = 0;
    waitpid(worker, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 2;
}
