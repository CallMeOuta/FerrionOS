#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

enum {
    ORDER_BUF_CAP = 256,
    WRITE_MAX_ITERS = 64,
};

#if defined(STATIC_BUILD)
static char g_local_order[ORDER_BUF_CAP];
static size_t g_local_order_len = 0;

static void record_event(const char *tag) {
    size_t n = strlen(tag);
    size_t need = (g_local_order_len > 0 ? 1 : 0) + n;
    assert(g_local_order_len + need < ORDER_BUF_CAP);
    if (g_local_order_len > 0) {
        g_local_order[g_local_order_len++] = ',';
    }
    memcpy(g_local_order + g_local_order_len, tag, n);
    g_local_order_len += n;
    g_local_order[g_local_order_len] = '\0';
}

static const char *get_order(void) {
    return g_local_order;
}

static int get_dep_ctor_runs(void) {
    return 0;
}
#else
extern void initdep_record(const char *tag);
extern const char *initdep_order(void);
extern int initdep_ctor_runs(void);

static void record_event(const char *tag) {
    initdep_record(tag);
}

static const char *get_order(void) {
    return initdep_order();
}

static int get_dep_ctor_runs(void) {
    return initdep_ctor_runs();
}
#endif

#if defined(EXPORT_ARRAY_SYMS)
extern void (*__init_array_start[])(void);
extern void (*__init_array_end[])(void);
extern void (*__fini_array_start[])(void);
extern void (*__fini_array_end[])(void);

void *volatile g_exported_array_refs[4] = {
    (void *)__init_array_start,
    (void *)__init_array_end,
    (void *)__fini_array_start,
    (void *)__fini_array_end,
};
#endif

static int g_main_ctor_runs = 0;
static int g_main_dtor_runs = 0;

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

__attribute__((constructor)) static void main_ctor(void) {
    g_main_ctor_runs++;
    record_event("main_init");
}

__attribute__((destructor)) static void main_dtor(void) {
    g_main_dtor_runs++;
    char line[64];
    int n = snprintf(line, sizeof(line), "main_fini_run=%d\n", g_main_dtor_runs);
    if (n > 0 && (size_t)n < sizeof(line)) {
        write_all(line, (size_t)n);
    }
}

int main(void) {
    int export_ok = 0;
#if defined(EXPORT_ARRAY_SYMS)
    if (g_exported_array_refs[0] <= g_exported_array_refs[1] &&
        g_exported_array_refs[2] <= g_exported_array_refs[3]) {
        export_ok = 1;
    }
#endif
    char line[384];
    int n = snprintf(
        line,
        sizeof(line),
        "summary dep_init_runs=%d main_init_runs=%d export_ok=%d order=%s\n",
        get_dep_ctor_runs(),
        g_main_ctor_runs,
        export_ok,
        get_order());
    if (n > 0 && (size_t)n < sizeof(line)) {
        write_all(line, (size_t)n);
    }
    return 0;
}
