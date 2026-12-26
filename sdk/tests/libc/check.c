// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// check: the C library by its results, one line each. tests/libc.sh compares what it prints on SOS with
// what the same program prints with the PC's library. It works in the directory it is started in.

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static void printing(void) {
    printf("[%d] [%5d] [%-5d] [%05d] [%+d] [% d] [%.3d]\n", -42, 42, 42, -42, 42, 42, 7);
    printf("[%u] [%x] [%X] [%#x] [%o] [%#o] [%08x]\n", 4000000000u, 0xbeefu, 0xbeefu, 0xbeefu, 8u, 8u, 0x1234u);
    printf("[%ld] [%lld] [%llu] [%llx]\n", -123456789L, -1234567890123456789LL, 18446744073709551615ULL,
           0x123456789abcdefULL);
    printf("[%hhd] [%hd] [%zu] [%c] [%%]\n", (signed char)-3, (short)-300, (size_t)77, 'x');
    printf("[%s] [%10s] [%-10s] [%.2s] [%*s] [%.*s]\n", "abc", "abc", "abc", "abc", 6, "abc", 1, "abc");
    static const double D[] = {0.0, 1.0, -1.5, 3.14159265358979, 1e10, 1.5e-7, 123456.789, 0.1, 1e100, 2.5, 99.995, 9.5, 0.5, 1.7976931348623157e308,
                               5e-324, 2.2250738585072014e-308, 0.00001234, 123456789012345680.0};
    for (size_t i = 0; i < sizeof D / sizeof *D; i++)
        printf("[%f] [%.0f] [%.2f] [%e] [%.3e] [%g] [%10.3f] [%#g] [%.0e] [%.17g] [%G] [%-12.1f] [%012.4f]\n", D[i], D[i], D[i],
               D[i], D[i], D[i], D[i], D[i], D[i], D[i], D[i], D[i], D[i]);
    printf("[%f] [%e] [%g] [%F]\n", 1.0 / D[0], -1.0 / D[0], 1.0 / D[0], 1.0 / D[0]);
    // Many of every size, by their bits.
    uint64_t r = 1;
    for (int i = 0; i < 300; i++) {
        r = r * 6364136223846793005ull + 1442695040888963407ull;
        uint64_t b = r ^ r >> 31;
        double v;
        memcpy(&v, &b, sizeof v);
        if ((b >> 52 & 0x7ff) == 0x7ff)
            continue;
        printf("%.17g %g %.3f %.20e\n", v, v, v, v);
        char t[40];
        for (int digits = 5; digits <= 25; digits += 4) {
            snprintf(t, sizeof t, "%.*e", digits, v);
            double w = strtod(t, NULL);
            memcpy(&b, &w, sizeof b);
            printf("%016llx ", (unsigned long long)b);
        }
        printf("\n");
    }
    char s[8];
    printf("%d", snprintf(s, sizeof s, "%s", "longer than that"));
    printf(" [%s]\n", s);
}

static void numbers(void) {
    static const char *const S[] = {"0", "42", "-42", "  +7x", "0x1F", "077", "2147483647", "2147483648",
                                    "-2147483649", "4294967296", "z", "", "99999999999999999999"};
    for (size_t i = 0; i < sizeof S / sizeof *S; i++) {
        for (int base = 0; base <= 16; base += base ? 6 : 10) {
            char *end;
            errno = 0;
            long long v = strtoll(S[i], &end, base);
            printf("%s/%d: %lld %d %d", S[i], base, v, (int)(end - S[i]), errno);
            errno = 0;
            unsigned long long u = strtoull(S[i], &end, base);
            printf(" %llu %d\n", u, errno);
        }
    }
    static const char *const F[] = {"1", "-1.5", "1e3", "1.25e-3", ".5", "5.", "x", "3.14159abc", "1e400", "123456789.125", "0.1", "1e-7", "1e23",
                                    "9007199254740993", "2.2250738585072011e-308", "1e-400", "0.3", "3.141592653589793",
                                    "1.7976931348623157e308", "5e-324", "0x1.8p3", "inf", "nan", "0x1p-1074", "0x1p-1075",
                                    "0x1.8p-1074", "0x1.fffffffffffff8p0", "0x.8", "0x", "-0x1p1024", "2.4703282292062327e-324",
                                    "2.4703282292062328e-324", "1.7976931348623159e308", "9007199254740992.99999999999999999",
                                    "9007199254740993.00000000000000000001", "0.000000000000000000000000000001", "1e", "1e+",
                                    "-0", "Infinity", "8.5e-309", "100000000000000000000000"};
    for (size_t i = 0; i < sizeof F / sizeof *F; i++) {
        char *end;
        double v = strtod(F[i], &end);
        unsigned long long b;
        memcpy(&b, &v, sizeof b);
        printf("%s: %016llx %d\n", F[i], b, (int)(end - F[i]));
    }
    int a = 0, b = 0;
    char w[16] = "";
    printf("%d", sscanf("12 word 0x1f", "%d %15s %x", &a, w, (unsigned *)&b));
    printf(" %d %s %d\n", a, w, b);
}

static int sign(int v) { return (v > 0) - (v < 0); }

static void strings(void) {
    char b[64] = "hello";
    strcat(b, ", world");
    printf("%s %u %s %s %d\n", b, (unsigned)strlen(b), strchr(b, 'w'), strstr(b, "lo"), strrchr(b, 'x') == NULL);
    printf("%d %d %d %d\n", sign(strcmp("a", "b")), sign(strncmp("abc", "abd", 2)), sign(memcmp("b", "a", 1)),
           sign(strcmp("\xff", "a")));
    static const char *const C[] = {"inf", "INFINITY", "Inf", "", "infx"};
    for (int i = 0; i < 5; i++)
        for (int j = 0; j < 5; j++)
            printf("%d%d ", sign(strcasecmp(C[i], C[j])), sign(strncasecmp(C[i], C[j], 3 + (size_t)i)));
    printf("\n%d %d\n", sign(strcmp("abc", "ab")), sign(strncmp("ab", "abc", 3)));
    memmove(b + 2, b, 6);
    printf("%s\n", b);
    memmove(b, b + 2, 6);
    printf("%s\n", b);
    char list[] = "a,b,,c";
    for (char *t = strtok(list, ","); t; t = strtok(NULL, ","))
        printf("<%s>", t);
    printf(" %u %u\n", (unsigned)strspn("aabbc", "ab"), (unsigned)strcspn("aabbc", "c"));
    for (int c = 0; c < 128; c++)
        printf("%d", !!isalpha(c) + 2 * !!isdigit(c) + 4 * !!isspace(c) + !!ispunct(c) + !!isupper(c));
    printf("\n%c%c\n", toupper('q'), tolower('Q'));
}

static int by_value(const void *a, const void *b) {
    return (*(const uint32_t *)a > *(const uint32_t *)b) - (*(const uint32_t *)a < *(const uint32_t *)b);
}

// Blocks of many sizes taken, grown and given back in a fixed order: none may touch another.
static void memory(void) {
    static unsigned char *p[200];
    static unsigned n[200];
    uint32_t r = 1;
    int bad = 0;
    for (int i = 0; i < 20000; i++) {
        r = r * 1103515245u + 12345u;
        unsigned k = (r >> 16) % 200, want = (r >> 8) % 900;
        for (unsigned j = 0; j < n[k]; j++)
            bad |= p[k][j] != (unsigned char)k;
        if (r & 0x40000000) {
            free(p[k]);
            p[k] = NULL;
            n[k] = 0;
        } else {
            unsigned char *q = realloc(p[k], want ? want : 1);
            if (!q) {
                bad |= 2;
                continue;
            }
            bad |= ((uintptr_t)q & 7) != 0;
            for (unsigned j = 0; j < n[k] && j < want; j++)
                bad |= q[j] != (unsigned char)k;
            memset(q, (int)k, want);
            p[k] = q;
            n[k] = want;
        }
    }
    uint32_t v[500], sum = 0;
    for (int i = 0; i < 500; i++)
        v[i] = r = r * 1103515245u + 12345u;
    qsort(v, 500, sizeof *v, by_value);
    for (int i = 1; i < 500; i++)
        bad |= v[i - 1] > v[i];
    for (int i = 0; i < 500; i++)
        sum = sum * 31 + v[i];
    unsigned char *z = calloc(1000, 3);
    for (int i = 0; i < 3000; i++)
        bad |= z[i];
    free(z);
    printf("memory %d %u\n", bad, (unsigned)sum);
}

static void files(void) {
    mkdir("d", 0755);
    FILE *f = fopen("d/one", "w");
    for (int i = 0; i < 1000; i++)
        fprintf(f, "line %d\n", i);
    printf("%ld", ftell(f));
    printf(" %d\n", fclose(f));
    f = fopen("d/one", "r");
    char line[32];
    int n = 0;
    while (fgets(line, sizeof line, f))
        n++;
    printf("%d %d %d\n", n, !!feof(f), !!ferror(f));
    printf("%d", fseek(f, -9, SEEK_END));
    printf(" %s", fgets(line, sizeof line, f));
    rewind(f);
    int c = fgetc(f);
    ungetc(c, f);
    printf("%c", c);
    printf("%c\n", fgetc(f));
    fclose(f);
    f = fopen("d/one", "a");
    fputs("more\n", f);
    fclose(f);
    struct stat st;
    printf("%d", stat("d/one", &st));
    printf(" %d", st.st_mtim.tv_nsec > 0 && st.st_mtim.tv_nsec < 1000000000);   // its time has a fraction
    printf(" %ld %d\n", (long)st.st_size, !!S_ISREG(st.st_mode));
    static unsigned char big[10000], back[10000];
    for (int i = 0; i < 10000; i++)
        big[i] = (unsigned char)(i * 7);
    f = fopen("d/two", "wb+");
    printf("%d", (int)fwrite(big, 1, sizeof big, f));
    fseek(f, 0, SEEK_SET);
    printf(" %d", (int)fread(back, 1, sizeof back, f));
    printf(" %d\n", memcmp(big, back, sizeof big));
    fclose(f);
    printf("%d", rename("d/two", "d/three"));
    printf(" %d", access("d/two", F_OK));
    printf(" %d\n", errno);
    DIR *d = opendir("d");
    int seen = 0;
    struct dirent *e;
    while ((e = readdir(d)))
        if (e->d_name[0] != '.')
            seen += (int)strlen(e->d_name) * 10 + (e->d_type == DT_REG);
    printf("%d %d\n", seen, closedir(d));
    f = fopen("d/none", "r");
    printf("%d %d\n", f == NULL, errno);
    printf("%d", rmdir("d"));
    printf(" %d", errno);
    printf(" %d", unlink("d/one"));
    printf(" %d", unlink("d/three"));
    printf(" %d\n", rmdir("d"));
    int fd = open("low", O_RDWR | O_CREAT | O_TRUNC, 0644);
    printf("%d", (int)write(fd, "abcdef", 6));
    printf(" %ld", (long)lseek(fd, 2, SEEK_SET));
    printf(" %d", (int)read(fd, line, 3));
    printf(" %.3s", line);
    printf(" %d", close(fd));
    printf(" %d", close(fd));
    printf(" %d\n", errno);
    unlink("low");
}

static void last(void) { printf("at the end\n"); }

int main(int argc, char **argv) {
    printing();
    numbers();
    strings();
    memory();
    files();
    struct timeval a, b;
    struct timespec w = {0, 20000000};
    int bad = gettimeofday(&a, NULL) | nanosleep(&w, NULL) | gettimeofday(&b, NULL);
    long took = (long)(b.tv_sec - a.tv_sec) * 1000000 + (b.tv_usec - a.tv_usec);
    printf("%d %d %d\n", bad, took >= 20000 && took < 2000000, (int)(time(NULL) - a.tv_sec) < 5);
    printf("%s %d %s\n", getenv("USER") ? "user" : "-", getenv("NOTHERE") == NULL, argc > 1 ? argv[1] : "-");
    setenv("NEW", "1", 1);
    printf("%s\n", getenv("NEW"));
    atexit(last);
    return 3;
}
