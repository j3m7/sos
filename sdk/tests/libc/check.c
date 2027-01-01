// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// check: the C library by its results, one line each. tests/libc.sh compares what it prints on SOS with
// what the same program prints with the PC's library. It works in the directory it is started in.

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <float.h>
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

extern char **environ;      // as POSIX has it: declared by the program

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

// Precision and width together, and what %n says.
static void precisions(void) {
    printf("[%.2d] [%.2d] [%.1u] [%.0d] [%.d] [%8.3d] [%-8.3d] [%08.3d]\n", 12345, -12345, 100u, 42, 0, 7, 7, 7);
    printf("[%#.4x] [%#.3o] [%#o] [%#.0o] [%#x] [%+.0d] [%6.0x] [%-+6d]\n", 5, 8, 0, 0, 0, 0, 0, 7);
    printf("[%5.*d] [%.*s] [%.*f]\n", -1, 7, -1, "abc", -1, 2.5);
    printf("[%.f] [%.s] [%-10.3s] [%10.3s] [%-5.9s] [%.0s]\n", 2.75, "abc", "abcdefgh", "abcdefgh", "ab", "ab");
    printf("[%05.1f] [%06f] [%-6f]\n", 1.0 / 0.0, -1.0 / 0.0, 1.0 / 0.0);
    char four[4] = {'w', 'x', 'y', 'z'};
    printf("[%.4s] [%.2s]\n", four, four);
    int n = 0;
    signed char c[4] = {9, 9, 9, 9};
    short h[2] = {9, 9};
    long long ll = 9;
    char s[4];
    snprintf(s, sizeof s, "12345678%n", &n);
    printf("%s %d", s, n);
    printf(" ab%hhncd%hnef%lln", &c[0], &h[0], &ll);
    printf(" %d %d %d %d %lld\n", c[0], c[1], h[0], h[1], ll);
}

static void floats(void) {
    static const char *const F[] = {"1.00000005960464477539062500000001", "1.000000059604644775390625",
                                    "1.00000017881393432617187499999999", "-1.00000005960464477539062500000001",
                                    "3.4028235677973362e38", "3.4028235677973367e38", "1e39", "-1e39", "1e400", "1e-50",
                                    "1.5e-45", "7.006492321624085e-46", "7.0064923216240854e-46", "1e-40", "0x1p-149",
                                    "0x1p-150", "1.1754944e-38", "0x1.000001p0", "0x1.0000010000000000000001p0",
                                    "0x1.000003p0", "inf", "0", "0.1", "-0", "x"};
    for (size_t i = 0; i < sizeof F / sizeof *F; i++) {
        errno = 0;
        float v = strtof(F[i], NULL);
        int range = errno == ERANGE;
        uint32_t b;
        memcpy(&b, &v, sizeof b);
        printf("%s: %08x %d\n", F[i], (unsigned)b, range);
    }
}

static void numbers(void) {
    static const char *const S[] = {"0", "42", "-42", "  +7x", "0x1F", "077", "2147483647", "2147483648",
                                    "-2147483649", "4294967296", "z", "", "99999999999999999999"};
    for (size_t i = 0; i < sizeof S / sizeof *S; i++) {
        for (int base = 0; base <= 16; base += base ? 6 : 10) {
            char *end;
            errno = 0;
            long long v = strtoll(S[i], &end, base);
            printf("%s/%d: %lld %d %d", S[i], base, v, (int)(end - S[i]), errno == ERANGE);
            errno = 0;
            unsigned long long u = strtoull(S[i], &end, base);
            printf(" %llu %d\n", u, errno == ERANGE);         // of no number musl says EINVAL, as POSIX allows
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

// The library's own, not the compiler's: a plain call of these goes to the compiler's.
static void by_address(void) {
    __typeof__(&strstr) volatile find = (__typeof__(&strstr))strstr;
    __typeof__(&strrchr) volatile last = (__typeof__(&strrchr))strrchr;
    __typeof__(&strncpy) volatile copy = strncpy;
    char hidden[] = "\0needle", d[8] = "-------";
    const char *ab = "ab";
    printf("%d %d", find(hidden, "needle") == NULL, find(ab, "b") == ab + 1);
    printf(" %d %d", (int)(last(ab, 0) - ab), last(ab, 'z') == NULL);
    copy(d, "xy", 5);
    printf(" %s %d %d\n", d, d[4], d[5]);
    static const int E[] = {ENAMETOOLONG, ENOSYS, ENOTEMPTY, EOVERFLOW, ESTALE};
    for (int i = 0; i < 5; i++)
        printf("%d ", strerror(E[i])[0] != 0 && strcmp(strerror(E[i]), strerror(12345)));   // the words are musl's: edges.c
    printf("\n%d %d\n", CHAR_MIN, CHAR_MAX);
    srandom(1);
    long a = random();
    srandom(7);
    long b = random();
    srandom(1);
    printf("%d", random() == a);
    srandom(7);
    printf(" %d %d\n", random() == b, a != b);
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

static long held(const char *path) {
    struct stat st;
    return stat(path, &st) ? -1 : (long)st.st_size;
}

// Moving from where the program is, "x", fgets() with no room, and the buffering it asks for.
static void streams(void) {
    FILE *f = fopen("s", "w");
    fputs("0123456789", f);
    fclose(f);
    f = fopen("s", "r+");
    fgetc(f);
    printf("%d", fseek(f, 0, SEEK_CUR));
    printf(" %ld", ftell(f));
    fputc('X', f);
    fseek(f, 0, SEEK_SET);
    fgetc(f);
    fseek(f, -1, SEEK_CUR);
    printf(" %c", fgetc(f));
    int c = fgetc(f);
    ungetc(c, f);
    printf(" %c %ld", c, ftell(f));
    fseek(f, 0, SEEK_CUR);
    printf(" %ld", ftell(f));
    printf(" %c", fgetc(f));
    ungetc('q', f);
    fseek(f, 2, SEEK_CUR);
    printf(" %c\n", fgetc(f));
    rewind(f);
    char z[16] = "zzz";
    volatile int room = 0;
    printf("%d %c", fgets(z, room, f) == NULL, z[0]);
    room = 1;
    printf(" %d", fgets(z, room, f) == z);
    printf(" %s\n", fgets(z, sizeof z, f));
    fclose(f);
    f = fopen("s", "w");
    fputs("12 x", f);
    fclose(f);
    f = fopen("s", "r");
    int n = 0;
    printf("%d", fscanf(f, "%d", &n));
    printf(" %d %ld\n", n, ftell(f));
    fclose(f);
    f = fopen("s", "wx");
    printf("%d %d %ld", f == NULL, errno == EEXIST, held("s"));
    f = fopen("new", "w+x");
    printf(" %d", f != NULL);
    fclose(f);
    unlink("new");

    f = fopen("s", "w");
    printf(" %d", setvbuf(f, NULL, _IONBF, 0));
    fputs("ab", f);
    printf(" %ld", held("s"));
    fwrite("cd", 1, 2, f);
    printf(" %ld", held("s"));
    fclose(f);
    f = fopen("s", "w");
    setbuf(f, NULL);
    fputc('x', f);
    printf(" %ld", held("s"));
    fclose(f);
    f = fopen("s", "w");
    fputs("ab", f);
    printf(" %d", setvbuf(f, NULL, 7, 16) != 0);
    fclose(f);
    printf(" %ld\n", held("s"));
    unlink("s");
}

static void in_memory(void) {
    char m[16] = "oldoldold", got[16];
    FILE *f = fmemopen(m, sizeof m, "w");
    fputs("new", f);
    printf(" %d", fflush(f));
    printf(" [%s]", m);
    printf(" %d", fclose(f));
    f = fmemopen(NULL, 64, "w+");
    printf(" %d", f != NULL);
    fputs("own", f);
    printf(" %d", fclose(f));
    static char bytes[] = {'a', 'b', 0, 'c', 'd', '\n'};
    f = fmemopen(bytes, sizeof bytes, "r");
    printf(" %d", (int)fread(got, 1, sizeof got, f));
    printf(" %d %d\n", memcmp(got, bytes, sizeof bytes), fclose(f));
}

// One position to read and write, moved by fseek(); "a" writes at the end.
static void moved_in_memory(void) {
    char m[16] = "one.two.three", got[16];
    FILE *f = fmemopen(m, strlen(m), "r");
    printf("%d", fseek(f, 4, SEEK_SET));
    printf(" %s", fgets(got, 5, f));
    printf(" %ld", ftell(f));
    printf(" %d", fseek(f, -5, SEEK_END));
    printf(" %c", fgetc(f));
    printf(" %d", ungetc('T', f));
    printf(" %ld", ftell(f));
    printf(" %d", fseek(f, 1, SEEK_CUR));
    printf(" %c", fgetc(f));
    printf(" %d %d %d", fseek(f, -1, SEEK_SET), fseek(f, 14, SEEK_SET), fseek(f, 0, 9));
    printf(" %ld", ftell(f));
    while (fgetc(f) != EOF)
        ;
    printf(" %d", !!feof(f));
    rewind(f);
    printf(" %d", !!feof(f));
    printf(" %c", fgetc(f));
    printf(" %d\n", fclose(f));
    f = fmemopen(m, sizeof m, "r+");
    fputs("ONE", f);
    fflush(f);
    printf("%c", fgetc(f));
    fseek(f, 8, SEEK_SET);
    fputs("3", f);
    printf(" %d %s", fclose(f), m);
    f = fmemopen(m, sizeof m, "a");
    fseek(f, 0, SEEK_SET);
    fputs("!", f);
    printf(" %d %s", fclose(f), m);
    // "r+" has all of the buffer, not only the text in it; what isn't written stays.
    char all[8] = {'a', 'b', 0, 'c', 'd', 'e', 'f', 'g'};
    f = fmemopen(all, sizeof all, "r+");
    fseek(f, 0, SEEK_END);
    printf(" %ld", ftell(f));
    rewind(f);
    printf(" %d", (int)fread(got, 1, sizeof all, f));
    rewind(f);
    fputs("XYZ", f);
    printf(" %d %.8s", fclose(f), all);
    f = fmemopen(all, sizeof all, "r");
    printf(" %d", fputc('x', f));
    printf(" %d", !!ferror(f));
    printf(" %d", fclose(f));
    printf("\n");
}

static int size_of(const char *name) {
    struct stat st;
    return stat(name, &st) ? -1 : (int)st.st_size;
}

// What is written when, by the buffer's kind; a size of 0 leaves it to the library.
static void buffers(void) {
    static const int kinds[] = {_IOFBF, _IOLBF, _IONBF};
    for (int i = 0; i < 3; i++) {
        FILE *f = fopen("buffered", "w");
        printf("%d", setvbuf(f, NULL, kinds[i], 0));
        fputs("ab", f);
        printf(" %d", size_of("buffered"));
        fputs("c\n", f);
        printf(" %d", size_of("buffered"));
        fputs("d", f);
        printf(" %d,", size_of("buffered"));
        fclose(f);
        printf(" %d; ", size_of("buffered"));
    }
    FILE *f = fopen("buffered", "w");
    printf("%d", fputc(-1, f));
    printf(" %d", fputc(0x141, f));
    fclose(f);
    int fd = open("buffered", O_RDONLY);
    printf(" %d", dprintf(fd, "no"));
    errno = 0;
    printf(" %d", dprintf(-1, "no"));
    printf(" %d", errno == EBADF);
    printf(" %d\n", dprintf(fd, "%300d", 1));
    close(fd);
    unlink("buffered");
}

static void last(void) { printf("at the end\n"); }

static void counted(void) {
    static int n;
    if (++n == 31)
        printf("31 more\n");
}

int main(int argc, char **argv) {
    printing();
    precisions();
    floats();
    numbers();
    strings();
    by_address();
    memory();
    files();
    streams();
    in_memory();
    moved_in_memory();
    buffers();
    struct timeval a, b;
    struct timespec w = {0, 20000000};
    int bad = gettimeofday(&a, NULL) | nanosleep(&w, NULL) | gettimeofday(&b, NULL);
    long took = (long)(b.tv_sec - a.tv_sec) * 1000000 + (b.tv_usec - a.tv_usec);
    printf("%d %d %d\n", bad, took >= 20000 && took < 2000000, (int)(time(NULL) - a.tv_sec) < 5);
    printf("%s %d %s\n", getenv("USER") ? "user" : "-", getenv("NOTHERE") == NULL, argc > 1 ? argv[1] : "-");
    setenv("NEW", "1", 1);
    printf("%s\n", getenv("NEW"));
    int users = 0;
    for (char **e = environ; *e; e++)
        users += !strncmp(*e, "USER=", 5);
    printf("environ %d\n", users);
    atexit(last);
    int taken = 0;
    for (int i = 0; i < 31; i++)
        taken += !atexit(counted);
    printf("%d\n", taken);
    return 3;
}
