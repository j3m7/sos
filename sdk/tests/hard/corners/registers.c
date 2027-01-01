// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
typedef long long ll; typedef unsigned long long ull; typedef unsigned u;
static u h = 1; static void T(u x) { h = h * 31u + x; } static void T2(ull x) { T((u)x); T((u)(x >> 32)); }
#define NI __attribute__((noinline))
#define SHOW(s) do { printf("%s %u\n", s, h); h = 1; } while (0)
NI static int call(int a) { T(a); return a * 5 - 3; } NI static int many(int a, int b, int c, int d) { int e = a + b, f = b - c, g = c * d, i = d ^ a, j = e & f, k = g | i, l = j << 2, m = k >> 1, n = l - m, o = n * 3; for (int q = 0; q < 6; q++) { e += call(f); f ^= g; g -= i; i += j; j = k * q; k += l; l ^= m; m -= n; n += o; o = call(e) + a; a++, b--, c += b, d -= a; } return e + f * 2 + g * 3 + i * 4 + j * 5 + k * 6 + l * 7 + m * 8 + n * 9 + o * 10 + a + b + c + d; }
NI static int ptrs(const char *s, int *o) { int n = 0; const char *p = s; while (*p) { if (*p++ == 'a') o[n++] = p - s; else if (p[-1] == 'b' && *p) n += *++p == 'c'; } return n; } NI static u addr(u a, u b) { u *p = &a; for (u i = 0; i < 5; i++) { *p += b; b = a ^ i; } return a + b; } NI static int shad(int x) { int y = x; { int x = y + 1; y += x; { int y = x * 2; x = y; } y -= x; } return x * y; }
NI static int rec(int n, int a) { int b = a + n, c = b * 2; if (n <= 0) return a; int d = rec(n - 1, c - b); return d + rec(n - 2, d & 15) + b - c; } NI static u swap(u a, u b, int n) { while (n--) { u t = a; a = b; b = t; a += n; } return a * 7 + b; } NI static int cond(int a, int b) { int r = a > b ? a : b, s = a && b, t = a || b, v = !a; r += s ? t : v; r = r ? r - 1 : s; return (a < b) + (a == b) * 2 + (r > 3) * 4 + (v != t) * 8 + r * 16; }
NI static u narrow(int a) { char c = a; signed char s = a; short h1 = a; unsigned short w = a; unsigned char b = a; c += 200; s -= 100; h1 *= 3; w += h1; b <<= 1; return c + s * 2 + h1 * 3 + w * 4 + b * 5 + (c > s) + (w > h1); } NI static int incs(int a) { int b = a++ + 3, c = ++a - b--, d = a-- * b; return a + b * 10 + c * 100 + d * 1000; }
int main(void) { int o[20]; for (int i = -4; i < 5; i++) { T(many(i, i * 3, 7 - i, i ^ 21)); T(addr(i, 3)); T(shad(i)); T(rec(9, i)); T(swap(i, 9, i + 5)); for (int j = -3; j < 4; j++) T(cond(i, j)); T(narrow(i * 77)); T(incs(i)); } SHOW("values"); T(ptrs("banana abc bcb cab bbca", o)); SHOW("pointers"); register int r = 5; for (register int i = 0; i < 9; i++) r += r * i ^ call(r & 7); T(r); SHOW("loop"); return 0; }
