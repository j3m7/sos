// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <stdlib.h>
#define NI __attribute__((noinline))
struct node { struct node *next; int v; short s; char c; };
struct pair { int a, b; };
struct wide { int a[5]; };
int gi = 7; int garr[8] = {1, 2, 3, 4, 5, 6, 7, 8};
NI int one(int x) { return x + 1; }
NI int two(int x, int y) { return x * 3 + y; }
/* B: a variable changes while something of it waits on the value stack */
NI int B1(int *p, int c, int n) { int s = 0; while (n--) { s += *p + (c ? (p++, 1) : 2); c = !c; } return s; }
NI int B2(int *p, int c, int n) { int s = 0; while (n--) { s += *p + (c && p++); c = !c; } return s; }
NI int B3(int *p, int c, int n) { int s = 0; while (n--) { s += *p + ({ if (c) p++; 1; }); c = !c; } return s; }
NI int B4(struct node *p, int n) { int s = 0; while (p) { s += p->v + p->s + p->c; p = p->next; n++; } return s + n; }
NI int B5(int y, int c, int n) { int a = 0, b = 0, s = 0; while (n--) { a = b = y; s += (a = y) + ({ if (c) y++; 1; }); s += ++y + ({ if (c) y = 3; 1; }); c = !c; s += a + b; } return s + y; }
NI int B6(char *d, const char *s) { char *d0 = d; while ((*d++ = *s++)) ; return d - d0; }
NI int B7(int x, int n) { int s = 0; while (n--) { x = x; s += x; x = x + x; x += x; x -= 3; x = -x; x = ~x; x = !x + x; } return s + x; }
NI int B8(int *p, int n) { int s = 0, i; for (i = 0; i < n; i++) { int t = p[i]; s += t; t = *p; s += t; t = gi; s += t; t = garr[i & 7]; s += t; p[i] = s; } return s; }
NI int B9(void **p) { int n = 0; while (p) { p = *p; n++; } return n; }
NI int B10(int x, int y, int n) { int s = 0; while (n--) { s += (x = y) + (y = x + 1); s += x++ + y--; s += --x - ++y; } return s + x + y; }
NI int B11(int *p, int n) { int s = 0; while (n--) { s += *p++; s += (*p)++; s += *--p; s += ++*p; } return s; }
NI int B12(int x, int n) { int s = 0; while (n--) { s += (x += 2) * (x -= 1); s += x << 2 | x >> 1; s += x % 7 + x / 3; s ^= x; } return s; }
/* C: scopes and names */
NI int C1(int n) { int s = 0; while (n--) { s += ({ int t = one(n); t; }) + ({ int u = one(n + 1); u; }); s += ({ ({ int t = one(n); t; }); }) + ({ int t = one(n + 2); t; }); } return s; }
NI int C2(int n) { int s = 0, t = 5; while (n--) { { int t = n; s += t; t++; s += t; } s += t; { int t = s; t &= 15; s += t; { int t = 1; s += t; t++; s += t; } s += t; } t++; } return s + t; }
NI int C3(int n) { int s = 0; { int a = n; a++; a++; s += a; } { char *a = "xyz"; a++; s += *a; a++; s += *a; } { long long a = n; a <<= 33; a += 5; s += (int)(a >> 31); } { struct pair a = {1, 2}; a.a += n; a.b += a.a; s += a.b; } return s; }
NI int C4(int n) { int s = 0, i; for (i = 0; i < n; i++) { int k = i; switch (({ int t = k + 1; t; })) { case 1: { int t = 5; s += t; t++; s += t; } break; case 2: { int q = 9; s += q; q--; s += q; } default: s += k; k++; s += k; } } return s; }
NI int C5(int n) { int s = 0; for (int i = 0; i < n; i++) { for (int i = 0; i < 3; i++) s += i; s += i; } for (int i = n; i; i--) s += i; return s; }
/* D: parameters */
NI int D1(int a, int b, int c, int d, int e, int f, int g) { int s = 0; while (a--) { s += b + c + d; s += e + f + g; e++; g--; } return s; }
NI int D2(int a, long long b, int c, long long d, int e) { int s = 0; while (a--) { s += c + e; s += (int)(b >> 3) + (int)d; c++; e += c; } return s; }
NI int D3(int unused1, int a, int unused2, int b) { int s = 0; while (a--) { s += b; b += a; } return s; }
NI int D4(struct pair p, int a, struct wide w, int b) { int s = 0; while (a--) { s += b + p.a + w.a[4]; b += p.b; } return s; }
NI struct wide D5(int a, int b) { struct wide w; int i; for (i = 0; i < 5; i++) { w.a[i] = a + b; a += b; b++; } return w; }
NI int D6(int n, ...) { va_list ap; int s = 0, i; va_start(ap, n); for (i = 0; i < n; i++) { int v = va_arg(ap, int); s += v; s ^= i; v++; s += v; } va_end(ap); return s; }
int D7(a, b, c) int a; char b; int c; { int s = 0; while (a--) { s += b + c; c += b; } return s; }
NI int D8(char a, short b, unsigned char c, int d) { int s = 0; while (d--) { s += a + b + c; a++; b--; c += 3; } return s; }
NI int D9(int a, int b, int c, int d, int e) { int s = 0; while (a--) { s += e; e += a; } return s + one(e); }
NI double D10(double x, int n, float f, int m) { double s = 0; while (n--) { s += x * m + f; m++; x += m; } return s; }
NI long long D11(int a, int b) { long long s = 0; while (a--) { s += (long long)b * b; b += a; s += b; } return s; }
/* E: calls */
NI int E1(int (*f)(int), int n) { int s = 0; while (n--) { s += f(n); s += (*f)(s); s += f(f(n)); } return s; }
NI int E2(int (*f)(int, int), int (*g)(int), int n) { int s = 0; while (n--) { s += f(g(n), g(s)); f = n & 1 ? two : f; s += f(n, s); } return s; }
NI int E3(int n) { int a = n, b = n + 1; if (n <= 0) return 1; a += E3(n - 1); b += E3(n - 2); a += b; b += a; return a + b; }
static int cmp(const void *a, const void *b) { int x = *(const int *)a, y = *(const int *)b; int r = 0; if (x < y) r = -1; if (x > y) r = 1; return r; }
NI int E4(int n) { int a[16], i, s = 0; for (i = 0; i < 16; i++) a[i] = (i * 7 + n) % 16; qsort(a, 16, sizeof a[0], cmp); for (i = 0; i < 16; i++) s = s * 3 + a[i]; return s; }
NI int E5(int a, int b, int n) { int s = 0; while (n--) { s += two(a, b) + two(b, a); s += D1(1, a, b, s, a, b, n); a++; b += a; } return s; }
int main(void)
{
    int arr[40]; struct node nd[4]; void *ch[4]; char buf[32]; int i; struct wide w;
    for (i = 0; i < 40; i++) arr[i] = i * 3 + 1;
    for (i = 0; i < 4; i++) { nd[i].next = i < 3 ? &nd[i + 1] : 0; nd[i].v = i * 100; nd[i].s = -i; nd[i].c = 'a' + i; ch[i] = i < 3 ? &ch[i + 1] : 0; }
    printf("B %d\n", B4(nd, 2));     /* B1, B2, B3, B5, B10 and B12 are only compiled: C leaves their order open */
    printf("B %d %s %d %d %d\n", B6(buf, "registers"), buf, B7(5, 7), B8(arr, 12), B9(ch));
    printf("B %d\n", B11(arr, 6));
    printf("C %d %d %d %d %d\n", C1(5), C2(6), C3(9), C4(6), C5(7));
    printf("D %d %d %d %d\n", D1(3, 1, 2, 3, 4, 5, 6), D2(3, 1000, 2, 3000, 4), D3(99, 5, 98, 2), D4((struct pair){3, 4}, 4, (struct wide){{1, 2, 3, 4, 5}}, 6));
    w = D5(2, 3);
    printf("D %d %d %d %d %d %d\n", w.a[0], w.a[4], D6(5, 10, 20, 30, 40, 50), D7(3, 'x', 2), D8(-3, 300, 250, 6), D9(4, 0, 0, 0, 11));
    printf("D %d %lld\n", (int)D10(1.5, 5, 2.25f, 3), D11(7, 100000));
    printf("E %d %d %d %d %d\n", E1(one, 6), E2(two, one, 6), E3(12), E4(3), E5(1, 2, 5));
    return 0;
}
