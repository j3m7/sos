// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
typedef long long ll; typedef unsigned long long ull; typedef unsigned u;
static u h = 1; static void T(u x) { h = h * 31u + x; } static void T2(ull x) { T((u)x); T((u)(x >> 32)); }
#define NI __attribute__((noinline))
#define SHOW(s) do { printf("%s %u\n", s, h); h = 1; } while (0)
typedef int (*fn)(int); NI static int f0(int x) { return x + 1; } NI static int f1(int x) { return x * 2; } NI static int f2(int x) { return x ^ 0x55; } static fn tab[3] = { f0, f1, f2 }; NI static fn pick(int i) { return tab[i % 3]; } static int even(int); static int odd(int n) { return n ? even(n - 1) : 0; } static int even(int n) { return n ? odd(n - 1) : 1; } NI static int ack(int m, int n) { return !m ? n + 1 : !n ? ack(m - 1, 1) : ack(m - 1, ack(m, n - 1)); }
NI static int vm(const char *p) { static void *const L[] = { &&add, &&mul, &&dec, &&loop, &&end }; int a = 1, n = 9; const char *s = p; goto *L[*p++ - 'a']; add: a += 7; goto *L[*p++ - 'a']; mul: a *= 3; goto *L[*p++ - 'a']; dec: n--; goto *L[*p++ - 'a']; loop: if (n) p = s; goto *L[*p++ - 'a']; end: return a; }
NI static int loops(int n) { int r = 0, i, j; for (i = 0, j = n; i < j; i++, j--) { if (i == 3) continue; r += i * j; do { r ^= 5; if (r & 64) break; } while (r++ & 1); while (r > 5000) r -= 977; } for (;;) { if (r-- < 10 || n-- < 0) break; } return r; } NI static int conds(int a, int b, int c) { if ((a && b) || (!c && (a || b)) || (a > 3 && !(b < c))) return (a ? b ? c ? 1 : 2 : 3 : 4) + (a || (b && c)) * 10; else if (!(a == b || b == c)) return 50 + (a < b == b < c); return a & b ? 60 : 61; }
struct ops { fn f; struct ops *n; int (*two)(int, fn); }; NI static int apply(int x, fn f) { return f(f(x)); } int main(void) { struct ops o = { f0, 0, apply }, q = { f1, &o, apply }; o.n = &q; int x = 3; for (int i = 0; i < 30; i++) { x = pick(i)(x) & 0xffff; x = q.n->n->f(x) % 1000; x = (i & 1 ? o.n : &o)->two(x, pick(i + 1)) % 5000; x += (*q.f)(i) + (**tab)(1); T(x); } SHOW("pointers");
 T(odd(51)); T(even(51)); T(ack(2, 9)); SHOW("recursion"); T(vm("abcd" "e")); T(vm("bcde")); SHOW("labels"); for (int i = 0; i < 60; i += 7) T(loops(i)); for (int a = 0; a < 5; a++) for (int b = 0; b < 5; b++) for (int c = 0; c < 5; c++) T(conds(a, b, c)); SHOW("conditions"); return 0; }
