/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Julio Martinez
 *
 * `a && b` and `a || b` with values of 64 bits, at each place where a condition stands: what the compiler knows of a value
 * while it compiles must not change which way it goes. And a branch that a computed goto comes to. flags.sh compares with
 * what the PC's compiler makes of it.
 */
#include <stdio.h>

typedef long long ll;
typedef unsigned long long ull;
struct both { int before; ll wide; };

static const ll constant = 1LL << 40;
volatile int unknown = 1;

/* One function for each kind of value of b, and in it each place. `v` is an int, `b` the value of 64 bits. */
#define PLACES(name, type, ...)                                                                                                    \
    __attribute__((noinline)) static unsigned name(void) {                                                                         \
        unsigned said = 0;                                                                                                         \
        int a[4] = {36, 27, 5, 11};                                                                                                \
        __VA_ARGS__;                                                                                                                   \
        if (v && (type)(b))                                                                                                        \
            a[0] = 77;                                                                                                             \
        if (v || (type)(b))                                                                                                        \
            a[1] = 78;                                                                                                             \
        if (!(v && (type)(b)))                                                                                                     \
            a[2] = 79;                                                                                                             \
        if (!(v || (type)(b)))                                                                                                     \
            a[3] = 80;                                                                                                             \
        said = a[0] + 3 * a[1] + 5 * a[2] + 7 * a[3];                                                                              \
        said = said * 31 + (v && (type)(b)) + 2 * (v || (type)(b)) + 4 * !(v && (type)(b));                                        \
        said = said * 31 + (v && (type)(b) ? 3 : 4) + ((type)(b) && v ? 5 : 9) + ((type)(b) || (type)(b) ? 1 : 2);                 \
        int turns = 0;                                                                                                             \
        while (v && (type)(b) && turns < 3)                                                                                        \
            turns++;                                                                                                               \
        for (int i = 0; i < 4 && (v || (type)(b)); i++)                                                                            \
            turns += 10;                                                                                                           \
        do                                                                                                                         \
            turns += 100;                                                                                                          \
        while (turns < 400 && (type)(b));                                                                                          \
        int kept = v && (type)(b), other = v || (type)(b);                                                                         \
        switch (v && (type)(b)) {                                                                                                  \
        case 0: turns += 1000; break;                                                                                              \
        default: turns += 2000;                                                                                                    \
        }                                                                                                                          \
        return said * 31 + turns + 7 * kept + 9 * other;                                                                           \
    }

#define VALUES(name, V, B)                                                                                                         \
    PLACES(name##_local, ll, int v = V; ll b = B)                                                                                  \
    PLACES(name##_cast, ll, int v = V; int b = (int)(B))                                                                           \
    PLACES(name##_unsigned, ull, int v = V; ull b = B)                                                                             \
    PLACES(name##_field, ll, int v = V; struct both s = {1, B}; ll b = s.wide)                                                     \
    PLACES(name##_element, ll, int v = V; ll many[3] = {4, B, 5}; ll b = many[1])                                                  \
    PLACES(name##_run_time, ll, int v = unknown ? V : 3; ll b = unknown ? B : 8)

VALUES(zero_zero, 0, 0)
VALUES(zero_one, 0, 1)
VALUES(one_zero, 1, 0)
VALUES(one_one, 1, 5)
VALUES(one_high, 1, 1LL << 40)
VALUES(zero_high, 0, -(1LL << 32))
PLACES(of_constant, ll, int v = 1; ll b = constant)

#define SHOW(name)                                                                                                                 \
    printf(#name " %u %u %u %u %u %u\n", name##_local(), name##_cast(), name##_unsigned(), name##_field(), name##_element(), name##_run_time())

__attribute__((noinline)) static int id(int a) { return a; }
__attribute__((noinline)) static unsigned label(int a, int b) {
    int x = id(b) > 5;
    void *to = &&there;
    if (a > 2)
        goto *to;                       // x is 0 then
    x = id(a) >= b;
there:
    if (x)
        return 100u + (unsigned)id(a);
    return 7;
}
__attribute__((noinline)) static unsigned labels(const unsigned char *code, int a, int b) {
    static void *const to[] = {&&less, &&add, &&end};
    unsigned said = 1;
    int x = a > b;
    goto *to[*code++];
less:
    said = said * 3 + (x ? 1 : 2);
    x = a < b + 1;
    goto *to[*code++];
add:
    a += 2;
    if (x)
        said += 5;
    x = a == b;
    goto *to[*code++];
end:
    return x ? said : said + 1000;
}

// Arithmetic between a comparison and what goes by it, beside a computed goto.
__attribute__((noinline)) static int distance(int way, int a, int b) {
    static void *const to[] = {&&up, &&down};
    int x;
    goto *to[way];
up:
    x = a < b ? b - a : a;
    return x;
down:
    x = a > b ? a - b : a + b;
    return x;
}

int main(void) {
    SHOW(zero_zero);
    SHOW(zero_one);
    SHOW(one_zero);
    SHOW(one_one);
    SHOW(one_high);
    SHOW(zero_high);
    printf("constant %u\n", of_constant());
    printf("labels %u %u %u", label(5, 2), label(2, 1), label(0, 1));
    for (int a = 0; a < 4; a++)
        printf(" %u %u", labels((const unsigned char *)"\1\0\1\0\0\2", a, 3), labels((const unsigned char *)"\0\1\1\2", a, 3));
    for (int way = 0; way < 2; way++)
        printf(" %d %d %d", distance(way, 1, 5), distance(way, 5, 1), distance(way, -3, -2));
    printf("\n");
    return 0;
}
