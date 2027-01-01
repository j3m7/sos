// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdio.h>
#define NI __attribute__((noinline))
typedef long long ll;
int g[64]; short gs[64]; char gc[64];
NI int id(int x) { return x; }
NI int F1(int *p, int i, int n) { int s = 0, k;
  p[id(i)] = id(3) + g[id(2)]; g[id(i)] += p[id(i) + 1] + (g[id(1)] + (gc[id(2)] + (gs[id(3)] + (g[id(4)] + (gc[id(5)] + id(g[id(6)]))))));
  { int buf[1300]; for (k = 0; k < 1300; k++) buf[k] = k * 3 - i;
    for (k = 0; k < n; k++) { p[id(i)] = id(k) + buf[id(k) * 40]; buf[id(k) + 300] += p[id(i) + 1] + id(g[id(k)]); g[id(k + 8)] -= id(buf[id(k) + 300]) ? id(p[i]) : id(buf[k]);
      s += g[i] + (g[k] + (buf[k] + (gc[i] + (gs[k] + (g[k + 1] + (buf[k + 50] + (gs[i + 1] + (g[k + 2] + id(buf[i + 2] + (g[id(k)] + (buf[id(i)] + (gc[id(k)] + (gs[id(i)] + (g[id(k) + 1] + id(1)))))))))))))));
      buf[id(k)] = p[id(i)] < g[id(k)] ? buf[id(k) + 1] : g[id(i)]; s += buf[id(k)] * (p[id(i)] + (buf[id(k)] ^ (g[id(i)] + (gc[id(k)] - (gs[id(i)] * (buf[id(k) + 300] + id(k))))))); gc[id(k)] += p[id(k)]++ + gs[id(i)]--; } }
  return s; }
int main(void) { static int a[64]; int i, r; for (i = 0; i < 64; i++) a[i] = g[i] = i * 7 - 50, gc[i] = i * 3, gs[i] = i * 100 - 3000;
  r = F1(a, 20, 9); printf("F %d\n", r); for (i = 0, r = 0; i < 64; i++) r = r * 31u + a[i] + gc[i] * 5 + g[i] * 7 + gs[i]; printf("mem %d\n", r); return 0; }
