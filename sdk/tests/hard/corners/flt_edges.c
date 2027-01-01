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
static u B(float d) { u x; memcpy(&x, &d, 4); return d != d ? 0x7fc00000u : x; } static float D(u x) { float d; memcpy(&d, &x, 4); return d; }
static const u V[] = { 0, 1, 0x7fffff, 0x800000, 0x800001, 0x33800000, 0x33800001, 0x3effffff, 0x3f000000, 0x3f7fffff, 0x3f800000, 0x3f800001, 0x3fc00000, 0x40000000, 0x40490fdb, 0x4b000000, 0x4b800000, 0x4b800001, 0x4effffff, 0x4f000000, 0x4f800000, 0x5f000000, 0x7e800000, 0x7f7fffff, 0x7f800000, 0x7fc00000, 0x1fffffff };
#define N (int)(sizeof V / sizeof *V)
NI static float op(int k, float a, float b) { return k == 0 ? a + b : k == 1 ? a - b : k == 2 ? a * b : a / b; }
int main(void) { int i, j, k; for (k = 0; k < 4; k++) { for (i = 0; i < 2 * N; i++) for (j = 0; j < 2 * N; j++) T(B(op(k, D(V[i >> 1] | (u)(i & 1) << 31), D(V[j >> 1] | (u)(j & 1) << 31)))); printf("%d ", k); SHOW("op"); }
 for (i = 0; i < 2 * N; i++) for (j = 0; j < 2 * N; j++) { float a = D(V[i >> 1] | (u)(i & 1) << 31), b = D(V[j >> 1] | (u)(j & 1) << 31); T((a < b) | (a <= b) << 1 | (a > b) << 2 | (a >= b) << 3 | (a == b) << 4 | (a != b) << 5); } SHOW("compare");
 for (i = 0; i < N; i++) { float a = D(V[i]); double d = a; ull x; memcpy(&x, &d, 8); T2(d != d ? 1 : x); T(B(sqrtf(a))); if (a < 2147483000.0f) { T((int)a); T((int)-a); } if (a < 4294967000.0f) T((u)a); if (a < 9e18f) { T2((ll)-a); T2((ull)a); } }
 for (i = 0; i < 64; i++) { ull x = 1ull << i; for (j = -1; j < 2; j++) { ull y = x + j; double d = (double)y, e = (double)(ll)y; ull z; T(B((float)y)); T(B((float)(ll)y)); memcpy(&z, &d, 8); T2(z); memcpy(&z, &e, 8); T2(z); T(B((float)(int)y)); T(B((float)(u)y)); } } SHOW("convert"); return 0; }
