// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
typedef long long ll; typedef unsigned long long ull; typedef unsigned u;
static u h = 1; static void T(u x) { h = h * 31u + x; } static void T2(ull x) { T((u)x); T((u)(x >> 32)); }
#define NI __attribute__((noinline))
#define SHOW(s) do { printf("%s %u\n", s, h); h = 1; } while (0)
#define C5(n) case n: r += n * 3 + 1; break; case n + 1: r ^= n; case n + 2: r += 5; break; case n + 3: r -= n; break; case n + 4: r *= 3; break;
NI static int dense(int x) { int r = x; switch (x) { C5(0) C5(5) C5(10) C5(15) C5(20) C5(25) C5(30) C5(35) C5(40) C5(45) C5(50) C5(55) C5(60) C5(65) C5(70) C5(75) C5(80) C5(85) C5(90) C5(95) default: r = -1; } return r; }
NI static int sparse(int x) { switch (x) { case -2147483647 - 1: return 1; case -65537: return 2; case -256: return 3; case -255: return 4; case -1: return 5; case 0: return 6; case 255: return 7; case 256: return 8; case 4095: return 9; case 4096: return 10; case 65535: return 11; case 65536: return 12; case 0x00ff00ff: return 13; case 0x12345678: return 14; case 2147483647: return 15; } return 0; }
NI static int uns(u x) { switch (x) { case 0: return 1; case 0x7fffffff: return 2; case 0x80000000u: return 3; case 0xfffffffeu: return 4; case 0xffffffffu: return 5; case 10 ... 20: return 6; case 0xf0000000u ... 0xf00000ffu: return 7; default: return 8; } }
NI static int wide(ll x) { switch (x) { case 0: return 1; case 1ll << 32: return 2; case (1ll << 32) + 1: return 3; case -1: return 4; case -(1ll << 40): return 5; case 0xffffffffll: return 6; case 0x7fffffffffffffffll: return 7; case -5 ... -3: return 8; case 1ll << 33 ... (1ll << 33) + 9: return 9; } return 0; }
NI static int chr(signed char c) { switch (c) { case -128: return 1; case -1: return 2; case 'a' ... 'f': return c - 'a' + 10; case '0' ... '9': return c - '0'; case 127: return 3; } return -1; }
NI static void duff(char *to, const char *from, int n) { int k = (n + 7) / 8; switch (n % 8) { case 0: do { *to++ = *from++; case 7: *to++ = *from++; case 6: *to++ = *from++; case 5: *to++ = *from++; case 4: *to++ = *from++; case 3: *to++ = *from++; case 2: *to++ = *from++; case 1: *to++ = *from++; } while (--k > 0); } }
NI static int nest(int a, int b) { int r = 0; for (int i = 0; i < 9; i++) switch (a + i) { case 1: continue; case 2: switch (b) { case 1: r += 3; break; case 2: goto out; default: r += i; } break; case 5: if (b) { case 6: r += 100; } default: r++; } out: return r; }
int main(void) { int i, k; for (i = -5; i < 110; i++) T(dense(i)); SHOW("dense"); static const u v[] = { 0, 1, 10, 15, 20, 21, 255, 256, 257, 4095, 4096, 65535, 65536, 0xff00ff, 0x12345678, 0x7fffffff, 0x80000000u, 0xfffeffffu, 0xffffff00u, 0xffffff01u, 0xfffffffeu, 0xffffffffu, 0xf0000000u, 0xf00000ffu, 0xf0000100u }; for (i = 0; i < 25; i++) { T(sparse(v[i])); T(uns(v[i])); } SHOW("sparse");
 for (i = 0; i < 64; i++) for (k = -6; k < 12; k++) { T(wide((1ll << i) + k)); T(wide(k - (1ll << i))); } SHOW("wide"); for (i = -128; i < 128; i++) T(chr(i)); SHOW("char"); char a[60], b[60]; for (i = 0; i < 60; i++) a[i] = i * 3; for (k = 1; k < 50; k++) { memset(b, 0, 60); duff(b + 2, a, k); for (i = 0; i < 60; i++) T(b[i]); } SHOW("duff"); for (i = -5; i < 8; i++) for (k = 0; k < 4; k++) T(nest(i, k)); SHOW("nested"); return 0; }
