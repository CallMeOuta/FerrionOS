#include <stdint.h>

static __thread uint64_t g_pre_init = 0x55aa55aa12345678ULL;
static __thread uint64_t g_pre_bss;

uint64_t pre_tls_touch(uint64_t val)
{
    uint64_t prev = g_pre_init;
    g_pre_init = val;
    g_pre_bss = val ^ 0xdeadbeefULL;
    return prev;
}

uint64_t pre_tls_get_bss(void)
{
    return g_pre_bss;
}
