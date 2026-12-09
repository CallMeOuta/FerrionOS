#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
    MAX_CPUINFO_BYTES = 65536,
    MAX_PROFILE_BYTES = 65536,
    MAX_IO_ITERS = 1024,
    MAX_LINES = 4096,
    MAX_TOKENS = 2048,
};

static const char CPUINFO_PATH[] = "/scheme/sys/cpu";
static const char AES_PROFILE_PATH[] = "/usr/share/openssl/ferrion-aes.cnf";
static const char CHACHA_PROFILE_PATH[] = "/usr/share/openssl/ferrion-chacha.cnf";
static const char TARGET_CONF_PATH[] = "/etc/ssl/openssl.cnf";
static const char TMP_CONF_PATH[] = "/etc/ssl/openssl.cnf.tmp";

static bool read_bounded(const char *path, unsigned char *buf, size_t cap, size_t *out_len)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return false;
    }

    size_t total = 0;
    for (int iter = 0; iter < MAX_IO_ITERS; iter++) {
        if (total >= cap) {
            unsigned char extra = 0;
            ssize_t probe = read(fd, &extra, 1);
            close(fd);
            return probe == 0 && (*out_len = total, true);
        }
        ssize_t n = read(fd, buf + total, cap - total);
        if (n > 0) {
            total += (size_t)n;
        } else if (n == 0) {
            close(fd);
            *out_len = total;
            return true;
        } else if (errno != EINTR) {
            close(fd);
            return false;
        }
    }

    close(fd);
    return false;
}

static bool write_all_bounded(int fd, const unsigned char *buf, size_t len)
{
    size_t written = 0;
    for (int iter = 0; iter < MAX_IO_ITERS && written < len; iter++) {
        ssize_t n = write(fd, buf + written, len - written);
        if (n > 0) {
            written += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return written == len;
}

static bool cpu_has_aes_and_pclmulqdq(const unsigned char *buf, size_t len)
{
    static const char prefix[] = "Features:";
    const size_t prefix_len = sizeof(prefix) - 1;
    size_t pos = 0;

    for (int line_idx = 0; line_idx < MAX_LINES && pos < len; line_idx++) {
        size_t line_start = pos;
        while (pos < len && buf[pos] != '\n') {
            pos++;
        }
        size_t line_end = pos;
        if (pos < len && buf[pos] == '\n') {
            pos++;
        }

        if (line_end - line_start < prefix_len) {
            continue;
        }
        if (memcmp(buf + line_start, prefix, prefix_len) != 0) {
            continue;
        }

        bool has_aes = false;
        bool has_pclmulqdq = false;
        size_t cur = line_start + prefix_len;
        for (int tok_idx = 0; tok_idx < MAX_TOKENS && cur < line_end; tok_idx++) {
            while (cur < line_end && (buf[cur] == ' ' || buf[cur] == '\t' || buf[cur] == '\r')) {
                cur++;
            }
            size_t tok_start = cur;
            while (cur < line_end && buf[cur] != ' ' && buf[cur] != '\t' && buf[cur] != '\r') {
                cur++;
            }
            size_t tok_len = cur - tok_start;
            if (tok_len == 3 && memcmp(buf + tok_start, "aes", 3) == 0) {
                has_aes = true;
            } else if (tok_len == 9 && memcmp(buf + tok_start, "pclmulqdq", 9) == 0) {
                has_pclmulqdq = true;
            }
        }
        return has_aes && has_pclmulqdq;
    }

    return false;
}

int main(void)
{
    static unsigned char cpu_buf[MAX_CPUINFO_BYTES];
    static unsigned char want_buf[MAX_PROFILE_BYTES];
    static unsigned char cur_buf[MAX_PROFILE_BYTES];

    size_t cpu_len = 0;
    if (!read_bounded(CPUINFO_PATH, cpu_buf, sizeof(cpu_buf), &cpu_len)) {
        return 0;
    }

    const char *src_path = cpu_has_aes_and_pclmulqdq(cpu_buf, cpu_len)
        ? AES_PROFILE_PATH
        : CHACHA_PROFILE_PATH;

    size_t want_len = 0;
    if (!read_bounded(src_path, want_buf, sizeof(want_buf), &want_len) || want_len == 0) {
        return 1;
    }

    size_t cur_len = 0;
    if (read_bounded(TARGET_CONF_PATH, cur_buf, sizeof(cur_buf), &cur_len)
        && cur_len == want_len
        && memcmp(cur_buf, want_buf, want_len) == 0) {
        return 0;
    }

    if (unlink(TMP_CONF_PATH) != 0 && errno != ENOENT) {
        return 1;
    }

    int fd = open(TMP_CONF_PATH, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
    if (fd < 0) {
        return 1;
    }

    bool ok = write_all_bounded(fd, want_buf, want_len) && fsync(fd) == 0;
    if (close(fd) != 0) {
        ok = false;
    }
    if (!ok) {
        unlink(TMP_CONF_PATH);
        return 1;
    }

    if (rename(TMP_CONF_PATH, TARGET_CONF_PATH) != 0) {
        unlink(TMP_CONF_PATH);
        return 1;
    }

    return 0;
}
