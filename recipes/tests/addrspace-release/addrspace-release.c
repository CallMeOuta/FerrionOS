#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#define ERRNO_CUTOFF ((size_t)-4096)
#define PAGE 4096UL
#define OP_MMAP 0UL
#define K_PROT_WRITE 0x00020000UL
#define K_PROT_READ 0x00040000UL
#define K_MAP_SHARED 0x0001UL
#define K_MAP_PRIVATE 0x0002UL
#define EXIT_PASS 0
#define EXIT_FAIL 1
#define EXIT_SETUP 2
#define LINE_LENGTH 1024
#define FAN_WIDTH 1024
#define BRANCH_LENGTH 256
#define BRANCH_LEAVES 3
#define FRAME_SLACK 16ULL
#define SETTLE_TRIES 50
#define SETTLE_MS 100
#define STAT_READS 64
#define NCOUNTERS 8

extern size_t redox_cur_thrfd_v0(void);
extern size_t redox_dup_v1(size_t fd, const uint8_t *buf, size_t len);
extern size_t redox_write_v1(size_t fd, const uint8_t *buf, size_t len);
extern size_t redox_close_v1(size_t fd);

static const char *const COUNTERS[NCOUNTERS] = {
    "contexts_alive",
    "futex_registries",
    "futex_subcribers",
    "descriptions_dropped_unclosed",
    "descriptions_dropped_scheme_gone",
    "file_table_leases_dropped_unreleased",
    "quarantined_dma_frames",
    "dma_quarantine_overflow_frames",
};

typedef struct {
    long value[NCOUNTERS];
    unsigned long long free_frames;
} snapshot_t;

static size_t g_self;
static const char *g_case = "start";
static long g_calls;

static int is_err(size_t r)
{
    return r >= ERRNO_CUTOFF;
}

static void sleep_ms(long ms)
{
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    (void)nanosleep(&ts, NULL);
}

static void setup_error(const char *step, int err)
{
    printf("addrspace-release: SETUP %s %s errno=%d\n", g_case, step, err);
    fflush(stdout);
    exit(EXIT_SETUP);
}

static size_t checked(size_t r, const char *step)
{
    if (is_err(r)) {
        setup_error(step, (int)(-(intptr_t)r));
    }
    g_calls++;
    return r;
}

static size_t space_new(void)
{
    return checked(redox_dup_v1(g_self, (const uint8_t *)"empty", 5), "create");
}

static size_t space_map(size_t space, size_t source, size_t offset, size_t flags)
{
    size_t words[6] = {OP_MMAP, source, offset, 0, PAGE, flags};
    return checked(redox_write_v1(space, (const uint8_t *)words, sizeof(words)), "map");
}

static size_t space_page(size_t space)
{
    return space_map(space, (size_t)-1, 0, K_PROT_READ | K_PROT_WRITE | K_MAP_PRIVATE);
}

static size_t space_hold(size_t holder, size_t source, size_t addr)
{
    return space_map(holder, source, addr, K_PROT_READ | K_PROT_WRITE | K_MAP_SHARED);
}

static void handle_close(size_t handle)
{
    (void)checked(redox_close_v1(handle), "close");
}

static void expect_calls(long start, long want)
{
    if (g_calls - start != want) {
        setup_error("count", (int)(g_calls - start));
    }
}

static int release(size_t handle)
{
    size_t r = redox_close_v1(handle);
    if (is_err(r)) {
        printf("addrspace-release: FAIL %s release errno=%d\n", g_case, (int)(-(intptr_t)r));
        fflush(stdout);
        return 1;
    }
    return 0;
}

static void add_leaves(size_t holder, int leaves)
{
    for (int j = 0; j < leaves; j++) {
        size_t leaf = space_new();
        size_t addr = space_page(leaf);
        (void)space_hold(holder, leaf, addr);
        handle_close(leaf);
    }
}

static size_t build_line(int length, int leaves)
{
    long start = g_calls;
    size_t prev = space_new();
    size_t addr = space_page(prev);
    add_leaves(prev, leaves);
    for (int i = 1; i < length; i++) {
        size_t next = space_new();
        addr = space_hold(next, prev, addr);
        handle_close(prev);
        add_leaves(next, leaves);
        prev = next;
    }
    expect_calls(start, 3L * length - 1 + 4L * length * leaves);
    return prev;
}

static size_t build_fan(int width)
{
    long start = g_calls;
    size_t root = space_new();
    add_leaves(root, width);
    expect_calls(start, 1 + 4L * width);
    return root;
}

static int run_shared(void)
{
    long start = g_calls;
    size_t source = space_new();
    size_t addr = space_page(source);
    size_t first = space_new();
    (void)space_hold(first, source, addr);
    size_t second = space_new();
    size_t second_addr = space_hold(second, source, addr);
    handle_close(source);
    expect_calls(start, 7);
    if (release(first) != 0) {
        (void)redox_close_v1(second);
        return 1;
    }
    size_t mine = space_hold(g_self, second, second_addr);
    volatile uint8_t *p = (volatile uint8_t *)mine;
    uint8_t seen = p[0];
    if (munmap((void *)mine, PAGE) != 0) {
        setup_error("unmap", errno);
    }
    if (seen != 0) {
        printf("addrspace-release: FAIL %s content=%u\n", g_case, (unsigned)seen);
        fflush(stdout);
        (void)redox_close_v1(second);
        return 1;
    }
    return release(second);
}

static int run_case(const char *name, int shape)
{
    g_case = name;
    if (shape == 0) {
        return release(build_line(LINE_LENGTH, 0));
    }
    if (shape == 1) {
        return release(build_fan(FAN_WIDTH));
    }
    if (shape == 2) {
        return release(build_line(BRANCH_LENGTH, BRANCH_LEAVES));
    }
    return run_shared();
}

static int stat_value(const char *text, const char *key, long *out)
{
    size_t klen = strlen(key);
    const char *p = text;
    while ((p = strstr(p, key)) != NULL) {
        if ((p == text || p[-1] == '\n') && p[klen] == ':') {
            char *end = NULL;
            long v = strtol(p + klen + 1, &end, 10);
            if (end == p + klen + 1) {
                return -1;
            }
            *out = v;
            return 0;
        }
        p += klen;
    }
    return -1;
}

static void snapshot(snapshot_t *s)
{
    char buf[8192];
    int fd = open("/scheme/sys/stat", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        setup_error("stat-open", errno);
    }
    size_t len = 0;
    for (int i = 0; i < STAT_READS && len < sizeof(buf) - 1; i++) {
        ssize_t n = read(fd, buf + len, sizeof(buf) - 1 - len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            setup_error("stat-read", errno);
        }
        if (n == 0) {
            break;
        }
        len += (size_t)n;
    }
    (void)close(fd);
    buf[len] = '\0';
    for (int i = 0; i < NCOUNTERS; i++) {
        if (stat_value(buf, COUNTERS[i], &s->value[i]) != 0) {
            setup_error(COUNTERS[i], EIO);
        }
    }
    struct statvfs st;
    if (statvfs("/scheme/memory", &st) != 0) {
        setup_error("memory-stat", errno);
    }
    s->free_frames = (unsigned long long)st.f_bfree;
}

static int restored(const snapshot_t *before, const snapshot_t *after)
{
    for (int i = 0; i < NCOUNTERS; i++) {
        if (before->value[i] != after->value[i]) {
            return 0;
        }
    }
    return after->free_frames + FRAME_SLACK >= before->free_frames;
}

static const char *const CASES[] = {"line-1024", "line-1024-again", "fan-1024", "branching-256", "shared-source"};
static const int SHAPES[] = {0, 0, 1, 2, 3};

int main(void)
{
    printf("addrspace-release: uid=%d\n", (int)getuid());
    fflush(stdout);
    g_case = "open";
    g_self = checked(redox_dup_v1(redox_cur_thrfd_v0(), (const uint8_t *)"addrspace", 9), "open");
    for (int c = 0; c < 5; c++) {
        if (run_case("warm-up", SHAPES[c]) != 0) {
            return EXIT_FAIL;
        }
    }
    g_case = "counters";
    snapshot_t before;
    snapshot(&before);
    int failed = 0;
    for (int c = 0; c < 5; c++) {
        if (run_case(CASES[c], SHAPES[c]) != 0) {
            failed = 1;
            continue;
        }
        printf("addrspace-release: pass %s\n", CASES[c]);
        fflush(stdout);
    }
    g_case = "counters";
    snapshot_t after;
    snapshot(&after);
    for (int i = 0; i < SETTLE_TRIES && !restored(&before, &after); i++) {
        sleep_ms(SETTLE_MS);
        snapshot(&after);
    }
    if (restored(&before, &after)) {
        printf("addrspace-release: pass counters\n");
    } else {
        failed = 1;
        for (int i = 0; i < NCOUNTERS; i++) {
            if (before.value[i] != after.value[i]) {
                printf("addrspace-release: FAIL counters %s=%ld->%ld\n", COUNTERS[i], before.value[i], after.value[i]);
            }
        }
        if (after.free_frames + FRAME_SLACK < before.free_frames) {
            printf("addrspace-release: FAIL counters free_frames=%llu->%llu\n", before.free_frames, after.free_frames);
        }
    }
    fflush(stdout);
    (void)redox_close_v1(g_self);
    if (failed) {
        printf("addrspace-release: FAILED\n");
        fflush(stdout);
        return EXIT_FAIL;
    }
    printf("addrspace-release: PASS\n");
    fflush(stdout);
    return EXIT_PASS;
}
