// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
typedef long long ll; typedef unsigned long long ull; typedef unsigned u;
static u h = 1; static void T(u x) { h = h * 31u + x; } static void T2(ull x) { T((u)x); T((u)(x >> 32)); }
#define NI __attribute__((noinline))
#define SHOW(s) do { printf("%s %u\n", s, h); h = 1; } while (0)
static const ull V[] = { 1, 2, 3, 5, 7, 10, 16, 255, 256, 641, 1000, 65535, 65536, 65537, 0x7fffffff, 0x80000000u, 0x80000001u, 0xfffffffeu, 0xffffffffu, 0x100000000ull, 0x100000001ull, 0x1ffffffffull, 0x200000000ull,
 0x7fffffffffffull, 0x0000ffffffff0001ull, 0x8000000000000000ull, 0x8000000000000001ull, 0x7fffffffffffffffull, 0xffffffff00000000ull, 0xffffffff00000001ull, 0xfffffffffffffffeull, 0xffffffffffffffffull, 0x123456789abcdef0ull, 6700417, 0xfffffffeffffffffull, 0x80000000ffffffffull };
#define N (int)(sizeof V / sizeof *V)
NI static ull uq(ull a, ull b) { return a / b; } NI static ull ur(ull a, ull b) { return a % b; } NI static ll sq(ll a, ll b) { return a / b; } NI static ll sr(ll a, ll b) { return a % b; }
int main(void) { ull big[N + 1]; int i, j; big[0] = 0; for (i = 0; i < N; i++) big[i + 1] = V[i];
 for (i = 0; i <= N; i++) for (j = 0; j < N; j++) { ull a = big[i], b = V[j]; T2(uq(a, b)); T2(ur(a, b)); if (uq(a, b) * b + ur(a, b) != a || ur(a, b) >= b) printf("bad %d %d\n", i, j); } SHOW("unsigned");
 for (i = 0; i <= N; i++) for (j = 0; j < N; j++) { ll a = big[i], b = V[j]; ll c = (ll)(0 - (big[i] + 1)); if (b != -1 || big[i] != 1ull << 63) { T2(sq(a, b)); T2(sr(a, b)); } if (b != -1 || (ull)c != 1ull << 63) T2(sq(c, b)); } SHOW("signed");
 for (i = 0; i <= N; i++) { ull a = big[i]; ll s = a; T2(a / 3); T2(a % 10); T2(a / 1000000007u); T2(a / 0x100000000ull); T2(a % 0x10000001full); T2(s / -7); T2(s % -7); T2(s / 1024); T2(s % 1024); T2(s / 1000000000000ll); a /= 10; a %= 97; T2(a); s /= 9; s %= 1001; T2(s); } SHOW("constants");
 for (i = 0; i <= N; i++) for (j = 0; j < 64; j++) { ull a = big[i], b = (1ull << j) + (j & 1), q = a / b + a % b; T2(q); T2((a + i) / (b | 1) ^ (a - j) % (b | 3)); } SHOW("powers");
 { ull x = 88172645463325252ull; for (i = 0; i < 4000; i++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; ull b = x * 2685821657736338717ull >> (i & 63) | 1; T2(x / b); T2(x % b); T2((ll)x / (ll)b); T2((ll)x % (ll)b); } } SHOW("random"); return 0; }
