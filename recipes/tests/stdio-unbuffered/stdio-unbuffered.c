#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failed;

static FILE *input(const char *data, size_t length)
{
    char path[] = "stdio-unbuffered-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0 || unlink(path) || write(fd, data, length) != (ssize_t)length ||
        lseek(fd, 0, SEEK_SET) != 0) {
        perror("stdio-unbuffered: SETUP file");
        exit(2);
    }
    FILE *f = fdopen(fd, "r");
    if (!f || setvbuf(f, NULL, _IONBF, 0)) {
        perror("stdio-unbuffered: SETUP stream");
        exit(2);
    }
    return f;
}

static void report(FILE *f, const char *name, int ok)
{
    if (fclose(f) != 0) {
        ok = 0;
    }
    printf("stdio-unbuffered: %s %s\n", ok ? "pass" : "FAIL", name);
    failed |= !ok;
}

int main(void)
{
    char bytes[8] = {0};
    FILE *f = input("abcde", 5);
    size_t items = fread(bytes, 2, 3, f);
    printf("stdio-unbuffered: items=%zu eof=%d error=%d\n", items, !!feof(f), !!ferror(f));
    report(f, "fread", items == 2 && !memcmp(bytes, "abcde", 5) && feof(f) && !ferror(f));

    f = input("\xff!", 2);
    report(f, "getc", getc(f) == 255 && ungetc('?', f) == '?' && getc(f) == '?' &&
           getc(f) == '!' && getc(f) == EOF && feof(f) && !ferror(f));

    f = input("ab\ncd", 5);
    report(f, "fgets", fgets(bytes, 3, f) == bytes && !strcmp(bytes, "ab") &&
           fgets(bytes, sizeof bytes, f) == bytes && !strcmp(bytes, "\n") &&
           lseek(fileno(f), 0, SEEK_CUR) == 3 && fgets(bytes, sizeof bytes, f) == bytes &&
           !strcmp(bytes, "cd") && feof(f) && !ferror(f));

    char *line = NULL;
    size_t cap = 0;
    f = input("c\0x;z", 5);
    report(f, "getdelim", getdelim(&line, &cap, ';', f) == 4 && cap >= 5 &&
           !memcmp(line, "c\0x;", 5) && lseek(fileno(f), 0, SEEK_CUR) == 4 &&
           !feof(f) && !ferror(f) && getc(f) == 'z');

    f = input("ef\ng", 4);
    report(f, "getline", getline(&line, &cap, f) == 3 && cap >= 4 && !strcmp(line, "ef\n") &&
           lseek(fileno(f), 0, SEEK_CUR) == 3 && !feof(f) && getline(&line, &cap, f) == 1 &&
           !strcmp(line, "g") && getline(&line, &cap, f) == -1 && feof(f) && !ferror(f));
    free(line);

    int ends[2];
    if (pipe(ends) || write(ends[1], "ab\ncd", 5) != 5 || close(ends[1]) ||
        !(f = fdopen(ends[0], "r")) || setvbuf(f, NULL, _IONBF, 0)) {
        perror("stdio-unbuffered: SETUP pipe");
        return 2;
    }
    report(f, "pipe", fgets(bytes, sizeof bytes, f) == bytes && !strcmp(bytes, "ab\n") &&
           read(fileno(f), bytes, sizeof bytes) == 2 && !memcmp(bytes, "cd", 2) &&
           fread(bytes, 1, 1, f) == 0 && feof(f) && !ferror(f));

    if (pipe(ends) || !(f = fdopen(ends[1], "w")) || setvbuf(f, NULL, _IONBF, 0)) {
        perror("stdio-unbuffered: SETUP pipe");
        return 2;
    }
    errno = 0;
    report(f, "error", fread(bytes, 1, 1, f) == 0 && errno == EBADF && ferror(f) && !feof(f));
    close(ends[0]);

    static char store[64];
    f = input("abcd", 4);
    report(f, "switch", !setvbuf(f, store, _IOFBF, sizeof store) && getc(f) == 'a' &&
           lseek(fileno(f), 0, SEEK_CUR) == 4 && !setvbuf(f, NULL, _IONBF, 0) &&
           ftell(f) == 1 && getc(f) == 'b' && lseek(fileno(f), 0, SEEK_CUR) == 2);
    if (!failed) {
        puts("stdio-unbuffered: PASS");
    }
    return failed;
}
