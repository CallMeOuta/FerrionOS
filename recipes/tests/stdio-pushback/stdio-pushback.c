#define _GNU_SOURCE
#include <stdio.h>
#include <stdio_ext.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

enum { CHILD_TIMEOUT = 10, LINE_SIZE = 16 };
static int failed;

static void setup_error(void)
{
    perror("stdio-pushback: SETUP");
    exit(2);
}

static int input_fd(const char *data)
{
    int p[2];
    size_t n = strlen(data);
    if (pipe(p) || write(p[1], data, n) != (ssize_t)n || close(p[1])) setup_error();
    return p[0];
}

static FILE *input(const char *data)
{
    FILE *f = fdopen(input_fd(data), "r");
    if (!f) setup_error();
    return f;
}

static void report(const char *name, int ok)
{
    printf("stdio-pushback: %s %s\n", ok ? "pass" : "FAIL", name);
    failed |= !ok;
}

static int finish(FILE *f, int ok)
{
    return fclose(f) == 0 && ok;
}

static int close_stdin(void)
{
    pid_t child = fork();
    if (child < 0) setup_error();
    if (child == 0) {
        alarm(CHILD_TIMEOUT);
        int fd = input_fd("ok\n");
        if (fd != STDIN_FILENO && (dup2(fd, STDIN_FILENO) < 0 || close(fd))) _exit(2);
        char *line = NULL;
        size_t cap = 0;
        int ok = getline(&line, &cap, stdin) == 3 && !strcmp(line, "ok\n") &&
                 !__fwritable(stdin) && !ferror(stdin);
        free(line);
        _exit(!finish(stdin, ok));
    }
    int status;
    if (waitpid(child, &status, 0) != child) setup_error();
    if (WIFEXITED(status) && WEXITSTATUS(status) == 2) exit(2);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static FILE *stacked(void)
{
    FILE *f = input("xtail\n");
    if (getc(f) != 'x' || ungetc('B', f) != 'B' || ungetc('\n', f) != '\n' ||
        ungetc('A', f) != 'A') setup_error();
    return f;
}

static int order(void)
{
    char buf[LINE_SIZE];
    FILE *f = stacked();
    int a = finish(f, fgets(buf, sizeof buf, f) == buf && !strcmp(buf, "A\n") &&
                   fgets(buf, sizeof buf, f) == buf && !strcmp(buf, "Btail\n") &&
                   getc(f) == EOF && feof(f) && !ferror(f));
    char *line = NULL;
    size_t cap = 0;
    f = stacked();
    int b = finish(f, getline(&line, &cap, f) == 2 && !strcmp(line, "A\n") &&
                   getline(&line, &cap, f) == 6 && !strcmp(line, "Btail\n") &&
                   getc(f) == EOF && feof(f) && !ferror(f));
    free(line);
    f = stacked();
    int c = finish(f, fread(buf, 1, 2, f) == 2 && fread(buf + 2, 1, 6, f) == 6 &&
                   !memcmp(buf, "A\nBtail\n", 8) && getc(f) == EOF && feof(f) && !ferror(f));
    printf("stdio-pushback: order fgets=%d getline=%d fread=%d\n", a, b, c);
    return a && b && c;
}

int main(void)
{
    report("stdin-close", close_stdin());
    char buf[LINE_SIZE];
    FILE *f = input("\nfoo\nbar\n");
    report("peek-fgets", finish(f, getc(f) == '\n' && ungetc('\n', f) == '\n' &&
           fgets(buf, sizeof buf, f) == buf && !strcmp(buf, "\n") &&
           fgets(buf, sizeof buf, f) == buf && !strcmp(buf, "foo\n") && !ferror(f)));

    char *line = NULL;
    size_t cap = 0;
    f = input("foo\n");
    report("peek-getline", finish(f, getc(f) == 'f' && ungetc('f', f) == 'f' &&
           getline(&line, &cap, f) == 4 && !strcmp(line, "foo\n") &&
           getc(f) == EOF && feof(f) && !ferror(f)));

    f = input("z");
    report("only-byte", finish(f, getc(f) == 'z' && !feof(f) && ungetc('?', f) == '?' &&
           fgets(buf, sizeof buf, f) == buf && !strcmp(buf, "?") && feof(f) && !ferror(f)));

    f = input("x\n");
    report("read-only", finish(f, !__fwritable(f) && getline(&line, &cap, f) == 2 &&
           !strcmp(line, "x\n") && !__fwritable(f) && __freadable(f) && !feof(f) && !ferror(f)));

    int p[2];
    if (pipe(p) || !(f = fdopen(p[1], "w"))) setup_error();
    report("write-only", finish(f, !__freadable(f) && getdelim(&line, &cap, ';', f) == -1 &&
           !__freadable(f) && __fwritable(f) && ferror(f) && !feof(f)));
    if (close(p[0])) setup_error();
    free(line);

    report("lifo", order());

    char path[] = "stdio-pushback-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0 || unlink(path) || write(fd, "abcd", 4) != 4 || lseek(fd, 0, SEEK_SET) ||
        !(f = fdopen(fd, "r"))) setup_error();
    report("seek", finish(f, getc(f) == 'a' && ungetc('a', f) == 'a' &&
           fseek(f, 2, SEEK_CUR) == 0 && ftell(f) == 2 && getc(f) == 'c'));
    if (!failed) puts("stdio-pushback: PASS");
    return failed;
}
