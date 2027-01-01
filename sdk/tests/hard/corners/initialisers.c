// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
typedef long long ll; typedef unsigned long long ull; typedef unsigned u;
static u h = 1; static void T(u x) { h = h * 31u + x; } static void T2(ull x) { T((u)x); T((u)(x >> 32)); }
#define NI __attribute__((noinline))
#define SHOW(s) do { printf("%s %u\n", s, h); h = 1; } while (0)
struct in { int a; char b[3]; short c; }; struct out { struct in x[2]; union { int i; char c[4]; } u; const char *s; double d; int (*f)(int); int fl : 4, fm : 9; }; static int tw(int x) { return x * 2; } static struct out G[3] = { [2] = { .x = { [1] = { .b = "ab", .c = -3 } }, .s = "two" + 1, .f = tw, .fm = -5 }, [0] = { { { 1, { 2, 3 }, 4 } }, { 7 }, "zero", 1.5, 0, 3 } }; static int *const P[] = { &G[0].x[0].a, &G[2].x[1].a + 0, 0 }; static int A[] = { 1, [5] = 6, 7, [2] = 3 }; static const char W[][4] = { "abc", "defg", "h" };
NI static void show(const struct out *o) { for (int i = 0; i < 2; i++) { T(o->x[i].a); T(o->x[i].b[0]); T(o->x[i].b[1]); T(o->x[i].b[2]); T(o->x[i].c); } T(o->u.i); T(o->s ? strlen(o->s) : 99); T((int)(o->d * 4)); T(o->f ? o->f(21) : 0); T(o->fl); T(o->fm); } NI static int lit(int a) { struct in *p = &(struct in){ a, { a + 1 }, a * 2 }; int *q = (int[]){ a, [3] = a * a }; return p->a + p->b[0] + p->c + q[0] + q[3] + sizeof(int[]){ 1, 2, 3 }; }
int main(void) { for (int i = 0; i < 3; i++) show(G + i); SHOW("static"); for (int i = 0; i < 4; i++) { struct out l = { { { i, { [1] = i + 1 } }, { .c = i * 3 } }, { .c = { 1, i } }, W[i % 3], i * .25, i & 1 ? tw : 0, i, -i }; show(&l); struct out z = { 0 }; show(&z); l.x[1] = (struct in){ 5, "x", 6 }; z = l; show(&z); T(lit(i)); } SHOW("local"); T(sizeof A / sizeof *A); for (int i = 0; i < 7; i++) T(A[i]); T(*P[0]); T(W[1][3]); T(P[1] == &G[2].x[1].a); SHOW("tables"); return 0; }
