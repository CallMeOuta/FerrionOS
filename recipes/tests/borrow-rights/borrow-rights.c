#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define ERRNO_CUTOFF ((size_t)-4096)
#define FILE_PAGES 4
#define SRC_BYTE 0x5A
#define SENTINEL_BYTE 0xA5
#define WRITE_BYTE 0x3C
#define RED_EXIT_CODE 100
#define GRANT_PINNED 0x00000080UL
#define GRANT_CHUNK 32
#define MAX_GRANT_READS 1024
#define OPCODE_CLOSE 3
#define OPCODE_READ 5
#define OPCODE_CLOSE_MSG 27
#define SQE_ONEWAY 1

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

typedef struct {
    size_t sock_fd;
    atomic_int read_reqs;
    atomic_int err;
} scheme_server_t;

static int is_raw_err(size_t ret)
{
    return ret >= ERRNO_CUTOFF;
}

static int raw_errno(size_t ret)
{
    return (int)(-(intptr_t)ret);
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

static ssize_t pread_all_once(int fd, void *buf, size_t len, off_t off)
{
    for (;;) {
        ssize_t n = pread(fd, buf, len, off);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        return n;
    }
}

static ssize_t pwrite_all_once(int fd, const void *buf, size_t len, off_t off)
{
    for (;;) {
        ssize_t n = pwrite(fd, buf, len, off);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        return n;
    }
}

static int count_pinned_grants(size_t *out_count)
{
    static const uint8_t as_name[] = "addrspace";
    size_t thr_fd = redox_cur_thrfd_v0();
    size_t as_fd = redox_dup_v1(thr_fd, as_name, sizeof(as_name) - 1);
    if (is_raw_err(as_fd)) {
        return -raw_errno(as_fd);
    }
    grant_desc_t buf[GRANT_CHUNK];
    size_t pinned = 0;
    for (int iter = 0; iter < MAX_GRANT_READS; iter++) {
        size_t r = redox_read_v1(as_fd, (uint8_t *)buf, sizeof(buf));
        if (is_raw_err(r)) {
            int err = raw_errno(r);
            if (err == EINTR) {
                continue;
            }
            (void)redox_close_v1(as_fd);
            return -err;
        }
        if (r == 0) {
            (void)redox_close_v1(as_fd);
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
    (void)redox_close_v1(as_fd);
    return -E2BIG;
}

static void *scheme_server_thread(void *arg)
{
    scheme_server_t *srv = (scheme_server_t *)arg;
    sqe_t sqe;
    for (;;) {
        size_t r = redox_read_v1(srv->sock_fd, (uint8_t *)&sqe, sizeof(sqe));
        if (is_raw_err(r)) {
            int err = raw_errno(r);
            if (err == EINTR) {
                continue;
            }
            atomic_store(&srv->err, err);
            return NULL;
        }
        if (r == 0) {
            return NULL;
        }
        if (r != sizeof(sqe)) {
            atomic_store(&srv->err, EIO);
            return NULL;
        }
        if (sqe.opcode == OPCODE_READ) {
            atomic_fetch_add(&srv->read_reqs, 1);
        }
        if ((sqe.sqe_flags & SQE_ONEWAY) == 0 && sqe.opcode != OPCODE_CLOSE_MSG) {
            cqe_t cqe;
            memset(&cqe, 0, sizeof(cqe));
            cqe.tag = sqe.tag;
            cqe.result = 0;
            size_t w = redox_write_v1(srv->sock_fd, (const uint8_t *)&cqe, sizeof(cqe));
            if (is_raw_err(w)) {
                atomic_store(&srv->err, raw_errno(w));
                return NULL;
            }
        }
        if (sqe.opcode == OPCODE_CLOSE || sqe.opcode == OPCODE_CLOSE_MSG) {
            return NULL;
        }
    }
}

static void case_server_site4_and_ro(size_t ps, int *red_fail, int *other_fail)
{
    static const uint8_t create_name[] = "create-scheme";
    int cap_fd = open("/scheme/namespace/scheme-creation-cap", O_RDONLY | O_CLOEXEC);
    if (cap_fd < 0) {
        printf("borrow-rights: FAIL server-unmapped-no-pin-leak open-cap errno=%d\n", errno);
        printf("borrow-rights: FAIL server-ro-no-request open-cap errno=%d\n", errno);
        *other_fail = 1;
        return;
    }
    size_t sock_fd = redox_dup_v1((size_t)cap_fd, create_name, sizeof(create_name) - 1);
    (void)close(cap_fd);
    if (is_raw_err(sock_fd)) {
        int err = raw_errno(sock_fd);
        printf("borrow-rights: FAIL server-unmapped-no-pin-leak create-scheme errno=%d\n", err);
        printf("borrow-rights: FAIL server-ro-no-request create-scheme errno=%d\n", err);
        *other_fail = 1;
        return;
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
        printf("borrow-rights: FAIL server-unmapped-no-pin-leak create-fd errno=%d\n", err);
        printf("borrow-rights: FAIL server-ro-no-request create-fd errno=%d\n", err);
        *other_fail = 1;
        return;
    }

    int c_to_s[2];
    int s_to_c[2];
    if (pipe(c_to_s) != 0 || pipe(s_to_c) != 0) {
        (void)redox_close_v1(client_fd);
        (void)redox_close_v1(sock_fd);
        printf("borrow-rights: FAIL server-unmapped-no-pin-leak pipe errno=%d\n", errno);
        printf("borrow-rights: FAIL server-ro-no-request pipe errno=%d\n", errno);
        *other_fail = 1;
        return;
    }

    size_t pinned_before = 0;
    int rc_before = count_pinned_grants(&pinned_before);
    if (rc_before != 0) {
        (void)close(c_to_s[0]);
        (void)close(c_to_s[1]);
        (void)close(s_to_c[0]);
        (void)close(s_to_c[1]);
        (void)redox_close_v1(client_fd);
        (void)redox_close_v1(sock_fd);
        printf("borrow-rights: FAIL server-unmapped-no-pin-leak grants-before err=%d\n", -rc_before);
        printf("borrow-rights: FAIL server-ro-no-request grants-before err=%d\n", -rc_before);
        *other_fail = 1;
        return;
    }

    pid_t pid = fork();
    if (pid < 0) {
        (void)close(c_to_s[0]);
        (void)close(c_to_s[1]);
        (void)close(s_to_c[0]);
        (void)close(s_to_c[1]);
        (void)redox_close_v1(client_fd);
        (void)redox_close_v1(sock_fd);
        printf("borrow-rights: FAIL server-unmapped-no-pin-leak fork errno=%d\n", errno);
        printf("borrow-rights: FAIL server-ro-no-request fork errno=%d\n", errno);
        *other_fail = 1;
        return;
    }

    if (pid == 0) {
        (void)redox_close_v1(sock_fd);
        (void)close(c_to_s[0]);
        (void)close(s_to_c[1]);

        uint8_t *p1 = mmap(NULL, 2 * ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p1 == MAP_FAILED) {
            _exit(21);
        }
        memset(p1, SENTINEL_BYTE, ps);
        if (munmap(p1 + ps, ps) != 0) {
            _exit(22);
        }
        errno = 0;
        ssize_t n1 = pread_all_once((int)client_fd, p1 + (ps / 2), ps + (ps / 2), 0);
        int err1 = errno;
        (void)munmap(p1, ps);
        int32_t rep1[2] = {(int32_t)n1, err1};
        (void)write_full(c_to_s[1], rep1, sizeof(rep1));

        char go = 0;
        if (read_full(s_to_c[0], &go, 1) != 0) {
            _exit(23);
        }

        uint8_t *p2 = mmap(NULL, 2 * ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p2 == MAP_FAILED) {
            _exit(24);
        }
        memset(p2, SENTINEL_BYTE, 2 * ps);
        if (mprotect(p2 + ps, ps, PROT_READ) != 0) {
            _exit(25);
        }
        errno = 0;
        ssize_t n2 = pread_all_once((int)client_fd, p2 + (ps / 2), ps + (ps / 2), 0);
        int err2 = errno;
        (void)munmap(p2, 2 * ps);
        int32_t rep2[2] = {(int32_t)n2, err2};
        (void)write_full(c_to_s[1], rep2, sizeof(rep2));

        (void)close(c_to_s[1]);
        (void)close(s_to_c[0]);
        (void)redox_close_v1(client_fd);
        _exit(0);
    }

    (void)redox_close_v1(client_fd);
    (void)close(c_to_s[1]);
    (void)close(s_to_c[0]);

    scheme_server_t srv;
    srv.sock_fd = sock_fd;
    atomic_init(&srv.read_reqs, 0);
    atomic_init(&srv.err, 0);

    pthread_t tid;
    if (pthread_create(&tid, NULL, scheme_server_thread, &srv) != 0) {
        (void)close(c_to_s[0]);
        (void)close(s_to_c[1]);
        (void)redox_close_v1(sock_fd);
        int st = 0;
        (void)wait_child_status(pid, &st);
        printf("borrow-rights: FAIL server-unmapped-no-pin-leak pthread\n");
        printf("borrow-rights: FAIL server-ro-no-request pthread\n");
        *other_fail = 1;
        return;
    }

    int32_t rep1[2] = {0, 0};
    int r1_ok = (read_full(c_to_s[0], rep1, sizeof(rep1)) == 0);
    size_t pinned_after_unmapped = 0;
    int rc_after1 = count_pinned_grants(&pinned_after_unmapped);
    size_t leaked1 = (pinned_after_unmapped >= pinned_before) ? (pinned_after_unmapped - pinned_before) : 9999;

    if (!r1_ok || rc_after1 != 0 || rep1[0] >= 0 || rep1[1] != EINVAL) {
        printf("borrow-rights: FAIL server-unmapped-no-pin-leak r1_ok=%d rc=%d ret=%d errno=%d\n", r1_ok, rc_after1, rep1[0], rep1[1]);
        *other_fail = 1;
    } else if (leaked1 != 0) {
        printf("borrow-rights: FAIL server-unmapped-no-pin-leak leaked=%zu\n", leaked1);
        *red_fail = 1;
    } else {
        printf("borrow-rights: pass server-unmapped-no-pin-leak\n");
    }

    char go = 'G';
    (void)write_full(s_to_c[1], &go, 1);
    (void)close(s_to_c[1]);

    int32_t rep2[2] = {0, 0};
    int r2_ok = (read_full(c_to_s[0], rep2, sizeof(rep2)) == 0);
    (void)close(c_to_s[0]);

    int st = 0;
    int wait_ok = (wait_child_status(pid, &st) == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    (void)pthread_join(tid, NULL);

    int reqs = atomic_load(&srv.read_reqs);
    int srv_err = atomic_load(&srv.err);
    size_t pinned_after_ro = 0;
    int rc_after2 = count_pinned_grants(&pinned_after_ro);
    size_t leaked2 = (pinned_after_ro >= pinned_before) ? (pinned_after_ro - pinned_before) : 9999;
    (void)redox_close_v1(sock_fd);

    if (!r2_ok || !wait_ok || srv_err != 0 || rc_after2 != 0) {
        printf("borrow-rights: FAIL server-ro-no-request r2_ok=%d wait_ok=%d srv_err=%d rc=%d\n", r2_ok, wait_ok, srv_err, rc_after2);
        *other_fail = 1;
    } else if (rep2[0] >= 0 || reqs > 0) {
        printf("borrow-rights: FAIL server-ro-no-request accepted ret=%d reqs=%d leaked=%zu\n", rep2[0], reqs, leaked2);
        *red_fail = 1;
    } else if (rep2[1] != EFAULT || leaked2 != 0) {
        printf("borrow-rights: FAIL server-ro-no-request errno=%d leaked=%zu\n", rep2[1], leaked2);
        *other_fail = 1;
    } else {
        printf("borrow-rights: pass server-ro-no-request\n");
    }
}

static int case_read_refused(int fd, size_t ps, int prot, int restore_read, const char *name, int *red_fail, int *other_fail)
{
    uint8_t *p = mmap(NULL, ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        printf("borrow-rights: FAIL %s mmap errno=%d\n", name, errno);
        *other_fail = 1;
        return -1;
    }
    memset(p, SENTINEL_BYTE, ps);
    if (mprotect(p, ps, prot) != 0) {
        printf("borrow-rights: FAIL %s mprotect errno=%d\n", name, errno);
        (void)munmap(p, ps);
        *other_fail = 1;
        return -1;
    }

    errno = 0;
    ssize_t n = pread_all_once(fd, p, ps, 0);
    int err = errno;

    if (restore_read) {
        if (mprotect(p, ps, PROT_READ) != 0) {
            printf("borrow-rights: FAIL %s restore-mprotect errno=%d\n", name, errno);
            (void)munmap(p, ps);
            *other_fail = 1;
            return -1;
        }
    }

    int intact = check_bytes(p, ps, SENTINEL_BYTE);
    (void)munmap(p, ps);

    if (n >= 0) {
        printf("borrow-rights: FAIL %s accepted ret=%zd intact=%d\n", name, n, intact);
        *red_fail = 1;
        return -1;
    }
    if (err != EFAULT || !intact) {
        printf("borrow-rights: FAIL %s errno=%d intact=%d\n", name, err, intact);
        *other_fail = 1;
        return -1;
    }
    printf("borrow-rights: pass %s\n", name);
    return 0;
}

static void case_write_from_prot(int out_fd, size_t ps, int prot, const char *name, int *other_fail)
{
    uint8_t *p = mmap(NULL, ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        printf("borrow-rights: FAIL %s mmap errno=%d\n", name, errno);
        *other_fail = 1;
        return;
    }
    memset(p, WRITE_BYTE, ps);
    if (mprotect(p, ps, prot) != 0) {
        printf("borrow-rights: FAIL %s mprotect errno=%d\n", name, errno);
        (void)munmap(p, ps);
        *other_fail = 1;
        return;
    }
    ssize_t nw = pwrite_all_once(out_fd, p, ps, 0);
    uint8_t *verify = (uint8_t *)malloc(ps);
    ssize_t nr = verify ? pread_all_once(out_fd, verify, ps, 0) : -1;
    int ok = (nw == (ssize_t)ps) && (nr == (ssize_t)ps) && verify && check_bytes(verify, ps, WRITE_BYTE);
    free(verify);
    (void)munmap(p, ps);
    if (!ok) {
        printf("borrow-rights: FAIL %s nw=%zd nr=%zd errno=%d\n", name, nw, nr, errno);
        *other_fail = 1;
    } else {
        printf("borrow-rights: pass %s\n", name);
    }
}

int main(void)
{
    long ps_raw = sysconf(_SC_PAGESIZE);
    if (ps_raw <= 0) {
        printf("borrow-rights: FAIL setup pagesize\n");
        return 1;
    }
    size_t ps = (size_t)ps_raw;

    char src_path[128];
    char out_path[128];
    pid_t pid = getpid();
    snprintf(src_path, sizeof(src_path), "/tmp/borrow-rights-src-%ld", (long)pid);
    snprintf(out_path, sizeof(out_path), "/tmp/borrow-rights-out-%ld", (long)pid);

    int src_fd = open(src_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    int out_fd = open(out_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (src_fd < 0 || out_fd < 0) {
        printf("borrow-rights: FAIL setup open errno=%d\n", errno);
        if (src_fd >= 0) {
            (void)close(src_fd);
            (void)unlink(src_path);
        }
        if (out_fd >= 0) {
            (void)close(out_fd);
            (void)unlink(out_path);
        }
        return 1;
    }

    size_t file_len = FILE_PAGES * ps;
    uint8_t *seed = (uint8_t *)malloc(file_len);
    if (seed == NULL) {
        printf("borrow-rights: FAIL setup malloc\n");
        (void)close(src_fd);
        (void)close(out_fd);
        (void)unlink(src_path);
        (void)unlink(out_path);
        return 1;
    }
    memset(seed, SRC_BYTE, file_len);
    if (write_full(src_fd, seed, file_len) != 0 || write_full(out_fd, seed, ps) != 0) {
        printf("borrow-rights: FAIL setup write errno=%d\n", errno);
        free(seed);
        (void)close(src_fd);
        (void)close(out_fd);
        (void)unlink(src_path);
        (void)unlink(out_path);
        return 1;
    }
    free(seed);

    int red_fail = 0;
    int other_fail = 0;

    (void)case_read_refused(src_fd, ps, PROT_READ, 0, "read-into-ro-page", &red_fail, &other_fail);
    (void)case_read_refused(src_fd, ps, PROT_READ | PROT_EXEC, 0, "read-into-rx-page", &red_fail, &other_fail);
    (void)case_read_refused(src_fd, ps, PROT_NONE, 1, "read-into-none-page", &red_fail, &other_fail);

    {
        uint8_t *p = mmap(NULL, ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            printf("borrow-rights: FAIL write-from-none-page mmap errno=%d\n", errno);
            other_fail = 1;
        } else {
            memset(p, WRITE_BYTE, ps);
            if (mprotect(p, ps, PROT_NONE) != 0) {
                printf("borrow-rights: FAIL write-from-none-page mprotect errno=%d\n", errno);
                other_fail = 1;
            } else {
                errno = 0;
                ssize_t n = pwrite_all_once(out_fd, p, ps, 0);
                int err = errno;
                if (n >= 0) {
                    printf("borrow-rights: FAIL write-from-none-page accepted ret=%zd\n", n);
                    red_fail = 1;
                } else if (err != EFAULT) {
                    printf("borrow-rights: FAIL write-from-none-page errno=%d\n", err);
                    other_fail = 1;
                } else {
                    printf("borrow-rights: pass write-from-none-page\n");
                }
            }
            (void)munmap(p, ps);
        }
    }

    {
        uint8_t *p = mmap(NULL, 2 * ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            printf("borrow-rights: FAIL read-unaligned-rw-then-ro mmap errno=%d\n", errno);
            other_fail = 1;
        } else {
            memset(p, SENTINEL_BYTE, 2 * ps);
            if (mprotect(p + ps, ps, PROT_READ) != 0) {
                printf("borrow-rights: FAIL read-unaligned-rw-then-ro mprotect errno=%d\n", errno);
                other_fail = 1;
            } else {
                errno = 0;
                ssize_t n = pread_all_once(src_fd, p + (ps / 2), ps + (ps / 2), 0);
                int err = errno;
                int ro_intact = check_bytes(p + ps, ps, SENTINEL_BYTE);
                if (n >= 0) {
                    printf("borrow-rights: FAIL read-unaligned-rw-then-ro accepted ret=%zd ro_intact=%d\n", n, ro_intact);
                    red_fail = 1;
                } else if (err != EFAULT || !ro_intact) {
                    printf("borrow-rights: FAIL read-unaligned-rw-then-ro errno=%d ro_intact=%d\n", err, ro_intact);
                    other_fail = 1;
                } else {
                    printf("borrow-rights: pass read-unaligned-rw-then-ro\n");
                }
            }
            (void)munmap(p, 2 * ps);
        }
    }

    case_server_site4_and_ro(ps, &red_fail, &other_fail);

    {
        uint8_t small[128];
        memset(small, SENTINEL_BYTE, sizeof(small));
        ssize_t n = pread_all_once(src_fd, small, sizeof(small), 0);
        if (n != (ssize_t)sizeof(small) || !check_bytes(small, sizeof(small), SRC_BYTE)) {
            printf("borrow-rights: FAIL read-small-rw ret=%zd errno=%d\n", n, errno);
            other_fail = 1;
        } else {
            printf("borrow-rights: pass read-small-rw\n");
        }
    }

    {
        uint8_t *p = mmap(NULL, 3 * ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            printf("borrow-rights: FAIL read-large-rw mmap errno=%d\n", errno);
            other_fail = 1;
        } else {
            memset(p, SENTINEL_BYTE, 3 * ps);
            ssize_t n1 = pread_all_once(src_fd, p, 3 * ps, 0);
            int ok1 = (n1 == (ssize_t)(3 * ps)) && check_bytes(p, 3 * ps, SRC_BYTE);
            memset(p, SENTINEL_BYTE, 3 * ps);
            size_t unaligned_len = 2 * ps + 512;
            ssize_t n2 = pread_all_once(src_fd, p + 512, unaligned_len, 0);
            int ok2 = (n2 == (ssize_t)unaligned_len) && check_bytes(p + 512, unaligned_len, SRC_BYTE);
            if (!ok1 || !ok2) {
                printf("borrow-rights: FAIL read-large-rw n1=%zd ok1=%d n2=%zd ok2=%d errno=%d\n", n1, ok1, n2, ok2, errno);
                other_fail = 1;
            } else {
                printf("borrow-rights: pass read-large-rw\n");
            }
            (void)munmap(p, 3 * ps);
        }
    }

    {
        uint8_t *p = mmap(NULL, 2 * ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            printf("borrow-rights: FAIL read-lazy-untouched-rw mmap errno=%d\n", errno);
            other_fail = 1;
        } else {
            ssize_t n = pread_all_once(src_fd, p, 2 * ps, 0);
            if (n != (ssize_t)(2 * ps) || !check_bytes(p, 2 * ps, SRC_BYTE)) {
                printf("borrow-rights: FAIL read-lazy-untouched-rw ret=%zd errno=%d\n", n, errno);
                other_fail = 1;
            } else {
                printf("borrow-rights: pass read-lazy-untouched-rw\n");
            }
            (void)munmap(p, 2 * ps);
        }
    }

    {
        uint8_t *p = mmap(NULL, 2 * ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            printf("borrow-rights: FAIL read-spanning-boundary-rw mmap errno=%d\n", errno);
            other_fail = 1;
        } else {
            void *p2 = mmap(p + ps, ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, out_fd, 0);
            if (p2 == MAP_FAILED || p2 != (void *)(p + ps)) {
                printf("borrow-rights: FAIL read-spanning-boundary-rw mmap-fixed errno=%d\n", errno);
                other_fail = 1;
            } else {
                memset(p, SENTINEL_BYTE, 2 * ps);
                ssize_t n = pread_all_once(src_fd, p, 2 * ps, 0);
                if (n != (ssize_t)(2 * ps) || !check_bytes(p, 2 * ps, SRC_BYTE)) {
                    printf("borrow-rights: FAIL read-spanning-boundary-rw ret=%zd errno=%d\n", n, errno);
                    other_fail = 1;
                } else {
                    printf("borrow-rights: pass read-spanning-boundary-rw\n");
                }
            }
            (void)munmap(p, 2 * ps);
        }
    }

    case_write_from_prot(out_fd, ps, PROT_READ, "write-from-ro-page", &other_fail);
    case_write_from_prot(out_fd, ps, PROT_READ | PROT_EXEC, "write-from-rx-page", &other_fail);

    {
        uint8_t *p = mmap(NULL, 3 * ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            printf("borrow-rights: FAIL read-next-to-guard mmap errno=%d\n", errno);
            other_fail = 1;
        } else {
            memset(p + ps, SENTINEL_BYTE, ps);
            if (mprotect(p, ps, PROT_NONE) != 0 || mprotect(p + 2 * ps, ps, PROT_NONE) != 0) {
                printf("borrow-rights: FAIL read-next-to-guard mprotect errno=%d\n", errno);
                other_fail = 1;
            } else {
                ssize_t n = pread_all_once(src_fd, p + ps, ps, 0);
                if (n != (ssize_t)ps || !check_bytes(p + ps, ps, SRC_BYTE)) {
                    printf("borrow-rights: FAIL read-next-to-guard ret=%zd errno=%d\n", n, errno);
                    other_fail = 1;
                } else {
                    printf("borrow-rights: pass read-next-to-guard\n");
                }
            }
            (void)munmap(p, 3 * ps);
        }
    }

    {
        uint8_t *p = mmap(NULL, ps, PROT_READ | PROT_WRITE, MAP_SHARED, out_fd, 0);
        if (p == MAP_FAILED) {
            printf("borrow-rights: FAIL read-into-shared-mapping mmap errno=%d\n", errno);
            other_fail = 1;
        } else {
            memset(p, SENTINEL_BYTE, ps);
            ssize_t n = pread_all_once(src_fd, p, ps, 0);
            uint8_t *verify = (uint8_t *)malloc(ps);
            ssize_t nr = verify ? pread_all_once(out_fd, verify, ps, 0) : -1;
            int ok = (n == (ssize_t)ps) && check_bytes(p, ps, SRC_BYTE) && (nr == (ssize_t)ps) && verify && check_bytes(verify, ps, SRC_BYTE);
            free(verify);
            (void)munmap(p, ps);
            if (!ok) {
                printf("borrow-rights: FAIL read-into-shared-mapping n=%zd nr=%zd errno=%d\n", n, nr, errno);
                other_fail = 1;
            } else {
                printf("borrow-rights: pass read-into-shared-mapping\n");
            }
        }
    }

    {
        uint8_t *p = mmap(NULL, ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        int go_pipe[2];
        if (p == MAP_FAILED || pipe(go_pipe) != 0) {
            printf("borrow-rights: FAIL read-into-cow-after-fork setup errno=%d\n", errno);
            if (p != MAP_FAILED) {
                (void)munmap(p, ps);
            }
            other_fail = 1;
        } else {
            memset(p, SENTINEL_BYTE, ps);
            pid_t cpid = fork();
            if (cpid < 0) {
                printf("borrow-rights: FAIL read-into-cow-after-fork fork errno=%d\n", errno);
                (void)close(go_pipe[0]);
                (void)close(go_pipe[1]);
                other_fail = 1;
            } else if (cpid == 0) {
                (void)close(go_pipe[1]);
                char c = 0;
                if (read_full(go_pipe[0], &c, 1) != 0) {
                    _exit(31);
                }
                (void)close(go_pipe[0]);
                int unchanged = check_bytes(p, ps, SENTINEL_BYTE);
                _exit(unchanged ? 0 : 32);
            } else {
                (void)close(go_pipe[0]);
                ssize_t n = pread_all_once(src_fd, p, ps, 0);
                int parent_ok = (n == (ssize_t)ps) && check_bytes(p, ps, SRC_BYTE);
                char go = 'C';
                (void)write_full(go_pipe[1], &go, 1);
                (void)close(go_pipe[1]);
                int st = 0;
                int child_ok = (wait_child_status(cpid, &st) == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0);
                if (!parent_ok || !child_ok) {
                    printf("borrow-rights: FAIL read-into-cow-after-fork n=%zd parent_ok=%d child_ok=%d status=0x%x\n", n, parent_ok, child_ok, st);
                    other_fail = 1;
                } else {
                    printf("borrow-rights: pass read-into-cow-after-fork\n");
                }
            }
            (void)munmap(p, ps);
        }
    }

    (void)close(src_fd);
    (void)close(out_fd);
    (void)unlink(src_path);
    (void)unlink(out_path);

    if (other_fail != 0) {
        return 1;
    }
    if (red_fail != 0) {
        return RED_EXIT_CODE;
    }
    printf("borrow-rights: PASS\n");
    return 0;
}
