#define _GNU_SOURCE
#include <stdio.h>
#include <stdio_ext.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wchar.h>

enum { BUFFER_SIZE = 32 };
static int failed;

static void setup_error(void)
{
    perror("stdio-ungetc: SETUP");
    exit(2);
}

static FILE *stream(int mode, size_t length)
{
    int p[2];
    if (pipe(p) || write(p[1], "z", length) != (ssize_t)length || close(p[1])) setup_error();
    FILE *f = fdopen(p[0], "r");
    if (!f || setvbuf(f, NULL, mode, BUFFER_SIZE)) setup_error();
    return f;
}

static FILE *input(int mode)
{
    return stream(mode, 1);
}

static FILE *at_eof(int mode)
{
    FILE *f = stream(mode, 0);
    if (getc(f) != EOF || !feof(f) || ferror(f)) setup_error();
    return f;
}

static void report(FILE *f, int mode, const char *name, int ok)
{
    if (!__freadable(f) || __fwritable(f)) ok = 0;
    if (fclose(f)) ok = 0;
    printf("stdio-ungetc: %s %s-%s\n", ok ? "pass" : "FAIL",
           mode == _IONBF ? "unbuffered" : "buffered", name);
    failed |= !ok;
}

static void check(int mode)
{
    FILE *f = input(mode);
    report(f, mode, "reject-open", !feof(f) && ungetc(EOF, f) == EOF && !feof(f) &&
           fwide(f, 0) == 0 && getc(f) == 'z' && getc(f) == EOF && feof(f) && !ferror(f));

    f = at_eof(mode);
    report(f, mode, "reject-end", ungetc(EOF, f) == EOF && feof(f) && getc(f) == EOF &&
           feof(f) && !ferror(f));

    f = at_eof(mode);
    report(f, mode, "getc", ungetc('x', f) == 'x' && !feof(f) && getc(f) == 'x' &&
           !feof(f) && getc(f) == EOF && feof(f) && !ferror(f));

    char buf[BUFFER_SIZE];
    f = at_eof(mode);
    report(f, mode, "fgets", ungetc('\n', f) == '\n' && !feof(f) &&
           fgets(buf, sizeof buf, f) == buf && !strcmp(buf, "\n") && !feof(f) &&
           getc(f) == EOF && feof(f) && !ferror(f));

    char *line = NULL;
    size_t cap = 0;
    f = at_eof(mode);
    report(f, mode, "getline", ungetc('\n', f) == '\n' && !feof(f) &&
           getline(&line, &cap, f) == 1 && !strcmp(line, "\n") && !feof(f) &&
           getc(f) == EOF && feof(f) && !ferror(f));
    free(line);

    f = input(mode);
    int pushed = ungetc(0x141, f);
    report(f, mode, "converted", getc(f) == 65 && pushed == 65 && getc(f) == 'z' &&
           !feof(f) && !ferror(f));

    f = input(mode);
    int p[2];
    if (pipe(p) || dup2(p[1], fileno(f)) < 0 || close(p[1]) || close(p[0])) setup_error();
    report(f, mode, "error", getc(f) == EOF && ferror(f) && !feof(f) &&
           ungetc(EOF, f) == EOF && ferror(f) && !feof(f) && ungetc(0x141, f) == 65 &&
           ferror(f) && !feof(f) && getc(f) == 65 && ferror(f) && getc(f) == EOF);

    f = input(mode);
    report(f, mode, "wide", fgetwc(f) == L'z' && fgetwc(f) == WEOF && feof(f) &&
           ungetwc(WEOF, f) == WEOF && feof(f) && fgetwc(f) == WEOF &&
           ungetwc(0x141, f) == 0x141 && !feof(f) && fgetwc(f) == 0x141 &&
           !feof(f) && fgetwc(f) == WEOF && feof(f) && !ferror(f));
}

int main(void)
{
    check(_IOFBF);
    check(_IONBF);
    if (!failed) puts("stdio-ungetc: PASS");
    return failed;
}
