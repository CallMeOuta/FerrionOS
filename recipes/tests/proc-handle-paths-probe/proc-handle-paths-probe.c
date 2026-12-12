#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define NAME "proc-handle-paths-probe"
#define ROUNDS 100
#define RACE_ROUNDS 1000
#define RACE_CALLS 8
#define PROC_CAP 4096
#define FILL_ATTEMPTS 4200
#define TARGET_NOFILE 8192
#define MISSING_SLOT ((size_t)1 << 40)
#define ERRNO_CUTOFF ((size_t)-4096)
#define CALL_FLAG_CONSUME ((size_t)1 << 8)
#define CALL_FLAG_WRITE ((size_t)1 << 9)
#define VERB_DUP2 2
#define VERB_MOVE 6
#define STATUS_DEAD 3
#define STATUS_FORCE_KILLED 4
#define STATUS_UNHANDLED_EXCP 6
#define REPLY_LIMIT_MS 10000
#define READY_LIMIT_MS 5000
#define REQUEST_LIMIT_MS 2000
#define SETTLE_LIMIT_MS 5000
#define EOF_LIMIT_MS 500
#define REAP_LIMIT_MS 5000
#define HELPER_STACK_SIZE (256U * 1024U)
#define STAT_BUF_SIZE 65536
#define PS_BUF_SIZE 65536
#define PS_MAX_LINES 4096
#define PAGE_SENTINEL UINT64_C(0x70726f6368616e64)
#define EXIT_PASS 0
#define EXIT_FAIL 1
#define EXIT_SETUP 2
#define EXIT_RED 100

extern size_t redox_cur_thrfd_v0(void);
extern size_t redox_dup_v1(size_t fd, const uint8_t *buf, size_t len);
extern size_t redox_read_v1(size_t fd, uint8_t *dst_base, size_t dst_len);
extern size_t redox_close_v1(size_t fd);
extern size_t redox_sys_call_v0(
    size_t fd,
    uint8_t *payload,
    size_t payload_len,
    size_t flags,
    const uint64_t *metadata,
    size_t metadata_len
);

enum {
    OP_HELLO = 1,
    OP_TAKE,
    OP_FREE_SLOT,
    OP_PIPE,
    OP_CHECK_KEPT,
    OP_CHECK_ONTO_MOVE,
    OP_CHECK_ONTO_DUP2,
    OP_GO,
    OP_EXIT,
    OP_REPLY,
};

enum {
    METHOD_WRITE_STATUS,
    METHOD_CALL_STATUS,
    METHOD_WRITE_THREAD,
    METHOD_COUNT,
};

typedef struct {
    int32_t op;
    int32_t a;
    int32_t b;
    int32_t c;
} msg_t;

typedef struct {
    long unclosed;
    long handles;
} counts_t;

typedef struct {
    void *stack;
    int shared;
    atomic_int ready;
    atomic_int returned;
    atomic_int err;
    atomic_int status_fd;
    atomic_int dup_fd;
} exit_ctx_t;

typedef struct {
    int method;
    uint64_t *page;
    atomic_int ready;
    atomic_int returned;
    atomic_int err;
    atomic_int mapped;
    atomic_int setup_err;
    atomic_int status_fd;
    atomic_int req_fd;
} request_ctx_t;

static const uint64_t VERBS[2] = { VERB_MOVE, VERB_DUP2 };
static const uint64_t NO_METADATA = 0;

static size_t g_ovd;
static size_t g_ft_own;
static size_t g_ft_child;
static int g_sock = -1;
static pid_t g_child = -1;
static int g_check_pipe[2] = { -1, -1 };
static size_t *g_fill;
static long g_page_size;

static void setup_error(const char *stage, int err) __attribute__((noreturn));
static void child_serve(int sock) __attribute__((noreturn));
static void race_child(int sock) __attribute__((noreturn));

static void setup_error(const char *stage, int err)
{
    printf(NAME ": FAIL setup %s errno=%d\n", stage, err);
    fflush(stdout);
    exit(EXIT_SETUP);
}

static int is_raw_err(size_t r)
{
    return r >= ERRNO_CUTOFF;
}

static int raw_errno(size_t r)
{
    return (int)(0 - r);
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void sleep_ms(long ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000L;
    ts.tv_nsec = (ms % 1000L) * 1000000L;
    (void)nanosleep(&ts, NULL);
}

static size_t dup_named(size_t fd, const char *name)
{
    return redox_dup_v1(fd, (const uint8_t *)name, strlen(name));
}

static int dup_status(void)
{
    size_t fd = dup_named(g_ovd, "status");
    if (is_raw_err(fd)) {
        setup_error("dup-status", raw_errno(fd));
    }
    return (int)fd;
}

static int status_works(size_t fd)
{
    size_t word = 0;
    size_t r = redox_read_v1(fd, (uint8_t *)&word, sizeof(word));
    return !is_raw_err(r) && r == sizeof(word);
}

static int thread_ended(int status_fd)
{
    size_t word = 0;
    size_t r = redox_read_v1((size_t)status_fd, (uint8_t *)&word, sizeof(word));
    if (is_raw_err(r) || r != sizeof(word)) {
        return 0;
    }
    return word == STATUS_DEAD || word == STATUS_FORCE_KILLED || word == STATUS_UNHANDLED_EXCP;
}

static int table_call(size_t table, uint64_t verb, size_t old_fd, size_t new_fd)
{
    size_t payload[2] = { old_fd, new_fd };
    size_t r = redox_sys_call_v0(table, (uint8_t *)payload, sizeof(payload), CALL_FLAG_WRITE, &verb, 1);
    return is_raw_err(r) ? raw_errno(r) : 0;
}

static int wait_readable(int fd, int limit_ms)
{
    struct pollfd p;
    p.fd = fd;
    p.events = POLLIN;
    p.revents = 0;
    int n;
    do {
        n = poll(&p, 1, limit_ms);
    } while (n < 0 && errno == EINTR);
    return n == 1 ? 0 : -1;
}

static int sees_eof(int fd)
{
    if (wait_readable(fd, EOF_LIMIT_MS) != 0) {
        return 0;
    }
    char c;
    ssize_t n;
    do {
        n = read(fd, &c, 1);
    } while (n < 0 && errno == EINTR);
    return n == 0;
}

static int page_readable(const void *page, uint64_t *out)
{
    uint64_t got = 0;
    ssize_t w = write(g_check_pipe[1], page, sizeof(got));
    if (w != (ssize_t)sizeof(got)) {
        return 0;
    }
    if (read(g_check_pipe[0], &got, sizeof(got)) != (ssize_t)sizeof(got)) {
        return 0;
    }
    *out = got;
    return 1;
}

static int page_holds(const void *page, uint64_t want)
{
    uint64_t got = 0;
    return page_readable(page, &got) && got == want;
}

static int wait_flag(atomic_int *flag, int limit_ms)
{
    uint64_t deadline = now_ms() + (uint64_t)limit_ms;
    while (atomic_load_explicit(flag, memory_order_acquire) == 0) {
        if (now_ms() >= deadline) {
            return 0;
        }
        sleep_ms(1);
    }
    return 1;
}

static long read_unclosed(void)
{
    static char buf[STAT_BUF_SIZE];
    static const char key[] = "descriptions_dropped_unclosed:";
    int fd = open("/scheme/sys/stat", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        setup_error("stat-open", errno);
    }
    size_t total = 0;
    while (total + 1 < sizeof(buf)) {
        ssize_t n = read(fd, buf + total, sizeof(buf) - 1 - total);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0) {
            int err = errno;
            (void)close(fd);
            setup_error("stat-read", err);
        }
        if (n == 0) {
            break;
        }
        total += (size_t)n;
    }
    (void)close(fd);
    buf[total] = '\0';
    char *p = strstr(buf, key);
    if (p == NULL) {
        setup_error("stat-key", ENOENT);
    }
    return strtol(p + sizeof(key) - 1, NULL, 10);
}

static long proc_handles(void)
{
    size_t opened = 0;
    int err = 0;
    while (opened < FILL_ATTEMPTS) {
        size_t fd = dup_named(g_ovd, "status");
        if (is_raw_err(fd)) {
            err = raw_errno(fd);
            break;
        }
        g_fill[opened++] = fd;
    }
    for (size_t i = 0; i < opened; i++) {
        (void)redox_close_v1(g_fill[i]);
    }
    if (err != EMFILE || opened > PROC_CAP) {
        setup_error("fill", err);
    }
    return PROC_CAP - (long)opened;
}

static counts_t take_counts(void)
{
    counts_t c;
    c.unclosed = read_unclosed();
    c.handles = proc_handles();
    return c;
}

static int counts_equal(counts_t a, counts_t b)
{
    return a.unclosed == b.unclosed && a.handles == b.handles;
}

static int own_threads(void)
{
    int fd = open("/scheme/proc/ps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    char *buf = malloc(PS_BUF_SIZE);
    if (buf == NULL) {
        (void)close(fd);
        return -1;
    }
    size_t total = 0;
    while (total + 1 < PS_BUF_SIZE) {
        ssize_t n = read(fd, buf + total, PS_BUF_SIZE - 1 - total);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        total += (size_t)n;
    }
    (void)close(fd);
    buf[total] = '\0';
    long my_pid = (long)getpid();
    int found = -1;
    char *p = buf;
    for (int line = 0; line < PS_MAX_LINES && *p != '\0'; line++) {
        char *nl = strchr(p, '\n');
        if (nl != NULL) {
            *nl = '\0';
        }
        long pid = -1;
        long pgid = 0, ppid = 0, sid = 0, ruid = 0, rgid = 0, euid = 0, egid = 0;
        int nthrd = -1;
        if (sscanf(p, "%ld %ld %ld %ld %ld %ld %ld %ld %d",
                &pid, &pgid, &ppid, &sid, &ruid, &rgid, &euid, &egid, &nthrd) == 9 && pid == my_pid) {
            found = nthrd;
            break;
        }
        if (nl == NULL) {
            break;
        }
        p = nl + 1;
    }
    free(buf);
    return found;
}

static int wait_threads(int target)
{
    uint64_t deadline = now_ms() + SETTLE_LIMIT_MS;
    for (;;) {
        if (own_threads() == target) {
            return 0;
        }
        if (now_ms() >= deadline) {
            return -1;
        }
        sleep_ms(10);
    }
}

static int send_msg(int sock, const msg_t *m, int fd)
{
    union {
        struct cmsghdr align;
        char buf[CMSG_SPACE(sizeof(int))];
    } control;
    struct iovec iov;
    struct msghdr msg;
    iov.iov_base = (void *)m;
    iov.iov_len = sizeof(*m);
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    if (fd >= 0) {
        memset(&control, 0, sizeof(control));
        msg.msg_control = control.buf;
        msg.msg_controllen = CMSG_LEN(sizeof(int));
        struct cmsghdr *hdr = CMSG_FIRSTHDR(&msg);
        hdr->cmsg_level = SOL_SOCKET;
        hdr->cmsg_type = SCM_RIGHTS;
        hdr->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(hdr), &fd, sizeof(fd));
    }
    ssize_t n;
    do {
        n = sendmsg(sock, &msg, 0);
    } while (n < 0 && errno == EINTR);
    return n == (ssize_t)sizeof(*m) ? 0 : -1;
}

static int recv_msg(int sock, msg_t *m, int *fd, int limit_ms)
{
    union {
        struct cmsghdr align;
        char buf[CMSG_SPACE(sizeof(int))];
    } control;
    struct iovec iov;
    struct msghdr msg;
    iov.iov_base = m;
    iov.iov_len = sizeof(*m);
    memset(&msg, 0, sizeof(msg));
    memset(&control, 0, sizeof(control));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control.buf;
    msg.msg_controllen = sizeof(control.buf);
    *fd = -1;
    if (wait_readable(sock, limit_ms) != 0) {
        return -1;
    }
    ssize_t n;
    do {
        n = recvmsg(sock, &msg, 0);
    } while (n < 0 && errno == EINTR);
    if (n <= 0) {
        return -1;
    }
    if (msg.msg_controllen > 0) {
        for (struct cmsghdr *hdr = CMSG_FIRSTHDR(&msg); hdr != NULL; hdr = CMSG_NXTHDR(&msg, hdr)) {
            if (hdr->cmsg_level == SOL_SOCKET && hdr->cmsg_type == SCM_RIGHTS
                    && hdr->cmsg_len >= CMSG_LEN(sizeof(int))) {
                memcpy(fd, CMSG_DATA(hdr), sizeof(int));
            }
        }
    }
    size_t got = (size_t)n;
    while (got < sizeof(*m)) {
        if (wait_readable(sock, limit_ms) != 0) {
            return -1;
        }
        ssize_t r = read(sock, (char *)m + got, sizeof(*m) - got);
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0) {
            return -1;
        }
        got += (size_t)r;
    }
    return 0;
}

static void onto_check(int move, int old_fd, int target, int read_end, msg_t *r)
{
    r->a = status_works((size_t)target);
    int old_open = status_works((size_t)old_fd);
    r->b = move ? !old_open : old_open;
    r->c = sees_eof(read_end);
    (void)close(target);
    (void)close(old_fd);
    (void)close(read_end);
}

static void child_serve(int sock)
{
    size_t ft = dup_named(redox_cur_thrfd_v0(), "filetable");
    msg_t m = { OP_HELLO, is_raw_err(ft) ? raw_errno(ft) : 0, -1, 0 };
    if (send_msg(sock, &m, is_raw_err(ft) ? -1 : (int)ft) != 0) {
        _exit(EXIT_SETUP);
    }
    if (!is_raw_err(ft)) {
        (void)close((int)ft);
    }
    for (;;) {
        int fd = -1;
        if (recv_msg(sock, &m, &fd, -1) != 0 || m.op == OP_EXIT) {
            _exit(EXIT_PASS);
        }
        msg_t r = { OP_REPLY, 0, 0, 0 };
        if (m.op == OP_TAKE) {
            r.a = fd;
        } else if (m.op == OP_FREE_SLOT) {
            int t = dup(sock);
            r.a = t;
            if (t >= 0) {
                (void)close(t);
            }
        } else if (m.op == OP_PIPE) {
            int p[2];
            if (pipe(p) == 0) {
                r.a = p[0];
                r.b = p[1];
            } else {
                r.a = -1;
                r.b = -1;
            }
        } else if (m.op == OP_CHECK_KEPT) {
            r.a = status_works((size_t)m.a);
            (void)close(m.a);
        } else if (m.op == OP_CHECK_ONTO_MOVE || m.op == OP_CHECK_ONTO_DUP2) {
            onto_check(m.op == OP_CHECK_ONTO_MOVE, m.a, m.b, m.c, &r);
        } else if (fd >= 0) {
            (void)close(fd);
        }
        if (send_msg(sock, &r, -1) != 0) {
            _exit(EXIT_SETUP);
        }
    }
}

static void race_child(int sock)
{
    size_t thr = redox_cur_thrfd_v0();
    size_t ft = dup_named(thr, "filetable");
    size_t st = dup_named(thr, "status");
    msg_t m = { OP_HELLO, 0, is_raw_err(st) ? -1 : (int)st, 0 };
    if (is_raw_err(ft) || send_msg(sock, &m, (int)ft) != 0) {
        _exit(EXIT_SETUP);
    }
    (void)close((int)ft);
    int fd = -1;
    (void)recv_msg(sock, &m, &fd, REPLY_LIMIT_MS);
    _exit(EXIT_PASS);
}

static pid_t spawn_child(void (*serve)(int), int *sock_out, size_t *table_out, int *extra_out)
{
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        setup_error("socketpair", errno);
    }
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        setup_error("fork", errno);
    }
    if (pid == 0) {
        (void)close(sv[0]);
        serve(sv[1]);
        _exit(EXIT_SETUP);
    }
    (void)close(sv[1]);
    msg_t m = { 0, 0, -1, 0 };
    int fd = -1;
    if (recv_msg(sv[0], &m, &fd, REPLY_LIMIT_MS) != 0 || m.op != OP_HELLO || fd < 0) {
        setup_error("child-filetable", m.op == OP_HELLO && m.a != 0 ? m.a : EPROTO);
    }
    *sock_out = sv[0];
    *table_out = (size_t)fd;
    *extra_out = m.b;
    return pid;
}

static void reap(pid_t pid)
{
    uint64_t deadline = now_ms() + REAP_LIMIT_MS;
    int st = 0;
    for (;;) {
        pid_t got = waitpid(pid, &st, WNOHANG);
        if (got == pid || (got < 0 && errno != EINTR)) {
            return;
        }
        if (now_ms() >= deadline) {
            (void)kill(pid, SIGKILL);
            (void)waitpid(pid, &st, 0);
            return;
        }
        sleep_ms(1);
    }
}

static msg_t child_ask(int32_t op, int32_t a, int32_t b, int32_t c, int fd)
{
    msg_t m = { op, a, b, c };
    if (send_msg(g_sock, &m, fd) != 0) {
        setup_error("child-send", errno);
    }
    msg_t r = { 0, 0, 0, 0 };
    int rfd = -1;
    if (recv_msg(g_sock, &r, &rfd, REPLY_LIMIT_MS) != 0 || r.op != OP_REPLY) {
        setup_error("child-reply", ETIMEDOUT);
    }
    if (rfd >= 0) {
        (void)close(rfd);
    }
    return r;
}

static int give_child_status(void)
{
    int s = dup_status();
    msg_t r = child_ask(OP_TAKE, 0, 0, 0, s);
    (void)close(s);
    if (r.a < 0) {
        setup_error("child-take", EBADF);
    }
    return r.a;
}

static void setup(void)
{
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
        setup_error("getrlimit", errno);
    }
    if (rl.rlim_cur < TARGET_NOFILE) {
        rl.rlim_cur = rl.rlim_max < TARGET_NOFILE ? rl.rlim_max : TARGET_NOFILE;
        if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
            setup_error("setrlimit", errno);
        }
    }
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0 || rl.rlim_cur < PROC_CAP + 64) {
        setup_error("nofile", EMFILE);
    }
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        setup_error("sigpipe", errno);
    }
    g_page_size = sysconf(_SC_PAGESIZE);
    if (g_page_size <= 0) {
        setup_error("pagesize", EINVAL);
    }
    g_fill = calloc(FILL_ATTEMPTS, sizeof(size_t));
    if (g_fill == NULL) {
        setup_error("calloc", ENOMEM);
    }
    if (pipe(g_check_pipe) != 0) {
        setup_error("pipe", errno);
    }
    size_t ovd = dup_named(redox_cur_thrfd_v0(), "open_via_dup");
    if (is_raw_err(ovd)) {
        setup_error("dup-thread", raw_errno(ovd));
    }
    g_ovd = ovd;
    size_t ft = dup_named(g_ovd, "filetable");
    if (is_raw_err(ft)) {
        setup_error("dup-filetable", raw_errno(ft));
    }
    g_ft_own = ft;
}

static void start_child(void)
{
    int unused = 0;
    g_child = spawn_child(child_serve, &g_sock, &g_ft_child, &unused);
}

static void stop_child(void)
{
    msg_t m = { OP_EXIT, 0, 0, 0 };
    (void)send_msg(g_sock, &m, -1);
    (void)close(g_sock);
    g_sock = -1;
    reap(g_child);
    (void)close((int)g_ft_child);
}

static int case_refused_missing_slot(int *red)
{
    counts_t before = take_counts();
    int kept[2][2] = { { 0, 0 }, { 0, 0 } };
    int refused[2][2] = { { 0, 0 }, { 0, 0 } };
    long unclosed[2] = { 0, 0 };
    for (int v = 0; v < 2; v++) {
        long start = read_unclosed();
        for (int round = 0; round < ROUNDS; round++) {
            for (int child = 0; child < 2; child++) {
                int s = child ? give_child_status() : dup_status();
                if (table_call(child ? g_ft_child : g_ft_own, VERBS[v], (size_t)s, MISSING_SLOT) != 0) {
                    refused[v][child]++;
                }
                if (child) {
                    kept[v][child] += child_ask(OP_CHECK_KEPT, s, 0, 0, -1).a != 0;
                } else {
                    kept[v][child] += status_works((size_t)s);
                    (void)close(s);
                }
            }
        }
        unclosed[v] = read_unclosed() - start;
    }
    counts_t after = take_counts();
    int part_ok[2];
    for (int v = 0; v < 2; v++) {
        part_ok[v] = kept[v][0] == ROUNDS && kept[v][1] == ROUNDS
            && refused[v][0] == ROUNDS && refused[v][1] == ROUNDS && unclosed[v] == 0;
    }
    int ok = part_ok[0] && part_ok[1] && counts_equal(before, after);
    printf(NAME ": %s refused-missing-slot rounds=%d refused=%d/%d own_move_kept=%d/%d child_move_kept=%d/%d own_dup2_kept=%d/%d child_dup2_kept=%d/%d move_unclosed=%+ld dup2_unclosed=%+ld unclosed=%ld->%ld proc_handles=%ld->%ld\n",
        ok ? "pass" : "FAIL", ROUNDS,
        refused[0][0] + refused[0][1] + refused[1][0] + refused[1][1], 4 * ROUNDS,
        kept[0][0], ROUNDS, kept[0][1], ROUNDS, kept[1][0], ROUNDS, kept[1][1], ROUNDS,
        unclosed[0], unclosed[1], before.unclosed, after.unclosed, before.handles, after.handles);
    fflush(stdout);
    *red = refused[0][0] + refused[0][1] + refused[1][0] + refused[1][1] == 4 * ROUNDS
        && kept[0][0] == 0 && kept[0][1] == 0 && kept[1][0] == ROUNDS && kept[1][1] == ROUNDS
        && unclosed[0] == 2 * ROUNDS && unclosed[1] == 0
        && after.unclosed - before.unclosed == 2 * ROUNDS
        && after.handles - before.handles == 2 * ROUNDS;
    return ok;
}

static int case_old_not_open(int *red)
{
    counts_t before = take_counts();
    int kept[2][2] = { { 0, 0 }, { 0, 0 } };
    int ebadf[2][2] = { { 0, 0 }, { 0, 0 } };
    for (int v = 0; v < 2; v++) {
        for (int round = 0; round < ROUNDS; round++) {
            for (int child = 0; child < 2; child++) {
                if (child) {
                    int s = give_child_status();
                    msg_t f = child_ask(OP_FREE_SLOT, 0, 0, 0, -1);
                    if (f.a < 0) {
                        setup_error("child-free-slot", EMFILE);
                    }
                    ebadf[v][child] += table_call(g_ft_child, VERBS[v], (size_t)f.a, (size_t)s) == EBADF;
                    kept[v][child] += child_ask(OP_CHECK_KEPT, s, 0, 0, -1).a != 0;
                } else {
                    int s = dup_status();
                    int free_slot = dup_status();
                    (void)close(free_slot);
                    ebadf[v][child] += table_call(g_ft_own, VERBS[v], (size_t)free_slot, (size_t)s) == EBADF;
                    kept[v][child] += status_works((size_t)s);
                    (void)close(s);
                }
            }
        }
    }
    counts_t after = take_counts();
    int ok = counts_equal(before, after);
    for (int v = 0; v < 2; v++) {
        for (int child = 0; child < 2; child++) {
            ok = ok && kept[v][child] == ROUNDS && ebadf[v][child] == ROUNDS;
        }
    }
    printf(NAME ": %s old-not-open rounds=%d ebadf=%d/%d own_move_kept=%d/%d child_move_kept=%d/%d own_dup2_kept=%d/%d child_dup2_kept=%d/%d unclosed=%ld->%ld proc_handles=%ld->%ld\n",
        ok ? "pass" : "FAIL", ROUNDS,
        ebadf[0][0] + ebadf[0][1] + ebadf[1][0] + ebadf[1][1], 4 * ROUNDS,
        kept[0][0], ROUNDS, kept[0][1], ROUNDS, kept[1][0], ROUNDS, kept[1][1], ROUNDS,
        before.unclosed, after.unclosed, before.handles, after.handles);
    fflush(stdout);
    *red = ebadf[0][0] + ebadf[0][1] + ebadf[1][0] + ebadf[1][1] == 4 * ROUNDS
        && kept[0][0] + kept[0][1] + kept[1][0] + kept[1][1] == 0
        && counts_equal(before, after);
    return ok;
}

static int case_onto_open_target(void)
{
    counts_t before = take_counts();
    int done = 0, holds = 0, old_ok = 0, closed = 0;
    for (int v = 0; v < 2; v++) {
        for (int round = 0; round < ROUNDS; round++) {
            for (int child = 0; child < 2; child++) {
                int s;
                int read_end;
                int write_end;
                if (child) {
                    s = give_child_status();
                    msg_t p = child_ask(OP_PIPE, 0, 0, 0, -1);
                    if (p.a < 0 || p.b < 0) {
                        setup_error("child-pipe", EMFILE);
                    }
                    read_end = p.a;
                    write_end = p.b;
                } else {
                    s = dup_status();
                    int p[2];
                    if (pipe(p) != 0) {
                        setup_error("pipe", errno);
                    }
                    read_end = p[0];
                    write_end = p[1];
                }
                done += table_call(child ? g_ft_child : g_ft_own, VERBS[v], (size_t)s, (size_t)write_end) == 0;
                msg_t r = { OP_REPLY, 0, 0, 0 };
                if (child) {
                    r = child_ask(v == 0 ? OP_CHECK_ONTO_MOVE : OP_CHECK_ONTO_DUP2, s, write_end, read_end, -1);
                } else {
                    onto_check(v == 0, s, write_end, read_end, &r);
                }
                holds += r.a != 0;
                old_ok += r.b != 0;
                closed += r.c != 0;
            }
        }
    }
    counts_t after = take_counts();
    int total = 4 * ROUNDS;
    int ok = done == total && holds == total && old_ok == total && closed == total && counts_equal(before, after);
    printf(NAME ": %s onto-open-target rounds=%d done=%d/%d target_holds=%d/%d old_slot=%d/%d replaced_closed=%d/%d unclosed=%ld->%ld proc_handles=%ld->%ld\n",
        ok ? "pass" : "FAIL", ROUNDS, done, total, holds, total, old_ok, total, closed, total,
        before.unclosed, after.unclosed, before.handles, after.handles);
    fflush(stdout);
    return ok;
}

static void *consume_worker(void *arg)
{
    exit_ctx_t *c = (exit_ctx_t *)arg;
    size_t st = dup_named(redox_cur_thrfd_v0(), "status");
    if (is_raw_err(st)) {
        atomic_store_explicit(&c->err, raw_errno(st), memory_order_relaxed);
        atomic_store_explicit(&c->returned, 1, memory_order_release);
        atomic_store_explicit(&c->ready, 1, memory_order_release);
        return NULL;
    }
    atomic_store_explicit(&c->status_fd, (int)st, memory_order_relaxed);
    if (c->shared) {
        atomic_store_explicit(&c->dup_fd, dup((int)st), memory_order_relaxed);
    }
    atomic_store_explicit(&c->ready, 1, memory_order_release);
    size_t payload[3] = { SIZE_MAX, (size_t)c->stack, HELPER_STACK_SIZE };
    size_t rc = redox_sys_call_v0(st, (uint8_t *)payload, sizeof(payload),
        CALL_FLAG_WRITE | CALL_FLAG_CONSUME, &NO_METADATA, 0);
    atomic_store_explicit(&c->err, is_raw_err(rc) ? raw_errno(rc) : 0, memory_order_relaxed);
    atomic_store_explicit(&c->returned, 1, memory_order_release);
    return NULL;
}

static int consume_round(int shared, int base_threads)
{
    exit_ctx_t *c = calloc(1, sizeof(*c));
    if (c == NULL) {
        setup_error("calloc", ENOMEM);
    }
    c->shared = shared;
    atomic_store(&c->status_fd, -1);
    atomic_store(&c->dup_fd, -1);
    c->stack = mmap(NULL, HELPER_STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (c->stack == MAP_FAILED) {
        setup_error("mmap-stack", errno);
    }
    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);
    if (rc == 0) {
        rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    }
    if (rc == 0) {
        rc = pthread_attr_setstack(&attr, c->stack, HELPER_STACK_SIZE);
    }
    pthread_t tid;
    if (rc == 0) {
        rc = pthread_create(&tid, &attr, consume_worker, c);
    }
    (void)pthread_attr_destroy(&attr);
    if (rc != 0) {
        setup_error("thread-create", rc);
    }
    if (!wait_flag(&c->ready, READY_LIMIT_MS)) {
        setup_error("thread-ready", ETIMEDOUT);
    }
    int settled = wait_threads(base_threads) == 0;
    int returned = atomic_load_explicit(&c->returned, memory_order_acquire);
    int st = atomic_load_explicit(&c->status_fd, memory_order_relaxed);
    int dfd = atomic_load_explicit(&c->dup_fd, memory_order_relaxed);
    int gone = st >= 0 && fcntl(st, F_GETFL) < 0 && errno == EBADF;
    uint64_t word = 0;
    int unmapped = !page_readable(c->stack, &word);
    int shared_dead = 1;
    if (shared) {
        size_t status = SIZE_MAX;
        size_t r = dfd >= 0 ? redox_read_v1((size_t)dfd, (uint8_t *)&status, sizeof(status)) : (size_t)-EBADF;
        shared_dead = !is_raw_err(r) && r == sizeof(status)
            && (status == STATUS_DEAD || status == STATUS_FORCE_KILLED);
        if (dfd >= 0) {
            (void)close(dfd);
        }
    }
    if (st >= 0) {
        (void)close(st);
    }
    int ok = !returned && settled && gone && unmapped && shared_dead;
    if (!returned) {
        free(c);
    }
    return ok;
}

static int case_consuming_self_end(void)
{
    counts_t before = take_counts();
    int base = own_threads();
    if (base < 1) {
        setup_error("ps", EIO);
    }
    int sole = 0;
    int shared = 0;
    for (int round = 0; round < ROUNDS && sole + shared == 2 * round; round++) {
        sole += consume_round(0, base);
        shared += consume_round(1, base);
    }
    counts_t after = take_counts();
    int ok = sole == ROUNDS && shared == ROUNDS && counts_equal(before, after);
    printf(NAME ": %s consuming-self-end rounds=%d sole_ended=%d/%d shared_ended=%d/%d unclosed=%ld->%ld proc_handles=%ld->%ld\n",
        ok ? "pass" : "FAIL", ROUNDS, sole, ROUNDS, shared, ROUNDS,
        before.unclosed, after.unclosed, before.handles, after.handles);
    fflush(stdout);
    return ok;
}

static void *request_worker(void *arg)
{
    request_ctx_t *c = (request_ctx_t *)arg;
    size_t thr = redox_cur_thrfd_v0();
    size_t st = dup_named(thr, "status");
    if (is_raw_err(st)) {
        atomic_store_explicit(&c->setup_err, raw_errno(st), memory_order_relaxed);
        atomic_store_explicit(&c->ready, 1, memory_order_release);
        return NULL;
    }
    size_t req = st;
    if (c->method == METHOD_WRITE_THREAD) {
        req = dup_named(thr, "open_via_dup");
        if (is_raw_err(req)) {
            atomic_store_explicit(&c->setup_err, raw_errno(req), memory_order_relaxed);
            (void)close((int)st);
            atomic_store_explicit(&c->ready, 1, memory_order_release);
            return NULL;
        }
        atomic_store_explicit(&c->req_fd, (int)req, memory_order_relaxed);
    }
    atomic_store_explicit(&c->status_fd, (int)st, memory_order_relaxed);
    atomic_store_explicit(&c->ready, 1, memory_order_release);
    size_t payload[3] = { SIZE_MAX, (size_t)c->page, (size_t)g_page_size };
    int err = 0;
    if (c->method == METHOD_CALL_STATUS) {
        size_t rc = redox_sys_call_v0(req, (uint8_t *)payload, sizeof(payload), CALL_FLAG_WRITE, &NO_METADATA, 0);
        err = is_raw_err(rc) ? raw_errno(rc) : 0;
    } else {
        ssize_t n = write((int)req, payload, sizeof(payload));
        err = n < 0 ? errno : 0;
    }
    atomic_store_explicit(&c->err, err, memory_order_relaxed);
    atomic_store_explicit(&c->mapped, page_holds(c->page, PAGE_SENTINEL), memory_order_relaxed);
    atomic_store_explicit(&c->returned, 1, memory_order_release);
    return NULL;
}

static int request_round(int method, int *ended, int *timed_out, int *mapped)
{
    uint64_t *page = mmap(NULL, (size_t)g_page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED) {
        setup_error("mmap-page", errno);
    }
    page[0] = PAGE_SENTINEL;
    request_ctx_t *c = calloc(1, sizeof(*c));
    if (c == NULL) {
        setup_error("calloc", ENOMEM);
    }
    c->method = method;
    c->page = page;
    atomic_store(&c->status_fd, -1);
    atomic_store(&c->req_fd, -1);
    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);
    if (rc == 0) {
        rc = pthread_attr_setstacksize(&attr, HELPER_STACK_SIZE);
    }
    pthread_t tid;
    if (rc == 0) {
        rc = pthread_create(&tid, &attr, request_worker, c);
    }
    (void)pthread_attr_destroy(&attr);
    if (rc != 0) {
        setup_error("thread-create", rc);
    }
    if (!wait_flag(&c->ready, READY_LIMIT_MS)) {
        setup_error("thread-ready", ETIMEDOUT);
    }
    int setup_err = atomic_load_explicit(&c->setup_err, memory_order_relaxed);
    if (setup_err != 0) {
        (void)pthread_join(tid, NULL);
        setup_error("thread-dup", setup_err);
    }
    int st = atomic_load_explicit(&c->status_fd, memory_order_relaxed);
    int outcome = 0;
    uint64_t deadline = now_ms() + REQUEST_LIMIT_MS;
    while (outcome == 0) {
        if (atomic_load_explicit(&c->returned, memory_order_acquire) != 0) {
            outcome = 1;
        } else if (thread_ended(st)) {
            outcome = atomic_load_explicit(&c->returned, memory_order_acquire) != 0 ? 1 : 2;
        } else if (now_ms() >= deadline) {
            outcome = 3;
        } else {
            sleep_ms(1);
        }
    }
    int ok = 0;
    if (outcome == 1) {
        (void)pthread_join(tid, NULL);
        int was_mapped = atomic_load_explicit(&c->mapped, memory_order_relaxed);
        *mapped += was_mapped;
        ok = atomic_load_explicit(&c->err, memory_order_relaxed) == EINVAL && was_mapped;
    } else if (outcome == 2) {
        (*ended)++;
    } else {
        (*timed_out)++;
    }
    (void)close(st);
    int req = atomic_load_explicit(&c->req_fd, memory_order_relaxed);
    if (req >= 0) {
        (void)close(req);
    }
    if (outcome != 3) {
        (void)munmap(page, (size_t)g_page_size);
        free(c);
    }
    return ok;
}

static int case_self_end_refused(int *red)
{
    counts_t before = take_counts();
    int base = own_threads();
    if (base < 1) {
        setup_error("ps", EIO);
    }
    int refused[METHOD_COUNT] = { 0, 0, 0 };
    int ended = 0;
    int timed_out = 0;
    int mapped = 0;
    for (int round = 0; round < ROUNDS && timed_out == 0; round++) {
        for (int method = 0; method < METHOD_COUNT; method++) {
            refused[method] += request_round(method, &ended, &timed_out, &mapped);
        }
    }
    int settled = wait_threads(base) == 0;
    counts_t after = take_counts();
    int ok = refused[METHOD_WRITE_STATUS] == ROUNDS && refused[METHOD_CALL_STATUS] == ROUNDS
        && refused[METHOD_WRITE_THREAD] == ROUNDS && ended == 0 && timed_out == 0
        && counts_equal(before, after);
    printf(NAME ": %s self-end-refused rounds=%d write_status=%d/%d call_status=%d/%d write_thread=%d/%d ended=%d timed_out=%d mapped=%d/%d threads_settled=%d unclosed=%ld->%ld proc_handles=%ld->%ld\n",
        ok ? "pass" : "FAIL", ROUNDS,
        refused[METHOD_WRITE_STATUS], ROUNDS, refused[METHOD_CALL_STATUS], ROUNDS,
        refused[METHOD_WRITE_THREAD], ROUNDS, ended, timed_out, mapped, METHOD_COUNT * ROUNDS,
        settled, before.unclosed, after.unclosed, before.handles, after.handles);
    fflush(stdout);
    *red = refused[METHOD_WRITE_STATUS] + refused[METHOD_CALL_STATUS] + refused[METHOD_WRITE_THREAD] == 0
        && ended == METHOD_COUNT * ROUNDS && timed_out == 0 && mapped == 0
        && after.unclosed == before.unclosed
        && after.handles - before.handles == METHOD_COUNT * ROUNDS;
    return ok;
}

static int case_exit_race(void)
{
    counts_t before = take_counts();
    int succeeded = 0;
    int failed = 0;
    for (int round = 0; round < RACE_ROUNDS; round++) {
        int sock = -1;
        size_t table = 0;
        int st = -1;
        pid_t pid = spawn_child(race_child, &sock, &table, &st);
        if (st < 0) {
            setup_error("race-status", EBADF);
        }
        msg_t go = { OP_GO, 0, 0, 0 };
        if (send_msg(sock, &go, -1) != 0) {
            setup_error("race-go", errno);
        }
        for (int k = 0; k < RACE_CALLS; k++) {
            int err = (k % 2 == 0)
                ? table_call(table, VERB_DUP2, (size_t)st, (size_t)st + 1 + (size_t)k)
                : table_call(table, VERB_MOVE, (size_t)st + (size_t)k, (size_t)st + 1 + (size_t)k);
            if (err == 0) {
                succeeded++;
            } else {
                failed++;
            }
        }
        (void)close(sock);
        reap(pid);
        (void)close((int)table);
    }
    counts_t after = take_counts();
    int ok = counts_equal(before, after);
    printf(NAME ": %s exit-race rounds=%d calls=%d succeeded=%d failed=%d unclosed=%ld->%ld proc_handles=%ld->%ld\n",
        ok ? "pass" : "FAIL", RACE_ROUNDS, RACE_ROUNDS * RACE_CALLS, succeeded, failed,
        before.unclosed, after.unclosed, before.handles, after.handles);
    fflush(stdout);
    return ok;
}

int main(int argc, char **argv)
{
    int race = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--exit-race") == 0) {
            race = 1;
        } else {
            printf(NAME ": FAIL setup argument=%s\n", argv[i]);
            return EXIT_SETUP;
        }
    }
    setup();
    start_child();
    int red1 = 0;
    int red2 = 0;
    int red4 = 0;
    int ok1 = case_refused_missing_slot(&red1);
    int ok2 = case_old_not_open(&red2);
    int ok3 = case_onto_open_target();
    stop_child();
    int ok5 = case_consuming_self_end();
    int ok4 = case_self_end_refused(&red4);
    int ok6 = race ? case_exit_race() : 1;
    if (ok1 && ok2 && ok3 && ok4 && ok5 && ok6) {
        printf(NAME ": PASS\n");
        return EXIT_PASS;
    }
    if (!race && red1 && red2 && ok3 && red4 && ok5) {
        printf(NAME ": FAIL red\n");
        return EXIT_RED;
    }
    printf(NAME ": FAIL\n");
    return EXIT_FAIL;
}
