// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// edges: what the PC's library has no answer to compare with: our own functions, calls C leaves undefined or
// glibc takes otherwise, the last bytes of the program's memory and a file of 3 GiB ("big", which tests/libc.sh
// makes). What it prints is in edges.txt.

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define END ((char *)0x11100000)    // where tools/run.py's memory ends

int main(void) {
    char b[64], d[8] = "--";

    // A format that ends early is read no further.
    static const char percent[] = {'1', '0', '0', '%', 0, 'd', 0}, flag[] = {'%', '-', 0, 's', 0};
    int n = snprintf(b, sizeof b, percent, 42);
    printf("[%s] %d", b, n);
    n = snprintf(b, sizeof b, flag, "more");
    printf(" [%s] %d\n", b, n);
    // %a isn't written out, and takes its argument.
    printf("%a %s\n", 1.0, "next");

    printf("%s", itoa(1234, b, 10));
    printf(" %s", itoa(INT_MIN, b, 10));
    printf(" %s", itoa(-255, b, 16));
    printf(" %s\n", itoa(0, b, 2));

    FILE *f = fopen("s", "w");
    printf("%d", setvbuf(f, NULL, _IOFBF, 64u << 20) != 0);     // no memory for that
    fputc('x', f);
    printf(" %d", fclose(f));
    unlink("s");
    f = fmemopen(b, sizeof b, "r");
    errno = 0;
    printf(" %d", fseek(f, -1, SEEK_SET));
    printf(" %d\n", errno == EINVAL);
    fclose(f);

    // Below 1 there is no acosh(); the PC's own rounds differently, so it isn't in maths.c.
    static const double below[] = {-0.0, 0.5, -1.5, -2, -1e3, -1e5, -1e8, -1e300};
    int none = 0;
    for (int i = 0; i < 8; i++) {
        volatile double v = acosh(below[i]);
        volatile float w = acoshf((float)below[i]);
        none += (v != v) + (w != w);
    }
    printf("%d\n", none);

    // A buffer in memory that is too small, and one of the program's own for a file: glibc has its own ways.
    char small[4];
    f = fmemopen(small, sizeof small, "w");
    printf("%d", fputs("1234", f) >= 0);
    printf(" %d", fputs("5", f));
    printf(" %d", errno == ENOSPC);
    printf(" %d %.4s,", fclose(f), small);
    static const int kinds[] = {_IOFBF, _IOLBF, _IONBF};
    static char own[64];
    for (int i = 0; i < 3; i++) {
        struct stat was[2];
        f = fopen("own", "w");
        setvbuf(f, own, kinds[i], sizeof own);
        fputs("ab", f);
        stat("own", &was[0]);
        fputs("c\n", f);
        stat("own", &was[1]);
        printf(" %d %d %d", (int)was[0].st_size, (int)was[1].st_size, fclose(f));
    }
    unlink("own");
    printf("\n");

    // Bases that don't exist: nothing is read. And no memory for a line: an error, not the end of the input.
    static const int bases[] = {-1, 1, 37};
    for (int i = 0; i < 3; i++) {
        char *stop;
        errno = 0;
        printf("%ld", strtol("11", &stop, bases[i]));
        printf(" %s %d", stop, errno == EINVAL);
        errno = 0;
        printf(" %lu", strtoul("11", &stop, bases[i]));
        printf(" %s %d, ", stop, errno == EINVAL);
    }
    f = fmemopen(b, sizeof b, "r");
    void *all = NULL;
    for (size_t size = 1 << 20; size >= sizeof(void *); size /= 2)
        for (void **p; (p = malloc(size)); all = p)
            *p = all;
    char *line = NULL;
    size_t room_for = 0;
    ssize_t got = getline(&line, &room_for, f);
    while (all) {
        void *before = *(void **)all;
        free(all);
        all = before;
    }
    printf("%d %d %d\n", (int)got, !!ferror(f), !!feof(f));
    fclose(f);

    // A size above INT_MAX, fgets() with room for the NUL alone, and "w" in memory, empty from the start.
    volatile size_t most = SIZE_MAX;
    n = snprintf(b, most, "ab");
    printf("%d [%s]", n, b);
    f = fmemopen(b, sizeof b, "r");
    volatile int room = 1;
    printf(" %d", fgets(d, room, f) == d);
    printf(" [%s]", d);
    fclose(f);
    f = fmemopen(b, sizeof b, "w");
    printf(" [%s]\n", b);
    fclose(f);

    struct stat st;
    printf("%d", stat("big", &st));
    printf(" %d", errno == EOVERFLOW);
    char *full = realpath("big", NULL);
    printf(" %s", full ? full : "-");
    free(full);
    printf(" %d", remove("big"));
    printf(" %d\n", access("big", F_OK));

    // Four bytes with no NUL and nothing behind them: nothing more is read. This overwrites the arguments.
    char *end = END - 4;
    memcpy(end, "abcd", 4);
    printf("[%.4s] [%6.*s]\n", end, 3, end);
    __typeof__(&strncpy) volatile copy = strncpy;
    copy(d, end, 4);
    printf("%s\n", d);
    // A line is out when it ends, whichever function the compiler takes; what comes behind it is lost with _exit().
    fputs("a line\n", stdout);
    fputs("not this", stdout);
    _exit(0);
}
