// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The functions of <string.h>, <strings.h>, <ctype.h> and <stdlib.h> without system calls, at their edges: every
// alignment, every short length, overlapping, empty, long, and lengths without an end. A line for each function with a
// sum of all it returned and wrote, bytes around it included. The PC's library and ours must print the same. A
// comparison counts by its sign, a class of characters by zero or not: C promises no more.

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define LONG 70000
static unsigned char a[LONG + 64], b[LONG + 64], was[LONG + 64];
static uint32_t sum;
static unsigned cases;

static void add(uint32_t v) { sum = (sum ^ v) * 16777619u; sum ^= sum >> 13; cases++; }
static void add_bytes(const void *p, size_t n) { const unsigned char *s = p; uint32_t h = 1; while (n--) h = h * 31 + *s++; add(h); }
static void add_place(const void *p, const void *from) { add(p ? (uint32_t)((const char *)p - (const char *)from) : 0xffffffffu); }
static void add_sign(int v) { add(v > 0 ? 1 : v < 0 ? 2 : 0); }
static uint32_t state = 1;
static void said(const char *name) { printf("%s: %u cases, %08x\n", name, cases, (unsigned)sum); sum = 0; cases = 0; state = 1; }  // each line on its own

static uint32_t any(void) { state ^= state << 13; state ^= state >> 17; state ^= state << 5; return state; }
static void fill(unsigned char *p, size_t n) { while (n--) *p++ = (unsigned char)any(); }
// A string of n bytes at p, of few different ones, 0x80 and more among them.
static char *text(unsigned char *p, size_t n) {
    static const char of[] = "abAB\x80\xff\x01z";
    for (size_t i = 0; i < n; i++) p[i] = (unsigned char)of[any() & 7];
    p[n] = 0;
    return (char *)p;
}
static const size_t longs[] = { 255, 256, 257, 1023, 4095, 4096, 4097, 65535, 65536, LONG };
#define LONGS (sizeof longs / sizeof longs[0])
#define SHORT 70

// Each length up to SHORT with each pair of alignments, then the long ones with some; those of 64 KB with four, as they take the most time.
#define EACH(n, x, y) \
    for (size_t i_ = 0, n = 0; i_ < SHORT + LONGS; i_++) \
        for (unsigned x = (n = i_ < SHORT ? i_ : longs[i_ - SHORT], 0); x < 8; x += n > 5000 ? 5 : 1) \
            for (unsigned y = 0; y < 8; y += i_ < SHORT ? 1 : n > 5000 ? 5 : 3)

static const char *const sets[] = { "", "a", "ab", "abAB", "\x80\xff", "abAB\x80\xff\x01z", "zq", "\x01" };

// strchr() and the like take an int and look for its lowest byte: some of these are beyond a byte, or negative.
static const int letter[] = { 'a', 'b' + 256, -1, -128, 0, 'q', 'z' - 512, 256 };

static void copies(void) {
    fill(b, sizeof b);
    EACH(n, x, y) { memset(a, 7, n + 32); add_place(memcpy(a + 8 + x, b + y, n), a); add_bytes(a, n + 32); }
    said("memcpy");
    EACH(n, x, y) { memset(a, 7, n + 32); add_place(mempcpy(a + 8 + x, b + y, n), a); add_bytes(a, n + 32); }
    said("mempcpy");
    EACH(n, x, y) { memset(a, 7, n + 32); add_place(memset(a + 8 + x, (int)y * 37 - 5, n), a); add_bytes(a, n + 32); }
    said("memset");
    EACH(n, x, y) { memset(a, 7, n + 32); explicit_bzero(a + 8 + x, n); add_bytes(a, n + 32); }
    said("explicit_bzero");
    fill(was, sizeof was);
    for (int by = -40; by <= 40; by++)
        EACH(n, x, y) {
            if (y || (n > 300 && by % 8)) continue;
            size_t all = n + 100 < sizeof a ? n + 100 : sizeof a;
            if (48u + x + (by > 0 ? (unsigned)by : 0) + n > sizeof a) continue;
            for (size_t i = 0; i < all; i++) a[i] = was[i];
            add_place(memmove(a + 48 + x + by, a + 48 + x, n), a);
            add_bytes(a, all);
        }
    said("memmove");
    EACH(n, x, y) {
        fill(b, 80);
        int c = n && n < SHORT ? b[y + any() % n] : 300;
        if (n >= SHORT) { memset(b + y, 5, n); if (x & 1) b[y + n - 1 - x] = 44; }
        memset(a, 7, n + 32); add_place(memccpy(a + 8 + x, b + y, c, n), a); add_bytes(a, n + 32);
    }
    said("memccpy");
}

static void searches(void) {
    EACH(n, x, y) {
        fill(a, n + 16);
        int c = y < 6 && n ? a[x + any() % n] : (int)(any() & 0x3ff) - 256;
        add_place(memchr(a + x, c, n), a);
    }
    a[200] = 9; memset(a, 1, 200);
    for (int x = 0; x < 8; x++) add_place(memchr(a + x, 9, SIZE_MAX - 2 * LONG), a);     // it stops where it finds it
    said("memchr");
    EACH(n, x, y) { fill(a, n + 16); add_place(memrchr(a + x, y < 6 && n ? a[x + any() % n] : 0x141, n), a); }
    said("memrchr");
    EACH(n, x, y) {
        fill(a, n + 16); memcpy(b + y, a + x, n);
        add_sign(memcmp(a + x, b + y, n));
        if (n) { size_t at = any() % n; b[y + at] ^= (unsigned char)(1u << (any() & 7)); add_sign(memcmp(a + x, b + y, n)); }
    }
    said("memcmp");
    EACH(n, x, y) { text(a + x, n); a[x + n + 1] = 'q'; add(strlen((char *)a + x)); (void)y; }
    said("strlen");
    EACH(n, x, y) { text(a + x, n); add(strnlen((char *)a + x, y ? n + y - 4 : SIZE_MAX)); }
    for (unsigned n = 0; n < 9; n++) { memset(a, 'x', 32); add(strnlen((char *)a + n, n)); }
    said("strnlen");
    EACH(n, x, y) { char *s = text(a + x, n); a[x + n + 1] = 'q'; add_place(strchr(s, letter[y]), s); }
    said("strchr");
    EACH(n, x, y) { char *s = text(a + x, n); a[x + n + 1] = 'q'; add_place(strrchr(s, letter[y]), s); }
    said("strrchr");
    EACH(n, x, y) { char *s = text(a + x, n); a[x + n + 1] = 'q'; add_place(strchrnul(s, letter[y]), s); }
    said("strchrnul");
    EACH(n, x, y) { char *s = text(a + x, n); add(strspn(s, sets[y])); }
    said("strspn");
    EACH(n, x, y) { char *s = text(a + x, n); add(strcspn(s, sets[y])); }
    said("strcspn");
    EACH(n, x, y) { char *s = text(a + x, n); add_place(strpbrk(s, sets[y]), s); }
    said("strpbrk");
    // Needles taken from the text, some of them changed at the end, so near misses are many.
    EACH(n, x, y) {
        char *s = text(a + x, n), needle[600];
        for (int i = 0; i < 4; i++) {
            size_t from = n ? any() % n : 0, len = any() % (y == 7 ? 599 : 12);
            if (len > n - from) len = n - from;
            memcpy(needle, s + from, len); needle[len] = 0;
            if (i & 1 && len) needle[len - 1] = 'b';
            add_place(strstr(s, needle), s);
        }
    }
    memset(a, 'a', 3000); a[3000] = 0; a[2999] = 'b';       // the slow case of a simple search
    for (int n = 1; n < 400; n += 13) {
        char needle[401];
        memset(needle, 'a', (size_t)n); needle[n - 1] = 'b'; needle[n] = 0; add_place(strstr((char *)a, needle), a);
        needle[0] = 'b'; add_place(strstr((char *)a, needle), a);
    }
    said("strstr");
}

static void strings(void) {
    EACH(n, x, y) { memset(a, 7, n + 32); add_place(strcpy((char *)a + 8 + x, text(b + y, n)), a); add_bytes(a, n + 32); }
    said("strcpy");
    EACH(n, x, y) { memset(a, 7, n + 32); add_place(stpcpy((char *)a + 8 + x, text(b + y, n)), a); add_bytes(a, n + 32); }
    said("stpcpy");
    for (int which = 0; which < 5; which++) {
        EACH(n, x, y)
            for (int more = -9; more <= 9; more += 3) {
                size_t room = (int)n + more < 0 ? 0 : (size_t)((int)n + more);
                char *s = text(b + y, n), *d = (char *)a + 8 + x;
                memset(a, 7, n + 48);
                switch (which) {
                case 0: add_place(strncpy(d, s, room), a); break;
                case 1: add_place(stpncpy(d, s, room), a); break;
                case 2: text(a + 8 + x, y); add_place(strncat(d, s, more == 9 ? SIZE_MAX : room), a); break;
                case 3: add(strlcpy(d, s, room)); break;
                case 4: text(a + 8 + x, y); add(strlcat(d, s, room)); break;
                }
                add_bytes(a, n + 48);
            }
        said((const char *[]){ "strncpy", "stpncpy", "strncat", "strlcpy", "strlcat" }[which]);
    }
    EACH(n, x, y) { memset(a, 7, n + 48); text(a + 8 + x, x); add_place(strcat((char *)a + 8 + x, text(b + y, n)), a); add_bytes(a, n + 48); }
    said("strcat");
    for (int which = 0; which < 4; which++) {
        EACH(n, x, y) {
            char *s = text(a + x, n), *t = (char *)b + y;
            memcpy(t, s, n + 1);
            for (int i = 0; i < 4; i++) {
                size_t len = i == 3 ? SIZE_MAX : n ? any() % (n + 2) : (size_t)i;
                add_sign(which == 0 ? strcmp(s, t) : which == 1 ? strncmp(s, t, len) : which == 2 ? strcasecmp(s, t) : strncasecmp(s, t, len));
                if (!n) continue;
                size_t at = any() % n;
                t[at] ^= i ? 1 << (any() & 7) : 0x20;               // the other case, then any bit: an end among them
            }
        }
        said((const char *[]){ "strcmp", "strncmp", "strcasecmp", "strncasecmp" }[which]);
    }
    EACH(n, x, y) {
        char *s = text(a + x, n), *d = y & 1 ? strdup(s) : strndup(s, n > y ? n - y : n + y);
        if (!d) { add(12345); continue; }
        add_bytes(d, strlen(d) + 1); free(d);
    }
    said("strdup, strndup");
    EACH(n, x, y) {
        char *rest = NULL, *s = text(a + x, n);
        if (n > 300) continue;
        for (char *t = strtok_r(s, sets[y], &rest); t; t = strtok_r(NULL, sets[y], &rest)) { add_place(t, s); add(strlen(t)); }
        add_bytes(s, n + 1);
        s = text(a + x, n);
        for (char *t = strtok(s, sets[y]); t; t = strtok(NULL, sets[y])) add_place(t, s);
        add(strtok(NULL, "a") == NULL);
    }
    said("strtok");
}

static void characters(void) {
#define CLASS(f) do { int (*volatile p)(int) = f; for (int c = -1; c < 256; c++) { add(!!f(c)); add(!!p(c)); } said(#f); } while (0)
    CLASS(isalnum); CLASS(isalpha); CLASS(isascii); CLASS(isblank); CLASS(iscntrl); CLASS(isdigit); CLASS(isgraph);
    CLASS(islower); CLASS(isprint); CLASS(ispunct); CLASS(isspace); CLASS(isupper); CLASS(isxdigit);
#define CHANGE(f) do { int (*volatile p)(int) = f; for (int c = -1; c < 256; c++) { add((uint32_t)f(c)); add((uint32_t)p(c)); } said(#f); } while (0)
    CHANGE(tolower); CHANGE(toupper);
}

static size_t width;
static int by_bytes(const void *x, const void *y) { return memcmp(x, y, width); }
static int by_int(const void *x, const void *y) { int p = *(const int *)x, q = *(const int *)y; return (p > q) - (p < q); }
static int by_int_down(const void *x, const void *y, void *n) { ++*(unsigned *)n; return by_int(y, x); }

static void numbers(void) {
    static const int ints[] = { 0, 1, -1, 7, -7, INT_MAX, -INT_MAX };
    for (int i = 0; i < 7; i++) {
        add((uint32_t)abs(ints[i])); add((uint32_t)labs(ints[i]));
        long long v = llabs(ints[i] * 1294967311ll); add((uint32_t)v); add((uint32_t)(v >> 32));
    }
    said("abs, labs, llabs");
    static const char *const texts[] = { "", "0", "7", "-7", "+7", " \t\n\v\f\r42x", "2147483647", "-2147483648", "- 1", "+-1", "--1",
                                         "0x10", "010", "00000000000000000000012", "x", "9 9", "\xff" "1", ":1", "/1" };
    for (size_t i = 0; i < sizeof texts / sizeof texts[0]; i++) {
        long long v = atoll(texts[i]);
        add((uint32_t)atoi(texts[i])); add((uint32_t)atol(texts[i])); add((uint32_t)v); add((uint32_t)(v >> 32));
    }
    static const char *const big[] = { "9223372036854775807", "-9223372036854775808", "4294967296", "-1234567890123" };
    for (int i = 0; i < 4; i++) { long long v = atoll(big[i]); add((uint32_t)v); add((uint32_t)(v >> 32)); }
    said("atoi, atol, atoll");
    // Elements that are equal are the same bytes, so any right order is one and the same.
    static const size_t widths[] = { 1, 2, 3, 4, 5, 8, 12, 16, 31, 255, 256, 257, 600 };
    for (size_t w = 0; w < sizeof widths / sizeof widths[0]; w++)
        for (size_t n = 0; n < 40; n++)
            for (int how = 0; how < 4; how++) {
                width = widths[w];
                unsigned char *s = a + 8 + (width & 3 ? n & 3 : 0);
                memset(a, 7, n * width + 32);
                for (size_t i = 0; i < n * width; i++)
                    s[i] = how == 0 ? (unsigned char)any() : how == 1 ? (unsigned char)(i / width) : how == 2 ? (unsigned char)(n - i / width) : any() & 1;
                qsort(s, n, width, by_bytes);
                for (size_t i = 1; i < n; i++) if (memcmp(s + (i - 1) * width, s + i * width, width) > 0) { add(99); break; }
                add_bytes(a, n * width + 32);
            }
    static int many[5000];
    for (int how = 0; how < 3; how++) {
        for (int i = 0; i < 5000; i++) many[i] = how == 0 ? (int)any() : how == 1 ? i : (int)(any() % 9);
        qsort(many, 5000, sizeof many[0], by_int);
        add_bytes(many, sizeof many);
    }
    said("qsort");
    for (int n = 0; n < 300; n += 1 + n / 9) {
        unsigned calls = 0;
        for (int i = 0; i < n; i++) many[i] = (int)any();
        qsort_r(many, (size_t)n, sizeof many[0], by_int_down, &calls);
        add_bytes(many, (size_t)n * sizeof many[0]); add(n < 2 || calls >= (unsigned)n - 1);
    }
    said("qsort_r");
    for (int n = 0; n < 70; n++) {
        for (int i = 0; i < n; i++) many[i] = 2 * i;
        for (int key = -1; key <= 2 * n; key++) add_place(bsearch(&key, many, (size_t)n, sizeof many[0], by_int), many);
    }
    said("bsearch");
}

int main(void) {
    copies(); searches(); strings(); characters(); numbers();
    return 0;
}
