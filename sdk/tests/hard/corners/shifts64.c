// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
typedef long long ll; typedef unsigned long long ull; typedef unsigned u;
static u h = 1; static void T(u x) { h = h * 31u + x; } static void T2(ull x) { T((u)x); T((u)(x >> 32)); }
#define NI __attribute__((noinline))
#define SHOW(s) do { printf("%s %u\n", s, h); h = 1; } while (0)
NI static ull sl(ull a, int n) { return a << n; } NI static ull sr(ull a, int n) { return a >> n; } NI static ll sa(ll a, int n) { return a >> n; }
#define K(n) T2(x << n); T2(x >> n); T2((ll)x >> n); y = x; y <<= n; T2(y); y >>= n; T2(y);
int main(void) { static const ull V[] = { 0, 1, 0x80000000u, 0xffffffffu, 0x100000000ull, 0x8000000000000000ull, 0xffffffffffffffffull, 0x123456789abcdef0ull, 0xfedcba9876543210ull }; for (int i = 0; i < 9; i++) for (int n = 0; n < 64; n++) { T2(sl(V[i], n)); T2(sr(V[i], n)); T2(sa(V[i], n)); } SHOW("variable"); for (int i = 0; i < 9; i++) { ull x = V[i], y; K(0) K(1) K(7) K(8) K(16) K(31) K(32) K(33) K(40) K(48) K(63) } SHOW("constant");
 for (int i = 0; i < 9; i++) for (int j = 0; j < 9; j++) { ull a = V[i], b = V[j]; ll c = a, d = b; T((a < b) | (a <= b) << 1 | (a > b) << 2 | (a >= b) << 3 | (a == b) << 4 | (c < d) << 5 | (c <= d) << 6 | (c > d) << 7 | (c >= d) << 8 | (a != b) << 9); T2(a * b); T2(a + b); T2(a - b); T2(-a ^ ~b); T2((a & b) | (a ^ b)); T2(a + (int)b); T2(a * (u)b); T((int)a + (int)(b >> 32)); if (a < b && c > d) T(7); T(a && b); T(!a || !d); } SHOW("arithmetic"); for (int i = 0; i < 9; i++) for (int n = 0; n < 32; n++) { u a = V[i]; int b = V[i] >> 16; T(a << n); T(a >> n); T(b >> n); T(a >> n | a << (-n & 31)); } SHOW("32 bits"); return 0; }
