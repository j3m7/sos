// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
typedef long long ll; typedef unsigned long long ull; typedef unsigned u;
static u h = 1; static void T(u x) { h = h * 31u + x; } static void T2(ull x) { T((u)x); T((u)(x >> 32)); }
#define NI __attribute__((noinline))
#define SHOW(s) do { printf("%s %u\n", s, h); h = 1; } while (0)
#define G(n) char c##n; signed char sc##n = -n; short s##n; unsigned short us##n = n * 9; int i##n; unsigned char uc##n; ll l##n = n; float f##n = n; double d##n; _Bool b##n; static int *p##n = &i##n; static char pad##n[n * 13 % 97 + 1]; static short st##n; struct { char a; short b; int c; } z##n = { n, -n, n };
#define U(n) c##n += n; sc##n--; s##n = c##n * 300; us##n -= s##n; i##n = s##n ^ us##n; uc##n = i##n; l##n += i##n; f##n *= 1.5f; d##n += f##n; b##n = i##n & 1; (*p##n)++; pad##n[0]++; pad##n[sizeof pad##n - 1] += 3; st##n |= i##n; st##n >>= 1; z##n.b += z##n.a++; z##n.c = z##n.b-- * 7; i##n += b##n ? uc##n++ : --uc##n; l##n <<= 1;
#define H(n) T(c##n); T(sc##n); T(s##n); T(us##n); T(i##n); T(uc##n); T2(l##n); T((int)f##n); T((int)d##n); T(b##n); T(*p##n); T(pad##n[0]); T(pad##n[sizeof pad##n - 1]); T(st##n); T(z##n.a); T(z##n.b); T(z##n.c);
#define E8(X, a) X(a##0) X(a##1) X(a##2) X(a##3) X(a##4) X(a##5) X(a##6) X(a##7)
E8(G, 1) E8(G, 2) E8(G, 3) E8(G, 4) char huge[5000]; E8(G, 5) E8(G, 6) NI static void up(void) { E8(U, 1) E8(U, 2) E8(U, 3) } NI static void up2(void) { E8(U, 4) E8(U, 5) E8(U, 6) }
int main(void) { for (int k = 0; k < 12; k++) { up(); huge[k * 400] = k; up2(); E8(H, 1) E8(H, 2) E8(H, 3) E8(H, 4) E8(H, 5) E8(H, 6) T(huge[k * 400]); } SHOW("globals"); int *a = &i12, *b = &i63; *a = 5; *b += *a; T(i63 - i12); char *q = &c17; *q = 200; T(c17 > 0); { int i25 = 7; T(i25++); { extern int i25; i25 = 9; } T(i25); } T(i25); SHOW("addresses"); return 0; }
