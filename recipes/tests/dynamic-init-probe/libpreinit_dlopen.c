static int g_preinit_runs = 0;
static int g_init_runs = 0;

static void so_dlopen_preinit(void) {
    g_preinit_runs++;
}

__attribute__((section(".preinit_array"), used))
static void (*const g_dlopen_preinit_slot)(void) = so_dlopen_preinit;

__attribute__((constructor)) static void so_dlopen_init(void) {
    g_init_runs++;
}

int preinit_dlopen_preinit_runs(void) {
    return g_preinit_runs;
}

int preinit_dlopen_init_runs(void) {
    return g_init_runs;
}
