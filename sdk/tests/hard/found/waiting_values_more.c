// SPDX-License-Identifier: GPL-3.0-or-later
/* More places: operators and builtins between the waiting comparison and the statement expression, computed goto,
   a switch left from inside, a struct returned from inside, values waiting in a loop's head, old values of register
   variables, lazily held addresses (local arrays, members, pointers with an index). */
#include <stdio.h>
int G[16], *Q = G + 2, left; long long M[4] = { 5, -6, 1ll << 40, 9 }; double D = 2.25;
struct s { int a; short b; long long l; unsigned f:5; int v[3]; } S[4], *P = S + 1;
static int call(int a, int b) { return a * 3 - b; }
#define LEAVE(c) ({ int w = 8; if (c) return 9; w; })
#define OUT(c) ({ int w = 8; if (c) goto out; w; })
int a1(int x, int y, int c) { return (x > y) + (LEAVE(c)) + (x < y) + (int)LEAVE(c > 1) + (x == y) + -LEAVE(y == 4) + (x != y) + !LEAVE(x == 4) + (x >= y) + ~LEAVE(x == 5); }
int a2(int x, int y, int c) { return (x > y) + *({ int *w = &G[x & 7]; if (c) return 9; w; }) + (x < y) + ({ int *w = &G[y & 7]; if (c > 1) return 9; w; })[1] + (x == y) * ({ struct s *w = &S[x & 3]; if (y == 4) return 7; w; })->v[1]; }
int a3(int x, int y, int c) { return (x > y) + __builtin_expect(LEAVE(c), 8) + (x < y) + __builtin_choose_expr(1, LEAVE(c > 1), 0) + (x == y) + _Generic(x, int: LEAVE(y == 4), default: 0) + (x != y) + __extension__ LEAVE(x == 4); }
int a4(int x, int y, int c) { int r = (x > y) + ({ void *t = c > 1 ? &&out : c ? &&in2 : &&in; int w = 1; goto *t; in: w += 10; in2: w += 100; w; }); return r; out: return -5; }
int a5(int x, int y, int c) { int r = 0, i; for (i = 0; i < 3; i++) switch (c + i) { case 0: r += (x > y) + ({ int w = 8; if (y == 1) break; w; }); r += 1000; break; case 1: r += (x < y) + ({ int w = 80; if (y == 2) continue; w; }); default: r += 7; } return r; }
struct s a6s(int x, int y, int c) { struct s t = S[0]; t.a = (x > y) + ({ int w = 8; if (c) return S[2]; w; }); t.v[1] = (x < y) + ({ int w = 8; if (c) return S[3]; if (y == 3) return t; w; }); return t; }
int a6(int x, int y, int c) { struct s t = a6s(x, y, c); return t.a + t.b + t.v[0] + t.v[1] * 10 + t.f; }
int a7(int x, int y, int c) { int r = 0, i, k = 0; for (i = (x > y) + OUT(c == 1); (i < 12) + OUT(c == 2 && i == 10) > 8; i += (x > 2) + OUT(c == 3 && i == 9) - 7) r += i; while ((k < x) + OUT(k == 3 && c == 0) == 9) k++; r += 100000; out: return r + k * 1000; }
int a8(int x, int y, int c) { int i = x, j = y, k = c, r = 5; r = (i > j) + i + j * 3 + k * 5 + ({ int w = i + j; if (k > 1) goto out; if (j == 2) return 77; w; }) + i * 7 + (j > k); i = j = k = 0; r += 1000; out: return r + i + j * 2 + k * 3; }
int a9(int x, int y, int c) { int loc[8] = { 1, 2, 3, 4, 5, 6, 7, 8 }; struct s t = S[2], *p = &S[1]; int *q = loc + 1; return (loc[x & 7] > y) + loc[y & 7] + t.v[x & 1] + p->v[y & 1] + q[x & 3] + p[x & 1].b + (int)M[y & 3] + LEAVE(c) + loc[(x + y) & 7] * (q[y & 3] > x); }
int a10(int x, int y, int c) { int loc[8] = { 1, 2, 3, 4, 5, 6, 7, 8 }; int *q = loc; q[x & 7] = (x > y) + OUT(c); q[y & 7] += (x < y) + OUT(c > 1); loc[(x + y) & 7] -= OUT(y == 3); S[x & 3].v[y & 1] = S[x & 3].v[y & 1] + OUT(y == 4) - 8; out: return loc[0] + loc[1] * 2 + loc[2] * 3 + loc[3] * 4 + loc[4] * 5 + loc[5] * 6 + loc[6] * 7 + loc[7] * 8; }
double a11(int x, int y, int c) { double d = x * 1.5; float f = y; return (d > f) + d * D + ({ double w = f; if (c) return 0.5; w; }) + (f >= 2) + ({ float w = d; if (y == 3) return -1; w; }); }
long long a12(int x, int y, int c) { long long a = M[x & 3], b = y; return (a > b) + a * 3 + ({ long long w = b << 20; if (c) return 1ll << 50; w; }) + (a == b) + ({ long long w = a; if (y == 3) return -1; w > b; }); }
int a13(int x, int y, int c) { return (x > y) + ({ int w = (x < y) + ({ int v = (x == y) + ({ int u = (x != y) + LEAVE(c); if (y == 4) return 5; u; }); if (y == 3) return 4; v + 1; }); if (x == 3) return 3; w; }); }
int a14(int x, int y, int c) { return call((x > y) + LEAVE(c), (x < y) + LEAVE(c > 1)) + ((x > y) + LEAVE(y == 4) ? (x < y) + LEAVE(y == 3) : (x == y) + LEAVE(x == 5)); }
int main(void)
{
    int i, x, y, c; unsigned h = 0;
    for (i = 0; i < 16; i++) G[i] = i * 5 - 9;
    for (i = 0; i < 4; i++) { S[i].a = i + 3; S[i].b = -i; S[i].l = i * 1000000007ll * 9; S[i].f = i * 7; S[i].v[0] = i; S[i].v[1] = 2; S[i].v[2] = 8; }
#define RUN(f, fmt, cast) for (h = 0, x = -1; x < 6; x++) for (y = 0; y < 5; y++) for (c = -1; c < 4; c++) { cast v = f(x, y, c); h = h * 31 + (unsigned)(long long)v + (unsigned)((long long)v >> 32); if (x == 2 && y == 1 && c < 2) printf(#f "(%d,%d,%d)=" fmt " ", x, y, c, v); } printf(#f " %u %d\n", h, left);
    RUN(a1, "%d", int) RUN(a2, "%d", int) RUN(a3, "%d", int) RUN(a4, "%d", int) RUN(a5, "%d", int) RUN(a6, "%d", int) RUN(a7, "%d", int) RUN(a8, "%d", int)
    RUN(a9, "%d", int) RUN(a10, "%d", int) RUN(a11, "%f", double) RUN(a12, "%lld", long long) RUN(a13, "%d", int) RUN(a14, "%d", int)
    for (i = 0; i < 4; i++) printf("%d %d ", S[i].v[0], S[i].v[1]); printf("\n");
    return 0;
}
