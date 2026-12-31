// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Dates and the locale "C": <time.h>, <locale.h>, <langinfo.h>, strerror(). Compared with the PC's library in several zones
// (tests/libc.sh). Most times are within 32 bits; some are far beyond.

#include <errno.h>
#include <langinfo.h>
#include <locale.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint32_t state = 1;
static uint32_t any(void) { state ^= state << 13; state ^= state >> 17; state ^= state << 5; return state; }
static uint32_t sum;
// glibc's gmtime() says GMT, ours UTC, as musl has it.
static const char *name(const char *zone) { return strcmp(zone, "GMT") ? zone : "UTC"; }
static void add(const void *p, size_t n) { for (const unsigned char *s = p; n--; s++) sum = (sum ^ *s) * 16777619u; }
static void add_int(int32_t v) { add(&v, 4); }
static void add_tm(const struct tm *t) {
    add_int(t->tm_sec); add_int(t->tm_min); add_int(t->tm_hour); add_int(t->tm_mday); add_int(t->tm_mon); add_int(t->tm_year);
    add_int(t->tm_wday); add_int(t->tm_yday); add_int(t->tm_isdst); add_int((int32_t)t->tm_gmtoff); add(name(t->tm_zone), strlen(name(t->tm_zone)) + 1);
}
static void show(const char *what, time_t t, const struct tm *d) {
    printf("%s %lld: %d-%d-%d %d:%d:%d %d %d dst %d %ld %s\n", what, (long long)t, d->tm_year, d->tm_mon, d->tm_mday, d->tm_hour, d->tm_min,
           d->tm_sec, d->tm_wday, d->tm_yday, d->tm_isdst, (long)d->tm_gmtoff, name(d->tm_zone));
}
static void said(const char *what) { printf("%s: %08x\n", what, (unsigned)sum); sum = 0; state = 1; }

static const time_t edges[] = { 0, -1, 1, 86399, 86400, 951782399, 951782400, 951868800, 978307199, 1709164800, 1735689599, 2147397247,
                                2147483647, -2147397248, -2147483647, 1772971199, 1772971200, 1772964000, 1793523600, 1793530800, 1774746000,
                                2147483648, 4102444800, 253402128000, -30609792000 };
#define EDGES (sizeof edges / sizeof edges[0])

static void there_and_back(void) {
    struct tm d;
    for (size_t i = 0; i < EDGES; i++) { gmtime_r(&edges[i], &d); show("utc", edges[i], &d); localtime_r(&edges[i], &d); show("local", edges[i], &d); }
    for (int i = 0; i < 3000; i++) {
        time_t t = (time_t)(int32_t)any();
        if (t > 2147400000 || t < -2147400000) continue;
        gmtime_r(&t, &d); add_tm(&d); add_int((int32_t)timegm(&d)); add_tm(&d);
        if (t < 0 && daylight) continue;                    // glibc has no daylight saving time before 1970, SOS's rule has
        localtime_r(&t, &d); add_tm(&d);
        add_int((int32_t)mktime(&d)); add_tm(&d);           // with what it knows of daylight saving time: t itself
        if (mktime(&d) != t) printf("%lld came back as another time\n", (long long)t);
    }
    said("there and back");
}

static void out_of_range(void) {        // fields past their ends count on
    static const int f[][7] = { { 70, 14, 32, 25, 61, 61, 0 }, { 125, -1, 0, 0, 0, 0, 0 }, { 124, 1, 30, -1, -1, -1, 0 }, { 100, 25, -400, 100, 1000, 10000, 0 },
                                { 126, 0, 1, 0, 0, 0, -1 }, { 126, 6, 1, 12, 0, 0, -1 }, { 126, 6, 1, 12, 0, 0, 0 }, { 126, 0, 1, 12, 0, 0, 0 } };
    for (size_t i = 0; i < sizeof f / sizeof f[0]; i++) {
        struct tm d = { .tm_year = f[i][0], .tm_mon = f[i][1], .tm_mday = f[i][2], .tm_hour = f[i][3], .tm_min = f[i][4], .tm_sec = f[i][5], .tm_isdst = f[i][6] }, e = d;
        time_t t = mktime(&d); show("mktime", t, &d); t = timegm(&e); show("timegm", t, &e);
    }
}

static void half_hour(int m, int day, int half, int dst) {
    struct tm d = { .tm_year = 126, .tm_mon = m, .tm_mday = day, .tm_hour = half / 2, .tm_min = half % 2 * 30, .tm_isdst = dst };
    time_t t = mktime(&d);
    add_int((int32_t)t); add_tm(&d);
}

static void hours_twice(void) {         // the hour that is there twice and the one that isn't
    for (int m = 0; m < 12; m++)        // without saying which
        for (int day = 1; day <= 31; day++)
            for (int half = 0; half < 48; half++) half_hour(m, day, half, -1);
    said("every half hour of a year");
    for (int m = 0; m < 12; m++)        // the nights' hours, said to be daylight saving time and not to be; without it glibc takes no yes
        for (int day = 1; day <= 31; day++)
            for (int half = 0; half < 8; half++)
                for (int dst = 0; dst <= !!daylight; dst++) half_hour(m, day, half, dst);
    said("said to be daylight saving time or not");
}

static void written(void) {
    char to[400];
    for (size_t i = 0; i < EDGES; i++) {
        struct tm d = *localtime(&edges[i]);
        size_t n = strftime(to, sizeof to, "%a %A %b %B %c|%C %d %D %e %F %g %G|%h %H %I %j %m %M %p|%r %R %S %s %T|%u %U %V %w %W|%x %X %y %Y %z %Z %%", &d);
        printf("%u %s\n", (unsigned)n, to);
        printf("%s", asctime(&d)); printf("%s", ctime(&edges[i]));    // up to the year 9999: past it C leaves them open, and musl ends the program
    }
    struct tm d = *gmtime(&edges[9]);
    for (size_t room = 0; room < 14; room++) { memset(to, 'x', 20); size_t n = strftime(to, room, "%F", &d); printf("%u ", (unsigned)n); if (n) printf("%s ", to); }
    printf("\n");
    for (int i = 0; i < 1500; i++) {
        time_t t = (time_t)(int32_t)any();
        struct tm u = *gmtime(&t);
        size_t n = strftime(to, sizeof to, "%c %j %U %V %W %G %g %u %w %I %p %y %C %z", &u); add(to, n);
    }
    said("strftime");
    printf("difftime %.1f %.1f\n", difftime(2147483647, -2147483647), difftime(5, 7));
    time_t far = INT64_MAX;
    errno = 0; printf("%d", gmtime(&far) == NULL); printf(" %d\n", errno == EOVERFLOW);
}

static void read_back(void) {
    static const char *const in[][2] = { { "2026-12-30 21:07:59", "%Y-%m-%d %H:%M:%S" }, { "30 Dec 2026", "%d %b %Y" }, { "Wednesday, 30-December-26", "%A, %d-%B-%y" },
        { "12/30/26 09:07 PM", "%D %I:%M %p" }, { "2026-13-01", "%Y-%m-%d" }, { "24:00", "%R" }, { "99", "%y" }, { "68", "%y" }, { "x", "%d" }, { "2026-12-30 PST rest", "%F %Z rest" }, { "100%", "100%%" } };
    for (size_t i = 0; i < sizeof in / sizeof in[0]; i++) {
        struct tm d = { 0 };
        const char *end = strptime(in[i][0], in[i][1], &d);
        if (end) printf("strptime %s: %d-%d-%d %d:%d:%d, left '%s'\n", in[i][0], d.tm_year, d.tm_mon, d.tm_mday, d.tm_hour, d.tm_min, d.tm_sec, end);
        else printf("strptime %s: no\n", in[i][0]);
    }
}

static void locale(void) {
    char to[8];
    printf("%s %s %s %d\n", setlocale(LC_ALL, NULL), setlocale(LC_ALL, "C"), setlocale(LC_TIME, "POSIX"), setlocale(LC_ALL, "xx_YY") == NULL);
    const struct lconv *l = localeconv();
    printf("'%s' '%s' '%s' '%s' %d\n", l->decimal_point, l->thousands_sep, l->grouping, l->currency_symbol, l->frac_digits == (char)127 || l->frac_digits == (char)255);
    printf("%s %s %s %s %s\n", nl_langinfo(DAY_1), nl_langinfo(ABMON_12), nl_langinfo(RADIXCHAR), nl_langinfo(D_FMT), nl_langinfo(PM_STR));
    locale_t c = newlocale(LC_ALL_MASK, "C", (locale_t)0);
    printf("%d %d\n", c != (locale_t)0, newlocale(LC_ALL_MASK, "xx_YY", (locale_t)0) == (locale_t)0);
    freelocale(c);
    printf("%d %d %u %s\n", strcoll("a", "b") < 0, strcoll("b", "b"), (unsigned)strxfrm(to, "abc", sizeof to), to);
    errno = 5; int *p = &errno; *p += 1; printf("errno %d\n", errno);
}

int main(int argc, char **argv) {
    (void)argv;
    tzset();
    printf("%ld %d %s\n", timezone, daylight != 0, tzname[0]);
    if (daylight) printf("%s\n", tzname[1]);
    there_and_back(); out_of_range(); written(); read_back(); locale();
    if (argc > 1) hours_twice();
    return 0;
}
