// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdio.h>
#include <string.h>
#define NI __attribute__((noinline))
typedef long long ll; typedef unsigned char uc;
struct in { short s; char c; int a[3]; };
struct e { int first; char c; short h; ll w; float f; double d; unsigned b1 : 3, b2 : 11; int arr[4]; struct in in; int *p; int (*fn)(int); };
struct __attribute__((packed)) pk { char c; int i; double d; ll w; short h; float f; };
int g[64]; char gc[64]; short gs[64]; ll gl[16]; float gf[16]; double gd[16]; struct e ge[6]; struct pk gp[4]; int *gpp[8];
NI int id(int x) { return x; }
NI int twice(int x) { return 2 * x; }
NI int six(int a, int b, int c, int d, int e, int f) { return a + 2 * b + 3 * c + 4 * d + 5 * e + 6 * f; }
/* dup'ed lvalues */
NI int A1(int *p, int i, int n) { int s = 0, k; for (k = 0; k < n; k++) { p[i] += k; p[k] ^= p[i]; p[i + 1]++; s += p[k]++ + --p[i]; p[k] <<= 1; p[i] -= p[k] >> 3; } return s + p[i] + p[i + 1]; }
NI int A2(char *c, short *h, int i, int n) { int s = 0, k; for (k = 0; k < n; k++) { c[i] += k * 37; h[k] -= c[i]; c[k]++; s += c[i]-- + h[k]++; h[i] *= 3; c[k] |= h[i]; } return s + c[i] + h[i]; }
NI ll A3(ll *w, int i, int n) { ll s = 0; int k; for (k = 0; k < n; k++) { w[i] += (ll)k << 33; w[k] ^= w[i] + k; s += w[k]++ - --w[i]; w[k] *= 3; } return s + w[i]; }
NI double A4(float *f, double *d, int i, int n) { double s = 0; int k; for (k = 0; k < n; k++) { f[i] += k * 0.5f; d[k] -= f[i]; f[k]++; s += d[k]++ + f[i]--; d[i] *= 1.5; } return s + d[i] + f[i]; }
NI int A5(struct e *e, int i, int n) { int s = 0, k; for (k = 0; k < n; k++) { struct e *q = &e[k % 3];
    e[i].first += k; e[i].c += q->first; q->h -= e[i].c; e[i].w += (ll)q->h << 20; q->f += e[i].first; e[i].d -= q->f; q->b1 += k; e[i].b2 ^= q->b1 * 77; q->arr[k & 3] += e[i].b2; e[i].in.a[k % 3] += q->arr[(k + 1) & 3]; q->in.s += e[i].in.a[1]; e[i].in.c ^= q->in.s;
    s += e[i].first + e[i].c + q->h + (int)e[i].w + (int)q->f + (int)e[i].d + q->b1 + e[i].b2 + q->arr[k & 3] + e[i].in.a[k % 3] + q->in.s + e[i].in.c; } return s; }
NI int A6(struct pk *p, int i, int n) { int s = 0, k; for (k = 0; k < n; k++) { struct pk *q = &p[k & 1]; p[i].i += k * 3; q->d += p[i].i; p[i].w -= (ll)q->d; q->h ^= (short)p[i].w; p[i].f += q->h; q->c += (char)p[i].f; s += p[i].i + (int)q->d + (int)p[i].w + q->h + (int)p[i].f + q->c; } return s; }
/* addresses open across calls, ?:, &&, statement expressions */
NI int B1(int *p, int i, int n) { int s = 0, k; for (k = 0; k < n; k++) { p[i] = id(k) + p[k]; p[k] += twice(p[i]); g[k + i] = six(p[k], g[i], k, i, p[i], g[k]); g[i] += k & 1 ? p[k] : g[k + 1]; p[k] = (k && p[i]) || g[k]; g[k] -= ({ int t = p[i] + k; t * 2; }); s += g[k] + p[k]; } return s; }
NI int B2(int **pp, int i, int j, int n) { int s = 0, k; for (k = 0; k < n; k++) { pp[i][j] += pp[k & 3][k & 7]; pp[k & 3][j] -= id(pp[i][k & 7]); s += pp[i][j] * pp[k & 3][j] + *pp[i] + pp[j & 3][0]; } return s; }
NI int B3(struct e *e, int i, int n) { int s = 0, k; for (k = 0; k < n; k++) { s += e[i].fn(e[k % 3].first) + e[k % 3].fn(k); s += (*e[i].p += k); s += e[i].p[k & 3]; e[k % 3].p[i] ^= e[i].fn(s); } return s; }
/* pressure: many open addresses at once */
NI int C1(int i, int j, int n) { int s = 0, k; for (k = 0; k < n; k++) { s += g[i] + (g[j] + (g[k] + (gc[i] + (gs[j] + (g[k + 1] + (gc[k] + (gs[i + 1] + (g[j + 1] + id(g[i + 2]))))))))); g[k] = g[i] - (gc[j] * (gs[k] - (g[j] ^ (g[i + 1] | (gc[k] & (gs[j] + (g[k + 2] - twice(gc[i])))))))); } return s; }
NI int C2(int *p, int *q, int i, int j) { return (p[i] < q[j]) + (p[j] > q[i]) * 2 + ((p[i] == q[i]) + g[i] + (g[j] + (g[i + j] + (p[i + j] + (q[i + j] + id(p[0])))))) * 4 + (p[i] < g[j] ? q[i] : q[j]); }
/* constant offsets at the edges */
NI int D1(char *b, int n) { int s = 0, k; int *p = (int *)(b + 4096); short *h = (short *)(b + 4096); ll *w = (ll *)(b + 4096); float *f = (float *)(b + 4096); double *d = (double *)(b + 4096);
  for (k = 0; k < n; k++) { p[-64] += k; p[-63] ^= p[-64]; *(int *)((char *)p - 255) += 3; *(int *)((char *)p - 256) += 5; *(int *)((char *)p + 4091) += 7; *(int *)((char *)p + 4092) += 9; p[1023] += p[-1]; p[1024] -= p[1023];
    h[-128] += k; h[2047] -= h[-128]; *(short *)((char *)h + 4095) += 11; w[-32] += (ll)k << 40; *(ll *)((char *)w + 4088) += w[-32]; *(ll *)((char *)w + 4091) -= 1; w[511] ^= w[-31]; *(ll *)((char *)w - 255) += 5;
    f[-60] += 1.5f; *(float *)((char *)f + 4091) += f[-60]; f[1022] -= 2; d[-30] += 0.25; *(double *)((char *)d + 4085) += d[-30]; *(double *)((char *)d + 4091) += 1; d[510] -= 3;
    s += p[-64] + p[-63] + p[1023] + p[1024] + h[-128] + h[2047] + (int)w[-32] + (int)(w[511] >> 32) + (int)f[-60] + (int)f[1022] + (int)d[-30] + (int)d[510]; } return s; }
NI int D2(int *p, int i) { int *q = p + 4 + 8; char *c = (char *)p + 3; return *(p + 4 + 8) + c[5] + (p + i)[2] + p[i + 1] + *(q - 3 + i) + *(int *)((char *)(p + i) + 8) + (&p[i])[1] + (&q[-2])[i] + *(int *)((i << 2) + (char *)p) + *(int *)((char *)p + (i << 2) + 4); }
/* shifts in sums that are no addresses */
NI int E1(int i, int j, unsigned u, int n) { int s = 0, k; for (k = 0; k < n; k++) { int t = i << 2; s += (i << 1) + j; s ^= j + (k << 3); s += (i << 2) + (i << 2); s -= (u << 3) + (j << 1); s += t + (t << 1); s ^= (k << 2) + 12; s += ((i + k) << 1) + ((j - k) << 2) + (id(k) << 3) + (twice(j) << 1); s += (signed char)(k << 2) + j; s += (i << 4) + (j << 0) + (k << 31); i += s & 3; j ^= k; u += s; } return s; }
int main(void) {
  static int a[64]; static char c[64]; static short h[64]; static ll w[16]; static float f[16]; static double d[16]; static int rows[4][8]; static int *pp[4]; static char big[8300]; int i;
  for (i = 0; i < 64; i++) a[i] = g[i] = i * 7 - 50, c[i] = gc[i] = i * 3, h[i] = gs[i] = i * 100 - 3000;
  for (i = 0; i < 16; i++) w[i] = gl[i] = ((ll)i << 35) - i, f[i] = gf[i] = i * 0.5f, d[i] = gd[i] = i * 1.25;
  for (i = 0; i < 6; i++) { ge[i].first = i; ge[i].p = a + i; ge[i].fn = i & 1 ? twice : id; ge[i].w = i; ge[i].f = i; ge[i].d = i; }
  for (i = 0; i < 32; i++) rows[i / 8][i % 8] = i * i; for (i = 0; i < 4; i++) pp[i] = rows[i];
  for (i = 0; i < 8300; i++) big[i] = i * 13;
  { int r1, r2, r4; ll r3;
  r1 = A1(a, 20, 9); r2 = A2(c, h, 21, 9); r3 = A3(w, 9, 8); r4 = (int)(A4(f, d, 9, 8) * 16); printf("A %d %d %lld %d\n", r1, r2, r3, r4);
  r1 = A5(ge, 4, 12); r2 = A6(gp, 2, 9); printf("A %d %d\n", r1, r2);
  r1 = B1(a, 30, 9); r2 = B2(pp, 2, 5, 9); r4 = B3(ge, 5, 7); printf("B %d %d %d\n", r1, r2, r4);
  r1 = C1(3, 5, 9); r2 = C2(a, g, 3, 4); printf("C %d %d\n", r1, r2);
  r1 = D1(big, 5); r2 = D2(a, 3); printf("D %d %d\n", r1, r2);
  r1 = E1(3, 4, 5, 9); printf("E %d\n", r1); }
  return 0; }
