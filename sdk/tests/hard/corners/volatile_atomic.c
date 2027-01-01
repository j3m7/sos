// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
typedef long long ll; typedef unsigned long long ull; typedef unsigned u;
static u h = 1; static void T(u x) { h = h * 31u + x; } static void T2(ull x) { T((u)x); T((u)(x >> 32)); }
#define NI __attribute__((noinline))
#define SHOW(s) do { printf("%s %u\n", s, h); h = 1; } while (0)
#include <stdatomic.h>
volatile int vi; volatile char vc; volatile ll vl; volatile double vd; volatile struct { short a; u b : 5; } vs; _Atomic int ai; _Atomic ll al; _Atomic unsigned char ac;
NI static void up(int i) { vi = i; vi += vi; vi++; vc = vi; vc ^= 85; vl = vl * 3 + vi; vl--; vd += vc * 0.5; vs.a = vi; vs.a -= vs.a / 3; vs.b = vs.a; vs.b++; ai += i; ai ^= 7; ai++; --ai; al += (ll)i << 30; al -= 5; ac += 99; ac--; int e = ai; T(atomic_compare_exchange_strong(&ai, &e, e * 2)); T(atomic_exchange(&ai, i + 9)); T(atomic_fetch_add(&ai, 4)); al ^= 4; T2(al); T(atomic_fetch_and(&ai, 0xff)); e = -1; T(atomic_compare_exchange_strong(&ai, &e, 1)); T(e); }
int main(void) { for (int i = -20; i < 20; i++) { up(i); T(vi); T(vc); T2(vl); T((int)vd); T(vs.a); T(vs.b); T(ai); T2(al); T(ac); } SHOW("values"); return 0; }
