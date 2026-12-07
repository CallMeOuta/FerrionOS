#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_PREEXISTING_THREADS 64
#define PRE_INIT_EXPECTED 0x55aa55aa12345678ULL
#define LIB_A_INIT_EXPECTED 0x1122334455667788ULL
#define LIB_B_INIT_EXPECTED 0x99aabbccddeeff00ULL
#define LIB_A_PATH "/usr/lib/dlopen-tls-probe/libdlopen-tls-a.so"
#define LIB_B_PATH "/usr/lib/dlopen-tls-probe/libdlopen-tls-b.so"

extern uint64_t pre_tls_touch(uint64_t val);
extern uint64_t pre_tls_get_bss(void);

typedef uint64_t (*u64_fn_t)(void);
typedef void (*set_fn_t)(uint64_t, uint64_t);

typedef struct {
    u64_fn_t ctor_obs;
    u64_fn_t get_init;
    u64_fn_t get_bss;
    set_fn_t set_vals;
} lib_api_t;

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int phase;
    int parked;
    int total;
    lib_api_t a;
    lib_api_t b;
} batch_sync_t;

typedef struct {
    batch_sync_t *sync;
    int idx;
    int warm_dtv;
    int fail_code;
} worker_arg_t;

static void wait_for_phase(batch_sync_t *s, int target_phase)
{
    assert(pthread_mutex_lock(&s->mu) == 0);
    s->parked++;
    if (s->parked == s->total) {
        (void)pthread_cond_broadcast(&s->cv);
    }
    while (s->phase < target_phase) {
        (void)pthread_cond_wait(&s->cv, &s->mu);
    }
    assert(pthread_mutex_unlock(&s->mu) == 0);
}

static void advance_phase(batch_sync_t *s, int next_phase)
{
    assert(pthread_mutex_lock(&s->mu) == 0);
    while (s->parked < s->total) {
        (void)pthread_cond_wait(&s->cv, &s->mu);
    }
    s->parked = 0;
    s->phase = next_phase;
    (void)pthread_cond_broadcast(&s->cv);
    assert(pthread_mutex_unlock(&s->mu) == 0);
}

static void *preexisting_worker(void *raw)
{
    worker_arg_t *arg = (worker_arg_t *)raw;
    batch_sync_t *s = arg->sync;
    uint64_t tag = (uint64_t)(arg->idx + 1);

    if (arg->warm_dtv) {
        uint64_t prev = pre_tls_touch(0x30000000ULL + tag);
        if (prev != PRE_INIT_EXPECTED || pre_tls_get_bss() != ((0x30000000ULL + tag) ^ 0xdeadbeefULL)) {
            arg->fail_code = 1;
        }
    }

    wait_for_phase(s, 1);

    if (s->a.get_init() != LIB_A_INIT_EXPECTED || s->a.get_bss() != 0) {
        arg->fail_code = 2;
    }
    uint64_t a_init_w = 0xa1000000ULL + tag;
    uint64_t a_bss_w = 0xa2000000ULL + tag;
    s->a.set_vals(a_init_w, a_bss_w);

    wait_for_phase(s, 2);

    if (s->a.get_init() != a_init_w || s->a.get_bss() != a_bss_w) {
        arg->fail_code = 3;
    }

    wait_for_phase(s, 3);

    if (s->b.get_init() != LIB_B_INIT_EXPECTED || s->b.get_bss() != 0) {
        arg->fail_code = 4;
    }
    uint64_t b_init_w = 0xb1000000ULL + tag;
    uint64_t b_bss_w = 0xb2000000ULL + tag;
    s->b.set_vals(b_init_w, b_bss_w);

    wait_for_phase(s, 4);

    if (s->b.get_init() != b_init_w || s->b.get_bss() != b_bss_w) {
        arg->fail_code = 5;
    }
    if (s->a.get_init() != a_init_w || s->a.get_bss() != a_bss_w) {
        arg->fail_code = 6;
    }
    if (arg->warm_dtv && pre_tls_get_bss() != ((0x30000000ULL + tag) ^ 0xdeadbeefULL)) {
        arg->fail_code = 7;
    }
    return NULL;
}

typedef struct {
    lib_api_t a;
    lib_api_t b;
    int fail_code;
} post_arg_t;

static void *post_dlopen_worker(void *raw)
{
    post_arg_t *arg = (post_arg_t *)raw;
    if (arg->a.get_init() != LIB_A_INIT_EXPECTED || arg->a.get_bss() != 0) {
        arg->fail_code = 1;
        return NULL;
    }
    if (arg->b.get_init() != LIB_B_INIT_EXPECTED || arg->b.get_bss() != 0) {
        arg->fail_code = 2;
        return NULL;
    }
    arg->a.set_vals(0xc1000001ULL, 0xc2000001ULL);
    arg->b.set_vals(0xd1000001ULL, 0xd2000001ULL);
    if (arg->a.get_init() != 0xc1000001ULL || arg->a.get_bss() != 0xc2000001ULL) {
        arg->fail_code = 3;
        return NULL;
    }
    if (arg->b.get_init() != 0xd1000001ULL || arg->b.get_bss() != 0xd2000001ULL) {
        arg->fail_code = 4;
        return NULL;
    }
    arg->fail_code = 0;
    return NULL;
}

static int resolve_api(void *handle, const char *prefix, lib_api_t *out)
{
    char sym[64];
    snprintf(sym, sizeof(sym), "%s_ctor_observed", prefix);
    out->ctor_obs = (u64_fn_t)dlsym(handle, sym);
    snprintf(sym, sizeof(sym), "%s_get_init", prefix);
    out->get_init = (u64_fn_t)dlsym(handle, sym);
    snprintf(sym, sizeof(sym), "%s_get_bss", prefix);
    out->get_bss = (u64_fn_t)dlsym(handle, sym);
    snprintf(sym, sizeof(sym), "%s_set", prefix);
    out->set_vals = (set_fn_t)dlsym(handle, sym);
    if (!out->ctor_obs || !out->get_init || !out->get_bss || !out->set_vals) {
        return -1;
    }
    return 0;
}

static int run_batch_child(int n_threads)
{
    assert(n_threads >= 1 && n_threads <= MAX_PREEXISTING_THREADS);
    batch_sync_t sync;
    memset(&sync, 0, sizeof(sync));
    if (pthread_mutex_init(&sync.mu, NULL) != 0 || pthread_cond_init(&sync.cv, NULL) != 0) {
        return 10;
    }
    sync.total = n_threads;

    pthread_t tids[MAX_PREEXISTING_THREADS];
    worker_arg_t args[MAX_PREEXISTING_THREADS];
    for (int i = 0; i < n_threads; i++) {
        args[i].sync = &sync;
        args[i].idx = i;
        args[i].warm_dtv = (i % 2 == 1) ? 1 : 0;
        args[i].fail_code = 0;
        if (pthread_create(&tids[i], NULL, preexisting_worker, &args[i]) != 0) {
            return 11;
        }
    }

    assert(pthread_mutex_lock(&sync.mu) == 0);
    while (sync.parked < n_threads) {
        (void)pthread_cond_wait(&sync.cv, &sync.mu);
    }
    assert(pthread_mutex_unlock(&sync.mu) == 0);

    void *ha = dlopen(LIB_A_PATH, RTLD_NOW | RTLD_LOCAL);
    if (!ha) {
        fprintf(stderr, "dlopen-tls-probe: dlopen(%s) failed: %s\n", LIB_A_PATH, dlerror());
        return 12;
    }
    if (resolve_api(ha, "lib_a", &sync.a) != 0) {
        return 13;
    }
    if (sync.a.ctor_obs() != LIB_A_INIT_EXPECTED || sync.a.get_init() != LIB_A_INIT_EXPECTED
            || sync.a.get_bss() != 0x42424242ULL) {
        return 14;
    }
    sync.a.set_vals(0xaa000000ULL, 0xaa000001ULL);

    advance_phase(&sync, 1);
    advance_phase(&sync, 2);

    assert(pthread_mutex_lock(&sync.mu) == 0);
    while (sync.parked < n_threads) {
        (void)pthread_cond_wait(&sync.cv, &sync.mu);
    }
    assert(pthread_mutex_unlock(&sync.mu) == 0);

    void *hb = dlopen(LIB_B_PATH, RTLD_NOW | RTLD_LOCAL);
    if (!hb) {
        fprintf(stderr, "dlopen-tls-probe: dlopen(%s) failed: %s\n", LIB_B_PATH, dlerror());
        return 15;
    }
    if (resolve_api(hb, "lib_b", &sync.b) != 0) {
        return 16;
    }
    if (sync.b.ctor_obs() != LIB_B_INIT_EXPECTED || sync.b.get_init() != LIB_B_INIT_EXPECTED
            || sync.b.get_bss() != 0x73737373ULL) {
        return 17;
    }
    sync.b.set_vals(0xbb000000ULL, 0xbb000001ULL);

    advance_phase(&sync, 3);
    advance_phase(&sync, 4);

    int rc = 0;
    for (int i = 0; i < n_threads; i++) {
        if (pthread_join(tids[i], NULL) != 0) {
            rc = 18;
        }
        if (args[i].fail_code != 0) {
            fprintf(stderr, "dlopen-tls-probe: n=%d worker=%d fail_code=%d\n", n_threads, i, args[i].fail_code);
            rc = 20 + args[i].fail_code;
        }
    }

    if (sync.a.get_init() != 0xaa000000ULL || sync.a.get_bss() != 0xaa000001ULL
            || sync.b.get_init() != 0xbb000000ULL || sync.b.get_bss() != 0xbb000001ULL) {
        rc = 30;
    }

    post_arg_t post;
    post.a = sync.a;
    post.b = sync.b;
    post.fail_code = 99;
    pthread_t post_tid;
    if (pthread_create(&post_tid, NULL, post_dlopen_worker, &post) != 0) {
        rc = 31;
    } else {
        (void)pthread_join(post_tid, NULL);
        if (post.fail_code != 0) {
            rc = 32;
        }
    }

    (void)dlclose(hb);
    (void)dlclose(ha);
    (void)pthread_cond_destroy(&sync.cv);
    (void)pthread_mutex_destroy(&sync.mu);
    return rc;
}

static int run_batch(const char *label, int n_threads)
{
    pid_t pid = fork();
    if (pid < 0) {
        printf("dlopen-tls-probe: FAIL %s fork err=%d\n", label, errno);
        return 0;
    }
    if (pid == 0) {
        _exit(run_batch_child(n_threads));
    }
    int status = 0;
    pid_t wrc = waitpid(pid, &status, 0);
    if (wrc == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        printf("dlopen-tls-probe: pass %s\n", label);
        return 1;
    }
    printf("dlopen-tls-probe: FAIL %s wrc=%ld status=0x%x\n", label, (long)wrc, status);
    return 0;
}

int main(void)
{
    int all_ok = 1;
    all_ok &= run_batch("preexisting-1", 1);
    all_ok &= run_batch("preexisting-10", 10);
    all_ok &= run_batch("preexisting-64", 64);

    if (all_ok) {
        printf("dlopen-tls-probe: PASS\n");
        return 0;
    }
    printf("dlopen-tls-probe: FAIL\n");
    return 1;
}
