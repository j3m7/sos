// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// registers: functions with more values than there are registers, so that the compiler has to borrow one and put it back
// in the middle of an operation. tests/registers.sh compiles this at every level, and with a compiler that borrows
// every register it needs; the output has to be what the PC's compiler makes.

#include <stdio.h>

#define NOINLINE __attribute__((noinline))

typedef long long s64;
typedef unsigned long long u64;

static u64 h = 1;

static void mix(s64 v) {
    h = (h ^ (u64)v) * 1099511628211ULL;
}

static void show(const char *what) {
    printf("%s %08x%08x\n", what, (unsigned)(h >> 32), (unsigned)h);
    h = 1;
}

struct bytes { unsigned char b[10]; };
struct half { unsigned short v; };
struct mixed { short a; int b; float c; short d; double e; };
struct wide { u64 v[3]; };

// 64-bit parameters on the stack: both halves of each are loaded from there, with every register taken.
static NOINLINE struct bytes doubled(struct bytes a, s64 b, s64 c, unsigned short d, struct half e) {
    mix(a.b[9] * 2);
    mix(b * 2);
    mix(c * 2);
    mix(b + c);
    mix((s64)((u64)b << 9) ^ (c >> 5));
    mix(d * 2 + e.v);
    struct bytes q;
    for (int i = 0; i < 10; i++)
        q.b[i] = (unsigned char)(h >> i * 5);
    return q;
}

static NOINLINE struct bytes unrolled(struct bytes a, s64 b, s64 c, unsigned short d, struct half e) {
    (void)d; (void)e;                       // there to be passed
    mix(a.b[9] * 2);
    mix(b * 2);
    mix(c * 2);
    struct bytes q;
    q.b[0] = (unsigned char)(h >> 0) & 127;
    q.b[1] = (unsigned char)(h >> 5) & 127;
    q.b[2] = (unsigned char)(h >> 10) & 127;
    q.b[3] = (unsigned char)(h >> 15) & 127;
    q.b[4] = (unsigned char)(h >> 20) & 127;
    q.b[5] = (unsigned char)(h >> 25) & 127;
    q.b[6] = (unsigned char)(h >> 30) & 127;
    q.b[7] = (unsigned char)(h >> 35) & 127;
    q.b[8] = (unsigned char)(h >> 0) & 127;
    q.b[9] = (unsigned char)(h >> 5) & 127;
    return q;
}

// Arguments of every size on the stack, from the frame, from registers and through pointers.
static NOINLINE void taken(int a, s64 b, const s64 *c, struct wide d, char e, s64 f, double g, struct mixed i, int j, s64 k) {
    mix(a); mix(b); mix(*c); mix((s64)d.v[0]); mix((s64)d.v[2]); mix(e); mix(f); mix((s64)(g * 4)); mix(i.a); mix(i.b);
    mix((s64)i.c); mix(i.d); mix((s64)i.e); mix(j); mix(k);
}

static NOINLINE void passed(const s64 *p, const struct mixed *m, int n) {
    struct wide w = { { (u64)p[0], (u64)p[1], (u64)p[2] } };
    char small = (char)n;
    short shorts[3] = { (short)n, (short)(n * 3), (short)(n * 5) };
    for (int i = 0; i < 3; i++) {
        taken(n + i, p[i], &p[i + 1], w, small, p[2] - i, m->e + i, *m, shorts[i], p[3] - n);
        w.v[i] += (u64)p[3];
        small++;
        shorts[2] = (short)(shorts[2] - i);
        printf("%d %lld %lld %d %lld %.2f %lld %d %lld\n", i, p[i], p[3 - i], shorts[2], (s64)w.v[i], m->e, p[1] * n, small, p[2] / 7);
    }
}

// Products and quotients by a constant: a constant in a register beside an operand on the stack.
static NOINLINE void by_constant(const volatile s64 *v, int n) {
    for (int i = 0; i < n; i++) {
        s64 a = v[i];
        u64 u = (u64)v[i];
        int w = (int)v[i];
        unsigned q = (unsigned)v[i];
        mix(a / 86400); mix(a % 86400); mix((s64)(u % 86400)); mix((s64)(u * 86400)); mix((s64)w * 86400); mix((s64)((u64)q * q));
        mix(w / 1000000007); mix(q % 1000000007u); mix((s64)(u / 0x7fffffff)); mix((s64)((u64)((s64)w * w) * 0x7fffffff));
    }
}

// A switch, and calls through a pointer with arguments on the stack: what was borrowed is given back before the branch.
static NOINLINE int step(int x) {
    return x * 7 + 1;
}

static NOINLINE int chosen(int *to, const int *from, int a, int b, int c, int d, int e, int f) {
    int tag = from[0];
    int p = step(a), q = step(b), r = step(c), s = step(d), t = step(e), u = step(f), v = step(a + b), w = step(c + d);
    switch (tag) {
    case 0: to[0] = step(from[1]); to[1] = p; to[2] = 10; break;
    case 1: to[0] = step(from[2]); to[1] = q; to[2] = 21; break;
    case 2: to[0] = step(p); to[1] = r; to[2] = 32; break;
    case 3: to[0] = q - s; to[1] = step(s); to[2] = 43; break;
    case 4: to[0] = r * t; to[1] = t; to[2] = step(tag); break;
    case 5: to[0] = u ^ v; to[1] = step(v) - w; to[2] = 65; break;
    default: to[0] = 1; to[1] = tag; to[2] = 7; break;
    }
    return p + q * 2 + r * 3 + s * 4 + t * 5 + u * 6 + v * 7 + w * 8 + tag;
}

static NOINLINE int seven(int a, int b, int c, int d, int e, int f, int g) {
    return a + 2 * b + 3 * c + 5 * d + 7 * e + 11 * f + 13 * g;
}

static NOINLINE unsigned walk(const unsigned *table, unsigned n, const int *k, int (*call)(int, int, int, int, int, int, int)) {
    int a = k[0] * 3, b = k[1] ^ 0x1234, c = k[2] + 77, d = k[3] * 5, e = k[4] - 9, f = k[5] * 11, g = k[6] ^ 0xbeef;
    unsigned sum = 0;
    for (unsigned i = 0; i < n; i++) {
        sum = sum * 31 + table[i] * (i + 1) + ((unsigned)(a ^ (int)i) + ((unsigned)b & i) + ((unsigned)c | i) + (unsigned)(d - (int)i))
            + ((unsigned)(e + (int)i) ^ ((unsigned)f * i)) + ((unsigned)g >> (i & 7));
        if (table[i] % 3 == 1)
            sum += (unsigned)call((int)(sum & 0xffff), (int)i, a, b, c, d & 0xff, (int)(table[i] & 0xff));
    }
    return sum;
}

static NOINLINE void branches(void) {
    static const int k[] = { 9, -4, 1200, 77, 5, -31, 40 };
    unsigned table[24];
    for (int i = 0; i < 24; i++)
        table[i] = (unsigned)i * 40503U;
    for (int tag = -1; tag < 8; tag++) {
        int from[3] = { tag, 3, 5 }, to[3];
        mix(chosen(to, from, 1, 2, 3, 4, 5, 6));
        mix(to[0]); mix(to[1]); mix(to[2]);
    }
    show("chosen");
    mix(walk(table, 24, k, seven));
    show("called");
}

// A function in a function in a function: the outermost one's variables are reached over the frame between.
static NOINLINE int nested(int a, int b, int c) {
    int tag = a, x = b * 3, y = c ^ 21;
    int (*call)(int, int, int, int, int, int, int) = seven;
    int middle(int m) {
        int k = m + 2;
        int inner(int i) {
            int p = i * k, q = i + k, r = i - k, s = i ^ k, t = i | k, u = i & k, v = k * 5;
            switch (tag) {
            case 0: p += q; x++; break;
            case 1: p += r; y++; break;
            case 2: p += s * y; break;
            case 3: p += t - x; break;
            case 4: p += u + y; break;
            case 5: p += v * x; break;
            default: p = 0; break;
            }
            p += call(p, q, r, s, t, u, v);
            tag = (tag + 1) % 7;
            return p + q * 2 + r * 3 + s * 4 + t * 5 + u * 6 + v * 7;
        }
        return inner(k) + inner(m) * 3 + inner(m + k);
    }
    return middle(x) + middle(y) + tag * 1000 + x + y;
}

// Labels as values, with everything else in use, and complex numbers through a pointer.
static NOINLINE int jumped(const unsigned char *code, int a, int b, int c, int d, int e, int f, int g) {
    static const void *const to[] = { &&add, &&sub, &&mix, &&turn, &&end };
    int sum = 0;
    goto *to[*code++];
add: sum += a * 3 + b; a++; goto *to[*code++];
sub: sum -= c ^ d; d += e; goto *to[*code++];
mix: sum ^= e * f + g; b -= sum; goto *to[*code++];
turn: g += sum; f = a - b + c; goto *to[*code++];
end: return sum + a + 2 * b + 3 * c + 5 * d + 7 * e + 11 * f + 13 * g;
}

static NOINLINE void complex_ones(const _Complex double *p, const _Complex double *q, _Complex double *to, int n) {
    for (int i = 0; i < n; i++) {
        to[i] = p[i] * q[n - 1 - i] + p[n - 1 - i];
        to[i] -= q[i];
    }
}

static NOINLINE void more(void) {
    static const unsigned char code[] = { 0, 1, 2, 3, 2, 0, 0, 1, 3, 2, 1, 4 };
    static const double parts[] = { 1.5, 0, 2, 3, 0, -4.25, 0.5, -1, 7, 0, 2, 0.125 };
    _Complex double p[3], q[3], to[3];
    for (int i = 0; i < 3; i++) {
        __real__ p[i] = parts[i * 2]; __imag__ p[i] = parts[i * 2 + 1];
        __real__ q[i] = parts[i * 2 + 6]; __imag__ q[i] = parts[i * 2 + 7];
    }
    for (int i = 0; i < 7; i++)
        mix(nested(i, i + 4, i * 9));
    show("nested");
    mix(jumped(code, 1, 2, 3, 4, 5, 6, 7));
    show("jumped");
    complex_ones(p, q, to, 3);
    for (int i = 0; i < 3; i++) {
        mix((s64)(__real__ to[i] * 64));
        mix((s64)(__imag__ to[i] * 64));
    }
    show("complex");
}

// One register saved around inline assembly.
static NOINLINE int in_assembly(int x) {
    int y, z;
#ifdef __arm__
    __asm__ volatile("mov r4, %1\n\tmov %0, r4" : "=r"(y) : "r"(x) : "r4");
    __asm__ volatile("mov r8, %1\n\tmov %0, r8" : "=r"(z) : "r"(y + 1) : "r8");
#else
    y = x;
    z = y + 1;
#endif
    return y * 1000 + z;
}

int main(void) {
    static const volatile s64 values[] = { 0, 1, -1, 33, 0x7fffffff, 0x80000000LL, 0xffffffffLL, 0x100000000LL,
        0x123456789abcdefLL, -0x123456789abcdefLL, 0x7fffffffffffffffLL, 1000000007, -7 };
    static const s64 wide[] = { 0x1122334455667788LL, -5, 0x7000000080000001LL, 77 };
    static const struct mixed m = { -3, 70000, 2.5f, 12, 1234.5 };
    struct bytes b = { { 1, 2, 3, 4, 5, 6, 7, 8, 9, 40 } };
    struct half e = { 68 };
    struct bytes q = doubled(b, 77, 114, 31, e);
    show("doubled");
    q = doubled(q, -77, 0x123456789aLL, 31, e);
    mix(q.b[3]);
    show("doubled again");
    unrolled(b, 77, 114, 31, e);
    show("unrolled");
    passed(wide, &m, 21);
    show("passed");
    by_constant(values, (int)(sizeof values / sizeof values[0]));
    show("by constant");
    branches();
    more();
    printf("in assembly %d\n", in_assembly(99));
    return 0;
}
