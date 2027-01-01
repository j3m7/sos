// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
typedef long long ll; typedef unsigned long long ull; typedef unsigned u;
static u h = 1; static void T(u x) { h = h * 31u + x; } static void T2(ull x) { T((u)x); T((u)(x >> 32)); }
#define NI __attribute__((noinline))
#define SHOW(s) do { printf("%s %u\n", s, h); h = 1; } while (0)
struct p { int a, b; }; struct q { char c[5]; }; struct r { double d; int i; };
NI static u f20(int a, int b, int c, int d, int e, int f, int g, int i, int j, int k, int l, int m, int n, int o, int p, int q, int r, int s, int t, int v) { int *w = &t; u x = a; x = x * 3 + b; x = x * 3 + c; x = x * 3 + d; x = x * 3 + e; x = x * 3 + f; x = x * 3 + g; x = x * 3 + i; x = x * 3 + j; x = x * 3 + k; x = x * 3 + l; x = x * 3 + m; x = x * 3 + n; x = x * 3 + o; x = x * 3 + p; x = x * 3 + q; x = x * 3 + r; x = x * 3 + s; x = x * 3 + *w; return x * 3 + v; }
NI static u mix(char a, ll b, short c, double d, float e, struct p f, unsigned char g, ll i, struct q j, int k, struct r l, float m, _Bool n, double o) { T(a); T2(b); T(c); T((int)(d * 8)); T((int)(e * 8)); T(f.a); T(f.b); T(g); T2(i); T(j.c[4]); T(k); T((int)(l.d * 4)); T(l.i); T((int)(m * 2)); T(n); T((int)(o * 16)); a++; b -= a; f.a += b; j.c[0] = f.a; l.d += j.c[0]; o *= 2; return a + (u)b + f.a + j.c[0] + (int)l.d + (int)o; }
NI static ll odd(int a, ll b, int c, ll d, int e, ll f, int g) { return a + b * 2 + c * 3 + d * 4 + e * 5 + f * 6 + g * 7; }
static int id(int x) { T(x); return x; }
int main(void) { u (*p20)(int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int) = f20; for (int i = -3; i < 4; i++) { T(f20(i, 2, 3, i * 4, 5, 6, 7, 8, i, 10, 11, 12, 13, 14, 15, i, 17, 18, 19, 20)); T(p20(1, i, i + 1, i + 2, i + 3, i + 4, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, i, i * i)); } SHOW("20");
 struct p a = { 4, -5 }; struct q b = { { 1, 2, 3, 4, 250 } }; struct r c = { 2.25, 9 }; for (int i = 0; i < 9; i++) { a.a = i; T(mix(i * 40, (ll)i << 33 | 7, -i, i * 1.5, i * 0.25f, a, i * 50, -i, b, i, c, i + 0.5f, i & 2, i / 8.0)); } SHOW("mixed");
 T2(odd(1, 1ll << 40, 3, -4, 5, 1ll << 50, 7)); T2(odd(f20(1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20), odd(1, 2, 3, 4, 5, 6, 7), id(3), odd(7, 6, 5, 4, 3, 2, 1), 9, f20(0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1), 2)); SHOW("nested"); return 0; }
