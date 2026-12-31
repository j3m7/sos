// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// names: functions of the program's own that have a library function's name. tests/names.sh compiles this:
// static here (HOW=1), global here (HOW=2), global in another file (HOW=3 calls them, HOW=4 has them), and declared as
// the library's are, with the functions after their calls or by an alias (HOW=5). HOW=6: variables with such names,
// which point to functions.
// Each must run, once per call, whatever the library's one would have done. Only printf() is the library's, and what that
// calls itself can't be the program's too: C keeps those names for the library. So the global ones leave out four.

int printf(const char *fmt, ...);
extern int ran;

#if HOW < 5

#define NAMES(X) X(strlen) X(strcmp) X(strncmp) X(strcpy) X(strncpy) X(stpcpy) X(stpncpy) X(strcat) X(strncat) \
    X(strchr) X(strrchr) X(strstr) X(strpbrk) X(strcspn) X(strspn) X(memcmp) X(memmove) PRINTFS(X) \
    X(bcopy) X(mempcpy) X(index) X(rindex) X(isdigit) X(toupper) X(labs) X(bcmp) X(isnan) \
    X(puts) X(putchar) X(fputs)

#if HOW == 1
#define PRINTFS(X) X(strnlen) X(memchr) X(memcpy) X(memset)
#define SORT static __attribute__((noinline))
#else
#define PRINTFS(X)
#define SORT __attribute__((noinline))
#endif

#if HOW == 3
#define OWN(name) int name(int a, int b, int c);
#else
#define OWN(name) SORT int name(int a, int b, int c) { ran++; return a * 100 + b * 10 + c; }
#endif
NAMES(OWN)
#if HOW != 3
SORT int abs(int a) { ran++; return a + 1000; }
#else
int abs(int a);
#endif

#if HOW != 4
int ran;

#define CALL(name) { \
        int before = ran, sum = 0; \
        name(1, 2, 3);                      /* its result unused */ \
        for (int i = 0; i < 3; i++) \
            sum += name(x, 2, 3);           /* the same each time */ \
        sum += name(x, 0, 1) - name(x, 0, 1); \
        sum += name(x, 1, 1) == name(x, 1, 1); \
        printf(#name " %d, ran %d\n", sum, ran - before); \
    }

int main(void) {
    volatile int seen = 4;
    int x = seen;
    NAMES(CALL)
    int texts = ran;                        // a printf() isn't made a call of our puts() or putchar()
    printf("a line\n");
    printf("%s\n", "another");
    printf("%c", 'c');
    printf("\n");
    printf("ran %d\n", ran - texts);
#if HOW != 3                                // with the library's declaration, in another file, it may be the library's
    int before = ran;
    printf("abs %d", abs(-x));
    printf(", ran %d\n", ran - before);
#endif
    return 0;
}
#endif

#elif HOW == 6
typedef __SIZE_TYPE__ size_t;
__attribute__((noinline)) static size_t length(const char *s) { return 100 + s[0]; }
__attribute__((noinline)) static int order(const char *a, const char *b) { return a[0] - b[0] + 56; }
__attribute__((noinline)) static double half(double a) { return a / 2; }
__attribute__((noinline)) static int same(int a) { return a; }
static size_t (*strlen)(const char *) = length;
int (*strcmp)(const char *, const char *) = order;
static double (*sqrt)(double) = half;

__attribute__((noinline)) static int given(int (*abs)(int)) { return abs(-3); }

int main(void) {
    size_t (*strnlen)(const char *) = length;
    printf("%d %d %g %d", (int)strlen("abc"), strcmp("a", "b"), sqrt(16), given(same));
    printf(" %d\n", (int)strnlen("abc"));
    return 0;
}

#else                                       // HOW == 5
typedef __SIZE_TYPE__ size_t;
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
void *memmove(void *to, const void *from, size_t n);
int abs(int a);
int ran;

__attribute__((noinline)) size_t two(const char *s, const char *t) { ran++; return (size_t)t[0] + (s[0] == 'a'); }
size_t strcspn(const char *s, const char *t) __attribute__((alias("two")));

int main(void) {
    int puts = 3;                           // not what a printf() calls either
    char to[4] = "";
    printf("%d %d", (int)strlen("abc"), strcmp("a", "b"));
    printf(" %d", (int)strcspn("abc", "("));
    memmove(to, "xyz", 4);
    printf(" %s %d", to, abs(-puts));
    printf("\n");
    printf("a line\n");
    printf("ran %d\n", ran);
    return 0;
}

__attribute__((noinline)) size_t strlen(const char *s) { ran++; return 77u + (s[0] == 'a'); }
__attribute__((noinline)) int strcmp(const char *a, const char *b) { ran++; return a[0] * b[0]; }
__attribute__((noinline)) int abs(int a) { ran++; return a + 1000; }
__attribute__((noinline)) void *memmove(void *to, const void *from, size_t n) {
    ran++;
    for (size_t i = 0; i < n; i++)
        ((char *)to)[i] = i + 1 < n ? (char)(((const char *)from)[i] - 1) : '\0';
    return to;
}
#endif
