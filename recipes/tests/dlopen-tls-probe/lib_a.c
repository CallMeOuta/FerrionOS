#include <stdint.h>

__thread uint64_t g_a_init = 0x1122334455667788ULL;
__thread uint64_t g_a_bss;
static uint64_t g_a_ctor_seen;

__attribute__((constructor))
static void lib_a_ctor(void)
{
    g_a_ctor_seen = g_a_init;
    g_a_bss = 0x42424242ULL;
}

uint64_t lib_a_ctor_observed(void)
{
    return g_a_ctor_seen;
}

uint64_t lib_a_get_init(void)
{
    return g_a_init;
}

uint64_t lib_a_get_bss(void)
{
    return g_a_bss;
}

void lib_a_set(uint64_t init_v, uint64_t bss_v)
{
    g_a_init = init_v;
    g_a_bss = bss_v;
}
