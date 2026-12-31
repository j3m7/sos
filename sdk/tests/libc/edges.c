// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// edges: what the PC's library has no answer to compare with: our own functions, calls C leaves undefined or
// glibc takes otherwise, the last bytes of the program's memory and a file of 3 GiB ("big", which tests/libc.sh
// makes). What it prints is in edges.txt.

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

#define END ((char *)0x11100000)    // where tools/run.py's memory ends

int main(void) {
    char b[64], d[8] = "--";
    setvbuf(stdout, NULL, _IOLBF, 0);

    // A format that ends early is read no further.
    static const char percent[] = {'1', '0', '0', '%', 0, 'd', 0}, flag[] = {'%', '-', 0, 's', 0};
    int n = snprintf(b, sizeof b, percent, 42);
    printf("[%s] %d", b, n);
    n = snprintf(b, sizeof b, flag, "more");
    printf(" [%s] %d\n", b, n);

    FILE *f = fopen("s", "w");
    printf("%d", setvbuf(f, NULL, _IOFBF, 64u << 20));          // the size is ignored: it keeps its own buffer
    fputc('x', f);
    printf(" %d", fclose(f));
    unlink("s");
    f = fmemopen(b, sizeof b, "r");
    errno = 0;
    printf(" %d", fseek(f, -1, SEEK_SET));
    printf(" %d\n", errno == EINVAL);
    fclose(f);

    // SOS takes O_APPEND at the open for good: when it goes, the file is opened again. One that came later goes too.
    int fd = open("s", O_WRONLY | O_CREAT | O_APPEND, 0644);
    printf("%d", fcntl(fd, F_SETFL, 0));
    printf(" %d", fcntl(fd, F_GETFL) == O_WRONLY);
    printf(" %d %d", fcntl(fd, F_SETFL, O_APPEND), !!(fcntl(fd, F_GETFL) & O_APPEND));
    close(fd);
    fd = open("s", O_WRONLY);
    fcntl(fd, F_SETFL, O_APPEND);
    printf(" %d %d\n", fcntl(fd, F_SETFL, 0), fcntl(fd, F_GETFL) == O_WRONLY);
    printf("%d", open("s", O_RDONLY));                          // and who writes a file has it alone
    printf(" %d\n", errno == EBUSY);
    close(fd);
    unlink("s");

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

    static const int E[] = { 0, ENOENT, EBADF, ENAMETOOLONG, ENOSYS, ENOTEMPTY, EOVERFLOW, ESTALE, 12345 };
    for (int i = 0; i < 9; i++)
        printf("%s. ", strerror(E[i]));
    printf("\n");

    // strptime() and strftime() with a zone's name, which glibc ignores in the first and believes in the second.
    setenv("TZ", "IST-1GMT0,M10.5.0,M3.5.0/1", 1);
    static const char *const Z[] = { "IST", "GMT", "UTC", "IS" };
    struct tm t = { .tm_mday = 1 };
    for (int i = 0; i < 4; i++) {
        t.tm_isdst = 7;
        const char *end = strptime(Z[i], "%Z", &t);
        printf("%d %d ", t.tm_isdst, end && !*end);
    }
    time_t summer = 1782907200, winter = 1767268800;
    printf("%s ", localtime(&summer)->tm_zone);
    printf("%s ", localtime(&winter)->tm_zone);
    t.tm_zone = "mine";
    t.tm_isdst = 0;
    printf("%d", (int)strftime(d, sizeof d, "%Z", &t));
    setenv("TZ", "PST8PDT,M3.2.0,M11.1.0", 1);              // another zone while the program runs
    printf(" %s\n", localtime(&summer)->tm_zone);

    // Bytes that aren't ASCII, as wide characters: each is one of its own, and no letter of Unicode has a byte.
    wchar_t w = 0, ws[4] = { 0 };
    printf("%d", (int)MB_CUR_MAX);
    printf(" %d", mbtowc(&w, "\xe9", 1));
    printf(" %x", (unsigned)w);
    printf(" %d", wctomb(d, w));
    printf(" %02x", (unsigned char)d[0]);
    errno = 0;
    printf(" %d", wctomb(d, 0xe9));
    printf(" %d", errno == EILSEQ);
    printf(" %d", snprintf(d, sizeof d, "%ls", (wchar_t[]){ 'a', w, 0 }));
    printf(" %02x", (unsigned char)d[1]);
    printf(" %d", snprintf(d, sizeof d, "%lc", (wint_t)0xe9));
    printf(" %d", sscanf("\xe9z", "%3ls", ws));
    printf(" %x %x\n", (unsigned)ws[0], (unsigned)ws[1]);

    // A file that is only read and was put aside, as SOS has six open: it isn't removed, and is read on under its new name.
    int nine[9];
    for (int i = 0; i < 9; i++) {
        char at[2] = { (char)('p' + i), 0 };
        nine[i] = open(at, O_WRONLY | O_CREAT, 0644);
        write(nine[i], at, 1);
        write(nine[i], "123", 3);
        close(nine[i]);
        nine[i] = open(at, O_RDONLY);
        read(nine[i], d, 1);
    }
    errno = 0;
    int kept = unlink("p");
    printf("%d %d", kept, errno == EBUSY);
    for (int i = 2; i < 9; i++)
        read(nine[i], d, 1);
    printf(" %d", rename("p", "moved"));
    for (int i = 2; i < 9; i++)                             // aside again: opened by the new name
        read(nine[i], d, 1);
    d[1] = 0;
    printf(" %d %c", (int)read(nine[0], d, 1), d[0]);
    errno = 0;                                              // "q" was put aside, and isn't replaced or removed either
    kept = rename("r", "q");
    printf(" %d %d", kept, errno == EBUSY);
    for (int i = 2; i < 9; i++)
        read(nine[i], d, 1);
    errno = 0;
    kept = remove("q");
    printf(" %d %d", kept, errno == EBUSY);
    printf(" %d", (int)read(nine[1], d, 1));
    // Six files that are written: nothing can be put aside for "q", so it can't be opened again and stays all the same.
    int six[6];
    for (int i = 2; i < 9; i++)
        close(nine[i]);
    for (int i = 0; i < 6; i++) {
        char at[2] = { (char)('A' + i), 0 };
        six[i] = open(at, O_WRONLY | O_CREAT, 0644);
    }
    errno = 0;
    kept = unlink("q");
    printf(" %d %d", kept, errno == EBUSY);
    for (int i = 0; i < 6; i++) {
        char at[2] = { (char)('A' + i), 0 };
        close(six[i]);
        unlink(at);
    }
    printf(" %d", (int)read(nine[1], d, 1));
    // Every entry of a directory has a number.
    DIR *here = opendir(".");
    int entries = 0, numberless = 0;
    for (struct dirent *e; (e = readdir(here)); )
        entries++, numberless += !e->d_ino;
    closedir(here);
    for (int i = 0; i < 9; i++) {
        char at[2] = { (char)('p' + i), 0 };
        if (i < 2)
            close(nine[i]);
        unlink(at);
    }
    printf(" %d", unlink("moved"));
    printf(" %d %d\n", entries >= 9, numberless);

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
