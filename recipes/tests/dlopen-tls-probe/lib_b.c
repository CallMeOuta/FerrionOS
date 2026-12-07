#include <stdint.h>

__thread uint64_t g_b_init = 0x99aabbccddeeff00ULL;
__thread uint64_t g_b_bss;
static uint64_t g_b_ctor_seen;

__attribute__((constructor))
static void lib_b_ctor(void)
{
    g_b_ctor_seen = g_b_init;
    g_b_bss = 0x73737373ULL;
}

uint64_t lib_b_ctor_observed(void)
{
    return g_b_ctor_seen;
}

uint64_t lib_b_get_init(void)
{
    return g_b_init;
}

uint64_t lib_b_get_bss(void)
{
    return g_b_bss;
}

void lib_b_set(uint64_t init_v, uint64_t bss_v)
{
    g_b_init = init_v;
    g_b_bss = bss_v;
}
