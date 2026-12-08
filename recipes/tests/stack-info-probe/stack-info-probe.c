#define _GNU_SOURCE
#include <inttypes.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef STACK_INFO_VARIANT
#define STACK_INFO_VARIANT "unknown"
#endif

#define STACK_INFO_MAX_SIZE ((size_t)(64u * 1024u * 1024u))

#ifdef STACK_INFO_HAS_CTOR
extern void stack_info_ctor_get(
    int *ran,
    unsigned long *pagesz,
    int *pagesz_err,
    unsigned long *secure,
    int *secure_err
);
#endif

struct worker_result {
    int failures;
};

static int check_range(
    const char *variant,
    const char *thread_kind,
    uintptr_t base,
    size_t size,
    const char *addr_kind,
    uintptr_t addr
) {
    int ok = 0;
    uintptr_t top = 0;

    if (base != 0 && size > 0 && base <= UINTPTR_MAX - size) {
        top = base + size;
        if (addr >= base && addr < top) {
            ok = 1;
        }
    }

    printf(
        "STACK_INFO %s %s %s %s base=0x%" PRIxPTR " top=0x%" PRIxPTR " size=0x%zx addr=0x%" PRIxPTR "\n",
        variant,
        thread_kind,
        addr_kind,
        ok ? "PASS" : "FAIL",
        base,
        top,
        size,
        addr
    );
    fflush(stdout);
    return ok ? 0 : 1;
}

static int check_top(
    const char *variant,
    const char *thread_kind,
    uintptr_t base,
    size_t size
) {
    int ok = 0;
    uintptr_t top = 0;
    uintptr_t word_addr = 0;
    uintptr_t word = 0;

    if (
        base != 0
        && size >= sizeof(uintptr_t)
        && size <= STACK_INFO_MAX_SIZE
        && base <= UINTPTR_MAX - size
    ) {
        top = base + size;
        word_addr = top - sizeof(uintptr_t);
        if ((word_addr % sizeof(uintptr_t)) == 0) {
            fflush(stdout);
            word = *(const volatile uintptr_t *)word_addr;
            ok = 1;
        }
    }

    printf(
        "STACK_INFO %s %s top %s base=0x%" PRIxPTR " top=0x%" PRIxPTR " size=0x%zx addr=0x%" PRIxPTR " word=0x%" PRIxPTR "\n",
        variant,
        thread_kind,
        ok ? "PASS" : "FAIL",
        base,
        top,
        size,
        word_addr,
        word
    );
    fflush(stdout);
    return ok ? 0 : 1;
}

static int query_self_stack(uintptr_t *out_base, size_t *out_size) {
    pthread_attr_t attr;
    void *stack_addr = NULL;
    size_t stack_size = 0;
    int rc = pthread_getattr_np(pthread_self(), &attr);
    if (rc != 0) {
        return rc;
    }
    rc = pthread_attr_getstack(&attr, &stack_addr, &stack_size);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        return rc;
    }
    *out_base = (uintptr_t)stack_addr;
    *out_size = stack_size;
    return 0;
}

__attribute__((noinline)) static int check_frame_local(
    const char *variant,
    uintptr_t base,
    size_t size
) {
    volatile uintptr_t frame_local = 0;
    return check_range(
        variant,
        "main",
        base,
        size,
        "frame",
        (uintptr_t)&frame_local
    );
}

static void *worker_entry(void *arg) {
    struct worker_result *res = (struct worker_result *)arg;
    volatile uintptr_t worker_local = 0;
    uintptr_t base = 0;
    size_t size = 0;
    int rc = query_self_stack(&base, &size);
    if (rc != 0) {
        printf("STACK_INFO %s worker local FAIL getattr_rc=%d\n", STACK_INFO_VARIANT, rc);
        printf("STACK_INFO %s worker top FAIL getattr_rc=%d\n", STACK_INFO_VARIANT, rc);
        fflush(stdout);
        res->failures = 2;
        return NULL;
    }
    res->failures = check_range(
        STACK_INFO_VARIANT,
        "worker",
        base,
        size,
        "local",
        (uintptr_t)&worker_local
    );
    res->failures += check_top(
        STACK_INFO_VARIANT,
        "worker",
        base,
        size
    );
    return NULL;
}

int main(int argc, char **argv) {
    volatile uintptr_t main_local = 0;
    uintptr_t base = 0;
    size_t size = 0;
    int failures = 0;
    int rc = query_self_stack(&base, &size);

    uintptr_t argv0_addr = (argc > 0 && argv != NULL && argv[0] != NULL) ? (uintptr_t)argv[0] : 0;

    if (rc != 0) {
        printf("STACK_INFO %s main local FAIL getattr_rc=%d\n", STACK_INFO_VARIANT, rc);
        printf("STACK_INFO %s main frame FAIL getattr_rc=%d\n", STACK_INFO_VARIANT, rc);
        printf("STACK_INFO %s main top FAIL getattr_rc=%d\n", STACK_INFO_VARIANT, rc);
        fflush(stdout);
        failures += 3;
    } else {
        failures += check_range(
            STACK_INFO_VARIANT,
            "main",
            base,
            size,
            "local",
            (uintptr_t)&main_local
        );
        failures += check_frame_local(
            STACK_INFO_VARIANT,
            base,
            size
        );
        failures += check_top(
            STACK_INFO_VARIANT,
            "main",
            base,
            size
        );
    }

    struct worker_result worker_res = { 2 };
    pthread_t tid;
    rc = pthread_create(&tid, NULL, worker_entry, &worker_res);
    if (rc != 0) {
        printf("STACK_INFO %s worker local FAIL create_rc=%d\n", STACK_INFO_VARIANT, rc);
        printf("STACK_INFO %s worker top FAIL create_rc=%d\n", STACK_INFO_VARIANT, rc);
        fflush(stdout);
        failures += 2;
    } else {
        rc = pthread_join(tid, NULL);
        if (rc != 0) {
            printf("STACK_INFO %s worker local FAIL join_rc=%d\n", STACK_INFO_VARIANT, rc);
            printf("STACK_INFO %s worker top FAIL join_rc=%d\n", STACK_INFO_VARIANT, rc);
            fflush(stdout);
            failures += 2;
        } else {
            failures += worker_res.failures;
        }
    }

#ifdef STACK_INFO_HAS_CTOR
    int ctor_ran = 0;
    unsigned long ctor_pagesz = 0;
    int ctor_pagesz_err = 0;
    unsigned long ctor_secure = 0;
    int ctor_secure_err = 0;
    stack_info_ctor_get(
        &ctor_ran,
        &ctor_pagesz,
        &ctor_pagesz_err,
        &ctor_secure,
        &ctor_secure_err
    );
    int ctor_ok = (
        ctor_ran == 1
        && ctor_pagesz > 0
        && ctor_pagesz_err == 0
        && ctor_secure_err == 0
    );
    if (!ctor_ok) {
        failures += 1;
    }
    printf(
        "STACK_INFO %s ctor getauxval %s ran=%d pagesz=%lu pagesz_errno=%d secure=%lu secure_errno=%d\n",
        STACK_INFO_VARIANT,
        ctor_ok ? "PASS" : "FAIL",
        ctor_ran,
        ctor_pagesz,
        ctor_pagesz_err,
        ctor_secure,
        ctor_secure_err
    );
#endif

    printf(
        "STACK_INFO %s SUMMARY %s failures=%d argv0=0x%" PRIxPTR "\n",
        STACK_INFO_VARIANT,
        failures == 0 ? "PASS" : "FAIL",
        failures,
        argv0_addr
    );
    fflush(stdout);
    return failures == 0 ? 0 : 1;
}
