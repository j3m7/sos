// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// more: what a compiler asks of the C library beyond check.c, one line each, compared the same way
// (tests/libc.sh). It works in the directory it is started in.

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static jmp_buf back;

static void deep(int n) {
    volatile char room[64];
    room[0] = (char)n;
    if (!n)
        longjmp(back, 7);
    deep(n - 1);
    room[1] = room[0];
}

static void jumps(void) {
    volatile int kept = 5;
    register int a = 11, b = 22;
    float f = 1.5f;
    int r = setjmp(back);
    printf("setjmp %d %d %d %d %.2f\n", r, kept, a, b, r ? 0.0 : f);
    if (!r) {
        kept = 6;
        deep(20);
    }
    if (r == 7)
        longjmp(back, 0);               // comes back as 1
}

// -0.0 is false, a NaN is true.
static int truth(volatile double *p, volatile float *q) {
    double x = *p;
    float y = *q;
    int n = 0, k = 0;
    if (x)
        n |= 1;
    n |= !x << 1 | (x ? 4 : 0) | (x && n >= 0) << 3 | (x || n < 0) << 4 | (_Bool)x << 5 | (x != 0) << 6;
    while (x && k < 3)
        k++;
    if (y)
        n |= 1 << 7;
    return n | !y << 8 | (y && n >= 0) << 9 | k << 10;
}

static void truths(void) {
    double x[] = {0.0, -0.0, 1.0, 5e-324, HUGE_VAL, HUGE_VAL - HUGE_VAL};
    for (unsigned i = 0; i < sizeof x / sizeof x[0]; i++) {
        volatile double d = x[i];
        volatile float f = (float)x[i];
        printf("%x ", truth(&d, &f));
    }
    if (-0.0)
        printf("minus zero is true");
    printf("%d\n", !-0.0f);
}

static void maths(void) {
    static const double V[] = {0.0, -0.0, 0.4, 0.5, 0.6, 1.0, 1.5, 2.5, -0.5, -1.5, -2.5, 1e9 + 0.5, 4503599627370495.5,
                               4503599627370497.0, 1e300, 5e-324, 0.49999999999999994, 123.456, -7.999};
    for (unsigned i = 0; i < sizeof V / sizeof V[0]; i++) {
        double whole, x = V[i], part = modf(x, &whole);
        printf("%.17g: %g %g %g %g %g, %.17g %g, %.17g %.17g %g\n", x, trunc(x), floor(x), ceil(x), round(x), fabs(x), part,
               whole, ldexp(x, 3), ldexp(x, -1060), copysign(3.0, x));
        float y = (float)x, w, p = modff(y, &w);
        printf("  %g %g %g %g %g, %g %g\n", truncf(y), floorf(y), ceilf(y), roundf(y), fabsf(y), p, w);
    }
    static const double S[] = {0x1p-1023, 0x1p-1074, 0x1.8p-1040, 0x1p-1022, 1.0};
    for (unsigned i = 0; i < sizeof S / sizeof S[0]; i++) {
        volatile double x = S[i];
        printf("%d ", ilogb(x));
    }
    printf("\n");
    double inf = HUGE_VAL, nan = inf - inf;
    printf("%d%d%d %d%d%d %d%d%d %d%d\n", !!isnan(nan), !!isinf(nan), !!isfinite(nan), !!isnan(inf), !!isinf(-inf), !!isfinite(inf),
           !!isnan(1.0), !!isinf(1.0), !!isfinite(1.0), !!signbit(-0.0), !!signbit(0.0));
    printf("%g %g %g %g %g\n", ldexp(1, 1023), ldexp(1, 1024), ldexp(1, -1074), ldexp(3, -1075), ldexp(1, -1076));
}

// Not the library's, which localtime() goes on using.
int tzrule_at(void);
int tzrule_at(void) { return 7; }
int timeconv_to_cal(void);
int timeconv_to_cal(void) { return 8; }

static void days(void) {
    printf("%d %d\n", tzrule_at(), timeconv_to_cal());
    static const long T[] = {0, 1, 86399, 86400, 951782400, 951868800, 1078012800, 1772963999, 1772964000, 1793523599, 1793523600, 1735084800, 1798761599, 2147483647, -1, -86401};
    for (unsigned i = 0; i < sizeof T / sizeof T[0]; i++) {
        time_t t = (time_t)T[i];
        struct tm *d = gmtime(&t);
        printf("%ld: %d-%d-%d %d:%d:%d, %d %d\n", T[i], d->tm_year, d->tm_mon, d->tm_mday, d->tm_hour, d->tm_min, d->tm_sec,
               d->tm_wday, d->tm_yday);
        d = localtime(&t);
        printf("%d-%d-%d %d:%d:%d, %d %d, %d %ld %s\n", d->tm_year, d->tm_mon, d->tm_mday, d->tm_hour, d->tm_min, d->tm_sec,
               d->tm_wday, d->tm_yday, d->tm_isdst, (long)d->tm_gmtoff, d->tm_zone);
    }
}

#define MANY 20

static void files(void) {
    char name[32], b[64];
    int fd[MANY];
    for (int i = 0; i < MANY; i++) {
        snprintf(name, sizeof name, "many-%d", i);
        FILE *f = fopen(name, "w");
        for (int k = 0; k < 10; k++)
            fprintf(f, "file %02d, line %d\n", i, k);
        printf("%d", fclose(f));
    }
    printf("\n");
    for (int i = 0; i < MANY; i++) {    // more than SOS keeps open: the library puts some aside
        snprintf(name, sizeof name, "many-%d", i);
        fd[i] = open(name, O_RDONLY);
        printf("%d", fd[i] >= 0);
    }
    printf("\n");
    for (int k = 0; k < 10; k++)
        for (int j = 0; j < MANY; j++) {
            int i = (j * 7 + k) % MANY, n = (int)read(fd[i], b, 16);
            if (i % 5 == 0)
                printf("%d %.*s", n, n, b);
        }
    int out = open("out", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    struct stat st;
    printf("%d %d\n", (int)write(out, "abc", 3), fstat(fd[0], &st));
    printf("%ld %ld\n", (long)st.st_size, (long)lseek(fd[1], -16, SEEK_END));
    printf("%d %.16s", (int)read(fd[1], b, 16), b);
    int copy = dup(fd[2]);
    printf("%d %ld", copy >= 0, (long)lseek(fd[2], 32, SEEK_SET));
    printf(" %d\n", close(fd[2]));
    printf("%d %.16s", (int)read(copy, b, 16), b);
    printf("%d\n", close(copy));
    for (int i = 0; i < MANY; i++)
        if (i != 2)
            printf("%d", close(fd[i]));
    errno = 0;
    printf(" %d", close(fd[3]));
    printf(" %d", errno == EBADF);
    errno = 0;
    printf(" %d", (int)read(fd[3], b, 1));
    printf(" %d %d\n", errno == EBADF, close(out));

    char *full = realpath("./many-1", NULL), *up = realpath("many-1/../out", NULL), here[512];
    getcwd(here, sizeof here);
    printf("%d %s\n", full && !strncmp(full, here, strlen(here)), full ? strrchr(full, '/') : "none");
    (void)up;
    free(full);
    free(up);
    errno = 0;
    printf("%d", realpath("nowhere", NULL) == NULL);
    printf(" %d\n", errno == ENOENT);
    mkdir("dir", 0755);
    printf("%d%d", remove("dir"), remove("out"));
    for (int i = 0; i < MANY; i++) {
        snprintf(name, sizeof name, "many-%d", i);
        printf("%d", remove(name));
    }
    printf(" %d\n", remove("dir"));
}

int main(void) {
    jumps();
    truths();
    maths();
    days();
    files();
    return 0;
}
