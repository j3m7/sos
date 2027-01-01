// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
typedef long long ll; typedef unsigned long long ull; typedef unsigned u;
static u h = 1; static void T(u x) { h = h * 31u + x; } static void T2(ull x) { T((u)x); T((u)(x >> 32)); }
#define NI __attribute__((noinline))
#define SHOW(s) do { printf("%s %u\n", s, h); h = 1; } while (0)
#include <alloca.h>
NI static u v1(int n, int m) { int a[n][m]; for (int i = 0; i < n; i++) for (int j = 0; j < m; j++) a[i][j] = i * 100 + j; u r = sizeof a; for (int i = 0; i < n; i++) r = r * 31 + a[i][(i * 3) % m] + sizeof a[i]; return r; } NI static u v2(int n) { u r = 0; for (int i = 1; i < n; i++) { char c[i * 7]; ll d[i]; memset(c, i, i * 7); d[i - 1] = i; if (i % 3 == 0) continue; r = r * 33 + c[i * 7 - 1] + (u)d[i - 1]; if (i == n - 2) break; } return r; }
NI static u al(int n) { char *p[10]; for (int i = 0; i < 10; i++) { p[i] = alloca(n + i); memset(p[i], i + 1, n + i); } u r = 0; for (int i = 0; i < 10; i++) for (int k = 0; k < n + i; k += 5) r = r * 3 + p[i][k]; return r; } NI static u par(int n, int a[n], int b[][n]) { return a[n - 1] + b[1][n - 1] + sizeof b[0]; } NI static u g(int n) { u r = 0; again:; int a[n]; a[0] = n; a[n - 1] = n * 2; r = r * 7 + a[0] + a[n - 1]; if (--n > 0) goto again; return r; }
int main(void) { T(v1(3, 4)); T(v1(20, 31)); T(v1(1, 1)); T(v2(40)); SHOW("arrays"); T(al(1)); T(al(63)); T(al(1000)); SHOW("alloca"); int a[5] = { 1, 2, 3, 4, 5 }, b[2][5] = { { 0 }, { 9, 8, 7, 6, 5 } }; T(par(5, a, b)); T(g(50)); SHOW("parameters"); return 0; }
