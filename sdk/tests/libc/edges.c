// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// edges: what the PC's library has no answer to compare with: our own functions, calls C leaves undefined or
// glibc takes otherwise, the last bytes of the program's memory and a file of 3 GiB ("big", which tests/libc.sh
// makes). What it prints is in edges.txt.

#include <errno.h>
#include <limits.h>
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
    printf(" %d", fseek(f, 1, SEEK_SET));
    printf(" %d\n", errno == ESPIPE);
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
    return 0;
}
