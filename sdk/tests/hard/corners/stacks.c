// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
typedef long long ll; typedef unsigned long long ull; typedef unsigned u;
static u h = 1; static void T(u x) { h = h * 31u + x; } static void T2(ull x) { T((u)x); T((u)(x >> 32)); }
#define NI __attribute__((noinline))
#define SHOW(s) do { printf("%s %u\n", s, h); h = 1; } while (0)
#define F(n) NI static int f##n(int a, int b) { int x = a; char p[n]; long long y = b; short q[3]; double d = a; memset(p, a, n); p[0] = b; p[n - 1] = a; q[a & 1] = b; y += p[0] + p[n - 1] + p[b % n]; d += p[n / 2]; return x + (int)y + q[a & 1] + (int)d; }
F(1) F(7) F(100) F(120) F(124) F(128) F(244) F(252) F(256) F(260) F(492) F(500) F(504) F(508) F(512) F(1000) F(1008) F(1012) F(1016) F(1020) F(1024) F(1028) F(4060) F(4076) F(4080) F(4084) F(4088) F(4092) F(4096) F(4100) F(8192) F(32768) F(65528) F(65536) F(65540) F(100000)
NI static u deep(int n, int a, ll b, double c) { int v[17]; for (int i = 0; i < 17; i++) v[i] = a * i + n; if (!n) return a + (u)b + (u)(int)c; u r = deep(n - 1, a + v[3], b * 3 + n, c + 0.5); for (int i = 0; i < 17; i++) r = r * 33 + v[i]; return r + (u)b + (int)c; }
NI static int far2(int i) { int a[3000], b[3000]; for (int k = 0; k < 3000; k++) a[k] = k * i, b[k] = k ^ i; int *p = &a[2999], *q = b; a[i & 7]++; b[2998]--; return p[-5] + q[1023] + q[1024] + a[i & 7] - b[2998]; }
int main(void) {
#define G(n) T(f##n(5, 9)); T(f##n(-3, 77));
G(1) G(7) G(100) G(120) G(124) G(128) G(244) G(252) G(256) G(260) G(492) G(500) G(504) G(508) G(512) SHOW("small"); G(1000) G(1008) G(1012) G(1016) G(1020) G(1024) G(1028) G(4060) G(4076) G(4080) G(4084) G(4088) G(4092) G(4096) G(4100) SHOW("middle"); G(8192) G(32768) G(65528) G(65536) G(65540) G(100000) SHOW("large");
 T(deep(300, 3, 5, 1.25)); SHOW("deep"); for (int i = -9; i < 9; i++) T(far2(i)); SHOW("two arrays"); return 0; }
