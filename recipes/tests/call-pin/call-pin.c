#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ERRNO_CUTOFF ((size_t)-4096)
#define RED_EXIT_CODE 100
#define WAIT_TIMEOUT_MS 5000
#define FILL_BYTE 0x5A
#define INIT_BYTE 0xA5
#define WRITE_BYTE 0x3C
#define NEIGHBOUR_BYTE 0x77

#define GRANT_PINNED 0x00000080UL
#define GRANT_CHUNK 32
#define MAX_GRANT_READS 1024

#define OPCODE_CLOSE 3
#define OPCODE_READ 5
#define OPCODE_WRITE 6
#define OPCODE_CANCEL 25
#define OPCODE_CLOSE_MSG 27
#define SQE_ONEWAY 1
#define K_ECANCELED 125

#define SYS_MREMAP_NR 155UL
#define MREMAP_K_FIXED 1UL
#define MREMAP_K_FIXED_REPLACE 3UL

#define ADDRSPACE_OP_MMAP 0UL
#define ADDRSPACE_OP_MUNMAP 1UL
#define ADDRSPACE_OP_MPROTECT 2UL
#define ADDRSPACE_OP_TRANSFER 3UL

#define K_PROT_NONE 0x00000000UL
#define K_PROT_EXEC 0x00010000UL
#define K_PROT_WRITE 0x00020000UL
#define K_PROT_READ 0x00040000UL
#define K_MAP_SHARED 0x0001UL
#define K_MAP_PRIVATE 0x0002UL
#define K_MAP_FIXED 0x0004UL

extern size_t redox_cur_thrfd_v0(void);
extern size_t redox_dup_v1(size_t fd, const uint8_t *buf, size_t len);
extern size_t redox_read_v1(size_t fd, uint8_t *buf, size_t len);
extern size_t redox_write_v1(size_t fd, const uint8_t *buf, size_t len);
extern size_t redox_close_v1(size_t fd);

typedef struct {
    size_t base;
    size_t size;
    size_t flags;
    uint64_t offset;
} grant_desc_t;

typedef struct {
    uint64_t offset;
    size_t number;
    size_t flags;
    uint8_t internal_flags;
} new_fd_params_t;

typedef struct {
    uint8_t opcode;
    uint8_t sqe_flags;
    uint16_t rsvd;
    uint32_t tag;
    uint64_t args[6];
    uint64_t caller;
} sqe_t;

typedef struct {
    uint8_t flags;
    uint8_t extra_raw[3];
    uint32_t tag;
    uint64_t result;
} cqe_t;

_Static_assert(sizeof(new_fd_params_t) == 32, "new_fd_params size");
_Static_assert(sizeof(sqe_t) == 64, "sqe size");
_Static_assert(sizeof(cqe_t) == 16, "cqe size");

static int is_raw_err(size_t ret)
{
    return ret >= ERRNO_CUTOFF;
}

static int raw_errno(size_t ret)
{
    return (int)(-(intptr_t)ret);
}

static size_t raw_mremap(
    size_t old_addr,
    size_t old_size,
    size_t new_addr,
    size_t new_size,
    size_t flags
)
{
    register size_t rax __asm__("rax") = SYS_MREMAP_NR;
    register size_t rdi __asm__("rdi") = old_addr;
    register size_t rsi __asm__("rsi") = old_size;
    register size_t rdx __asm__("rdx") = new_addr;
    register size_t r10 __asm__("r10") = new_size;
    register size_t r8 __asm__("r8") = flags;
    __asm__ volatile(
        "syscall"
        : "+r"(rax)
        : "r"(rdi), "r"(rsi), "r"(rdx), "r"(r10), "r"(r8)
        : "rcx", "r11", "r9", "memory"
    );
    return rax;
}

static void sleep_ms(unsigned int ms)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000U);
    ts.tv_nsec = (long)((ms % 1000U) * 1000000U);
    (void)nanosleep(&ts, NULL);
}

static int check_bytes(const uint8_t *buf, size_t len, uint8_t expected)
{
    for (size_t i = 0; i < len; i++) {
        if (buf[i] != expected) {
            return 0;
        }
    }
    return 1;
}

static int write_full(int fd, const void *buf, size_t len)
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

static int read_full(int fd, void *buf, size_t len)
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

static int send_byte(int fd, uint8_t b)
{
    return write_full(fd, &b, 1);
}

static int recv_byte(int fd, uint8_t *b)
{
    return read_full(fd, b, 1);
}

static int open_own_addrspace(size_t *out_fd)
{
    static const uint8_t name[] = "addrspace";
    size_t fd = redox_dup_v1(redox_cur_thrfd_v0(), name, sizeof(name) - 1);
    if (is_raw_err(fd)) {
        return -raw_errno(fd);
    }
    *out_fd = fd;
    return 0;
}

static int open_empty_addrspace(size_t base_as, size_t *out_fd)
{
    static const uint8_t name[] = "empty";
    size_t fd = redox_dup_v1(base_as, name, sizeof(name) - 1);
    if (is_raw_err(fd)) {
        return -raw_errno(fd);
    }
    *out_fd = fd;
    return 0;
}

static size_t as_op_mmap(size_t dst_as, size_t src_fd, size_t offset, size_t addr, size_t len, size_t flags)
{
    size_t words[6] = {ADDRSPACE_OP_MMAP, src_fd, offset, addr, len, flags};
    return redox_write_v1(dst_as, (const uint8_t *)words, sizeof(words));
}

static size_t as_op_transfer(size_t dst_as, size_t src_as, size_t src_addr, size_t dst_addr, size_t len, size_t flags)
{
    size_t words[6] = {ADDRSPACE_OP_TRANSFER, src_as, src_addr, dst_addr, len, flags};
    return redox_write_v1(dst_as, (const uint8_t *)words, sizeof(words));
}

static size_t as_op_munmap(size_t target_as, size_t addr, size_t len)
{
    size_t words[3] = {ADDRSPACE_OP_MUNMAP, addr, len};
    return redox_write_v1(target_as, (const uint8_t *)words, sizeof(words));
}

static size_t as_op_mprotect(size_t target_as, size_t addr, size_t len, size_t flags)
{
    size_t words[4] = {ADDRSPACE_OP_MPROTECT, addr, len, flags};
    return redox_write_v1(target_as, (const uint8_t *)words, sizeof(words));
}

static int count_pinned_grants_in(size_t as_fd, size_t *out_count)
{
    grant_desc_t buf[GRANT_CHUNK];
    size_t pinned = 0;
    for (int iter = 0; iter < MAX_GRANT_READS; iter++) {
        size_t r = redox_read_v1(as_fd, (uint8_t *)buf, sizeof(buf));
        if (is_raw_err(r)) {
            int err = raw_errno(r);
            if (err == EINTR) {
                continue;
            }
            return -err;
        }
        if (r == 0) {
            *out_count = pinned;
            return 0;
        }
        size_t n = r / sizeof(grant_desc_t);
        for (size_t i = 0; i < n; i++) {
            if ((buf[i].flags & GRANT_PINNED) != 0) {
                pinned++;
            }
        }
    }
    return -E2BIG;
}

static int count_own_pinned_grants(size_t *out_count)
{
    size_t as_fd = 0;
    int rc = open_own_addrspace(&as_fd);
    if (rc != 0) {
        return rc;
    }
    rc = count_pinned_grants_in(as_fd, out_count);
    (void)redox_close_v1(as_fd);
    return rc;
}

static int has_grant_at(size_t as_fd, size_t base_addr)
{
    grant_desc_t buf[GRANT_CHUNK];
    if (lseek((int)as_fd, 0, SEEK_SET) != 0) {
        return -1;
    }
    for (int iter = 0; iter < MAX_GRANT_READS; iter++) {
        size_t r = redox_read_v1(as_fd, (uint8_t *)buf, sizeof(buf));
        if (is_raw_err(r)) {
            if (raw_errno(r) == EINTR) {
                continue;
            }
            return -1;
        }
        if (r == 0) {
            return 0;
        }
        size_t n = r / sizeof(grant_desc_t);
        for (size_t i = 0; i < n; i++) {
            if (buf[i].base == base_addr) {
                return 1;
            }
        }
    }
    return -1;
}

static int create_scheme_pair(size_t *sock_out, size_t *client_out)
{
    static const uint8_t create_name[] = "create-scheme";
    int cap_fd = open("/scheme/namespace/scheme-creation-cap", O_RDONLY | O_CLOEXEC);
    if (cap_fd < 0) {
        return -errno;
    }
    size_t sock_fd = redox_dup_v1((size_t)cap_fd, create_name, sizeof(create_name) - 1);
    (void)close(cap_fd);
    if (is_raw_err(sock_fd)) {
        return -raw_errno(sock_fd);
    }
    new_fd_params_t params;
    memset(&params, 0, sizeof(params));
    params.offset = 0;
    params.number = 1;
    params.flags = (size_t)O_RDWR;
    params.internal_flags = 0;
    size_t client_fd = redox_dup_v1(sock_fd, (const uint8_t *)&params, sizeof(params));
    if (is_raw_err(client_fd)) {
        int err = raw_errno(client_fd);
        (void)redox_close_v1(sock_fd);
        return -err;
    }
    *sock_out = sock_fd;
    *client_out = client_fd;
    return 0;
}

static int read_sqe(size_t sock_fd, sqe_t *sqe)
{
    for (;;) {
        size_t r = redox_read_v1(sock_fd, (uint8_t *)sqe, sizeof(*sqe));
        if (is_raw_err(r)) {
            int err = raw_errno(r);
            if (err == EINTR) {
                continue;
            }
            return -err;
        }
        if (r == 0) {
            return 0;
        }
        if (r != sizeof(*sqe)) {
            return -EIO;
        }
        return 1;
    }
}

static int send_cqe(size_t sock_fd, uint32_t tag, uint64_t result)
{
    cqe_t cqe;
    memset(&cqe, 0, sizeof(cqe));
    cqe.tag = tag;
    cqe.result = result;
    for (;;) {
        size_t w = redox_write_v1(sock_fd, (const uint8_t *)&cqe, sizeof(cqe));
        if (is_raw_err(w)) {
            int err = raw_errno(w);
            if (err == EINTR) {
                continue;
            }
            return -err;
        }
        return 0;
    }
}

typedef struct {
    int fd;
    void *buf;
    size_t len;
    int is_write;
    ssize_t ret;
    int err;
} io_worker_t;

static void *io_worker_fn(void *arg)
{
    io_worker_t *w = (io_worker_t *)arg;
    errno = 0;
    if (w->is_write) {
        w->ret = pwrite(w->fd, w->buf, w->len, 0);
    } else {
        w->ret = pread(w->fd, w->buf, w->len, 0);
    }
    w->err = errno;
    return NULL;
}

#define VIEW_NOT_IN_SERVER_EXIT 25

typedef enum {
    CASE_MUNMAP = 0,
    CASE_MPROTECT_NONE,
    CASE_MPROTECT_EXEC,
    CASE_MADVISE,
    CASE_MAP_FIXED,
    CASE_ALIAS_SOURCE_KEPT,
    CASE_ALIAS_DEPTH,
    CASE_MREMAP,
    CASE_AS_OP_MUNMAP_MPROTECT,
    CASE_AS_OP_TRANSFER,
    CASE_RANGE_NEIGHBOURS,
    CASE_WRITE_BUFFER,
    CASE_FORK_ALLOWED,
    CASE_SIGNAL_CANCEL,
    CASE_EIGHT_THREADS,
    CASE_ADJACENT_ALLOWED,
    CASE_PARTIAL_FIRST_ALLOWED,
} single_case_t;

static volatile sig_atomic_t g_sigusr1_seen = 0;

static void sigusr1_handler(int sig)
{
    (void)sig;
    g_sigusr1_seen = 1;
}

static int server_run_case(
    single_case_t kind,
    size_t sock_fd,
    int s_ready_w,
    int c_done_r,
    size_t before
)
{
    if (kind == CASE_EIGHT_THREADS) {
        sqe_t reqs[8];
        int got = 0;
        while (got < 8) {
            sqe_t sqe;
            int rc = read_sqe(sock_fd, &sqe);
            if (rc <= 0) {
                return 20;
            }
            if (sqe.opcode == OPCODE_READ) {
                reqs[got++] = sqe;
            } else if ((sqe.sqe_flags & SQE_ONEWAY) == 0 && sqe.opcode != OPCODE_CLOSE_MSG) {
                (void)send_cqe(sock_fd, sqe.tag, 0);
            }
        }
        size_t during = 0;
        if (count_own_pinned_grants(&during) != 0 || during != before + 8) {
            return VIEW_NOT_IN_SERVER_EXIT;
        }
        if (send_byte(s_ready_w, 'R') != 0) {
            return 21;
        }
        uint8_t b = 0;
        if (recv_byte(c_done_r, &b) != 0) {
            return 22;
        }
        for (int i = 0; i < 8; i++) {
            uint8_t *dst = (uint8_t *)(uintptr_t)reqs[i].args[1];
            size_t len = (size_t)reqs[i].args[2];
            memset(dst, (int)(FILL_BYTE + i), len);
            if (send_cqe(sock_fd, reqs[i].tag, len) != 0) {
                return 23;
            }
        }
        return 0;
    }

    if (kind == CASE_SIGNAL_CANCEL) {
        sqe_t req;
        for (;;) {
            int rc = read_sqe(sock_fd, &req);
            if (rc <= 0) {
                return 30;
            }
            if (req.opcode == OPCODE_READ) {
                break;
            }
            if ((req.sqe_flags & SQE_ONEWAY) == 0 && req.opcode != OPCODE_CLOSE_MSG) {
                (void)send_cqe(sock_fd, req.tag, 0);
            }
        }
        size_t during = 0;
        if (count_own_pinned_grants(&during) != 0 || during != before + 1) {
            return VIEW_NOT_IN_SERVER_EXIT;
        }
        if (send_byte(s_ready_w, 'R') != 0) {
            return 31;
        }
        for (;;) {
            sqe_t cancel_sqe;
            int rc = read_sqe(sock_fd, &cancel_sqe);
            if (rc <= 0) {
                return 32;
            }
            if (cancel_sqe.opcode == OPCODE_CANCEL && cancel_sqe.tag == req.tag) {
                break;
            }
        }
        if (send_byte(s_ready_w, 'C') != 0) {
            return 33;
        }
        uint8_t b = 0;
        if (recv_byte(c_done_r, &b) != 0) {
            return 34;
        }
        if (send_cqe(sock_fd, req.tag, (uint64_t)(-(int64_t)K_ECANCELED)) != 0) {
            return 35;
        }
        return 0;
    }

    if (kind == CASE_ALIAS_DEPTH) {
        for (;;) {
            sqe_t sqe;
            int rc = read_sqe(sock_fd, &sqe);
            if (rc <= 0) {
                return 0;
            }
            if (sqe.opcode == OPCODE_READ) {
                size_t during = 0;
                if (count_own_pinned_grants(&during) != 0 || during != before + 1) {
                    return VIEW_NOT_IN_SERVER_EXIT;
                }
                uint8_t *dst = (uint8_t *)(uintptr_t)sqe.args[1];
                size_t len = (size_t)sqe.args[2];
                memset(dst, FILL_BYTE, len);
                (void)send_cqe(sock_fd, sqe.tag, len);
                return 0;
            }
            if (sqe.opcode == OPCODE_CLOSE || sqe.opcode == OPCODE_CLOSE_MSG) {
                if ((sqe.sqe_flags & SQE_ONEWAY) == 0 && sqe.opcode != OPCODE_CLOSE_MSG) {
                    (void)send_cqe(sock_fd, sqe.tag, 0);
                }
                return 0;
            }
            if ((sqe.sqe_flags & SQE_ONEWAY) == 0) {
                (void)send_cqe(sock_fd, sqe.tag, 0);
            }
        }
    }

    for (;;) {
        sqe_t sqe;
        int rc = read_sqe(sock_fd, &sqe);
        if (rc <= 0) {
            return 40;
        }
        if (sqe.opcode == OPCODE_READ || sqe.opcode == OPCODE_WRITE) {
            size_t expect = (kind == CASE_PARTIAL_FIRST_ALLOWED) ? 2 : 1;
            size_t during = 0;
            if (count_own_pinned_grants(&during) != 0 || during != before + expect) {
                return VIEW_NOT_IN_SERVER_EXIT;
            }
            if (send_byte(s_ready_w, 'R') != 0) {
                return 41;
            }
            uint8_t b = 0;
            if (recv_byte(c_done_r, &b) != 0) {
                return 42;
            }
            uint8_t *buf = (uint8_t *)(uintptr_t)sqe.args[1];
            size_t len = (size_t)sqe.args[2];
            if (sqe.opcode == OPCODE_READ) {
                memset(buf, FILL_BYTE, len);
            } else {
                if (!check_bytes(buf, len, WRITE_BYTE)) {
                    (void)send_cqe(sock_fd, sqe.tag, (uint64_t)(-(int64_t)EIO));
                    return 43;
                }
            }
            if (send_cqe(sock_fd, sqe.tag, len) != 0) {
                return 44;
            }
            return 0;
        }
        if ((sqe.sqe_flags & SQE_ONEWAY) == 0 && sqe.opcode != OPCODE_CLOSE_MSG) {
            (void)send_cqe(sock_fd, sqe.tag, 0);
        }
        if (sqe.opcode == OPCODE_CLOSE || sqe.opcode == OPCODE_CLOSE_MSG) {
            return 45;
        }
    }
}

static void client_run_case(single_case_t kind, size_t ps, int client_fd, int s_ready_r, int c_done_w)
{
    uint8_t b = 0;

    if (kind == CASE_ALIAS_DEPTH) {
        size_t my_as = 0;
        if (open_own_addrspace(&my_as) != 0) {
            _exit(50);
        }
        size_t chain[17];
        for (int i = 0; i < 17; i++) {
            if (open_empty_addrspace(my_as, &chain[i]) != 0) {
                _exit(51);
            }
        }
        size_t base_addr = as_op_mmap(chain[0], (size_t)-1, 0, 0, ps, K_PROT_READ | K_PROT_WRITE | K_MAP_PRIVATE);
        if (is_raw_err(base_addr)) {
            _exit(52);
        }
        size_t cur_addr = base_addr;
        for (int i = 1; i < 17; i++) {
            cur_addr = as_op_mmap(chain[i], chain[i - 1], cur_addr, 0, ps, K_PROT_READ | K_PROT_WRITE | K_MAP_SHARED);
            if (is_raw_err(cur_addr)) {
                _exit(53);
            }
        }
        size_t local_addr = as_op_mmap(my_as, chain[16], cur_addr, 0, ps, K_PROT_READ | K_PROT_WRITE | K_MAP_SHARED);
        if (is_raw_err(local_addr)) {
            _exit(54);
        }
        errno = 0;
        ssize_t n = pread(client_fd, (void *)local_addr, ps, 0);
        int err = errno;
        (void)munmap((void *)local_addr, ps);
        for (int i = 0; i < 17; i++) {
            (void)redox_close_v1(chain[i]);
        }
        (void)redox_close_v1(my_as);
        (void)close(client_fd);
        if (n < 0 && err == EFAULT) {
            _exit(0);
        }
        _exit(RED_EXIT_CODE);
    }

    if (kind == CASE_EIGHT_THREADS) {
        uint8_t *bufs[8];
        io_worker_t workers[8];
        pthread_t tids[8];
        for (int i = 0; i < 8; i++) {
            bufs[i] = mmap(NULL, ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (bufs[i] == MAP_FAILED) {
                _exit(60);
            }
            memset(bufs[i], INIT_BYTE, ps);
            workers[i].fd = client_fd;
            workers[i].buf = bufs[i];
            workers[i].len = ps;
            workers[i].is_write = 0;
            workers[i].ret = -1;
            workers[i].err = 0;
            if (pthread_create(&tids[i], NULL, io_worker_fn, &workers[i]) != 0) {
                _exit(61);
            }
        }
        if (recv_byte(s_ready_r, &b) != 0) {
            _exit(62);
        }
        int accepted = 0;
        int other = 0;
        for (int i = 0; i < 8; i++) {
            errno = 0;
            int rc = munmap(bufs[i], ps);
            if (rc == 0) {
                accepted = 1;
            } else if (errno != EBUSY) {
                other = 1;
            }
        }
        (void)send_byte(c_done_w, 'D');
        for (int i = 0; i < 8; i++) {
            (void)pthread_join(tids[i], NULL);
        }
        if (accepted) {
            _exit(RED_EXIT_CODE);
        }
        if (other) {
            _exit(63);
        }
        unsigned int seen = 0;
        for (int i = 0; i < 8; i++) {
            unsigned int j = (uint8_t)(bufs[i][0] - FILL_BYTE);
            if (workers[i].ret != (ssize_t)ps || j >= 8 || (seen & (1U << j)) != 0
                || !check_bytes(bufs[i], ps, (uint8_t)(FILL_BYTE + j))) {
                _exit(64);
            }
            seen |= 1U << j;
            if (munmap(bufs[i], ps) != 0) {
                _exit(65);
            }
        }
        _exit(0);
    }

    if (kind == CASE_SIGNAL_CANCEL) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = sigusr1_handler;
        if (sigaction(SIGUSR1, &sa, NULL) != 0) {
            _exit(70);
        }
        uint8_t *p = mmap(NULL, ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            _exit(71);
        }
        memset(p, INIT_BYTE, ps);
        io_worker_t w = {client_fd, p, ps, 0, -1, 0};
        pthread_t tid;
        if (pthread_create(&tid, NULL, io_worker_fn, &w) != 0) {
            _exit(72);
        }
        if (recv_byte(s_ready_r, &b) != 0) {
            _exit(73);
        }
        if (pthread_kill(tid, SIGUSR1) != 0) {
            _exit(74);
        }
        if (recv_byte(s_ready_r, &b) != 0 || b != 'C') {
            _exit(75);
        }
        errno = 0;
        int rc_before = munmap(p, ps);
        int err_before = errno;
        (void)send_byte(c_done_w, 'D');
        (void)pthread_join(tid, NULL);
        if (rc_before == 0) {
            _exit(RED_EXIT_CODE);
        }
        if (err_before != EBUSY) {
            _exit(76);
        }
        if (w.ret != -1 || w.err != EINTR) {
            _exit(77);
        }
        if (munmap(p, ps) != 0) {
            _exit(78);
        }
        _exit(0);
    }

    if (kind == CASE_ALIAS_SOURCE_KEPT) {
        size_t my_as = 0;
        size_t src_as = 0;
        if (open_own_addrspace(&my_as) != 0 || open_empty_addrspace(my_as, &src_as) != 0) {
            _exit(80);
        }
        size_t src_addr = as_op_mmap(src_as, (size_t)-1, 0, 0, ps, K_PROT_READ | K_PROT_WRITE | K_MAP_PRIVATE);
        if (is_raw_err(src_addr)) {
            _exit(81);
        }
        size_t alias_addr = as_op_mmap(my_as, src_as, src_addr, 0, ps, K_PROT_READ | K_PROT_WRITE | K_MAP_SHARED);
        if (is_raw_err(alias_addr)) {
            _exit(82);
        }
        uint8_t *p = (uint8_t *)alias_addr;
        io_worker_t w = {client_fd, p, ps, 0, -1, 0};
        pthread_t tid;
        if (pthread_create(&tid, NULL, io_worker_fn, &w) != 0) {
            _exit(83);
        }
        if (recv_byte(s_ready_r, &b) != 0) {
            _exit(84);
        }
        size_t unmap_res = as_op_munmap(src_as, src_addr, ps);
        (void)send_byte(c_done_w, 'D');
        (void)pthread_join(tid, NULL);
        (void)redox_close_v1(src_as);
        (void)redox_close_v1(my_as);
        if (is_raw_err(unmap_res)) {
            _exit(85);
        }
        if (w.ret != (ssize_t)ps || !check_bytes(p, ps, FILL_BYTE)) {
            (void)munmap(p, ps);
            _exit(86);
        }
        if (munmap(p, ps) != 0) {
            _exit(87);
        }
        _exit(0);
    }

    size_t map_pages = 1;
    if (kind == CASE_MREMAP || kind == CASE_ADJACENT_ALLOWED || kind == CASE_PARTIAL_FIRST_ALLOWED) {
        map_pages = 2;
    } else if (kind == CASE_RANGE_NEIGHBOURS) {
        map_pages = 3;
    }
    uint8_t *p = mmap(NULL, map_pages * ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        _exit(110);
    }
    if (kind != CASE_MUNMAP && kind != CASE_MPROTECT_NONE && kind != CASE_AS_OP_MUNMAP_MPROTECT) {
        memset(p, (kind == CASE_WRITE_BUFFER) ? WRITE_BYTE : INIT_BYTE, map_pages * ps);
    }

    void *io_buf = p;
    size_t io_len = ps;
    int is_write = 0;
    if (kind == CASE_RANGE_NEIGHBOURS) {
        io_buf = p + ps;
        io_len = ps;
    } else if (kind == CASE_PARTIAL_FIRST_ALLOWED) {
        io_buf = p + (ps / 2);
        io_len = ps + (ps / 2);
    } else if (kind == CASE_WRITE_BUFFER) {
        is_write = 1;
    }

    io_worker_t w = {client_fd, io_buf, io_len, is_write, -1, 0};
    pthread_t tid;
    if (pthread_create(&tid, NULL, io_worker_fn, &w) != 0) {
        _exit(111);
    }
    if (recv_byte(s_ready_r, &b) != 0) {
        _exit(112);
    }

    int red_hit = 0;
    int bad = 0;
    uint8_t *dst_extra = NULL;
    size_t my_as = 0;
    size_t dst_as = 0;
    size_t dst_as_addr = 0;

    switch (kind) {
    case CASE_MUNMAP: {
        errno = 0;
        int rc = munmap(p, ps);
        if (rc == 0) {
            red_hit = 1;
        } else if (errno != EBUSY) {
            bad = 1;
        }
        break;
    }
    case CASE_MPROTECT_NONE: {
        errno = 0;
        int rc = mprotect(p, ps, PROT_NONE);
        if (rc == 0) {
            red_hit = 1;
        } else if (errno != EBUSY) {
            bad = 1;
        }
        break;
    }
    case CASE_MPROTECT_EXEC: {
        errno = 0;
        int rc = mprotect(p, ps, PROT_READ | PROT_EXEC);
        if (rc == 0) {
            red_hit = 1;
        } else if (errno != EBUSY) {
            bad = 1;
        }
        break;
    }
    case CASE_MADVISE: {
        errno = 0;
        int rc = madvise(p, ps, MADV_DONTNEED);
        if (rc == 0) {
            red_hit = 1;
        } else if (errno != EBUSY) {
            bad = 1;
        }
        break;
    }
    case CASE_MAP_FIXED: {
        errno = 0;
        void *r = mmap(p, ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (r != MAP_FAILED) {
            red_hit = 1;
        } else if (errno != EBUSY) {
            bad = 1;
        }
        break;
    }
    case CASE_MREMAP: {
        dst_extra = mmap(NULL, ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (dst_extra == MAP_FAILED) {
            bad = 1;
            break;
        }
        memset(dst_extra, INIT_BYTE, ps);
        size_t r1 = raw_mremap((size_t)p, ps, 0, ps, K_PROT_READ | K_PROT_WRITE);
        size_t r2 = raw_mremap((size_t)p, 2 * ps, 0, ps, K_PROT_READ | K_PROT_WRITE);
        size_t r3 = raw_mremap((size_t)dst_extra, ps, (size_t)p, ps, MREMAP_K_FIXED_REPLACE | K_PROT_READ | K_PROT_WRITE);
        size_t r4 = raw_mremap((size_t)p, ps, (size_t)dst_extra, ps, MREMAP_K_FIXED_REPLACE | K_PROT_READ | K_PROT_WRITE);
        if (!is_raw_err(r1) || !is_raw_err(r2) || !is_raw_err(r3) || !is_raw_err(r4)) {
            red_hit = 1;
        } else if (raw_errno(r1) != EBUSY || raw_errno(r2) != EBUSY || raw_errno(r3) != EBUSY || raw_errno(r4) != EBUSY) {
            bad = 1;
        } else if (!check_bytes(dst_extra, ps, INIT_BYTE)) {
            bad = 1;
        }
        break;
    }
    case CASE_AS_OP_MUNMAP_MPROTECT: {
        if (open_own_addrspace(&my_as) != 0) {
            bad = 1;
            break;
        }
        size_t r1 = as_op_munmap(my_as, (size_t)p, ps);
        size_t r2 = as_op_mprotect(my_as, (size_t)p, ps, K_PROT_READ);
        if (!is_raw_err(r1) || !is_raw_err(r2)) {
            red_hit = 1;
        } else if (raw_errno(r1) != EBUSY || raw_errno(r2) != EBUSY) {
            bad = 1;
        }
        break;
    }
    case CASE_AS_OP_TRANSFER: {
        if (open_own_addrspace(&my_as) != 0 || open_empty_addrspace(my_as, &dst_as) != 0) {
            bad = 1;
            break;
        }
        dst_as_addr = as_op_mmap(dst_as, (size_t)-1, 0, 0, ps, K_PROT_READ | K_PROT_WRITE | K_MAP_PRIVATE);
        if (is_raw_err(dst_as_addr)) {
            bad = 1;
            break;
        }
        size_t r = as_op_transfer(dst_as, my_as, (size_t)p, dst_as_addr, ps, K_PROT_READ | K_PROT_WRITE | K_MAP_FIXED);
        if (!is_raw_err(r)) {
            red_hit = 1;
        } else if (raw_errno(r) != EBUSY) {
            bad = 1;
        } else {
            int kept = has_grant_at(dst_as, dst_as_addr);
            if (kept < 0) {
                bad = 1;
            } else if (kept == 0) {
                red_hit = 1;
            }
        }
        break;
    }
    case CASE_RANGE_NEIGHBOURS: {
        errno = 0;
        int rc = mprotect(p, 3 * ps, PROT_READ);
        if (rc == 0) {
            red_hit = 1;
        } else if (errno != EBUSY) {
            bad = 1;
        } else {
            p[0] = NEIGHBOUR_BYTE;
            p[2 * ps] = NEIGHBOUR_BYTE;
        }
        break;
    }
    case CASE_WRITE_BUFFER: {
        errno = 0;
        int rc1 = munmap(p, ps);
        int err1 = errno;
        errno = 0;
        int rc2 = mprotect(p, ps, PROT_NONE);
        int err2 = errno;
        if (rc1 == 0 || rc2 == 0) {
            red_hit = 1;
        } else if (err1 != EBUSY || err2 != EBUSY) {
            bad = 1;
        }
        break;
    }
    case CASE_FORK_ALLOWED: {
        pid_t child = fork();
        if (child < 0) {
            bad = 1;
            break;
        }
        if (child == 0) {
            if (munmap(p, ps) != 0) {
                _exit(12);
            }
            _exit(0);
        }
        int cst = 0;
        if (waitpid(child, &cst, 0) != child || !WIFEXITED(cst) || WEXITSTATUS(cst) != 0) {
            bad = 1;
        }
        break;
    }
    case CASE_ADJACENT_ALLOWED: {
        if (mprotect(p + ps, ps, PROT_READ) != 0 || munmap(p + ps, ps) != 0) {
            bad = 1;
        }
        break;
    }
    case CASE_PARTIAL_FIRST_ALLOWED: {
        if (munmap(p, ps) != 0) {
            bad = 1;
        }
        break;
    }
    default:
        bad = 1;
        break;
    }

    (void)send_byte(c_done_w, 'D');
    (void)pthread_join(tid, NULL);

    if (dst_as != 0) {
        (void)redox_close_v1(dst_as);
    }
    if (my_as != 0) {
        (void)redox_close_v1(my_as);
    }
    if (dst_extra != NULL && dst_extra != MAP_FAILED) {
        (void)munmap(dst_extra, ps);
    }
    if (red_hit) {
        _exit(RED_EXIT_CODE);
    }
    if (bad) {
        _exit(113);
    }

    if (kind == CASE_PARTIAL_FIRST_ALLOWED) {
        if (w.ret != -1 || w.err != EFAULT) {
            _exit(114);
        }
        if (munmap(p + ps, ps) != 0) {
            _exit(115);
        }
        _exit(0);
    }

    if (w.ret != (ssize_t)io_len) {
        _exit(116);
    }
    if (!is_write && !check_bytes((const uint8_t *)io_buf, io_len, FILL_BYTE)) {
        _exit(117);
    }
    if (kind == CASE_RANGE_NEIGHBOURS && (p[0] != NEIGHBOUR_BYTE || p[2 * ps] != NEIGHBOUR_BYTE)) {
        _exit(118);
    }
    if (kind == CASE_MPROTECT_EXEC && mprotect(p, ps, PROT_READ | PROT_EXEC) != 0) {
        _exit(119);
    }
    if (kind == CASE_MPROTECT_NONE && mprotect(p, ps, PROT_NONE) != 0) {
        _exit(120);
    }
    if (kind == CASE_MADVISE && madvise(p, ps, MADV_DONTNEED) != 0) {
        _exit(121);
    }
    if (kind == CASE_MAP_FIXED) {
        void *r = mmap(p, ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (r == MAP_FAILED) {
            _exit(122);
        }
    }
    if (kind == CASE_ADJACENT_ALLOWED) {
        if (munmap(p, ps) != 0) {
            _exit(123);
        }
    } else {
        if (munmap(p, map_pages * ps) != 0) {
            _exit(124);
        }
    }
    _exit(0);
}

static void run_orchestrated_case(
    const char *name,
    single_case_t kind,
    size_t ps,
    int is_control,
    int *red_fail,
    int *other_fail
)
{
    int pid_pipe[2];
    int status_pipe[2];
    if (pipe(pid_pipe) != 0) {
        printf("call-pin: FAIL %s pipe errno=%d\n", name, errno);
        *other_fail = 1;
        return;
    }
    if (pipe(status_pipe) != 0) {
        (void)close(pid_pipe[0]);
        (void)close(pid_pipe[1]);
        printf("call-pin: FAIL %s pipe errno=%d\n", name, errno);
        *other_fail = 1;
        return;
    }

    pid_t srv_pid = fork();
    if (srv_pid < 0) {
        (void)close(pid_pipe[0]);
        (void)close(pid_pipe[1]);
        (void)close(status_pipe[0]);
        (void)close(status_pipe[1]);
        printf("call-pin: FAIL %s fork-server errno=%d\n", name, errno);
        *other_fail = 1;
        return;
    }
    if (srv_pid == 0) {
        (void)close(pid_pipe[0]);
        (void)close(status_pipe[0]);
        size_t sock_fd = 0;
        size_t client_fd = 0;
        if (create_scheme_pair(&sock_fd, &client_fd) != 0) {
            _exit(12);
        }
        size_t before = 0;
        if (count_own_pinned_grants(&before) != 0) {
            _exit(13);
        }
        int s_ready[2];
        int c_done[2];
        if (pipe(s_ready) != 0 || pipe(c_done) != 0) {
            _exit(14);
        }
        pid_t cli_pid = fork();
        if (cli_pid < 0) {
            _exit(15);
        }
        if (cli_pid == 0) {
            (void)close(pid_pipe[1]);
            (void)close(status_pipe[1]);
            (void)redox_close_v1(sock_fd);
            (void)close(s_ready[1]);
            (void)close(c_done[0]);
            client_run_case(kind, ps, (int)client_fd, s_ready[0], c_done[1]);
            _exit(1);
        }
        (void)redox_close_v1(client_fd);
        (void)close(s_ready[0]);
        (void)close(c_done[1]);
        (void)write_full(pid_pipe[1], &cli_pid, sizeof(cli_pid));
        (void)close(pid_pipe[1]);
        int sret = server_run_case(kind, sock_fd, s_ready[1], c_done[0], before);
        (void)close(s_ready[1]);
        (void)close(c_done[0]);
        (void)redox_close_v1(sock_fd);
        if (sret != 0) {
            (void)kill(cli_pid, SIGKILL);
            (void)waitpid(cli_pid, NULL, 0);
            _exit(sret);
        }
        int cli_st = 0;
        if (waitpid(cli_pid, &cli_st, 0) != cli_pid) {
            _exit(16);
        }
        (void)write_full(status_pipe[1], &cli_st, sizeof(cli_st));
        (void)close(status_pipe[1]);
        _exit(0);
    }

    (void)close(pid_pipe[1]);
    (void)close(status_pipe[1]);
    pid_t cli_pid = -1;
    if (read_full(pid_pipe[0], &cli_pid, sizeof(cli_pid)) != 0) {
        cli_pid = -1;
    }
    (void)close(pid_pipe[0]);

    int srv_st = 0;
    int elapsed = 0;
    int srv_done = 0;
    while (elapsed < WAIT_TIMEOUT_MS) {
        if (waitpid(srv_pid, &srv_st, WNOHANG) == srv_pid) {
            srv_done = 1;
            break;
        }
        sleep_ms(10);
        elapsed += 10;
    }
    if (!srv_done) {
        if (cli_pid > 0) {
            (void)kill(cli_pid, SIGKILL);
        }
        (void)kill(srv_pid, SIGKILL);
        (void)waitpid(srv_pid, &srv_st, 0);
        (void)close(status_pipe[0]);
        printf("call-pin: FAIL %s timeout\n", name);
        *other_fail = 1;
        return;
    }

    int cli_st = 0;
    int have_cli = (read_full(status_pipe[0], &cli_st, sizeof(cli_st)) == 0);
    (void)close(status_pipe[0]);

    if (WIFSIGNALED(srv_st)) {
        if (cli_pid > 0) {
            (void)kill(cli_pid, SIGKILL);
        }
        int sig = WTERMSIG(srv_st);
        printf("call-pin: FAIL %s server-signal=%d\n", name, sig);
        if (!is_control && sig == SIGSEGV) {
            *red_fail = 1;
        } else {
            *other_fail = 1;
        }
        return;
    }
    if (WIFEXITED(srv_st) && WEXITSTATUS(srv_st) == VIEW_NOT_IN_SERVER_EXIT) {
        if (cli_pid > 0) {
            (void)kill(cli_pid, SIGKILL);
        }
        printf("call-pin: FAIL %s view-not-in-server\n", name);
        *other_fail = 1;
        return;
    }
    if (!have_cli || !WIFEXITED(srv_st) || WEXITSTATUS(srv_st) != 0) {
        if (cli_pid > 0) {
            (void)kill(cli_pid, SIGKILL);
        }
        printf("call-pin: FAIL %s srv=0x%x\n", name, srv_st);
        *other_fail = 1;
        return;
    }
    if (WIFEXITED(cli_st) && WEXITSTATUS(cli_st) == RED_EXIT_CODE) {
        printf("call-pin: FAIL %s accepted\n", name);
        if (!is_control) {
            *red_fail = 1;
        } else {
            *other_fail = 1;
        }
        return;
    }
    if (!WIFEXITED(cli_st) || WEXITSTATUS(cli_st) != 0) {
        printf("call-pin: FAIL %s srv=0x%x cli=0x%x\n", name, srv_st, cli_st);
        *other_fail = 1;
        return;
    }
    printf("call-pin: pass %s\n", name);
}

static int run_kill_or_exec_sub(size_t ps, int do_exec)
{
    int pid_pipe[2];
    if (pipe(pid_pipe) != 0) {
        return -1;
    }

    pid_t srv_pid = fork();
    if (srv_pid < 0) {
        (void)close(pid_pipe[0]);
        (void)close(pid_pipe[1]);
        return -1;
    }
    if (srv_pid == 0) {
        (void)close(pid_pipe[0]);
        size_t sock_fd = 0;
        size_t client_fd = 0;
        if (create_scheme_pair(&sock_fd, &client_fd) != 0) {
            _exit(20);
        }
        size_t before = 0;
        if (count_own_pinned_grants(&before) != 0) {
            _exit(21);
        }
        int s_ready[2] = {-1, -1};
        if (do_exec && pipe(s_ready) != 0) {
            _exit(22);
        }
        pid_t cli_pid = fork();
        if (cli_pid < 0) {
            _exit(23);
        }
        if (cli_pid == 0) {
            (void)close(pid_pipe[1]);
            (void)redox_close_v1(sock_fd);
            if (do_exec) {
                (void)close(s_ready[1]);
            }
            uint8_t *p = mmap(NULL, ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (p == MAP_FAILED) {
                _exit(30);
            }
            memset(p, INIT_BYTE, ps);
            io_worker_t w = {(int)client_fd, p, ps, 0, -1, 0};
            pthread_t tid;
            if (pthread_create(&tid, NULL, io_worker_fn, &w) != 0) {
                _exit(31);
            }
            if (do_exec) {
                uint8_t b = 0;
                if (recv_byte(s_ready[0], &b) != 0) {
                    _exit(32);
                }
                int devnull = open("/dev/null", O_WRONLY);
                if (devnull >= 0) {
                    (void)dup2(devnull, STDOUT_FILENO);
                    (void)dup2(devnull, STDERR_FILENO);
                    (void)close(devnull);
                }
                execl("/usr/bin/file", "file", "--version", (char *)NULL);
                _exit(33);
            }
            for (;;) {
                pause();
            }
        }
        (void)redox_close_v1(client_fd);
        if (do_exec) {
            (void)close(s_ready[0]);
        }
        (void)write_full(pid_pipe[1], &cli_pid, sizeof(cli_pid));
        (void)close(pid_pipe[1]);
        sqe_t sqe;
        for (;;) {
            int rc = read_sqe(sock_fd, &sqe);
            if (rc <= 0) {
                (void)kill(cli_pid, SIGKILL);
                (void)waitpid(cli_pid, NULL, 0);
                _exit(24);
            }
            if (sqe.opcode == OPCODE_READ) {
                break;
            }
            if ((sqe.sqe_flags & SQE_ONEWAY) == 0 && sqe.opcode != OPCODE_CLOSE_MSG) {
                (void)send_cqe(sock_fd, sqe.tag, 0);
            }
        }
        size_t during = 0;
        int view_here = count_own_pinned_grants(&during) == 0 && during == before + 1;
        if (!view_here) {
            (void)kill(cli_pid, SIGKILL);
            (void)waitpid(cli_pid, NULL, 0);
            _exit(VIEW_NOT_IN_SERVER_EXIT);
        }
        int cst = 0;
        if (!do_exec) {
            (void)kill(cli_pid, SIGKILL);
            if (waitpid(cli_pid, &cst, 0) != cli_pid || !WIFSIGNALED(cst) || WTERMSIG(cst) != SIGKILL) {
                _exit(26);
            }
        } else {
            if (send_byte(s_ready[1], 'R') != 0) {
                (void)kill(cli_pid, SIGKILL);
                (void)waitpid(cli_pid, NULL, 0);
                _exit(27);
            }
            (void)close(s_ready[1]);
            if (waitpid(cli_pid, &cst, 0) != cli_pid || !WIFEXITED(cst) || WEXITSTATUS(cst) != 0) {
                _exit(28);
            }
        }
        uint8_t *dst = (uint8_t *)(uintptr_t)sqe.args[1];
        size_t len = (size_t)sqe.args[2];
        memset(dst, FILL_BYTE, len);
        if (send_cqe(sock_fd, sqe.tag, len) != 0) {
            _exit(29);
        }
        size_t after = 0;
        if (count_own_pinned_grants(&after) != 0 || after != before) {
            _exit(34);
        }
        _exit(0);
    }

    (void)close(pid_pipe[1]);
    pid_t cli_pid = -1;
    if (read_full(pid_pipe[0], &cli_pid, sizeof(cli_pid)) != 0) {
        cli_pid = -1;
    }
    (void)close(pid_pipe[0]);

    int sst = 0;
    int elapsed = 0;
    int sdone = 0;
    while (elapsed < WAIT_TIMEOUT_MS) {
        if (waitpid(srv_pid, &sst, WNOHANG) == srv_pid) {
            sdone = 1;
            break;
        }
        sleep_ms(10);
        elapsed += 10;
    }
    if (!sdone) {
        if (cli_pid > 0) {
            (void)kill(cli_pid, SIGKILL);
        }
        (void)kill(srv_pid, SIGKILL);
        (void)waitpid(srv_pid, &sst, 0);
        return -1;
    }
    if (WIFEXITED(sst) && WEXITSTATUS(sst) == 0) {
        return 0;
    }
    if (cli_pid > 0) {
        (void)kill(cli_pid, SIGKILL);
    }
    if (WIFEXITED(sst) && WEXITSTATUS(sst) == VIEW_NOT_IN_SERVER_EXIT) {
        return -2;
    }
    return -1;
}

static void case_exec_and_kill(size_t ps, int *other_fail)
{
    int r1 = run_kill_or_exec_sub(ps, 0);
    if (r1 == -2) {
        printf("call-pin: FAIL exec-and-kill-cleanup view-not-in-server\n");
        *other_fail = 1;
        return;
    }
    if (r1 != 0) {
        printf("call-pin: FAIL exec-and-kill-cleanup sigkill\n");
        *other_fail = 1;
        return;
    }
    int r2 = run_kill_or_exec_sub(ps, 1);
    if (r2 == -2) {
        printf("call-pin: FAIL exec-and-kill-cleanup view-not-in-server\n");
        *other_fail = 1;
        return;
    }
    if (r2 != 0) {
        printf("call-pin: FAIL exec-and-kill-cleanup exec\n");
        *other_fail = 1;
        return;
    }
    printf("call-pin: pass exec-and-kill-cleanup\n");
}

static void case_other_responder_cleanup(size_t ps, int *red_fail, int *other_fail)
{
    int pid_pipe[2];
    if (pipe(pid_pipe) != 0) {
        printf("call-pin: FAIL other-responder-cleanup pipe\n");
        *other_fail = 1;
        return;
    }
    pid_t srv_pid = fork();
    if (srv_pid < 0) {
        (void)close(pid_pipe[0]);
        (void)close(pid_pipe[1]);
        printf("call-pin: FAIL other-responder-cleanup fork-server\n");
        *other_fail = 1;
        return;
    }
    if (srv_pid == 0) {
        (void)close(pid_pipe[0]);
        size_t sock_fd = 0;
        size_t client_fd = 0;
        if (create_scheme_pair(&sock_fd, &client_fd) != 0) {
            _exit(20);
        }
        size_t before = 0;
        if (count_own_pinned_grants(&before) != 0) {
            _exit(21);
        }
        pid_t cli_pid = fork();
        if (cli_pid < 0) {
            _exit(22);
        }
        if (cli_pid == 0) {
            (void)close(pid_pipe[1]);
            (void)redox_close_v1(sock_fd);
            uint8_t *p = mmap(NULL, ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (p == MAP_FAILED) {
                _exit(30);
            }
            memset(p, INIT_BYTE, ps);
            (void)pread((int)client_fd, p, ps, 0);
            _exit(31);
        }
        (void)redox_close_v1(client_fd);
        (void)write_full(pid_pipe[1], &cli_pid, sizeof(cli_pid));
        (void)close(pid_pipe[1]);
        sqe_t sqe;
        for (;;) {
            int rc = read_sqe(sock_fd, &sqe);
            if (rc <= 0) {
                (void)kill(cli_pid, SIGKILL);
                (void)waitpid(cli_pid, NULL, 0);
                _exit(23);
            }
            if (sqe.opcode == OPCODE_READ) {
                break;
            }
            if ((sqe.sqe_flags & SQE_ONEWAY) == 0 && sqe.opcode != OPCODE_CLOSE_MSG) {
                (void)send_cqe(sock_fd, sqe.tag, 0);
            }
        }
        size_t during = 0;
        int view_here = count_own_pinned_grants(&during) == 0 && during == before + 1;
        (void)kill(cli_pid, SIGKILL);
        int cst = 0;
        if (waitpid(cli_pid, &cst, 0) != cli_pid || !WIFSIGNALED(cst) || WTERMSIG(cst) != SIGKILL) {
            _exit(24);
        }
        if (!view_here) {
            _exit(25);
        }
        pid_t responder = fork();
        if (responder < 0) {
            _exit(26);
        }
        if (responder == 0) {
            _exit(send_cqe(sock_fd, sqe.tag, 0) == 0 ? 0 : 1);
        }
        int rst = 0;
        if (waitpid(responder, &rst, 0) != responder || !WIFEXITED(rst) || WEXITSTATUS(rst) != 0) {
            _exit(27);
        }
        size_t after = 0;
        if (count_own_pinned_grants(&after) != 0) {
            _exit(28);
        }
        _exit(after == before ? 0 : RED_EXIT_CODE);
    }

    (void)close(pid_pipe[1]);
    pid_t cli_pid = -1;
    if (read_full(pid_pipe[0], &cli_pid, sizeof(cli_pid)) != 0) {
        cli_pid = -1;
    }
    (void)close(pid_pipe[0]);

    int sst = 0;
    int elapsed = 0;
    int sdone = 0;
    while (elapsed < WAIT_TIMEOUT_MS) {
        if (waitpid(srv_pid, &sst, WNOHANG) == srv_pid) {
            sdone = 1;
            break;
        }
        sleep_ms(10);
        elapsed += 10;
    }
    if (!sdone) {
        if (cli_pid > 0) {
            (void)kill(cli_pid, SIGKILL);
        }
        (void)kill(srv_pid, SIGKILL);
        (void)waitpid(srv_pid, &sst, 0);
        printf("call-pin: FAIL other-responder-cleanup timeout\n");
        *other_fail = 1;
        return;
    }
    if (WIFEXITED(sst) && WEXITSTATUS(sst) == 0) {
        printf("call-pin: pass other-responder-cleanup\n");
        return;
    }
    if (cli_pid > 0) {
        (void)kill(cli_pid, SIGKILL);
    }
    if (WIFEXITED(sst) && WEXITSTATUS(sst) == RED_EXIT_CODE) {
        printf("call-pin: FAIL other-responder-cleanup leaked\n");
        *red_fail = 1;
        return;
    }
    if (WIFEXITED(sst) && WEXITSTATUS(sst) == 25) {
        printf("call-pin: FAIL other-responder-cleanup view-not-in-server\n");
        *other_fail = 1;
        return;
    }
    printf("call-pin: FAIL other-responder-cleanup srv=0x%x\n", sst);
    *other_fail = 1;
}

typedef struct {
    int fd;
    void *buf;
    size_t len;
    atomic_int entered;
    ssize_t ret;
    int err;
} pipe_worker_t;

static void *pipe_worker_fn(void *arg)
{
    pipe_worker_t *pw = (pipe_worker_t *)arg;
    atomic_store(&pw->entered, 1);
    errno = 0;
    pw->ret = read(pw->fd, pw->buf, pw->len);
    pw->err = errno;
    return NULL;
}

static void case_pipe_read_allowed(size_t ps, int *other_fail)
{
    int pfd[2];
    if (pipe(pfd) != 0) {
        printf("call-pin: FAIL pipe-read-allowed pipe errno=%d\n", errno);
        *other_fail = 1;
        return;
    }
    uint8_t *p = mmap(NULL, ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        (void)close(pfd[0]);
        (void)close(pfd[1]);
        printf("call-pin: FAIL pipe-read-allowed mmap errno=%d\n", errno);
        *other_fail = 1;
        return;
    }
    pipe_worker_t pw;
    pw.fd = pfd[0];
    pw.buf = p;
    pw.len = ps;
    atomic_init(&pw.entered, 0);
    pw.ret = 0;
    pw.err = 0;
    pthread_t tid;
    if (pthread_create(&tid, NULL, pipe_worker_fn, &pw) != 0) {
        (void)munmap(p, ps);
        (void)close(pfd[0]);
        (void)close(pfd[1]);
        printf("call-pin: FAIL pipe-read-allowed pthread\n");
        *other_fail = 1;
        return;
    }
    while (atomic_load(&pw.entered) == 0) {
        sleep_ms(1);
    }
    sleep_ms(50);
    errno = 0;
    int rc = munmap(p, ps);
    int uerr = errno;
    uint8_t one = 0x42;
    (void)write(pfd[1], &one, 1);
    (void)pthread_join(tid, NULL);
    (void)close(pfd[0]);
    (void)close(pfd[1]);
    if (rc != 0) {
        (void)munmap(p, ps);
        printf("call-pin: FAIL pipe-read-allowed munmap errno=%d\n", uerr);
        *other_fail = 1;
        return;
    }
    if (pw.ret != -1 || pw.err != EFAULT) {
        printf("call-pin: FAIL pipe-read-allowed read ret=%zd errno=%d\n", pw.ret, pw.err);
        *other_fail = 1;
        return;
    }
    printf("call-pin: pass pipe-read-allowed\n");
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a;
    uint64_t y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

typedef struct {
    size_t sock_fd;
} timing_server_t;

static void *timing_server_fn(void *arg)
{
    timing_server_t *t = (timing_server_t *)arg;
    for (;;) {
        sqe_t sqe;
        int rc = read_sqe(t->sock_fd, &sqe);
        if (rc <= 0) {
            return NULL;
        }
        if (sqe.opcode == OPCODE_READ) {
            uint8_t *dst = (uint8_t *)(uintptr_t)sqe.args[1];
            size_t len = (size_t)sqe.args[2];
            dst[0] = FILL_BYTE;
            (void)send_cqe(t->sock_fd, sqe.tag, len);
        } else if (sqe.opcode == OPCODE_CLOSE || sqe.opcode == OPCODE_CLOSE_MSG) {
            if ((sqe.sqe_flags & SQE_ONEWAY) == 0 && sqe.opcode != OPCODE_CLOSE_MSG) {
                (void)send_cqe(t->sock_fd, sqe.tag, 0);
            }
            return NULL;
        } else if ((sqe.sqe_flags & SQE_ONEWAY) == 0) {
            (void)send_cqe(t->sock_fd, sqe.tag, 0);
        }
    }
}

static int run_timing_client(size_t ps, size_t client_fd)
{
    enum { ITERS = 500 };
    uint64_t samples_read[ITERS];
    uint64_t samples_mprot[ITERS];

    uint8_t *p = mmap(NULL, ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        return 1;
    }
    memset(p, INIT_BYTE, ps);
    for (int i = 0; i < 20; i++) {
        (void)pread((int)client_fd, p, ps, 0);
    }
    for (int i = 0; i < ITERS; i++) {
        uint64_t t0 = now_ns();
        ssize_t n = pread((int)client_fd, p, ps, 0);
        uint64_t t1 = now_ns();
        if (n != (ssize_t)ps) {
            return 1;
        }
        samples_read[i] = t1 - t0;
    }
    (void)redox_close_v1(client_fd);

    for (int i = 0; i < ITERS; i++) {
        uint64_t t0 = now_ns();
        (void)mprotect(p, ps, PROT_READ);
        (void)mprotect(p, ps, PROT_READ | PROT_WRITE);
        uint64_t t1 = now_ns();
        samples_mprot[i] = (t1 - t0) / 2;
    }
    (void)munmap(p, ps);

    qsort(samples_read, ITERS, sizeof(uint64_t), cmp_u64);
    qsort(samples_mprot, ITERS, sizeof(uint64_t), cmp_u64);
    printf(
        "call-pin: timing whole-page-pread-ns min=%llu median=%llu p95=%llu\n",
        (unsigned long long)samples_read[0],
        (unsigned long long)samples_read[ITERS / 2],
        (unsigned long long)samples_read[(ITERS * 95) / 100]
    );
    printf(
        "call-pin: timing mprotect-ns min=%llu median=%llu p95=%llu\n",
        (unsigned long long)samples_mprot[0],
        (unsigned long long)samples_mprot[ITERS / 2],
        (unsigned long long)samples_mprot[(ITERS * 95) / 100]
    );
    return 0;
}

static int run_timing(size_t ps)
{
    size_t sock_fd = 0;
    size_t client_fd = 0;
    if (create_scheme_pair(&sock_fd, &client_fd) != 0) {
        printf("call-pin: FAIL timing setup\n");
        return 1;
    }
    pid_t cli = fork();
    if (cli < 0) {
        (void)redox_close_v1(client_fd);
        (void)redox_close_v1(sock_fd);
        return 1;
    }
    if (cli == 0) {
        (void)redox_close_v1(sock_fd);
        _exit(run_timing_client(ps, client_fd));
    }
    (void)redox_close_v1(client_fd);
    timing_server_t t = {sock_fd};
    pthread_t tid;
    if (pthread_create(&tid, NULL, timing_server_fn, &t) != 0) {
        (void)kill(cli, SIGKILL);
        (void)waitpid(cli, NULL, 0);
        (void)redox_close_v1(sock_fd);
        return 1;
    }
    int st = 0;
    (void)waitpid(cli, &st, 0);
    (void)pthread_join(tid, NULL);
    (void)redox_close_v1(sock_fd);
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : 1;
}

int main(int argc, char **argv)
{
    long ps_raw = sysconf(_SC_PAGESIZE);
    if (ps_raw <= 0) {
        printf("call-pin: FAIL setup pagesize\n");
        return 1;
    }
    size_t ps = (size_t)ps_raw;

    int timing_mode = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--timing") == 0) {
            timing_mode = 1;
        }
    }

    setvbuf(stdout, NULL, _IOLBF, 0);

    if (timing_mode) {
        return run_timing(ps);
    }

    int red_fail = 0;
    int other_fail = 0;

    run_orchestrated_case("munmap-refused", CASE_MUNMAP, ps, 0, &red_fail, &other_fail);
    run_orchestrated_case("mprotect-none-refused", CASE_MPROTECT_NONE, ps, 0, &red_fail, &other_fail);
    run_orchestrated_case("mprotect-exec-refused", CASE_MPROTECT_EXEC, ps, 0, &red_fail, &other_fail);
    run_orchestrated_case("madvise-refused", CASE_MADVISE, ps, 0, &red_fail, &other_fail);
    run_orchestrated_case("map-fixed-refused", CASE_MAP_FIXED, ps, 0, &red_fail, &other_fail);
    run_orchestrated_case("alias-source-kept", CASE_ALIAS_SOURCE_KEPT, ps, 0, &red_fail, &other_fail);
    run_orchestrated_case("alias-depth-refused", CASE_ALIAS_DEPTH, ps, 0, &red_fail, &other_fail);
    run_orchestrated_case("mremap-move-shrink-replace-refused", CASE_MREMAP, ps, 0, &red_fail, &other_fail);
    run_orchestrated_case("addrspace-op-munmap-mprotect-refused", CASE_AS_OP_MUNMAP_MPROTECT, ps, 0, &red_fail, &other_fail);
    run_orchestrated_case("addrspace-op-transfer-refused", CASE_AS_OP_TRANSFER, ps, 0, &red_fail, &other_fail);
    run_orchestrated_case("range-with-neighbours-preserved", CASE_RANGE_NEIGHBOURS, ps, 0, &red_fail, &other_fail);
    run_orchestrated_case("write-buffer-fixed", CASE_WRITE_BUFFER, ps, 0, &red_fail, &other_fail);
    run_orchestrated_case("fork-allowed", CASE_FORK_ALLOWED, ps, 1, &red_fail, &other_fail);
    case_exec_and_kill(ps, &other_fail);
    case_other_responder_cleanup(ps, &red_fail, &other_fail);
    run_orchestrated_case("signal-cancel-lifecycle", CASE_SIGNAL_CANCEL, ps, 0, &red_fail, &other_fail);
    run_orchestrated_case("eight-concurrent-calls", CASE_EIGHT_THREADS, ps, 0, &red_fail, &other_fail);
    run_orchestrated_case("adjacent-page-allowed", CASE_ADJACENT_ALLOWED, ps, 1, &red_fail, &other_fail);
    case_pipe_read_allowed(ps, &other_fail);
    run_orchestrated_case("partial-first-page-allowed", CASE_PARTIAL_FIRST_ALLOWED, ps, 1, &red_fail, &other_fail);

    if (other_fail == 0 && red_fail == 0) {
        printf("call-pin: PASS\n");
        return 0;
    }
    if (other_fail == 0 && red_fail != 0) {
        printf("call-pin: RED\n");
        return RED_EXIT_CODE;
    }
    printf("call-pin: FAIL\n");
    return 1;
}
