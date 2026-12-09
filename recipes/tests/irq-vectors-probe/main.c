#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum {
    MAX_CPUS = 64,
    MAX_IRQS = 224,
    MAX_DIR_ENTRIES = 512,
    IRQ_BASE_VECTOR = 32,
    BSP_FIRST_MSI_IRQ = 18,
    AP_CLOSE_PROBE_IRQ = 4,
    AP_LAPIC_TIMER_IRQ = 16,
    IPI_COUNT = 4,
    WRONG_RESERVED_COUNT = 2,
};

static const unsigned int IPI_VECTORS[IPI_COUNT] = {0x40, 0x41, 0x42, 0x43};
static const unsigned int WRONG_RESERVED_VECTORS[WRONG_RESERVED_COUNT] = {0x44, 0x48};

static bool parse_u8_dec(const char *s, unsigned int *out) {
    if (s == NULL || s[0] == '\0') {
        return false;
    }
    char *end = NULL;
    errno = 0;
    unsigned long val = strtoul(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || val >= MAX_IRQS) {
        return false;
    }
    *out = (unsigned int)val;
    return true;
}

static bool parse_cpu_hex(const char *name, unsigned int *out) {
    if (strncmp(name, "cpu-", 4) != 0 || name[4] == '\0') {
        return false;
    }
    char *end = NULL;
    errno = 0;
    unsigned long val = strtoul(name + 4, &end, 16);
    if (errno != 0 || end == name + 4 || *end != '\0' || val > 255) {
        return false;
    }
    *out = (unsigned int)val;
    return true;
}

static int cmp_uint(const void *a, const void *b) {
    unsigned int ua = *(const unsigned int *)a;
    unsigned int ub = *(const unsigned int *)b;
    return (ua > ub) - (ua < ub);
}

static size_t list_cpus(unsigned int *cpus, size_t cap) {
    assert(cap == MAX_CPUS);
    DIR *dir = opendir("/scheme/irq");
    if (dir == NULL) {
        printf("IRQ_VECTORS_ERR op=opendir_root errno=%d\n", errno);
        fflush(stdout);
        return 0;
    }
    size_t count = 0;
    for (size_t i = 0; i < MAX_DIR_ENTRIES; i++) {
        struct dirent *ent = readdir(dir);
        if (ent == NULL) {
            break;
        }
        unsigned int id = 0;
        if (parse_cpu_hex(ent->d_name, &id)) {
            if (count < cap) {
                cpus[count++] = id;
            }
        }
    }
    closedir(dir);
    qsort(cpus, count, sizeof(cpus[0]), cmp_uint);
    return count;
}

static bool scan_available_irqs(unsigned int cpu_id, bool listed[MAX_IRQS], int *first_free) {
    memset(listed, 0, MAX_IRQS * sizeof(bool));
    *first_free = -1;
    char dir_path[64];
    int n = snprintf(dir_path, sizeof(dir_path), "/scheme/irq/cpu-%02x", cpu_id);
    assert(n > 0 && (size_t)n < sizeof(dir_path));
    DIR *dir = opendir(dir_path);
    if (dir == NULL) {
        printf("IRQ_VECTORS_ERR op=opendir_cpu cpu=cpu-%02x errno=%d\n", cpu_id, errno);
        fflush(stdout);
        return false;
    }
    for (size_t i = 0; i < MAX_DIR_ENTRIES; i++) {
        struct dirent *ent = readdir(dir);
        if (ent == NULL) {
            break;
        }
        unsigned int irq = 0;
        if (parse_u8_dec(ent->d_name, &irq)) {
            assert(irq < MAX_IRQS);
            listed[irq] = true;
            if (*first_free < 0 || (int)irq < *first_free) {
                *first_free = (int)irq;
            }
        }
    }
    closedir(dir);
    return true;
}

static int open_irq_creat(unsigned int cpu_id, unsigned int irq, int *saved_errno) {
    char path[64];
    int n = snprintf(path, sizeof(path), "/scheme/irq/cpu-%02x/%u", cpu_id, irq);
    assert(n > 0 && (size_t)n < sizeof(path));
    errno = 0;
    int fd = open(path, O_WRONLY | O_CREAT, 0);
    *saved_errno = (fd < 0) ? errno : 0;
    return fd;
}

static const char *open_status_str(int fd, int err, char buf[32]) {
    if (fd >= 0) {
        return "OK";
    }
    if (err == EEXIST) {
        return "EEXIST";
    }
    snprintf(buf, 32, "ERR(%d)", err);
    return buf;
}

int main(void) {
    unsigned int cpus[MAX_CPUS];
    size_t cpu_count = list_cpus(cpus, MAX_CPUS);
    int fails = 0;

    if (cpu_count < 2) {
        printf("IRQ_VECTORS_ERR op=cpu_count cpus=%zu need=2\n", cpu_count);
        fflush(stdout);
        fails++;
    }

    for (size_t c = 0; c < cpu_count; c++) {
        unsigned int cpu = cpus[c];
        bool listed[MAX_IRQS];
        int first_free = -1;
        if (!scan_available_irqs(cpu, listed, &first_free)) {
            fails++;
            continue;
        }
        int free_fds[WRONG_RESERVED_COUNT];
        int free_errs[WRONG_RESERVED_COUNT];
        for (size_t k = 0; k < WRONG_RESERVED_COUNT; k++) {
            unsigned int vec = WRONG_RESERVED_VECTORS[k];
            unsigned int irq = vec - IRQ_BASE_VECTOR;
            assert(irq < MAX_IRQS);
            free_fds[k] = open_irq_creat(cpu, irq, &free_errs[k]);
        }
        for (size_t k = 0; k < WRONG_RESERVED_COUNT; k++) {
            unsigned int vec = WRONG_RESERVED_VECTORS[k];
            unsigned int irq = vec - IRQ_BASE_VECTOR;
            char sbuf[32];
            const char *st = open_status_str(free_fds[k], free_errs[k], sbuf);
            bool row_ok = listed[irq] && (free_fds[k] >= 0);
            if (!row_ok) {
                fails++;
            }
            printf(
                "IRQ_VECTORS_FREE cpu=cpu-%02x vec=0x%02x irq=%u listed=%d open=%s ok=%d\n",
                cpu,
                vec,
                irq,
                listed[irq] ? 1 : 0,
                st,
                row_ok ? 1 : 0
            );
        }
        for (size_t k = 0; k < WRONG_RESERVED_COUNT; k++) {
            if (free_fds[k] >= 0) {
                close(free_fds[k]);
            }
        }
        int opened[IPI_COUNT];
        int errs[IPI_COUNT];
        for (size_t k = 0; k < IPI_COUNT; k++) {
            unsigned int vec = IPI_VECTORS[k];
            unsigned int irq = vec - IRQ_BASE_VECTOR;
            assert(irq < MAX_IRQS);
            opened[k] = open_irq_creat(cpu, irq, &errs[k]);
        }
        for (size_t k = 0; k < IPI_COUNT; k++) {
            unsigned int vec = IPI_VECTORS[k];
            unsigned int irq = vec - IRQ_BASE_VECTOR;
            char sbuf[32];
            const char *st = open_status_str(opened[k], errs[k], sbuf);
            bool row_ok = (!listed[irq]) && (opened[k] < 0) && (errs[k] == EEXIST);
            if (!row_ok) {
                fails++;
            }
            printf(
                "IRQ_VECTORS_IPI cpu=cpu-%02x vec=0x%02x irq=%u listed=%d open=%s ok=%d\n",
                cpu,
                vec,
                irq,
                listed[irq] ? 1 : 0,
                st,
                row_ok ? 1 : 0
            );
        }
        for (size_t k = 0; k < IPI_COUNT; k++) {
            if (opened[k] >= 0) {
                close(opened[k]);
            }
        }
    }

    if (cpu_count >= 1) {
        unsigned int bsp = cpus[0];
        bool listed[MAX_IRQS];
        int first1 = -1;
        int first2 = -1;

        int err18 = 0;
        int fd18 = open_irq_creat(bsp, BSP_FIRST_MSI_IRQ, &err18);
        if (fd18 >= 0) {
            close(fd18);
        }
        char s18[32];
        const char *st18 = open_status_str(fd18, err18, s18);
        bool post_boot_ok = (fd18 < 0) && (err18 == EEXIST);

        int fd1 = -1;
        int err1 = 0;
        int dup1_fd = -1;
        int dup1_err = 0;
        int fd2 = -1;
        int err2 = 0;
        int dup2_fd = -1;
        int dup2_err = 0;

        if (scan_available_irqs(bsp, listed, &first1) && first1 >= 0) {
            fd1 = open_irq_creat(bsp, (unsigned int)first1, &err1);
            if (fd1 >= 0) {
                dup1_fd = open_irq_creat(bsp, (unsigned int)first1, &dup1_err);
                if (dup1_fd >= 0) {
                    close(dup1_fd);
                }
                if (scan_available_irqs(bsp, listed, &first2) && first2 >= 0) {
                    fd2 = open_irq_creat(bsp, (unsigned int)first2, &err2);
                    if (fd2 >= 0) {
                        dup2_fd = open_irq_creat(bsp, (unsigned int)first2, &dup2_err);
                        if (dup2_fd >= 0) {
                            close(dup2_fd);
                        }
                    }
                }
            }
        }
        if (fd2 >= 0) {
            close(fd2);
        }
        if (fd1 >= 0) {
            close(fd1);
        }

        int vec1 = (fd1 >= 0) ? (first1 + IRQ_BASE_VECTOR) : -1;
        int vec2 = (fd2 >= 0) ? (first2 + IRQ_BASE_VECTOR) : -1;
        int distinct = 0;
        int shared = 0;
        if (fd1 >= 0 && fd2 >= 0) {
            if (vec1 != vec2) {
                distinct = 2;
                shared = 0;
            } else {
                distinct = 1;
                shared = 2;
            }
        }
        char sd1[32];
        char sd2[32];
        const char *st_d1 = open_status_str(dup1_fd, dup1_err, sd1);
        const char *st_d2 = open_status_str(dup2_fd, dup2_err, sd2);
        bool alloc_ok = post_boot_ok
            && (fd1 >= 0)
            && (fd2 >= 0)
            && (vec1 != vec2)
            && (dup1_fd < 0 && dup1_err == EEXIST)
            && (dup2_fd < 0 && dup2_err == EEXIST);
        if (!alloc_ok) {
            fails++;
        }
        printf(
            "IRQ_VECTORS_ALLOC cpu=cpu-%02x irq18_post_boot=%s vec1=%d vec2=%d dup1=%s dup2=%s distinct=%d shared=%d ok=%d\n",
            bsp,
            st18,
            vec1,
            vec2,
            st_d1,
            st_d2,
            distinct,
            shared,
            alloc_ok ? 1 : 0
        );
    }

    if (cpu_count >= 2) {
        unsigned int ap = cpus[1];
        bool listed_before[MAX_IRQS];
        bool listed_after[MAX_IRQS];
        int dummy = -1;
        bool scan_b = scan_available_irqs(ap, listed_before, &dummy);

        int b_err = 0;
        int b_fd = open_irq_creat(ap, AP_LAPIC_TIMER_IRQ, &b_err);
        if (b_fd >= 0) {
            close(b_fd);
        }

        int p_err = 0;
        int p_fd = open_irq_creat(ap, AP_CLOSE_PROBE_IRQ, &p_err);
        if (p_fd >= 0) {
            close(p_fd);
        }

        bool scan_a = scan_available_irqs(ap, listed_after, &dummy);
        int a_err = 0;
        int a_fd = open_irq_creat(ap, AP_LAPIC_TIMER_IRQ, &a_err);
        if (a_fd >= 0) {
            close(a_fd);
        }

        char sb[32];
        char sp[32];
        char sa[32];
        const char *stb = open_status_str(b_fd, b_err, sb);
        const char *stp = open_status_str(p_fd, p_err, sp);
        const char *sta = open_status_str(a_fd, a_err, sa);
        bool close_ok = scan_b
            && scan_a
            && !listed_before[AP_LAPIC_TIMER_IRQ]
            && (b_fd < 0 && b_err == EEXIST)
            && (p_fd >= 0)
            && !listed_after[AP_LAPIC_TIMER_IRQ]
            && (a_fd < 0 && a_err == EEXIST);
        if (!close_ok) {
            fails++;
        }
        printf(
            "IRQ_VECTORS_CLOSE cpu=cpu-%02x target_vec=%u target_irq=%u before_listed=%d before_open=%s probe_vec=%u probe_irq=%u probe_open=%s after_listed=%d after_open=%s ok=%d\n",
            ap,
            AP_LAPIC_TIMER_IRQ + IRQ_BASE_VECTOR,
            AP_LAPIC_TIMER_IRQ,
            listed_before[AP_LAPIC_TIMER_IRQ] ? 1 : 0,
            stb,
            AP_CLOSE_PROBE_IRQ + IRQ_BASE_VECTOR,
            AP_CLOSE_PROBE_IRQ,
            stp,
            listed_after[AP_LAPIC_TIMER_IRQ] ? 1 : 0,
            sta,
            close_ok ? 1 : 0
        );
    }

    printf("IRQ_VECTORS_DONE cpus=%zu fails=%d ok=%d\n", cpu_count, fails, fails == 0 ? 1 : 0);
    fflush(stdout);
    return 0;
}
