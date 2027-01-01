// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
typedef long long ll; typedef unsigned long long ull; typedef unsigned u;
static u h = 1; static void T(u x) { h = h * 31u + x; } static void T2(ull x) { T((u)x); T((u)(x >> 32)); }
#define NI __attribute__((noinline))
#define SHOW(s) do { printf("%s %u\n", s, h); h = 1; } while (0)
#define O(X) X(0) X(1) X(2) X(4) X(31) X(32) X(62) X(63) X(64) X(124) X(127) X(128) X(252) X(255) X(256) X(257) X(508) X(511) X(512) X(1016) X(1020) X(1023) X(1024) X(1028) X(4092) X(4095) X(4096) X(4097) X(5000)
#define TY(t, n) NI static void r_##n(t *p, int i) { O(R) for (int k = 0; k < 4; k++) T2((ll)p[i + k * 300]); } NI static void w_##n(t *p, int i) { O(W) p[i]++; --p[-i]; p[i - 1] += p[i + 1]; p[i * 2 + 1] = p[i] = i; t *q = p + i; *q++ = 3; *--q += 2; q[-1] = *q; *(q + i) = q - p; }
#define R(n) T2((ll)p[n]); T2((ll)p[-n]); T2((ll)*(p + n + i));
#define W(n) p[n] = (n + i) % 100; p[-n] += 2; p[n + i] -= 1;
TY(char, c) TY(signed char, sc) TY(unsigned char, uc) TY(short, s) TY(unsigned short, us) TY(int, i) TY(u, u) TY(ll, l) TY(float, f) TY(double, d) TY(_Bool, b)
static ll mem[10400];
#define RUN(t, n) { memset(mem, 0, sizeof mem); t *p = (t *)mem + 5100; for (int k = -5050; k < 5150; k++) p[k] = k % 90; for (int k = 1; k < 9; k += 3) { w_##n(p, k); r_##n(p, k); } for (int k = -5050; k < 5150; k++) T2((ll)p[k]); SHOW(#t); }
int main(void) { RUN(char, c) RUN(signed char, sc) RUN(unsigned char, uc) RUN(short, s) RUN(unsigned short, us) RUN(int, i) RUN(u, u) RUN(ll, l) RUN(float, f) RUN(double, d) RUN(_Bool, b) int m[7][11][5]; for (int i = 0; i < 385; i++) m[i / 55][i / 5 % 11][i % 5] = i * i; for (int i = 0; i < 7; i++) for (int j = 0; j < 11; j++) T(m[i][j][(i + j) % 5] - m[6 - i][10 - j][i % 5]); SHOW("three dimensions"); return 0; }
