/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Julio Martinez
 *
 * `bool` is C's: a conversion gives 0 or 1, by whether the value compares unequal to 0 (C23 6.3.1.2). Each way a value
 * comes into a bool, with values whose low byte is 0; what the PC's compiler makes of it is right (bool.sh).
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define FAR __attribute__((noinline))

struct flags {
    char before;
    bool a;
    bool list[3];
    bool bit : 1;
    bool other : 1;
    unsigned three : 3;
    bool last;
};
union look {
    bool b;
    unsigned char byte;
};

static bool global = 0x100;
static bool of_float = 0.5;
static bool of_address = &global;
static bool table[] = {256, 0, -1, 0x80000000u, 0x100000000LL, 0.25f};
static struct flags fixed = {1, 0x200, {0, 0x300, 2}, 0x10, 0, 5, 0x400};

FAR static bool of_int(int v) { return v; }
FAR static bool of_masked(unsigned v) { return v & 1u << 26; }
FAR static bool of_long_long(long long v) { return v; }
FAR static bool of_f(float v) { return v; }
FAR static bool of_d(double v) { return v; }
FAR static bool of_pointer(const void *p) { return p; }
FAR static bool of_function(void (*f)(void)) { return f; }
FAR static int taken(bool a, bool b, int between, bool c, bool d, bool on_stack, bool also) {
    return a | b << 1 | c << 2 | d << 3 | on_stack << 4 | also << 5 | between << 8;
}
FAR static int counted(int n, ...) {
    va_list ap;
    int sum = 0;
    va_start(ap, n);
    while (n--)
        sum = sum * 10 + va_arg(ap, int);
    va_end(ap);
    return sum;
}
FAR static struct flags made(int v) {
    struct flags f = {.a = v, .list = {v, v >> 8, !v}, .bit = v, .other = !v, .three = v, .last = v & 0x100};
    return f;
}
FAR static void put(bool *to, int v) { *to = v; }
static void nothing(void) {}

static void show(const char *what, struct flags f) {
    printf("%s %d %d%d%d %d %d %d %d\n", what, f.a, f.list[0], f.list[1], f.list[2], f.bit, f.other, f.three, f.last);
}

int main(void) {
    static const int ints[] = {0, 1, 2, -1, 0x100, 0xff00, 0x10000, 0x1000000, INT32_MIN, 255, 128};
    printf("size %zu %zu %zu\n", sizeof(bool), sizeof(struct flags), sizeof table);
    printf("kind %d %d\n", _Generic((bool)1, _Bool: 1, default: 0), _Generic(+(bool)1, int: 1, default: 0));
    printf("static %d %d %d", global, of_float, of_address);
    for (unsigned i = 0; i < sizeof table; i++)
        printf(" %d", table[i]);
    printf("\n");
    show("fixed", fixed);
    for (unsigned i = 0; i < sizeof ints / sizeof *ints; i++) {
        volatile int v = ints[i];
        bool local = v, both = v && of_int(v), either = v || !of_int(v), chosen = v ? v : 0;
        bool stored;
        put(&stored, v);
        long long wide = v * 0x100000000LL;
        printf("%d: %d%d%d%d%d %d%d %d%d%d %d%d %d%d%d%d\n", v, local, both, either, chosen, stored, of_int(v), (bool)v, of_long_long(v),
               of_long_long(wide), (bool)wide, of_masked(v), of_masked((unsigned)v << 2), local == true, local == !!v, !local, ~local);
        printf(" %x %x\n", taken(v, !v, 7, v & 0x100, v & 1, v, v >> 8), taken(!v, v, 0, v, 0, wide, v == 0));
        show(" made", made(v));
        struct flags f;
        memset(&f, 0, sizeof f);
        f.bit = v;
        f.last = f.other = v & 0xff00;
        f.list[v & 1] = v;
        f.a |= v;
        show(" set", f);
        bool b = false;
        b |= v;
        printf(" %d", b);
        b &= v;
        printf(" %d", b);
        b ^= v;
        printf(" %d", b);
        b += v;
        printf(" %d", b);
        b -= v / 2;
        printf(" %d", b);
        b = !b;
        printf(" %d", b);
        b = b * 512;
        printf(" %d\n", b);
    }
    bool n = 0;
    int before = n++, middle = n++, last = n;
    ++n;
    printf("up %d %d %d %d\n", before, middle, last, n);
    before = n--;
    middle = n--;
    last = n;
    --n;
    printf("down %d %d %d %d\n", before, middle, last, n);
    static const float floats[] = {0.0f, -0.0f, 0.5f, 1e-40f, -256.0f, 1e30f, __builtin_nanf("")};
    for (unsigned i = 0; i < sizeof floats / sizeof *floats; i++) {
        volatile float f = floats[i];
        volatile double d = f / 3;
        bool a = f, b = d;
        printf("float %d%d%d%d%d\n", a, b, of_f(f), of_d(d), (bool)(f * 2));
    }
    volatile double tiny = 1e-300, wide = 4294967296.0;
    printf("double %d %d %d %d\n", of_d(tiny), (bool)tiny, of_d(wide), (bool)wide);
    static _Alignas(256) char aligned[512];
    char *volatile p = aligned, *volatile none = NULL;
    bool a = p, b = p + 256, c = none;
    printf("pointer %d %d %d %d%d%d %d%d\n", a, b, c, of_pointer(p), of_pointer(p + 256), of_pointer(none), of_function(nothing), of_function(0));
    printf("variable %d\n", counted(4, (bool)0x100, (bool)p, (bool)0, (bool)0.5));
    union look u = {.b = 0x700};
    printf("byte %d", u.byte);
    volatile bool v = 0x100;
    static volatile int counter;
    v = counter++ + 0x100;
    printf(" %d %d", v, counter);
    int given = (v = 0x200);
    printf(" %d %d\n", given, v);
    int seen[2] = {10, 20};
    printf("index %d %d\n", seen[(bool)p], seen[(bool)none]);
    switch ((bool)(counter << 9)) {
    case true: printf("switch true\n"); break;
    case false: printf("switch false\n"); break;
    }
    unsigned long long shifted = (unsigned long long)(bool)0x100 << 40;
    printf("shift %llx %u\n", shifted, (bool)p + 1u);
    return 0;
}
