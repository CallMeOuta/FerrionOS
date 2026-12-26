#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CALL_READ (1UL << 10)
#define PROC_WAITPID 0ULL
#define PROC_WAITPGID 3ULL
#define HELD_MS 500L
#define MIN_WAIT_MS 200L
#define ANSWER_MS 10000

extern size_t redox_cur_procfd_v0(void);
extern size_t redox_dup_v1(size_t fd, const uint8_t *buf, size_t len);
extern size_t redox_sys_call_v0(
    size_t fd,
    uint8_t *payload,
    size_t payload_len,
    size_t flags,
    const uint64_t *metadata,
    size_t metadata_len);

typedef enum { ANY_CHILD, ONE_CHILD, SAME_GROUP, ONE_GROUP } target_t;

typedef struct {
    const char *name;
    target_t target;
    int killed;
} wait_case_t;

typedef struct {
    pid_t child;
    pid_t waiter;
} owner_t;

typedef struct {
    long waited_ms;
    long result;
} answer_t;

static long now_ms(void)
{
    struct timespec ts;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void sleep_ms(long ms)
{
    const struct timespec ts = { .tv_sec = ms / 1000L, .tv_nsec = (ms % 1000L) * 1000000L };
    (void)nanosleep(&ts, NULL);
}

static void waiter_main(size_t owner_fd, target_t target, pid_t child, int entered, int answers)
{
    int status = 0;
    uint64_t meta[3] = { PROC_WAITPID, 0, 0 };
    if (target == ONE_CHILD) {
        meta[1] = (uint64_t)child;
    } else if (target == SAME_GROUP) {
        meta[0] = PROC_WAITPGID;
    } else if (target == ONE_GROUP) {
        meta[0] = PROC_WAITPGID;
        meta[1] = (uint64_t)getpgrp();
    }
    if (write(entered, "e", 1) != 1) {
        _exit(1);
    }
    long start = now_ms();
    size_t ret = redox_sys_call_v0(owner_fd, (uint8_t *)&status, sizeof(status), CALL_READ, meta, 3);
    answer_t answer = { now_ms() - start, (long)ret };
    _exit(write(answers, &answer, sizeof(answer)) == (ssize_t)sizeof(answer) ? 0 : 1);
}

static void owner_main(target_t target, int killed, const int hold[2], int report, int answers)
{
    int entered[2];
    size_t owner_fd = redox_dup_v1(redox_cur_procfd_v0(), (const uint8_t *)"", 0);
    if (setpgid(0, 0) != 0 || pipe(entered) != 0 || owner_fd >= (size_t)-4096) {
        _exit(2);
    }
    owner_t owner = { -1, -1 };
    owner.child = fork();
    if (owner.child == 0) {
        char byte;
        (void)close(hold[1]);
        (void)close(report);
        (void)close(answers);
        (void)!read(hold[0], &byte, 1);
        _exit(0);
    }
    if (owner.child < 0) {
        _exit(3);
    }
    owner.waiter = fork();
    if (owner.waiter == 0) {
        (void)close(hold[1]);
        (void)close(report);
        waiter_main(owner_fd, target, owner.child, entered[1], answers);
    }
    char byte;
    if (owner.waiter < 0 || read(entered[0], &byte, 1) != 1) {
        _exit(4);
    }
    sleep_ms(HELD_MS);
    if (write(report, &owner, sizeof(owner)) != (ssize_t)sizeof(owner)) {
        _exit(5);
    }
    if (killed) {
        for (;;) {
            sleep_ms(1000L);
        }
    }
    _exit(0);
}

static int run_case(const wait_case_t *test)
{
    int hold[2];
    int report[2];
    int answers[2];
    if (pipe(hold) != 0 || pipe(report) != 0 || pipe(answers) != 0) {
        printf("exit-waits: FAIL %s pipe errno=%d\n", test->name, errno);
        return 1;
    }
    pid_t pid = fork();
    if (pid == 0) {
        (void)close(report[0]);
        (void)close(answers[0]);
        owner_main(test->target, test->killed, hold, report[1], answers[1]);
    }
    (void)close(hold[0]);
    (void)close(report[1]);
    (void)close(answers[1]);
    int failed = 1;
    int status = 0;
    owner_t owner = { -1, -1 };
    ssize_t got = pid < 0 ? -1 : read(report[0], &owner, sizeof(owner));
    if (got == (ssize_t)sizeof(owner) && test->killed) {
        (void)kill(pid, SIGKILL);
    }
    if (got != (ssize_t)sizeof(owner) || waitpid(pid, &status, 0) != pid) {
        printf("exit-waits: FAIL %s setup status=0x%x errno=%d\n", test->name, status, errno);
    } else {
        struct pollfd ready = { .fd = answers[0], .events = POLLIN };
        answer_t answer = { 0, 0 };
        if (poll(&ready, 1, ANSWER_MS) != 1) {
            printf("exit-waits: FAIL %s no-answer\n", test->name);
            (void)kill(owner.waiter, SIGKILL);
        } else if (read(answers[0], &answer, sizeof(answer)) != (ssize_t)sizeof(answer)) {
            printf("exit-waits: FAIL %s waiter\n", test->name);
        } else if (answer.result != -ECHILD || answer.waited_ms < MIN_WAIT_MS) {
            printf("exit-waits: FAIL %s result=%ld waited=%ld\n", test->name, answer.result, answer.waited_ms);
        } else {
            printf("exit-waits: pass %s\n", test->name);
            failed = 0;
        }
    }
    (void)close(hold[1]);
    (void)close(report[0]);
    (void)close(answers[0]);
    return failed;
}

int main(void)
{
    static const wait_case_t cases[] = {
        { "any-child", ANY_CHILD, 0 },
        { "one-child", ONE_CHILD, 0 },
        { "same-group", SAME_GROUP, 0 },
        { "one-group", ONE_GROUP, 0 },
        { "killed", ANY_CHILD, 1 },
    };
    (void)setvbuf(stdout, NULL, _IOLBF, 0);
    int failed = 0;
    for (size_t index = 0; index < sizeof(cases) / sizeof(cases[0]); index++) {
        failed += run_case(&cases[index]);
    }
    if (failed != 0) {
        printf("exit-waits: %d of %zu cases failed\n", failed, sizeof(cases) / sizeof(cases[0]));
        return 1;
    }
    puts("exit-waits: PASS");
    return 0;
}
