// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdio.h>
#define NI __attribute__((noinline))
struct node { struct node *next; int v; };
NI int one(int x) { return x + 1; }
NI int two(int x, int y) { return x * 3 + y; }
char gc; short gs; unsigned char guc; int ga[64];
NI int K1(int y, int n) { int s = 0; char c = 0; short h = 0; unsigned char u = 0; signed char sc = 0; while (n--) { s += (c = y); s += (h = y); s += (u = y); s += (sc = y); y = y * 7 + 300; s += c + h + u + sc; } return s; }
NI int K2(int y, int n) { int s = 0; while (n--) { s += (gc = y); s += (gs = y); s += (guc = y); y = y * 7 + 300; s ^= (gc = ++y) + (gs = ++y); s += two((gc = y), (gs = y)); } return s + gc + gs + guc; }
NI int K3(int i, int y, int n) { int s = 0, x = 0; while (n--) { s += -(++i); s += ~(x = y); s += !(++i); s += (char)(++i); s += (short)(x = y); s += (int)((long long)(++i) >> 1); s += (int)(float)(++i); s += (++i) & 0xff; s += (++i) << 3; s += (x = y) >> 2; s += (unsigned char)(x = y); y = y * 5 + 999; } return s + i + x; }
NI int K4(int i, int y, int n) { int s = 0, x = 0; while (n--) { i &= 31; y &= 31; s += ga[++i]; s += ga[x = y]; ga[++i] = s; ga[x = y + 1] += 3; s += two(++i, x = y); s += ++i < (x = y); s += n & 1 ? ++i : (x = y); x += ++i; x = y = ++i; s += x + y; } return s + i; }
NI int K5(struct node *p, struct node *q, int n) { int s = 0; struct node *r; while (n--) { s += (r = q)->v; s += (*(r = p)).v; s += (r = p->next) ? r->v : 0; p = (q = p)->next ? p->next : p; s += p->v + q->v; } return s; }
NI int K6(int *p, int *q, int n) { int s = 0; while (n--) { s += *++p; s += (*++p)++; *p++ = *++q; s += *p-- + *--q; s += p[1] + q[-1]; } return s; }
NI int K7(int i, int n) { int s = 0; while (n--) { if (n & 1) return ++i; s += i; i += 2; } return i = s; }
NI long long K8(int x, int y, int n) { long long l = 0; while (n--) { l += (long long)x * y; l += (unsigned)x; l ^= ++x; l += (x = y); y += 7; l -= x--; } return l; }
NI int K9(char *p, int n) { int s = 0; char c; while (n--) { c = *p++; s += c; s += (c = *p); c++; s += c; s += (gc = c); } return s; }
NI int K10(unsigned y, int n) { int s = 0; _Bool b = 0; while (n--) { s += (b = y); s += (b = y & 2); y = y * 3 + 1; s += b; } return s; }
int main(void)
{
    struct node nd[4]; int i, arr[64];
    for (i = 0; i < 4; i++) { nd[i].next = i < 3 ? &nd[i + 1] : 0; nd[i].v = i * 100 + 1; }
    for (i = 0; i < 64; i++) ga[i] = arr[i] = i * 5 + 2;
    printf("K %d %d %d %d %d\n", K1(250, 7), K2(250, 7), K3(100, 300, 7), K4(3, 9, 7), K5(nd, nd + 1, 6));
    printf("K %d %d %d %lld %d %d\n", K6(arr, arr + 20, 7), K7(5, 8), K7(5, 0), K8(70000, 90000, 7), K9("registers!!", 5), K10(5, 7));
    return 0;
}
