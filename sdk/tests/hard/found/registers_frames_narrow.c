// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <alloca.h>
#include <setjmp.h>
#define NI __attribute__((noinline))
struct pair { int a, b; };
NI int one(int x) { return x + 1; }
NI int six(int a, int b, int c, int d, int e, int f) { return a + 2 * b + 3 * c + 4 * d + 5 * e + 6 * f; }
NI int fill(char *p, int n) { memset(p, n, n); return p[n - 1]; }
/* G: the stack pointer moves */
NI int G1(int n) { int s = 0, i; for (i = 1; i < n; i++) { char *p = alloca(i * 8); s += fill(p, i * 8); } return s + n; }
NI int G2(int n) { int s = 0, i; for (i = 1; i < n; i++) { char v[i * 4]; s += fill(v, i * 4); s += sizeof v; } return s + n; }
NI int G3(int n) { int r = fill(alloca(n), n); r += fill(alloca(n + 8), n); return r + n; }
NI int G4(int n) { int r = n; char big[600]; r += fill(big, 100); r += fill(alloca(n), n); r += big[5]; return r + n; }
NI int G5(int n) { int r = n, k = 3; while (k--) { r += fill(__builtin_alloca(n + k), n); r += six(r, k, n, r, k, n); } return r + n; }
NI int G6(int n, int a, int b, int c, int d, int e) { int r = fill(alloca(n), n); r += e; r += e + d; e++; return r + e; }
/* H: frames of many sizes */
NI int H0(void) { return 5; }
NI int H1(int a) { a++; a++; a++; return a; }
NI int H2(int a, int b) { a += b; b += a; a += b; b += a; return a + b; }
NI int H3(int a, int b, int c) { a += b; b += c; c += a; a += b; b += c; c += a; return a + b + c; }
NI int H4(int a, int b, int c, int d) { a += d; b += a; c += b; d += c; a += d; b += a; c += b; d += c; return a + b + c + d; }
NI int H5(int a, int b, int c, int d) { int e = a; e += d; a += e; b += a; c += b; d += c; e += d; a += e; b += a; c += b; d += c; return a + b + c + d + e; }
NI int H6(int a, int b, int c, int d) { int e = a, f = b; f += e; e += d; a += e; b += a; c += b; d += c; e += d; f += c; a += e; b += a; c += b; d += c; f += d; return a + b + c + d + e + f; }
NI int H7(int a, int b, int c, int d) { int e = a, f = b, g = c; g += f; g += e; f += e; e += d; a += e; b += a; c += b; d += c; e += d; f += c; a += e; b += a; c += b; d += c; f += d; g += a; return a + b + c + d + e + f + g + one(g); }
NI int H8(int a) { char buf[500]; int i; for (i = 0; i < 500; i++) buf[i] = i + a; return buf[a] + buf[499]; }
NI int H9(int a) { char buf[516]; int i; for (i = 0; i < 516; i++) buf[i] = i + a; return buf[a] + buf[515]; }
NI int H10(int a) { char buf[5000]; int i; for (i = 0; i < 5000; i++) buf[i] = i + a; return buf[a] + buf[4999]; }
NI int H11(int a) { int i, s = 0; for (i = 0; i < a; i++) s += six(i, a, s, i, a, s) + six(1, 2, 3, 4, 5, i); return s; }
NI long long H12(int a) { long long s = 1; int i; for (i = 0; i < a; i++) s = s * 3 + i; return s; }
NI float H13(int a) { float s = 1; int i; for (i = 0; i < a; i++) s = s * 1.5f + i; return s; }
NI struct pair H14(int a) { struct pair p = {0, 0}; int i; for (i = 0; i < a; i++) { p.a += i; p.b ^= p.a; } return p; }
NI int H15(int a) { int x1 = a, x2 = a + 1, x3 = a + 2; char c1 = a; short s1 = a * 3; long long l1 = a; double d = a; x1 += x2; x2 += x3; x3 += x1; c1 += x1; s1 += x2; l1 += x3; d += l1; x1 += c1; x2 += s1; x3 += (int)d; return x1 + x2 + x3 + c1 + s1 + (int)l1; }
/* J: narrow reads and other types' views */
NI int J1(int x, int n) { int s = 0; while (n--) { s += (char)x + (unsigned char)x + (short)x + (unsigned short)x; s += (signed char)x; x = x * 31 + 7; s += !x + -x + ~x; s += x ? 3 : 4; s += (x > 5) + (x < n) + (x == s); } return s; }
NI int J2(int x, int n) { int s = 0; char c = -3; unsigned short u = 65000; signed char sc = -100; while (n--) { x = c; s += x; x = u; s += x; x = sc; s += x; c++; u++; sc++; x = (char)s; s += x; x = (unsigned char)s; s += x; } return s; }
NI int J3(unsigned x, int y, int n) { int s = 0; while (n--) { s += x / 3 + x % 5 + y / 3 + y % 5; s += x >> 3; s += y >> 3; s += x << (n & 7); x += 0x90000000u; y -= 0x10000000; s += x > (unsigned)y; s += (long long)x * y >> 32; s += (int)((float)y / 3); } return s; }
NI int J4(int x, int n) { long long l = 0; double d = 0; while (n--) { l += x; d += x; l *= x; x += 3; d *= 1.5; } return (int)l + (int)d + x; }
/* N: code that isn't made */
NI int N1(int x, int n) { int s = 0; while (n--) { if (0) x = 5; s += sizeof(x = 9); s += 1 ? x : (x = 7); s += 0 ? (x = 8) : x; x++; if (1) s += x; else x = 0; s += 0 && (x = 1); s += 1 || (x = 2); } return s + x; goto L; { int y = 3; y++; y++; L: y++; x += y; } return x; }
NI int N2(int x) { int s = 0; for (;;) { s += x; x--; if (x < 0) return s; } { int dead = 5; dead++; dead++; s += dead; } return s; }
/* O: inline functions and jumps */
static inline int inl(int a, int b) { int s = 0; while (a--) { s += b; b += a; } return s; }
static inline __attribute__((always_inline)) int inl2(int a, int b) { int s = 0; while (a--) { s += b; b ^= a; } return s; }
NI int O1(int n) { int s = 0, i; for (i = 0; i < n; i++) s += inl(i, s) + inl2(i, n); return s; }
static jmp_buf jb;
NI void thrower(int n) { int a = n, b = n; a += b; b += a; a += b; if (a > 10) longjmp(jb, a); }
NI int O2(int n) { int s = 0, i; volatile int k = 0; for (i = 0; i < n; i++) s += i; if (!setjmp(jb)) { k = s; thrower(n); k += 1000; } else k += 5; return k + s; }
NI int O3(int n) { int s = 0, i = 0, j; top: if (i >= n) goto out; for (j = 0; j < 3; j++) { if (j == 2) goto next; s += j + i; } next: i++; goto top; out: return s; }
NI int O4(int n) { static void *tab[] = { &&a, &&b, &&c }; int s = 0, i = 0; again: goto *tab[i % 3]; a: s += 1; goto step; b: s += 10; goto step; c: s += 100; step: i++; if (i < n) goto again; return s; }
int main(void)
{
    struct pair p;
    printf("G %d %d %d\n", G2(9), G4(24), G6(24, 1, 2, 3, 4, 5));
    printf("H %d %d %d %d %d %d %d %d\n", H0(), H1(1), H2(1, 2), H3(1, 2, 3), H4(1, 2, 3, 4), H5(1, 2, 3, 4), H6(1, 2, 3, 4), H7(1, 2, 3, 4));
    p = H14(9);
    printf("H %d %d %d %d %lld %d %d %d %d\n", H8(3), H9(3), H10(3), H11(6), H12(20), (int)H13(9), p.a, p.b, H15(40));
    printf("J %d %d %d %d\n", J1(12345, 9), J2(1, 9), J3(77, -99, 9), J4(3, 9));
    printf("N %d %d\n", N1(3, 5), N2(6));
    printf("O %d %d %d %d\n", O1(7), O2(9), O3(5), O4(8));
    return 0;
}
