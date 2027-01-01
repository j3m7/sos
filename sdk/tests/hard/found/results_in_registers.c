// SPDX-License-Identifier: GPL-3.0-or-later
/* Results made in a variable's register: the cases where the last instruction isn't all there is to the value. */
#include <stdio.h>

unsigned char gb[16] = { 3, 250, 17, 128, 255, 0, 9, 77, 200, 1, 2, 3, 4, 5, 6, 7 };
signed char gsb[8] = { -3, 120, -128, 5, 0, -1, 99, -77 };
short gh[8] = { -300, 400, -32768, 32767, 5, -6, 700, -8 };
unsigned short guh[8] = { 65535, 400, 32768, 1, 5, 60000, 700, 8 };
int gw[16] = { 10, -20, 30, -40, 50, -60, 70, -80, 90, 100, 110, 120, 130, 140, 150, 160 };
char gc = -5; unsigned char guc = 201; short gs = -1234; unsigned short gus = 54321; int gi = 77;
long long gll = 0x123456789abcdefLL;
struct bits { unsigned a : 5; int b : 7; unsigned c : 11; int d : 9; } gbits = { 21, -40, 1500, -200 };
int sink;

/* six variables and more, so that the high registers take part */
int many(int a, int b, int c, int d)
{
    int e, f, g, h, i, j;
    e = a + b; f = b - c; g = c * d; h = d ^ a; i = a & ~b; j = b | c;
    e = e + f * 3; f = f - (g >> 2); g = g ^ (h << 3); h = h + i - j; i = i * 5 + e; j = j - f + g;
    a = e & f; b = f | g; c = g + h; d = h - i;
    e = a + j; f = b + i; g = c + h; h = d + g; i = e ^ f; j = g ^ h;
    return a + 3 * b + 5 * c + 7 * d + 11 * e + 13 * f + 17 * g + 19 * h + 23 * i + 29 * j;
}

/* the old value is still wanted, or the result is wanted twice */
int old_and_twice(int a, int b, int c)
{
    int t, u, v, w;
    t = a; a = t * 3 + a; u = a; a = a - b; v = u + a;
    w = t = a * b; w = w + t; u = v = w - c; t = (u = v ^ a) + v;
    a = (b = a + c) * (t = c - 1);
    v = (w = a + 1) + (u = b * 2) + t;
    return a + 3 * b + 5 * c + 7 * t + 11 * u + 13 * v + 17 * w;
}

/* values that come from two ways */
int two_ways(int a, int b, int c)
{
    int x, y, z, w, v, u;
    x = a ? b + c : b - c; y = a && b; z = a || c; w = !b; v = b < c; u = (a, b + 1);
    x = x + (a > b ? (y = c + 1) : (y = c - 1));
    z = (a < b) + (w = b + c); v = (b != c) * 4 + (u = a - c);
    w = w + ((a == 0) ? x : y); u = u ^ (a >= c && b <= c);
    x = 1 ? x + a : y + b; y = 0 ? x + a : y + b; z = z + 0 * sizeof(w = u);
    v = (a & 1) ? v : (v = v + 100, v - a);
    return x + 3 * y + 5 * z + 7 * w + 11 * v + 13 * u;
}

/* what is loaded as char or short, and extended */
int loads(int i, int n)
{
    int a = 0, b = 0, c = 0, d = 0, e = 0, sum = 0;
    unsigned char *p = gb; short *q = gh;
    for (; i < n; i++) {
        a = gb[i & 15]; b = gsb[i & 7]; c = gh[i & 7]; d = guh[i & 7];
        e = gb[a & 15]; a = gsb[e & 7]; i = i + (gb[i & 15] & 1);
        sum = sum + a + b * 3 + c * 5 + d * 7 + e;
        a = (signed char)sum; b = (unsigned char)sum; c = (short)sum; d = (unsigned short)sum;
        sum = sum ^ (a + b + c + d);
        e = p[i & 7]; p = gb + (e & 7); c = *q; q = gh + (c & 7); d = q[1 - (c & 1)];
        a = gc; b = guc; c = c + gs; d = d + gus; e = e + gi;
        sum = sum + a * 2 + b + c + d + e;
        a = gbits.a; b = gbits.b; c = gbits.c; d = gbits.d;
        sum = sum * 3 + a + b + c + d;
    }
    return sum;
}

/* from 64 bits */
int wide(int a, int b, long long x, long long y)
{
    int lo, hi, m, s, t, u;
    lo = (int)(x + y); hi = (int)((x + y) >> 32); m = (int)(x * y); s = (int)(x << (a & 31)); t = (int)(y >> (b & 31));
    u = (int)(x - gll); lo = lo + (int)((unsigned long long)a * (unsigned)b); hi = hi ^ (int)(((long long)a * b) >> 32);
    m = m + (int)(x / (b | 1)); s = s - (int)(y % ((a & 63) | 1)); t = t + (x < y) + (int)(-x); u = u + (int)(~y) + (int)!x;
    return lo + 3 * hi + 5 * m + 7 * s + 11 * t + 13 * u;
}

/* division, remainder, shifts by a variable, the store and its test together */
int tests_after(int a, int b, int c)
{
    int n = 0, r, q, s, k;
    r = a % (b | 1); q = a / (c | 1); s = a << (b & 15); k = (unsigned)a >> (c & 15);
    if ((r = r - q) < 0) n += 1;
    if ((q = q & s)) n += 2;
    while ((k = k - 300) > 0) n += 4;
    if ((s = s + b) == c) n += 8;
    do n += 16; while ((a = a - 1000) > b);
    for (k = 0; (r = r + 7) < 40; k = k + 2) n += 32;
    s = (r = q * 3) ? (q = r + 1) : (q = r - 1);
    return n + r * 3 + q * 5 + s * 7 + k * 11 + a;
}

/* beside i++, sums taken into an address, shifts taken into an operand */
int folds(int i, int j, int *p, unsigned char *cp)
{
    int a, b, c, d, e, f;
    a = i++ + 1; b = *p++ + 2; c = (i++, j + 1); d = p[i & 3]; e = (&p[j & 3])[2]; f = *(cp + (i & 3) + 3);
    a = a + (j << 2); b = (i << 3) + b; c = c - (j << 1); d = d ^ (i << 4); e = e + p[(j & 1) + 1]; f = f + cp[(a & 3) + (b & 3)];
    i = cp[i & 7]; j = p[j & 3]; p = p + (i & 1); cp = cp + (j & 3);
    a = a + *p; b = b + *cp; c = c + p[1]; d = d + cp[1]; e = e + i--; f = f + --j;
    return a + 3 * b + 5 * c + 7 * d + 11 * e + 13 * f + i + j;
}

/* labels and jumps right behind a store */
int places(int a, int b, int n)
{
    int x = 0, y = 1, z = 2;
again:
    x = a + b;
    if (n & 1) goto odd;
    y = x ^ n; z = y + a;
    goto join;
odd:
    y = x - n; z = y * b;
join:
    a = z + 1;
    switch (n & 3) {
    case 0: b = a + x; break;
    case 1: b = a - y; /* on into the next */
    case 2: b = b ^ z; break;
    default: b = a & x;
    }
    x = ({ int t = a * b; t = t + 1; t - y; });
    y = b + ({ int t = x ^ z; if (n > 100) return t; t + 2; });
    if (--n > 0) goto again;
    return x + 3 * y + 5 * z + 7 * a + 11 * b;
}

int main(void)
{
    int i;
    for (i = 0; i < 4; i++)
        printf("M %d %d\n", many(i * 7 - 3, 100 - i, i * i + 1, -5 * i + 2), many(-i, i << 20, 0x7fff0000 + i, 3));
    for (i = 0; i < 4; i++)
        printf("O %d %d\n", old_and_twice(i + 1, 5 - i, i * 9), old_and_twice(-1000 * i, 77, i - 2));
    for (i = 0; i < 6; i++)
        printf("T %d %d %d\n", two_ways(i % 3, i - 2, 2 - i), two_ways(0, i, 3), two_ways(i, 0, i & 1));
    i = loads(0, 9); printf("L %d\n", i);
    i = loads(3, 40); printf("L %d\n", i);
    for (i = 0; i < 4; i++)
        printf("W %d %d\n", wide(i * 5 + 1, 31 - i, gll * (i + 1), -gll + i), wide(-i, i + 2, i, -1LL << (i * 9)));
    for (i = 0; i < 6; i++)
        printf("A %d %d\n", tests_after(i * 1234 - 2000, i - 3, 2 * i), tests_after(5000 - i, 7 * i, i * i));
    for (i = 0; i < 4; i++)
        printf("F %d %d\n", folds(i, 3 - i, gw + i, gb + i), folds(-i, i * 5, gw + 2 * i, gb + 3));
    for (i = 0; i < 5; i++)
        printf("P %d %d\n", places(i, 9 - i, i + 1), places(-i * 3, i, 6 - i));
    return 0;
}
