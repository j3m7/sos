// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdio.h>
#include <string.h>
#define NI __attribute__((noinline))
typedef long long ll;
struct t { int a; }; struct s { int a, b; }; struct u3 { int a, b, c; };
struct node { int v; struct node *next; int (*fn)(struct s, int); int (*one)(struct t); int arr[6]; char name[5]; short h; ll w; };
int g[64]; short gs[64]; char gc[64]; struct node gn[8]; int (*gtab[4])(struct s, int); int (*gone[4])(struct t);
NI int id(int x) { return x; }
NI int h2(struct s x, int n) { return x.a + 10 * x.b + 100 * n; }
NI int h2b(struct s x, int n) { return x.a * n - x.b; }
NI int h1(struct t x) { return x.a + 1; }
NI int h1b(struct t x) { return x.a * 3; }
NI int six(int a, int b, int c, int d, int e, int f) { return a + 2 * b + 3 * c + 4 * d + 5 * e + 6 * f; }
NI ll mix(int a, ll b, int c, ll d) { return a + b * 3 + c * 5 + d * 7; }
NI double fmix(int a, double b, float c, int d) { return a + b * 2 + c * 4 + d; }
/* a large frame: what is put aside lies far from the frame pointer */
NI int F1(int *p, int i, int n) { int buf[400]; int s = 0, k; for (k = 0; k < 400; k++) buf[k] = k * 3 - i;
  for (k = 0; k < n; k++) { p[id(i)] = id(k) + buf[id(k) * 40]; buf[id(k) + 300] += p[id(i) + 1] + id(g[id(k)]); g[id(k + 8)] -= id(buf[id(k) + 300]) ? id(p[i]) : id(buf[k]);
    s += g[i] + (g[k] + (buf[k] + (gc[i] + (gs[k] + (g[k + 1] + (buf[k + 50] + (gs[i + 1] + (g[k + 2] + id(buf[i + 2] + (g[id(k)] + (buf[id(i)] + (gc[id(k)] + (gs[id(i)] + (g[id(k) + 1] + id(1)))))))))))))));
    buf[id(k)] = p[id(i)] < g[id(k)] ? buf[id(k) + 1] : g[id(i)]; s += buf[id(k)] * six(p[id(i)], buf[id(k)], g[id(i)], gc[id(k)], gs[id(i)], buf[id(k) + 300]); } return s; }
/* the function's entry is an open address; structures go to the registers */
NI int F2(struct node *n, int i, int k) { struct s w = { i, k }; struct t v = { k }; int s = 0, j;
  for (j = 0; j < k; j++) { s += n[i].fn(w, j) + n[j & 3].one(v) + gtab[j & 3](w, i) + gone[id(j) & 3](v) + n[id(i)].fn(w, n[id(j) & 3].one(v)) + (n + id(i))->next->fn(w, j) + n[i].next[j & 1].one(v) + gn[id(j) & 7].fn(w, gn[id(i)].one(v)); w.a += s & 7; v.a ^= j; } return s; }
/* arguments that are open addresses, of all kinds */
NI ll F3(struct node *n, int *p, ll *w, double *d, float *f, int i, int k) { ll s = 0; int j;
  for (j = 0; j < k; j++) { s += six(p[i], p[j], n[i].v, n[j & 3].arr[j % 6], n[i].name[j % 5], n[j & 3].h); s += mix(p[id(i)], w[id(j) & 7], n[id(i)].arr[id(j) % 6], n[id(j) & 3].w) + mix(p[j], w[i], p[i], w[j & 7]);
    s += (ll)fmix(p[id(j)], d[id(i)], f[id(j) & 7], n[id(i)].h) + (ll)fmix(p[i], d[j & 7], f[i], p[j]); w[id(j) & 7] += n[id(i)].w++ - --n[id(j) & 3].w; d[id(i)] += f[id(j) & 7]++; } return s; }
/* i++ and p++ with the address */
NI int F4(int *p, int *q, char *c, int n) { int s = 0, i = 0, j = 3, k; int *a = p, *b = q; char *e = c;
  for (k = 0; k < n; k++) { p[i++] += 2; s += p[i++]; q[j++] = p[i] + k; s += q[--j] + q[j + 1]; *a++ = *b++ + 1; s += *a++ + *--b; *e++ ^= k; s += *e++ + e[-2] + e[1]; a[-1] += b[1]; s += a[-1] * (*b++ & 3); (*a)++; s += (*a)-- + ++*a; a -= 2; e -= 2; i -= 1; b -= 1; c[i] = p[j++]++; j -= 1; } return s + i + j + (a - p) + (b - q) + (e - c); }
/* scopes, x * 1, and variables that change while an address is open */
NI int F5(int *p, int n) { int s = 0, k, i = 2; for (k = 0; k < n; k++) {
    s += ({ int *q = p + k; q; })[i] + ({ int z = k * 3; z; }); s += *({ int *q = p + i, m = k & 3; q + m; }) * ({ int z = 50 + k, y = z + n; y ^ z; });
    ({ int *q = p + k; q; })[i] = ({ int z = s & 15, y = z + 1; z * y; }); s += p[i * 1] + p[k * 1 + 0] + (p + 0)[i | 0] + (i * 1) + p[(k << 0) + 1];
    { int *q = p + k; int r = q[i]; { int z = r + i; int y = z * 2; s += q[i] + y; q[i] = z; } } { int m = k + 1, o = m * 2, w = o + m; s += p[m & 7] + p[o & 7] + p[w & 7]; }
    i = (i + 1) & 3; } return s; }
NI int F6(struct node *n, int i, int k) { int s = 0, j; struct node *q; for (j = 0; j < k; j++) { q = &n[j & 3]; s += q->next->next->v + n[i].next->arr[j % 6] + q->next->name[j % 5] + (int)q->next->w + q->next->next->h; q->next->v += j; n[i].next->next->arr[j % 6] ^= s; n[j & 3].next->w += (ll)s << 8; q = q->next; s += q->arr[q->v & 3] + q->next->arr[q->next->v % 5 & 3]; } return s; }
int main(void) {
  static int a[64], b[64]; static char c[64]; static ll w[8]; static double d[8]; static float f[8]; int i, r1, r2, r4, r5, r6; ll r3;
  for (i = 0; i < 64; i++) a[i] = g[i] = i * 7 - 50, b[i] = 90 - i * 5, c[i] = gc[i] = i * 3, gs[i] = i * 100 - 3000;
  for (i = 0; i < 8; i++) { w[i] = ((ll)i << 35) - i; d[i] = i * 1.25; f[i] = i * 0.5f; gn[i].v = i * 11; gn[i].next = &gn[(i + 3) & 7]; gn[i].fn = i & 1 ? h2 : h2b; gn[i].one = i & 2 ? h1 : h1b; gn[i].h = -i * 9; gn[i].w = -(ll)i << 33; memcpy(gn[i].name, "abcd", 5); for (r1 = 0; r1 < 6; r1++) gn[i].arr[r1] = i * 10 + r1; }
  for (i = 0; i < 4; i++) gtab[i] = i & 1 ? h2b : h2, gone[i] = i & 1 ? h1 : h1b;
  r1 = F1(a, 20, 9); r2 = F2(gn, 2, 7); r3 = F3(gn, a, w, d, f, 3, 9); r4 = F4(a, b, c, 9); r5 = F5(b, 9); r6 = F6(gn, 1, 9);
  printf("F %d %d %lld %d %d %d\n", r1, r2, r3, r4, r5, r6);
  for (i = 0, r1 = 0; i < 64; i++) r1 = r1 * 31 + a[i] + b[i] * 3 + c[i] * 5 + g[i] * 7; for (i = 0; i < 8; i++) r1 = r1 * 31 + (int)w[i] + (int)d[i] + (int)f[i] + gn[i].v + (int)gn[i].w + gn[i].arr[i % 6];
  printf("mem %d\n", r1); return 0; }
