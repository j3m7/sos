// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// numbers.c: which file numbers open(), dup(), dup2(), dup3() and fcntl() give, and what two numbers of one file share. The
// output is the same with the PC's library, on Linux.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char text[200];

static const char *in(const char *path) {
    int fd = open(path, O_RDONLY), n = fd < 0 ? -1 : (int)read(fd, text, sizeof text - 1);
    text[n < 0 ? 0 : n] = 0;
    close(fd);
    return text;
}

static void make(const char *path, const char *what) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    write(fd, what, strlen(what));
    close(fd);
}

// -1 and errno's name, or the number.
static void say(int r) {
    if (r >= 0)
        printf(" %d", r);
    else
        printf(" %s", errno == EBADF ? "EBADF" : errno == EINVAL ? "EINVAL" : errno == EMFILE ? "EMFILE" : "?");
}

static int regular(int fd) {
    struct stat st;
    return fstat(fd, &st) ? -1 : !!S_ISREG(st.st_mode);
}

int main(void) {
    char c[8] = "";
    make("a", "0123456789");
    printf("lowest:");
    int a = open("a", O_RDONLY), b = open("a", O_RDONLY), d = open("a", O_RDONLY);
    say(a), say(b), say(d);
    close(b);
    say(dup(a));                                // the place that b had
    say(dup(a));
    close(b), close(5), close(6);
    say(fcntl(a, F_DUPFD, 10)), say(fcntl(a, F_DUPFD_CLOEXEC, 10)), say(fcntl(a, F_DUPFD, -1));
    say(dup2(a, 20)), say(dup2(a, a)), say(dup2(a, -1)), say(dup2(40, a)), say(dup2(40, 40)), say(dup(-1)), say(dup(40));
    say(dup3(a, a, 0)), say(dup3(a, 21, O_CLOEXEC)), say(dup3(a, 21, 1));
    puts("");

    printf("one place:");
    read(a, c, 2), read(10, c + 2, 2), read(20, c + 4, 2);
    printf(" %s %d", c, (int)lseek(11, 0, SEEK_CUR));
    close(a);
    say((int)read(20, c, 1));
    printf(" %c", c[0]);
    say(close(10)), say(close(11)), say(close(20)), say(close(21)), say(close(21)), say((int)read(20, c, 1));
    puts("");

    // More files than SOS keeps open, two numbers for each: the place is still one when a file was put aside.
    printf("put aside:");
    int one[9], two[9], fine = 0;
    for (int i = 0; i < 9; i++)
        one[i] = open("a", O_RDONLY), two[i] = dup(one[i]);
    for (int i = 0; i < 9; i++)
        lseek(one[i], i, SEEK_SET);
    for (int i = 0; i < 9; i++)
        fine += read(two[i], c, 1) == 1 && c[0] == '0' + i;
    for (int i = 0; i < 9; i++)
        close(one[i]);
    for (int i = 0; i < 9; i++)
        fine += read(two[i], c, 1) == 1 && c[0] == '1' + i && !close(two[i]);
    printf(" %d\n", fine);

    printf("append:");
    a = open("b", O_WRONLY | O_CREAT | O_TRUNC, 0644), b = dup(a);
    write(a, "one", 3);
    fcntl(a, F_SETFL, O_APPEND);
    printf(" %d", !!(fcntl(b, F_GETFL) & O_APPEND));
    lseek(b, 0, SEEK_SET), write(b, "two", 3);
    fcntl(b, F_SETFL, 0);
    lseek(a, 1, SEEK_SET), write(a, "N", 1);
    close(a), close(b);
    printf(" %s", in("b"));
    a = open("b", O_RDWR | O_APPEND), b = dup(a);           // opened so, and then without it
    write(a, "3", 1);
    lseek(a, 2, SEEK_SET);
    say(fcntl(b, F_SETFL, 0)), say(fcntl(a, F_GETFL) & (O_ACCMODE | O_APPEND));
    write(b, "E", 1), read(a, c, 1);
    printf(" %c", c[0]);
    printf(" %d", fcntl(a, F_SETFL, O_APPEND));
    write(a, "4", 1), close(a), close(b);
    printf(" %s", in("b"));
    FILE *f = fopen("b", "a");
    fputs("5", f);
    f = freopen(NULL, "r+", f);
    if (f) {
        rewind(f), fputs("X", f);
        printf(" %ld", ftell(f));
        fclose(f);
    }
    printf(" %d %s\n", !!f, in("b"));

    // The standard streams to files and back.
    printf("output:");
    fflush(stdout);
    int was = dup(1);
    close(1);
    int out = open("out", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    printf("in the file, %d %d", out, regular(1)), fflush(stdout);
    dup2(was, 1);
    printf(" back %d %s", was, in("out"));
    fflush(stdout);
    out = open("out", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    dup2(out, 1), close(out);
    puts("line"), fflush(stdout);
    int error = dup(2);
    dup2(1, 2);                                 // 2>&1
    fprintf(stderr, "error"), printf(" %d", error), fflush(stdout);
    dup2(error, 2), dup2(was, 1);
    say(close(error)), say(close(was));
    printf(" %s\n", in("out"));

    printf("input:");
    was = dup(0);
    close(0);
    say(open("a", O_RDONLY));
    printf(" %d %d", regular(0), isatty(0));
    printf(" %c", getchar());
    printf("%c", getchar());
    say(dup2(was, 0)), say(close(was));
    close(0), close(2);
    say(open("a", O_RDONLY)), say(open("a", O_RDONLY)), say(open("a", O_RDONLY));
    puts("");

    // All numbers: the PC allows 1024, SOS's library 64. And what is written last, to a file that is `stdout` at the end.
    int n = 0, r;                               // (one call to a statement: which comes first in one printf() isn't said)
    while ((r = dup(0)) >= 0)
        n = r;
    printf("all: %d %d", n > 60, errno == EMFILE), say(open("a", O_RDONLY));
    close(9), say(open("a", O_RDONLY));
    puts("");
    fflush(stdout);
    close(9), close(1);
    open("last", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    printf("written by exit()\n");
    return 0;
}
