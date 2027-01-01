// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdio.h>
#define NI __attribute__((noinline))
typedef long long ll;
int g[64];
NI int id(int x) { return x; }
#ifdef __TINYC__
#define TCC2(i, k, p) (({ i << 2; L2:; }) + k + *({ p + k; L3:; }))
#else
#define TCC2(i, k, p) ((i << 2) + k + *(p + k))
#endif
/* records that must not outlive what they describe */
NI int S1(int *p, int i, int c, int n) { int s = 0, k; for (k = 0; k < n; k++) {
    (void)(p + i); s += *(int *)(sizeof(p[i]) + (char *)p); (void)(i << 2); s += (i << 2) + k; s += 0 ? p[i] : k; s += 1 ? k : p[i + 1]; if (0) { s += p[i]; }
    s += *({ p + i; }); s += *({ if (c) s++; p + k; }); s += *(c ? p + i : p + k); s += *(p + (c ? i : k)); s += *((s++, p) + i);
    s += *({ int *t = p + i; L1: t; }); s += TCC2(i, k, p); s += (c && k) ? *(p + i + 1) : *(p + k - 1 + 1);
    s += (k & 1 ? p : g)[i] + (c ? g : p)[k] + *(k & 2 ? &p[i] : &g[k]); c = !c; } return s; }
/* offsets that merge, also below zero */
NI int S2(int *p, int i, int x) { char *c = (char *)p; return *(p + 8 - 12 + i) + p[-1 + i] + *(p + i - 1) + *(p - i + 9) + *(int *)(c + 4 + 4 + 4 - 8) + *(int *)(c + 4092 - 4088 + 4) + (p + 2)[i - 1] + (&p[i + 1])[-1]
    + (x - (-2147483647 - 1)) + (x + 2147483647) + (int)(((unsigned)x << 3) + 0x80000000u) + *(int *)((char *)(p + i) - 4 + 260 - 256) + p[i + 0] + (i + 0 + p)[1]; }
/* two-dimensional, long long and narrow indexes */
NI int S3(int (*m)[8], ll w, unsigned char b, short h, int n) { int s = 0, k; for (k = 0; k < n; k++) { s += m[k & 3][b & 7] + m[b & 3][k & 7] + m[w & 3][h & 7] + (*m)[b & 7] + m[1][k & 7] + m[k & 3][2]; m[b & 3][h & 7] += k; m[k & 3][w & 7] ^= s; b += 3; h -= 5; w += 0x100000001LL; } return s; }
/* variables that change while an address is open: only compiled, C leaves the order open */
NI int S4(int *p, int i, int n) { int s = 0, k, j = 1; for (k = 0; k < n; k++) { int *q = p + k; p[i] = (i = (i + 1) & 7, s); q[j] += (j ^= 1, k); s += p[j] + (j = (j + 1) & 3) + q[i] * (q = p + 1, 2) + p[i] + (i ^= 2); } return s + i + j; }
#ifdef __TINYC__
/* operands in memory for the assembler */
NI int S5(int *p, int i, int n) { int s = 0, k, t; for (k = 0; k < n; k++) { __asm__("ldr %0, %1" : "=r"(t) : "m"(p[i])); s += t; __asm__("ldr %0, %1" : "=r"(t) : "m"(p[k + 1])); s += t; __asm__("str %1, %0" : "=m"(p[i + 1]) : "r"(s)); __asm__("ldr %0, %1" : "=r"(t) : "m"(g[k])); s ^= t; i = (i + 3) & 15; } return s; }
#else
NI int S5(int *p, int i, int n) { int s = 0, k; for (k = 0; k < n; k++) { s += p[i]; s += p[k + 1]; p[i + 1] = s; s ^= g[k]; i = (i + 3) & 15; } return s; }
#endif
int main(void) { static int a[64], m[4][8]; int i, r1, r2, r3, r4, r5; for (i = 0; i < 64; i++) a[i] = g[i] = i * 7 - 50; for (i = 0; i < 32; i++) m[i / 8][i % 8] = i * i - 9;
  r1 = S1(a + 8, 5, 1, 9); r2 = S2(a + 20, 3, 77); r3 = S3(m, 5, 2, 9, 9); printf("S %d %d %d\n", r1, r2, r3);
  r5 = S5(a, 2, 9); printf("S5 %d\n", r5);
  for (i = 0, r1 = 0; i < 64; i++) r1 = r1 * 31u + a[i] + g[i] * 7 + m[(i / 8) & 3][i % 8]; 
  printf("mem %d\n", r1); return 0; }
