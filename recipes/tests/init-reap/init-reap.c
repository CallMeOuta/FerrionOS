#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define WORKERS 8
#define JOBS (WORKERS + 2)
#define MAX_POLLS 300
#define POLL_NS 50000000L
#define MAX_READS 64
#define READ_SIZE 4096
#define CHILD_EXIT 49

static void tick(void)
{
    const struct timespec delay = { .tv_nsec = POLL_NS };
    (void)nanosleep(&delay, NULL);
}

static int process_count(void)
{
    int fd = open("/scheme/proc/ps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    int rows = 0;
    int complete = 0;
    char buffer[READ_SIZE];
    for (int attempt = 0; attempt < MAX_READS; attempt++) {
        ssize_t length = read(fd, buffer, sizeof(buffer));
        if (length < 0 && errno == EINTR) {
            continue;
        }
        if (length <= 0) {
            close(fd);
            return length == 0 && complete && rows > 1 ? rows - 1 : -1;
        }
        if (rows == 0 && (length < 3 || memcmp(buffer, "PID", 3) != 0)) {
            break;
        }
        for (ssize_t pos = 0; pos < length; pos++) {
            rows += buffer[pos] == '\n';
        }
        complete = buffer[length - 1] == '\n';
    }
    close(fd);
    return -1;
}

static void on_child(int signal)
{
    (void)signal;
}

static int hold_child_signal(sigset_t *set)
{
    struct sigaction action = { .sa_handler = on_child };
    sigemptyset(&action.sa_mask);
    sigemptyset(set);
    sigaddset(set, SIGCHLD);
    return sigaction(SIGCHLD, &action, NULL) == 0 && sigprocmask(SIG_BLOCK, set, NULL) == 0 ? 0 : -1;
}

static int child_exited(const sigset_t *set)
{
    const struct timespec limit = { .tv_sec = 15 };
    for (int attempt = 0; attempt < 4; attempt++) {
        int signal = sigtimedwait(set, NULL, &limit);
        if (signal == SIGCHLD) {
            return 0;
        }
        if (signal >= 0 || errno != EINTR) {
            return -1;
        }
    }
    return -1;
}

static int worker(void)
{
    pid_t pid = getpid();
    for (int attempt = 0; attempt < MAX_POLLS; attempt++) {
        if (getppid() == 1) {
            if (getpgrp() <= 1 || kill(pid, 0) != 0) {
                return 1;
            }
            return write(STDOUT_FILENO, &pid, sizeof(pid)) == sizeof(pid) ? 0 : 1;
        }
        tick();
    }
    return 1;
}

static int launch(pid_t workers[WORKERS])
{
    int reports[2];
    if (pipe2(reports, O_NONBLOCK) < 0) {
        return -1;
    }
    pid_t shells[WORKERS];
    for (int index = 0; index < WORKERS; index++) {
        shells[index] = fork();
        if (shells[index] < 0) {
            return -1;
        }
        if (shells[index] == 0) {
            close(reports[0]);
            if (setpgid(0, 0) < 0 || dup2(reports[1], STDOUT_FILENO) < 0) {
                _exit(126);
            }
            close(reports[1]);
            execl("/usr/bin/bash", "bash", "-c", "/usr/bin/init-reap worker &", (char *)NULL);
            _exit(127);
        }
    }
    close(reports[1]);
    size_t received = 0;
    const size_t expected = WORKERS * sizeof(pid_t);
    int remaining = WORKERS;
    for (int attempt = 0; attempt < MAX_POLLS; attempt++) {
        for (int index = 0; index < WORKERS; index++) {
            if (shells[index] == 0) {
                continue;
            }
            int status;
            pid_t result = waitpid(shells[index], &status, WNOHANG);
            if (result == 0 || (result < 0 && errno == EINTR)) {
                continue;
            }
            if (result != shells[index] || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
                return -1;
            }
            shells[index] = 0;
            remaining--;
        }
        if (received < expected) {
            ssize_t count = read(reports[0], (char *)workers + received, expected - received);
            if (count == 0 || (count < 0 && errno != EAGAIN && errno != EINTR)) {
                return -1;
            }
            if (count > 0) {
                received += (size_t)count;
            }
        }
        if (remaining == 0 && received == expected) {
            close(reports[0]);
            return 0;
        }
        tick();
    }
    return -1;
}

static int finish_parent(pid_t parent, int report, void *data, size_t size)
{
    ssize_t length = read(report, data, size);
    close(report);
    int status;
    if (waitpid(parent, &status, 0) != parent || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return -1;
    }
    return length == (ssize_t)size ? 0 : -1;
}

static pid_t early_job(void)
{
    int report[2];
    if (pipe2(report, O_CLOEXEC) < 0) {
        return -1;
    }
    pid_t parent = fork();
    if (parent < 0) {
        return -1;
    }
    if (parent == 0) {
        close(report[0]);
        sigset_t set;
        if (setpgid(0, 0) < 0 || hold_child_signal(&set) < 0) {
            _exit(126);
        }
        pid_t job = fork();
        if (job == 0) {
            _exit(0);
        }
        if (job < 0 || child_exited(&set) < 0) {
            _exit(125);
        }
        _exit(write(report[1], &job, sizeof(job)) == sizeof(job) ? 0 : 124);
    }
    close(report[1]);
    pid_t job = -1;
    return finish_parent(parent, report[0], &job, sizeof(job)) == 0 ? job : -1;
}

static void nested_owner(int ready, int report)
{
    int result[2] = { (int)getpid(), 1 };
    sigset_t set;
    if (hold_child_signal(&set) < 0) {
        _exit(126);
    }
    pid_t child = fork();
    if (child == 0) {
        _exit(CHILD_EXIT);
    }
    if (child < 0 || child_exited(&set) < 0 || write(ready, "r", 1) != 1) {
        _exit(125);
    }
    close(ready);
    for (int attempt = 0; attempt < MAX_POLLS && getppid() != 1; attempt++) {
        tick();
    }
    for (int attempt = 0; getppid() == 1 && attempt < MAX_POLLS; attempt++) {
        int status;
        pid_t done = waitpid(-1, &status, WNOHANG);
        if (done == child && WIFEXITED(status) && WEXITSTATUS(status) == CHILD_EXIT) {
            result[1] = 0;
            break;
        }
        if (done != 0) {
            result[1] = done < 0 ? 3 : 4;
            break;
        }
        result[1] = 2;
        tick();
    }
    _exit(write(report, result, sizeof(result)) == sizeof(result) ? 0 : 124);
}

static pid_t nested_job(int *outcome)
{
    int report[2];
    int ready[2];
    if (pipe2(report, O_CLOEXEC) < 0 || pipe2(ready, O_CLOEXEC) < 0) {
        return -1;
    }
    pid_t parent = fork();
    if (parent < 0) {
        return -1;
    }
    if (parent == 0) {
        close(report[0]);
        if (setpgid(0, 0) < 0) {
            _exit(126);
        }
        pid_t owner = fork();
        if (owner == 0) {
            close(ready[0]);
            nested_owner(ready[1], report[1]);
        }
        close(ready[1]);
        close(report[1]);
        char byte;
        _exit(owner > 0 && read(ready[0], &byte, 1) == 1 ? 0 : 125);
    }
    close(report[1]);
    close(ready[0]);
    close(ready[1]);
    int result[2] = { -1, -1 };
    if (finish_parent(parent, report[0], result, sizeof(result)) < 0) {
        return -1;
    }
    *outcome = result[1];
    return result[0];
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "worker") == 0) {
        return worker();
    }
    int before = process_count();
    pid_t jobs[JOBS];
    if (getuid() == 0 || geteuid() != getuid() || before < 1 || launch(jobs) != 0) {
        printf("init-reap: FAIL setup uid=%ld before=%d errno=%d\n", (long)getuid(), before, errno);
        return 1;
    }
    printf("init-reap: pass adopted workers=%d before=%d\n", WORKERS, before);
    int failed = 0;
    jobs[WORKERS] = early_job();
    if (jobs[WORKERS] <= 1) {
        puts("init-reap: FAIL early setup");
        return 1;
    }
    puts("init-reap: pass early");
    int outcome = -1;
    jobs[WORKERS + 1] = nested_job(&outcome);
    if (jobs[WORKERS + 1] <= 1) {
        puts("init-reap: FAIL nested setup");
        return 1;
    }
    if (outcome == 0) {
        puts("init-reap: pass nested");
    } else {
        printf("init-reap: FAIL nested result=%d\n", outcome);
        failed = 1;
    }
    for (int index = 0; index < JOBS; index++) {
        if (jobs[index] <= 1) {
            puts("init-reap: FAIL invalid PID");
            return 1;
        }
        for (int prior = 0; prior < index; prior++) {
            if (jobs[prior] == jobs[index]) {
                puts("init-reap: FAIL duplicate PID");
                return 1;
            }
        }
    }
    int remaining = JOBS;
    int after = -1;
    for (int attempt = 0; attempt < MAX_POLLS; attempt++) {
        remaining = 0;
        for (int index = 0; index < JOBS; index++) {
            if (kill(jobs[index], 0) == 0) {
                remaining++;
            } else if (errno != ESRCH) {
                printf("init-reap: FAIL PID %ld errno=%d\n", (long)jobs[index], errno);
                return 1;
            }
        }
        if (remaining == 0 || attempt == MAX_POLLS - 1) {
            after = process_count();
            if (remaining == 0 && after == before) {
                printf("init-reap: pass gone jobs=%d\n", JOBS);
                printf("init-reap: pass count before=%d after=%d\n", before, after);
                if (!failed) {
                    puts("init-reap: PASS");
                }
                return failed;
            }
        }
        tick();
    }
    printf("init-reap: FAIL remaining=%d before=%d after=%d\n", remaining, before, after);
    return 1;
}
