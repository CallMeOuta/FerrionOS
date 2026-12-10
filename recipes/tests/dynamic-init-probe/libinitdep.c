#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

enum {
    ORDER_BUF_CAP = 256,
    WRITE_MAX_ITERS = 64,
};

static char g_order[ORDER_BUF_CAP];
static size_t g_order_len = 0;
static int g_dep_ctor_runs = 0;
static int g_dep_dtor_runs = 0;

void initdep_record(const char *tag) {
    size_t n = strlen(tag);
    size_t need = (g_order_len > 0 ? 1 : 0) + n;
    assert(g_order_len + need < ORDER_BUF_CAP);
    if (g_order_len > 0) {
        g_order[g_order_len++] = ',';
    }
    memcpy(g_order + g_order_len, tag, n);
    g_order_len += n;
    g_order[g_order_len] = '\0';
}

const char *initdep_order(void) {
    return g_order;
}

int initdep_ctor_runs(void) {
    return g_dep_ctor_runs;
}

static void write_all(const char *buf, size_t len) {
    size_t off = 0;
    for (size_t i = 0; i < WRITE_MAX_ITERS && off < len; i++) {
        ssize_t r = write(STDOUT_FILENO, buf + off, len - off);
        if (r <= 0) {
            break;
        }
        off += (size_t)r;
    }
}

__attribute__((constructor)) static void dep_ctor(void) {
    g_dep_ctor_runs++;
    initdep_record("dep_init");
}

__attribute__((destructor)) static void dep_dtor(void) {
    g_dep_dtor_runs++;
    char line[64];
    int n = snprintf(line, sizeof(line), "dep_fini_run=%d\n", g_dep_dtor_runs);
    if (n > 0 && (size_t)n < sizeof(line)) {
        write_all(line, (size_t)n);
    }
}
