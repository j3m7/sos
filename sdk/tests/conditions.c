/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Julio Martinez
 *
 * `a && b` and `a || b` with values of 64 bits, at each place where a condition stands: what the compiler knows of a value
 * while it compiles must not change which way it goes. flags.sh compares with what the PC's compiler makes of it.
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

int main(void) {
    SHOW(zero_zero);
    SHOW(zero_one);
    SHOW(one_zero);
    SHOW(one_one);
    SHOW(one_high);
    SHOW(zero_high);
    printf("constant %u\n", of_constant());
    return 0;
}
