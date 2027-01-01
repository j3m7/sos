// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// printf(), scanf() and the streams of <stdio.h>, compared with the PC's library (tests/libc.sh). In the directory it is
// started in it makes "f" and takes it away again.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <float.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static uint32_t sum, seed = 1;
static void add(const char *s) { for (; *s; s++) sum = (sum ^ (unsigned char)*s) * 16777619u; sum = (sum ^ '|') * 16777619u; }
static void said(const char *what) { printf("%s: %08x\n", what, (unsigned)sum); sum = 0; }
static uint32_t any(void) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; }
static char out[1200];

// renameat2(): a name that is taken stays, and flags SOS has none of are refused on both.
static void no_replace(void) {
    FILE *f = fopen("f", "w");
    fclose(f);
    printf("%d", renameat2(AT_FDCWD, "f", AT_FDCWD, "f2", RENAME_NOREPLACE));
    f = fopen("f", "w");
    fputs("new", f);
    fclose(f);
    errno = 0;
    printf(" %d", renameat2(AT_FDCWD, "f", AT_FDCWD, "f2", RENAME_NOREPLACE));
    printf(" %d", errno == EEXIST);
    printf(" %d", renameat2(AT_FDCWD, "f", AT_FDCWD, "f2", 1u << 9));
    printf(" %d", errno == EINVAL);
    printf(" %d", renameat2(AT_FDCWD, "f", AT_FDCWD, "f2", 0));
    struct stat st;
    printf(" %d", stat("f2", &st));
    printf(" %d %d\n", (int)st.st_size, unlink("f2"));
}

static const char *const FLAGS[] = {"", "-", "0", "+", " ", "#", "-#", "0+", "0 ", "#0", "+-", "'"};
static const char *const WIDTHS[] = {"", "1", "7", "30", ".0", ".", ".1", ".5", "12.4", "3.12", "25.20"};
enum { NFLAGS = sizeof FLAGS / sizeof *FLAGS, NWIDTHS = sizeof WIDTHS / sizeof *WIDTHS };

static void whole_numbers(void) {
    static const long long V[] = {0, 1, -1, 42, -1234567, INT_MAX, INT_MIN, LLONG_MAX, LLONG_MIN, 0x80, 0xffff, 1000000000000};
    static const char *const KINDS[] = {"hhd", "hd", "d", "ld", "lld", "jd", "zd", "td", "hhu", "hu", "u", "llu", "x", "X", "llx", "llX", "o", "llo", "i"};
    for (size_t k = 0; k < sizeof KINDS / sizeof *KINDS; k++) {
        for (int f = 0; f < NFLAGS; f++)
            for (int w = 0; w < NWIDTHS; w++) {
                char how[24];
                snprintf(how, sizeof how, "%%%s%s%s", FLAGS[f], WIDTHS[w], KINDS[k]);
                int wide = strstr(KINDS[k], "ll") || KINDS[k][0] == 'j';
                for (size_t v = 0; v < sizeof V / sizeof *V; v++) {
                    int n = wide ? snprintf(out, sizeof out, how, V[v]) : KINDS[k][0] == 'l' ? snprintf(out, sizeof out, how, (long)(int)V[v])
                          : KINDS[k][0] == 'z' || KINDS[k][0] == 't' ? snprintf(out, sizeof out, how, (ssize_t)(int)V[v]) : snprintf(out, sizeof out, how, (int)V[v]);
                    add(out); sum += (unsigned)n;
                }
            }
        said(KINDS[k]);
    }
}

static void doubles(void) {
    static const double V[] = {0.0, -0.0, 1, -1.5, 0.1, 9.995, 0.5, 1.5, 2.5, 123456789.125, 1e23, 1e-7, 9.9999999, 1e300, DBL_MAX, DBL_MIN, 4.9e-324,
                               INFINITY, -INFINITY, 0x1.fffffffffffffp+0, 1024, 3.141592653589793};
    static const char *const KINDS[] = {"f", "F", "e", "E", "g", "G", "a", "A", "Lf", "Lg", "La"};
    for (size_t k = 0; k < sizeof KINDS / sizeof *KINDS; k++) {
        int is_long = KINDS[k][0] == 'L', hex = (KINDS[k][is_long] | 32) == 'a';
        if (is_long && hex) continue;                       // the PC's long double has other digits
        for (int f = 0; f < NFLAGS; f++)
            for (int w = 0; w < NWIDTHS; w++) {
                char how[24];
                snprintf(how, sizeof how, "%%%s%s%s", FLAGS[f], WIDTHS[w], KINDS[k]);
                for (size_t v = 0; v < sizeof V / sizeof *V; v++) {
                    if (hex && fpclassify(V[v]) == FP_SUBNORMAL) continue;      // written with another first digit, as C allows
                    int n = is_long ? snprintf(out, sizeof out, how, (long double)V[v]) : snprintf(out, sizeof out, how, V[v]);
                    add(out); sum += (unsigned)n;
                }
            }
        said(KINDS[k]);
    }
    for (int i = 0; i < 1500; i++) {                        // any bits at all, there and back
        uint64_t bits = (uint64_t)any() << 32 | any();
        double d, back;
        memcpy(&d, &bits, 8);
        if (d != d) continue;
        snprintf(out, sizeof out, "%.17g", d); add(out);
        back = strtod(out, NULL);
        if (memcmp(&back, &d, 8)) printf("%s came back as %.17g\n", out, back);
        snprintf(out, sizeof out, "%.*e %.3f", (int)(any() % 25), d, fmod(d, 1e9)); add(out);
    }
    said("any double");
    snprintf(out, sizeof out, "%.400f|%.60e|%#.0f|%.340g", 1e-300, 1.0 / 3, 3.0, DBL_MIN);
    add(out); said("long ones");
    printf("%f %F %5.1f|%-8f|%08f|%+f\n", INFINITY, -INFINITY, INFINITY, INFINITY, INFINITY, INFINITY);
    printf("%a %a %.2a %A %a %.0a\n", 1.0, -0.1, 1.999, 255.5, 0.0, 1.5);
}

static void texts(void) {
    int n1 = 0; long long n2 = 0; signed char n3 = 0;
    printf("[%s] [%.3s] [%10s] [%-10s] [%10.2s] [%.0s] [%c] [%5c] [%-5c] [%%]\n", "text", "text", "text", "text", "text", "text", 'c', 'c', 'c');
    printf("[%*d] [%-*d] [%*d] [%.*s] [%.*s] [%.*d]\n", 6, 42, 6, 42, -6, 42, 2, "text", -1, "text", 4, 42);
    printf("%2$s %1$s %2$.1s %1$5s|%3$*4$d|%3$-*4$d|\n", "one", "two", 7, 4);
    printf("four%n more%lln!%hhn\n", &n1, &n2, &n3);
    printf("%d %lld %d\n", n1, n2, n3);
    printf("%d", snprintf(NULL, 0, "%s %d", "how long", 12345));
    printf(" %d", snprintf(out, 5, "%s", "cut off"));
    printf(" [%s]\n", out);
    printf("%s %d\n", out, sprintf(out + 10, "%05d%c", 12, 0));
    char *made = NULL;
    printf("%d", asprintf(&made, "%s-%d", "made", 1));
    printf(" %s\n", made);
    free(made);
    static const char bad[] = "%";
    errno = 0;
    printf("%d\n", snprintf(out, sizeof out, bad, 1) < 0);
    memset(out, 'x', 1100); out[1100] = '\0';
    printf("%d\n", printf("%s\n", out));
}

static void scans(void) {
    int a, b, c, n; long long l; unsigned u; double d; float f; char s[40], t[40], ch[4]; short h; signed char hh; void *p; long double ld; char *made;
#define SCAN(in, how, ...) (a = b = c = n = -7, l = -7, u = 7, d = f = -7, ld = -7, h = -7, hh = -7, s[0] = t[0] = '\0', memset(ch, '.', 4), n = -7, r = sscanf(in, how, __VA_ARGS__))
    int r;
    SCAN("12 -34 0x1f", "%d%d%i", &a, &b, &c); printf("%d: %d %d %d\n", r, a, b, c);
    SCAN("077 08 0xg", "%i %i %x", &a, &b, &u); printf("%d: %d %d %u\n", r, a, b, u);
    SCAN("12345", "%2d%3d%d", &a, &b, &c); printf("%d: %d %d %d\n", r, a, b, c);
    SCAN("a=5, b=6", "a=%d, b=%d%n", &a, &b, &n); printf("%d: %d %d %d\n", r, a, b, n);
    SCAN("a=5; b=6", "a=%d, b=%d%n", &a, &b, &n); printf("%d: %d %d %d\n", r, a, b, n);
    SCAN("  word next", "%s%39s", s, t); printf("%d: %s|%s\n", r, s, t);
    SCAN("abc123", "%[a-z]%[^a-z]", s, t); printf("%d: %s|%s\n", r, s, t);
    SCAN("]-x^", "%[]-]%[x^]", s, t); printf("%d: %s|%s\n", r, s, t);
    SCAN("xyz", "%2c%c", ch, ch + 3); printf("%d: %.4s\n", r, ch);
    SCAN("1 2 3", "%*d %d %*s", &a); printf("%d: %d\n", r, a);
    SCAN("1.5e2 -.5 0x1p3", "%lf%f%Lf", &d, &f, &ld); printf("%d: %g %g %g\n", r, d, f, (double)ld);
    SCAN("inf nan(1) infinity", "%lf%f%Lf", &d, &f, &ld); printf("%d: %g %d %g\n", r, d, f != f, (double)ld);
    SCAN("1e", "%lf", &d); printf("%d: %g\n", r, d);
    SCAN("-9223372036854775808 4294967295", "%lld%u", &l, &u); printf("%d: %lld %u\n", r, l, u);
    SCAN("70000 300", "%hd%hhd", &h, &hh); printf("%d: %d %d\n", r, h, hh);
    SCAN("", "%d", &a); printf("%d\n", r);
    SCAN("x", "%d", &a); printf("%d\n", r);
    SCAN("   ", "%s", s); printf("%d\n", r);
    SCAN("50%", "%d%%%n", &a, &n); printf("%d: %d %d\n", r, a, n);
    SCAN("two one", "%2$s %1$s", s, t); printf("%d: %s|%s\n", r, s, t);
    SCAN("0x1234", "%p", &p); printf("%d: %d\n", r, p == (void *)0x1234);
    SCAN("made here", "%ms", &made); printf("%d: %s\n", r, made); free(made);
}

static void streams(void) {
    static const char *const MODES[] = {"r", "w", "a", "r+", "w+", "a+", "wx", "rb", "x"};
    for (int before = 0; before < 2; before++)
        for (size_t m = 0; m < sizeof MODES / sizeof *MODES; m++) {
            unlink("f");
            if (before) { FILE *f = fopen("f", "w"); fputs("before\n", f); fclose(f); }
            errno = 0;
            FILE *f = fopen("f", MODES[m]);
            printf("%s %d: ", MODES[m], before);
            if (!f) { printf("%d\n", errno); continue; }
            int w = fputs("new", f); printf("%d %d,", w >= 0, !!ferror(f)); clearerr(f);
            printf(" %d", fseek(f, 1, SEEK_SET)); printf(" %ld", ftell(f));
            int c = fgetc(f); printf(" %d %d %d,", c, !!feof(f), !!ferror(f));
            printf(" %d", fclose(f));
            f = fopen("f", "r"); size_t n = fread(out, 1, sizeof out - 1, f); out[n] = '\0'; fclose(f);
            for (char *p = out; *p; p++) if (*p == '\n') *p = '/';
            printf(" %s\n", out);
        }
    FILE *f = fopen("f", "w+");
    for (int i = 0; i < 3000; i++) fprintf(f, "%d,", i);
    printf("%ld", ftell(f)); printf(" %d", fseek(f, -20, SEEK_CUR)); printf(" %ld", ftell(f));
    fputs("XY", f); printf(" %ld", ftell(f)); fflush(f);
    fseek(f, -30, SEEK_END); printf(" [%s]\n", fgets(out, 40, f));
    rewind(f); for (int i = 0; i < 3; i++) printf("%d ", fgetc(f));
    printf("%d", ungetc('Z', f)); printf(" %ld", ftell(f)); printf(" %c", fgetc(f)); printf(" %ld\n", ftell(f));
    fseek(f, -7, SEEK_END); int rest = (int)fread(out, 1, 100, f); printf("%d %.*s %d\n", rest, rest, out, !!feof(f)); clearerr(f);
    fpos_t at; fseek(f, 5000, SEEK_SET); fgetpos(f, &at); int c1 = fgetc(f); fread(out, 1, 1100, f); fsetpos(f, &at); printf("%d %d\n", c1 == fgetc(f), !!feof(f));
    printf("%d", fseek(f, -1, SEEK_SET)); printf(" %d\n", errno == EINVAL);
    uint32_t all = 0; long bytes = 0; rewind(f);
    for (size_t want = 1, got; (got = fread(out, 1, want, f)) > 0; want = want * 3 % 1187 + 1) { bytes += (long)got; for (size_t i = 0; i < got; i++) all = all * 31 + (unsigned char)out[i]; }
    printf("%ld %08x %d", bytes, (unsigned)all, !!feof(f)); printf(" %d %d\n", fgetc(f), (int)fread(out, 10, 10, f));
    fclose(f);
    f = fopen("f", "w"); fputs("one\n\nthree\0four\nlast", f); fwrite("a\0b\nend", 1, 7, f); fclose(f);
    f = fopen("f", "r"); char *line = NULL; size_t room = 0; ssize_t n;
    while ((n = getline(&line, &room, f)) >= 0) printf("%d:%d ", (int)n, (int)strlen(line));
    printf("%d\n", !!feof(f)); rewind(f);
    while ((n = getdelim(&line, &room, 'e', f)) >= 0) printf("%d ", (int)n);
    free(line); rewind(f); while (fgets(out, 4, f)) printf("%d ", (int)strlen(out));
    printf("\n"); fclose(f);
    f = fopen("f", "r+"); setvbuf(f, NULL, _IONBF, 0); fgetc(f); fseek(f, 0, SEEK_CUR); fputc('N', f); fflush(f); rewind(f); printf("%s", fgets(out, 20, f)); fclose(f);
    f = fopen("f", "w"); static char own[16]; setvbuf(f, own, _IOFBF, sizeof own); for (int i = 0; i < 40; i++) fprintf(f, "%d ", i); printf("%ld", ftell(f)); fclose(f);
    f = fopen("f", "r"); int x, many = 0; while (fscanf(f, "%d", &x) == 1) many += x; printf(" %d %d\n", many, !!feof(f)); fclose(f);
    printf("%d", rename("f", "g")); printf(" %d", access("f", F_OK)); printf(" %d", remove("g")); printf(" %d %d\n", remove("g"), errno == ENOENT);
    char *mem = NULL; size_t size = 0; f = open_memstream(&mem, &size); fprintf(f, "%s %d", "in memory", 1); fflush(f); printf("%d %s", (int)size, mem);
    for (int i = 0; i < 500; i++) fputs("more ", f); fclose(f); printf(" %d %d\n", (int)size, (int)strlen(mem)); free(mem);
    f = fmemopen("a line\nand more", 15, "r"); printf("%s", fgets(out, 40, f)); printf("%s", fgets(out, 40, f)); printf(" %d\n", fgetc(f)); fclose(f);
    int fd = open("f", O_WRONLY | O_CREAT | O_TRUNC, 0644); dprintf(fd, "0123456789"); lseek(fd, 0, SEEK_SET);
    f = fdopen(fd, "a"); fputs("END", f); fflush(f); lseek(fd, 2, SEEK_SET); fputs("+", f); printf("%d ", !!(fcntl(fd, F_GETFL) & O_APPEND)); fclose(f);
    f = fopen("f", "r"); printf("%s ", fgets(out, 40, f)); f = freopen(NULL, "rb", f); if (f) rewind(f); printf("%d %s\n", !!f, f && fgets(out, 40, f) ? out : "-"); if (f) fclose(f);
    int fine = 0; for (int i = 0; i < 20; i++) { int a = open("g", O_RDWR | O_CREAT, 0644), d = dup(a); f = freopen("f", "r", fdopen(a, "r+")); fine += f && !fclose(f) && !close(d); if (!f) close(d); }
    printf("%d\n", fine);
    unlink("g");
    struct stat st; f = freopen("f", "r", stdin); printf("%d %d", !!f, fstat(0, &st)); printf(" %d %d", !!S_ISREG(st.st_mode), (int)st.st_size); fclose(stdin); printf(" %d\n", fstat(0, &st));
    // A stream's own file again, which is being written; and one that can't be opened then.
    f = fopen("own", "w"); fputs("one", f); f = freopen("own", "a", f); fputs(" two", f); f = freopen("own", "r+", f); printf("%s", f && fgets(out, 40, f) ? out : "-");
    f = freopen("own", "w", f); fputs("3", f); f = freopen("own", "r", f); printf(" %s", f && fgets(out, 40, f) ? out : "-"); f = freopen("own", "w", f); printf(" %d %d\n", !!f, f ? fclose(f) : -1);
    f = tmpfile(); printf("%d", f ? fileno(f) : -1); if (f) fclose(f); printf(" %d\n", close(0) < 0);      // 0 is free since fclose(stdin)
    unlink("own");
    unlink("f");
    f = tmpfile(); if (f) { fputs("tmp", f); rewind(f); printf("%s\n", fgets(out, 10, f)); fclose(f); } else printf("no tmpfile %d\n", errno);
    char name[L_tmpnam]; f = tmpnam(name) ? fopen(name, "wx") : NULL; printf("tmpnam %d", !!f); if (f) fclose(f); printf(" %d", remove(name)); f = tmpfile(); printf(" %d\n", !!f);   // this one is left open
    dprintf(1, "%s", ""); fflush(stdout); dprintf(1, "dprintf %d\n", 1);
}

int main(int argc, char **argv) {
    const char *part = argc > 1 ? argv[1] : "";
    if (!*part || !strcmp(part, "whole")) whole_numbers();
    if (!*part || !strcmp(part, "doubles")) doubles();
    if (!*part || !strcmp(part, "texts")) texts();
    if (!*part || !strcmp(part, "scans")) scans();
    if (!*part || !strcmp(part, "streams")) { streams(); no_replace(); }
    return 0;
}
