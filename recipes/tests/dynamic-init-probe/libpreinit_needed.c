extern void initdep_record(const char *tag);

static int g_preinit_runs = 0;
static int g_init_runs = 0;

static void so_needed_preinit(void) {
    g_preinit_runs++;
    initdep_record("so_needed_preinit");
}

__attribute__((section(".preinit_array"), used))
static void (*const g_needed_preinit_slot)(void) = so_needed_preinit;

__attribute__((constructor)) static void so_needed_init(void) {
    g_init_runs++;
    initdep_record("so_needed_init");
}

int preinit_needed_preinit_runs(void) {
    return g_preinit_runs;
}

int preinit_needed_init_runs(void) {
    return g_init_runs;
}
