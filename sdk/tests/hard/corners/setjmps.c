// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
typedef long long ll; typedef unsigned long long ull; typedef unsigned u;
static u h = 1; static void T(u x) { h = h * 31u + x; } static void T2(ull x) { T((u)x); T((u)(x >> 32)); }
#define NI __attribute__((noinline))
#define SHOW(s) do { printf("%s %u\n", s, h); h = 1; } while (0)
#include <setjmp.h>
static jmp_buf J, K; static int depth; NI static void down(int n, int v) { char p[40]; memset(p, n, 40); depth++; if (!n) longjmp(J, v); down(n - 1, v + p[3]); T(p[7]); }
NI static int once(int a, int b) { int x = a * 3, y = b ^ 5; float f = a * 0.5f; double d = b * 0.25; ll l = (ll)a << 35; volatile int n = 0; int r = setjmp(J); n++; if (r < 200) down(5, r + 11); return x + y * 2 + (int)f + (int)d + (int)(l >> 33) + n * 100 + r; }
NI static int two(int a) { volatile int s = 0; if (!setjmp(K)) { s += 1; for (volatile int i = 0; ; i++) { int r = setjmp(J); if (r == 0) { s += 10; down(i & 3, 7); } else { s += r; if (i > 4) longjmp(K, 3); } } } return s + a; }
NI static int zero(void) { volatile int n = 0; int r = setjmp(J); if (n++ == 0) longjmp(J, 0); return r * 10 + n; }
static double fsum(double x, float y, int n) { volatile int i = 0; double k = x * 2; float m = y + 1; setjmp(J); if (i++ < n) down(1, 1); return k + m + i; }
int main(void) { for (int i = -2; i < 5; i++) T(once(i, i * 7)); SHOW("once"); T(two(5)); T(depth); SHOW("two"); T(zero()); printf("%.3f\n", fsum(1.5, 2.25f, 9)); SHOW("end"); return 0; }
