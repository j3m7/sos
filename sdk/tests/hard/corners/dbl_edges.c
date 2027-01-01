// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
typedef long long ll; typedef unsigned long long ull; typedef unsigned u;
static u h = 1; static void T(u x) { h = h * 31u + x; } static void T2(ull x) { T((u)x); T((u)(x >> 32)); }
#define NI __attribute__((noinline))
#define SHOW(s) do { printf("%s %u\n", s, h); h = 1; } while (0)
#include <math.h>
static ull B(double d) { ull x; memcpy(&x, &d, 8); return d != d ? 0x7ff8000000000000ull : x; } static double D(ull x) { double d; memcpy(&d, &x, 8); return d; }
static const ull V[] = { 0, 1, 2, 0xfffffffffffffull, 0x10000000000000ull, 0x10000000000001ull, 0x1fffffffffffffull, 0x20000000000000ull, 0x3ca0000000000000ull, 0x3ca0000000000001ull, 0x3cb0000000000000ull, 0x3fdfffffffffffffull, 0x3fe0000000000000ull, 0x3fe5555555555555ull,
 0x3fefffffffffffffull, 0x3ff0000000000000ull, 0x3ff0000000000001ull, 0x3ff8000000000000ull, 0x3fffffffffffffffull, 0x4000000000000000ull, 0x4008000000000000ull, 0x4024000000000000ull, 0x41dfffffffc00000ull, 0x41e0000000000000ull, 0x41efffffffe00000ull, 0x4330000000000000ull, 0x4340000000000000ull,
 0x4340000000000001ull, 0x43e0000000000000ull, 0x5fe1234567890abcull, 0x7fd0000000000000ull, 0x7fe0000000000000ull, 0x7fefffffffffffffull, 0x7ff0000000000000ull, 0x7ff8000000000000ull, 0x1e50000000000000ull, 0x1e5fffffffffffffull, 0x0008000000000000ull };
#define N (int)(sizeof V / sizeof *V)
NI static double add(double a, double b) { return a + b; } NI static double sub(double a, double b) { return a - b; } NI static double mul(double a, double b) { return a * b; } NI static double dv(double a, double b) { return a / b; }
NI static int cmp(double a, double b) { return (a < b) | (a <= b) << 1 | (a > b) << 2 | (a >= b) << 3 | (a == b) << 4 | (a != b) << 5 | (!(a < b)) << 6 | (a && b) << 7; }
int main(void) { int i, j, k;
 for (k = 0; k < 4; k++) { for (i = 0; i < 2 * N; i++) for (j = 0; j < 2 * N; j++) { double a = D(V[i >> 1] | (ull)(i & 1) << 63), b = D(V[j >> 1] | (ull)(j & 1) << 63); T2(B(k == 0 ? add(a, b) : k == 1 ? sub(a, b) : k == 2 ? mul(a, b) : dv(a, b))); } SHOW(k == 0 ? "add" : k == 1 ? "sub" : k == 2 ? "mul" : "div"); }
 for (i = 0; i < 2 * N; i++) for (j = 0; j < 2 * N; j++) T(cmp(D(V[i >> 1] | (ull)(i & 1) << 63), D(V[j >> 1] | (ull)(j & 1) << 63))); SHOW("compare");
 for (i = 0; i < N; i++) { double a = D(V[i]); T2(B(sqrt(a))); T2(B(-a)); T2(B(fabs(-a))); float f = (float)a; u w; memcpy(&w, &f, 4); T(f != f ? 1 : w); if (a < 2147483647.0) { T((int)a); T((int)-a); T2((ll)a); } if (a < 4294967295.0) T((u)a); if (a < 9e18) { T2((ll)a); T2((ll)-a); T2((ull)a); } } SHOW("convert, sqrt");
 { ull x = 88172645463325252ull; double s = 1; for (i = 0; i < 6000; i++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; double a = D(x), b = D((x * 2685821657736338717ull & 0x800fffffffffffffull) | (((x >> 52 & 0x7ff) + (i % 120) - 60) & 0x7ff) << 52); T2(B(a + b)); T2(B(a - b)); T2(B(a * b)); T2(B(a / b)); T2(B(sqrt(fabs(a)))); T(cmp(a, b)); s = s * 1.0000001 + 1.0 / (i + 1); } T2(B(s)); } SHOW("random"); return 0; }
