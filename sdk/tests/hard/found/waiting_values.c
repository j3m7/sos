// SPDX-License-Identifier: GPL-3.0-or-later
/* Values that wait outside a statement expression (or a ?:, && or ||) while a jump leaves it or not.
   Nothing that waits is changed inside; called functions are pure. */
#include <stdio.h>
#include <stdarg.h>
int g1 = 5, g2 = 3, G[16], *Q = G + 2, n, left;
short H[16]; unsigned char B[16]; long long L = 77, M[4] = { 5, -6, 1ll << 40, 9 }; float F = 1.5f; double D = 2.25;
struct s { int a; short b; long long l; unsigned f:5; int v[3]; } S[4], *P = S + 1;
struct big { int v[12]; } BG = { { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 } };
static int call(int a, int b) { return a * 3 - b; }
static long long wide(int a) { return (long long)a << 33 | 5; }
static double dbl(int a) { return a * 1.25; }
static int many(int a, int b, int c, long long d, int e, int f, int g, double h) { return a + b * 2 + c * 3 + (int)d * 5 + e * 7 + f * 11 + g * 13 + (int)h * 17; }
static struct s whole(int i) { return S[i & 3]; }
static struct big bigf(int i) { struct big b = BG; b.v[0] = i; return b; }
static int (*ptr)(int, int) = call;
static int sum(int k, ...) { va_list ap; int r = 0; va_start(ap, k); while (k--) r = r * 7 + va_arg(ap, int); va_end(ap); return r; }
static void gone(int **p) { left += **p; }
#define LEAVE(c) ({ int w = 8; if (c) return 9; w; })
#define OUT(c) ({ int w = 8; if (c) goto out; w; })

/* 1: kinds of waiting values, left by return */
int a1(int x, int y, int c) { return (x > y) + LEAVE(c); }
int a2(int x, int y, int c) { return (x && y) * 3 + LEAVE(c); }
int a3(int x, int y, int c) { return (x || y) - LEAVE(c); }
int a4(int x, int y, int c) { return !x + LEAVE(c); }
int a5(int x, int y, int c) { return ((unsigned)x > (unsigned)y) + LEAVE(c); }
int a6(long long x, long long y, int c) { return (x > y) + (x == y) * 2 + LEAVE(c); }
int a7(float x, float y, int c) { return (x > y) + LEAVE(c); }
int a8(double x, double y, int c) { return (x <= y) + LEAVE(c); }
int a9(int x, int y, int c) { return (x > y ? x : y) + LEAVE(c); }
int a10(int x, int y, int c) { return (x > y && y > 2) + (x < y || y == 1) * 2 + LEAVE(c); }
int a11(int x, int y, int c) { return call(x, y) + LEAVE(c); }
long long a12(int x, int y, int c) { return wide(x) + L * y + LEAVE(c); }
double a13(int x, int y, int c) { return dbl(x) * D + F + LEAVE(c); }
int a14(int x, int y, int c) { return G[x & 7] + H[y & 7] * B[(x + 1) & 7] + LEAVE(c); }
int a15(int x, int y, int c) { return S[x & 3].b + P->v[y & 1] + P->f + (int)S[y & 3].l + LEAVE(c); }
int a16(int x, int y, int c) { int loc[8] = { 1, 2, 3, 4, 5, 6, 7, 8 }; struct s t = S[2]; return loc[x & 7] + t.v[y % 3 & 1] + *Q + Q[x & 3] + LEAVE(c); }
int a17(int x, int y, int c) { int i = x; int r = i++ + LEAVE(c); return r + i; }
int a18(int x, int y, int c) { int i = x, j = y; int r = (i++ > --j) + (j-- == i) + LEAVE(c); return r * 100 + i * 10 + j; }
int a19(int x, int y, int c) { return (char)x + (short)(y * 999) + (unsigned char)(x * 77) + (_Bool)y + LEAVE(c); }
int a20(int x, int y, int c) { return whole(x).a + whole(y).v[2] + bigf(x).v[11] + LEAVE(c); }
int a21(int x, int y, int c) { return (&G[x & 7] - G) + (int)((long)&H[y & 7] & 1) + LEAVE(c); }
int a22(int x, int y, int c) { return (x > y) + LEAVE(c) + (y > x) + LEAVE(c + 1 > 1) + (x == y); }
int a23(int x, int y, int c) { return -(x > y) + ~(x < y) + LEAVE(c); }
int a24(int x, int y, int c) { return (x > y) * LEAVE(c) - (x > y) / LEAVE(c) + ((x > y) << LEAVE(c) % 5) + ((x > y) | LEAVE(c)) + ((x > y) == LEAVE(c)) + ((x > y) < LEAVE(c)); }

/* 2: left by goto, break and continue */
int b1(int x, int y, int c) { int r = 0, i; for (i = 0; i < 4; i++) { r += (x > i) + OUT(c == i); r += (y > i) * 2 + ({ int w = i; if (i == 1) continue; w; }); r += (x == y) + ({ int w = 5; if (i == 2 && c < 0) break; w; }); } r += 1000; out: return r + i * 10000; }
int b2(int x, int y, int c) { int r = 0, i = 0; while (i < 5) { i++; r += (x > i && y < i) + ({ int w = i * 2; if (c == i) break; if (w == 4) continue; w; }); } do { r -= (x < i) + ({ int w = 1; if (--i < c) break; if (i & 1) continue; w; }); } while (i > 0); return r * 100 + i; }
int b3(int x, int y, int c) { int r = 0, i; for (i = 0; i < 3; i++) switch ((x + i > y) + ({ int w = i; if (c == i) goto out; w; })) { case 0: r += 1; break; case 1: r += 10; case 2: r += 100; break; default: r += 1000; } out: return r; }
int b4(int x, int y, int c) { int r = 0, i; for (i = 0; i < 4; i++) r += (x > y) + ({ int w = 0, k; for (k = 0; k < 4; k++) { if (k == c) break; if (k == i) continue; w += k + (x > k) + ({ int v = k; if (k + i == 5 && y) goto out; v; }); } w; }); r += 500; out: return r; }
int b5(int x, int y, int c) { int r = (x > y) + ({ int w = 0; again: w++; if (w < c) goto again; w; }); return r; }
int b6(int x, int y, int c) { int r = 0, i; for (i = 0; i < 4; i++) r += (x > i) + ({ int w = 3; switch (i ^ c) { case 0: w += 2; break; case 1: continue; case 2: goto out; default: w -= 1; } w; }); out: return r * 10 + i; }

/* 3: inside ?:, && and || */
int c1(int x, int y, int c) { return (x > y) + (c ? LEAVE(x == 3) : 4) + (c ? 5 : LEAVE(y == 3)); }
int c2(int x, int y, int c) { return (x > y) + (x && LEAVE(c) && y) + (y || LEAVE(c > 1) || x) * 2; }
int c3(int x, int y, int c) { return (x > y) + (LEAVE(c) ?: 3) + (x ?: LEAVE(c)) + (call(x, y) ?: LEAVE(y == 2)); }
int c4(int x, int y, int c) { return (x > y ? LEAVE(c) > 3 : y > 2) + (c ? x > 1 : LEAVE(y == 4) > x) * 2; }
int c5(int x, int y, int c) { if ((x > y) == LEAVE(c) || (x < y) + LEAVE(c > 1) == 9) return 1; return (c ? x > y : x < y) + LEAVE(x == 7); }
int c6(int x, int y, int c) { return (x > y) + (c ? (y > 1) + LEAVE(x == 2) : (y < 1) - LEAVE(x == 3)) + ((x < 2) + LEAVE(y == 9) && (y > 0) + LEAVE(c == 5)); }
long long c7(int x, int y, int c) { return (c ? wide(x) : LEAVE(y == 1)) + (x > y ? L : M[y & 3]) + LEAVE(x == 5); }
double c8(int x, int y, int c) { return (c ? dbl(x) : F) + (x > y) + (c > 1 ? LEAVE(y == 1) : D) + LEAVE(x == 5); }

/* 4: nested, and as arguments */
int d1(int x, int y, int c) { return (x > y) + ({ int w = (x < y) + ({ int v = (x == y) + LEAVE(c); v + 1; }); if (y == 3) return 4; w; }); }
int d2(int x, int y, int c) { return call((x > y), LEAVE(c)) + call(LEAVE(c > 1), (x < y)) + ptr((x == y), LEAVE(y == 6)); }
int d3(int x, int y, int c) { return many((x > y), x, LEAVE(c), wide(y), (x < y), LEAVE(y == 5), (x == y), dbl(x)) + sum(4, (x > y), LEAVE(c > 1), !x, LEAVE(x == 9)); }
int d4(int x, int y, int c) { return (x > y ? call : ptr)(LEAVE(c), (x > y)) + G[((x > y) + LEAVE(c)) & 7] + H[(x > y)] * LEAVE(y == 2); }
int d5(int x, int y, int c) { struct s t = S[((x > y) + LEAVE(c)) & 3]; struct big b = bigf((x > y) + LEAVE(y == 1)); return t.a + b.v[0] + b.v[5]; }
int d6(int x, int y, int c) { int q = (x > y) + LEAVE(c), v[(x > y) + LEAVE(y == 2) - 4], r; v[0] = q; v[(int)(sizeof v / sizeof *v) - 1] += 0; r = (int)sizeof v + v[0]; return r; }

/* 5: what is assigned to waits */
int Z[4]; long long ZL; struct s ZS;
int e1(int x, int y, int c) { int r = 1, i; for (i = 0; i < 4; i++) { Z[i] = OUT(c == i); Z[(x + i) & 3] += (y > i) + OUT(c == i + 4); r += ({ int w = i; if (y == i) continue; w; }); r *= ({ int w = 2; if (x == i) break; w; }); } out: return r + Z[0] * 3 + Z[1] * 5 + Z[2] * 7 + Z[3] * 11 + i * 1000; }
int e2(int x, int y, int c) { int i = 0, *p = Z + 1; ZL = 5; ZS = S[1]; *p = OUT(c); p++; ZL += (x > y) + OUT(c > 1); ZS.f = OUT(y == 1); ZS.v[x & 1] -= OUT(y == 2); P->b ^= OUT(y == 3) & 0; i = 50; out: return (int)ZL + ZS.f + ZS.v[0] + ZS.v[1] + (int)(p - Z) + i; }
int e3(int x, int y, int c) { struct s t = S[0]; struct big b = BG; t = ({ struct s w = S[x & 3]; if (c) goto out; w; }); b = ({ struct big w = bigf(y); if (c > 1) goto out; if (y == 4) return -1; w; }); out: return t.a + t.v[1] + b.v[0] + b.v[7]; }

/* 6: cleanup functions and arrays of variable length inside */
int f1(int x, int y, int c) { int r = 0, i; for (i = 0; i < 4; i++) { r += (x > i) + ({ int z = i + 1; __attribute__((cleanup(gone))) int *q = &z; int v[x + 2]; v[x + 1] = i; if (c == i) goto out; if (y == i) continue; if (y + 1 == i) break; v[x + 1] + z; }); } r += 100; out: return r; }
int f2(int x, int y, int c) { int z = 40; __attribute__((cleanup(gone))) int *q = &z; return (x > y) + ({ int z2 = 2; __attribute__((cleanup(gone))) int *q2 = &z2; int w = 8; if (c) return (x < y) + 20; w; }); }

int main(void)
{
    int i, x, y, c; unsigned h = 0;
    for (i = 0; i < 16; i++) G[i] = i * 5 - 9, H[i] = i * 7 - 20, B[i] = i * 31;
    for (i = 0; i < 4; i++) { S[i].a = i + 3; S[i].b = -i; S[i].l = i * 1000000007ll * 9; S[i].f = i * 7; S[i].v[0] = i; S[i].v[1] = 2; S[i].v[2] = 8; }
#define RUN(f, fmt, cast) for (h = 0, x = -1; x < 6; x++) for (y = 0; y < 5; y++) for (c = -1; c < 4; c++) { cast v = f(x, y, c); h = h * 31 + (unsigned)(long long)v + (unsigned)((long long)v >> 32); if (x == 2 && y == 1 && c < 2) printf(#f "(%d,%d,%d)=" fmt " ", x, y, c, v); } printf(#f " %u %d\n", h, left);
    RUN(a1, "%d", int) RUN(a2, "%d", int) RUN(a3, "%d", int) RUN(a4, "%d", int) RUN(a5, "%d", int) RUN(a6, "%d", int) RUN(a7, "%d", int) RUN(a8, "%d", int)
    RUN(a9, "%d", int) RUN(a10, "%d", int) RUN(a11, "%d", int) RUN(a12, "%lld", long long) RUN(a13, "%f", double) RUN(a14, "%d", int) RUN(a15, "%d", int) RUN(a16, "%d", int)
    RUN(a17, "%d", int) RUN(a18, "%d", int) RUN(a19, "%d", int) RUN(a20, "%d", int) RUN(a21, "%d", int) RUN(a22, "%d", int) RUN(a23, "%d", int) RUN(a24, "%d", int)
    RUN(b1, "%d", int) RUN(b2, "%d", int) RUN(b3, "%d", int) RUN(b4, "%d", int) RUN(b5, "%d", int) RUN(b6, "%d", int)
    RUN(c1, "%d", int) RUN(c2, "%d", int) RUN(c3, "%d", int) RUN(c4, "%d", int) RUN(c5, "%d", int) RUN(c6, "%d", int) RUN(c7, "%lld", long long) RUN(c8, "%f", double)
    RUN(d1, "%d", int) RUN(d2, "%d", int) RUN(d3, "%d", int) RUN(d4, "%d", int) RUN(d5, "%d", int) RUN(d6, "%d", int)
    RUN(e1, "%d", int) RUN(e2, "%d", int) RUN(e3, "%d", int) RUN(f1, "%d", int) RUN(f2, "%d", int)
    return 0;
}
