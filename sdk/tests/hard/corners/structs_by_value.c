// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
typedef long long ll; typedef unsigned long long ull; typedef unsigned u;
static u h = 1; static void T(u x) { h = h * 31u + x; } static void T2(ull x) { T((u)x); T((u)(x >> 32)); }
#define NI __attribute__((noinline))
#define SHOW(s) do { printf("%s %u\n", s, h); h = 1; } while (0)
#define S(n) struct s##n { unsigned char c[n]; }; NI static struct s##n m##n(int x) { struct s##n s; for (int i = 0; i < n; i++) s.c[i] = x += 7 + i; return s; } NI static u t##n(int p, struct s##n a, struct s##n b, char q) { u r = p; for (int i = 0; i < n; i++) r = r * 31 + a.c[i] * 3 + b.c[i]; a.c[n - 1] ^= 1; b = a; return r + b.c[n - 1] + q; } \
 NI static struct s##n w##n(struct s##n a, int k) { struct s##n b = a, *p = &b; p->c[k % n]++; a = *p; return k & 1 ? a : b; }
#define A(n) { struct s##n x = m##n(n), y[3] = { x, m##n(3), x }; T(t##n(1, x, y[1], 5)); y[2] = w##n(y[1], 3); T(t##n(2, w##n(m##n(8), 2), y[2], 6)); T(w##n(w##n(x, 4), 5).c[n - 1]); y[0] = y[1], x = y[0]; x = y[2]; T(t##n(3, x, x, 1)); struct s##n *q = y; *q++ = *(y + 2); T(q->c[0] + y->c[n / 2]); }
S(1) S(2) S(3) S(4) S(5) S(6) S(7) S(8) S(9) S(11) S(12) S(13) S(15) S(16) S(17) S(20) S(24) S(28) S(31) S(32) S(33) S(36) S(40) S(64) S(65) S(100) S(300) S(5000)
struct d { double a; float b; char c; }; struct l { ll a; short b; }; union un { ll a; float f[2]; char c[3]; }; struct n { struct l x; struct d y[2]; union un z; };
NI static struct n mk(int i) { struct n s = { { (ll)i << 34, i }, { { i, i * .5f, i }, { -i, i * .25f, i + 1 } }, { i } }; return s; } NI static double use(float f, struct n a, struct l b, union un c, struct d d) { return f + (double)a.x.a + a.x.b + a.y[1].a + a.y[0].b + a.z.a + (double)b.a + b.b + c.a + d.a + d.b + d.c; }
int main(void) { A(1) A(2) A(3) A(4) A(5) A(6) A(7) A(8) A(9) SHOW("to 9"); A(11) A(12) A(13) A(15) A(16) A(17) A(20) A(24) A(28) A(31) A(32) A(33) A(36) A(40) SHOW("to 40"); A(64) A(65) A(100) A(300) A(5000) SHOW("large");
 for (int i = 0; i < 7; i++) { struct n a = mk(i); printf("%.3f ", use(i, a, mk(i + 1).x, mk(3).z, a.y[i & 1])); } SHOW("mixed"); return 0; }
