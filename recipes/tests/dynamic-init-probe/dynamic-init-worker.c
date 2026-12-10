#include <assert.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#if !defined(STATIC_BUILD)
#include <dlfcn.h>
#endif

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
extern int preinit_needed_preinit_runs(void);
extern int preinit_needed_init_runs(void);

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

static int g_main_preinit_runs = 0;
static int g_preinit_pthread_ok = 0;
static int g_preinit_env_ok = 0;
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

static void main_preinit(void) {
    g_main_preinit_runs++;
    record_event("main_preinit");
    if (pthread_self() != (pthread_t)0) {
        g_preinit_pthread_ok = 1;
    }
    const char *env = getenv("DYNAMIC_INIT_ENV");
    if (env != NULL && strcmp(env, "ok") == 0) {
        g_preinit_env_ok = 1;
    }
}

__attribute__((section(".preinit_array"), used))
static void (*const g_main_preinit_slot)(void) = main_preinit;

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

    int so_needed_preinit = 0;
    int so_needed_init = 0;
    int so_dlopen_ok = 0;
    int so_dlopen_preinit = 0;
    int so_dlopen_init = 0;

#if !defined(STATIC_BUILD)
    so_needed_preinit = preinit_needed_preinit_runs();
    so_needed_init = preinit_needed_init_runs();
    void *h = dlopen("/usr/lib/dynamic-init-probe/libpreinit-dlopen.so", RTLD_NOW);
    if (h != NULL) {
        typedef int (*count_fn)(void);
        count_fn fn_pre = (count_fn)dlsym(h, "preinit_dlopen_preinit_runs");
        count_fn fn_init = (count_fn)dlsym(h, "preinit_dlopen_init_runs");
        if (fn_pre != NULL && fn_init != NULL) {
            so_dlopen_ok = 1;
            so_dlopen_preinit = fn_pre();
            so_dlopen_init = fn_init();
        }
        (void)dlclose(h);
    }
#endif

    char line[512];
    int n = snprintf(
        line,
        sizeof(line),
        "summary preinit_runs=%d preinit_pthread_ok=%d preinit_env_ok=%d "
        "dep_init_runs=%d main_init_runs=%d export_ok=%d "
        "so_needed_preinit=%d so_needed_init=%d "
        "so_dlopen_ok=%d so_dlopen_preinit=%d so_dlopen_init=%d order=%s\n",
        g_main_preinit_runs,
        g_preinit_pthread_ok,
        g_preinit_env_ok,
        get_dep_ctor_runs(),
        g_main_ctor_runs,
        export_ok,
        so_needed_preinit,
        so_needed_init,
        so_dlopen_ok,
        so_dlopen_preinit,
        so_dlopen_init,
        get_order());
    if (n > 0 && (size_t)n < sizeof(line)) {
        write_all(line, (size_t)n);
    }
    return 0;
}
