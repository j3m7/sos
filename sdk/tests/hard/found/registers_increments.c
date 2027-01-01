// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdio.h>
struct big { int a[20000]; };
struct mid { int a[100]; };
#define NI __attribute__((noinline))
int sink;
NI int one(int x) { return x + 1; }
NI int A1(int c, int n) { int i = 0, j = 0; while (n--) { ({ if (c) i++; }); j += i; c = !c; } return i * 100 + j; }
NI int A2(int c, int n) { int i = 0, j = 0; while (n--) { ({ i++; }); j += i; c = !c; } return i * 100 + j; }
NI int A3(int c, int n) { int i = 0, j = 0; while (n--) { c ? i++ : j++; j += i; c = !c; } return i * 100 + j; }
NI int A4(int c, int n) { int i = 0, j = 0; while (n--) { (void)(c ? i++ : 0); j += i; c = !c; } return i * 100 + j; }
NI int A5(int c, int n) { int i = 0, j = 0; while (n--) { c || i++; j += i; c = !c; } return i * 100 + j; }
NI int A6(int c, int n) { int i = 0, j = 0; while (n--) { if (c) i++; else j++; j += i; c = !c; } return i * 100 + j; }
NI int A7(int c, int n) { int i = 0, j = 0; while (n--) { switch (c) { case 0: i++; case 1: j++; break; default: i++; } j += i; c = (c + 1) % 3; } return i * 100 + j; }
NI int A8(int c, int n) { int i = 0, j = 0; do i++; while (--n); L: i++; j += 2; if (i < 40) goto L; return i * 100 + j + c; }
NI int A10(int c, int n) { int i = 0, j = 0; while (n--) { i++, j++; j += i; c ? i++ : (c = 0, j++); c = !c; } return i * 100 + j; }
NI long A11(struct big *p, struct mid *q, int n) { struct big *p0 = p; struct mid *q0 = q; while (n--) { p++; q++; if (n & 1) p--; q--; q++; } return (p - p0) * 1000 + (q - q0); }
NI int A12(int c, int n) { int i = 0, j = 0; for (; n; n--, i++) { if (c) continue; j++; if (j > 5) break; c = !c; } return i * 100 + j; }
NI int A13(int c, int n) { int i = 0, j = 0; while (n--) { int k = ({ i++; }); j += k; k = ({ if (c) i++; i++; }); j += k; c = !c; } return i * 100 + j; }
NI int A14(int c, int n) { int i = 0, j = 0; while (n--) { c ? (void)i++ : (void)j++; j += i; c ? ({ i++; }) : ({ j++; }); c = !c; } return i * 100 + j; }
NI int A15(int c, int n) { int i = 0, j = 0; while (n--) { c && one(i) && i++; j += i; c = !c; (c && n) ? i++ : i--; 1 ? i++ : j++; 0 ? i++ : j++; } return i * 100 + j; }
NI int A16(char *s, int n) { int i = 0; char *p = s; while (*p) p++; while (n--) { p--; i += *p; p++; p--; } return i + (p - s); }
int main(void)
{
    static struct big b[4]; static struct mid m[8];
    printf("%d %d %d %d\n", A1(0, 9), A1(1, 9), A2(0, 9), A3(1, 9));
    printf("%d %d %d %d\n", A4(0, 9), A4(1, 9), A5(0, 9), A5(1, 9));
    printf("%d %d %d %d\n", A6(0, 9), A6(1, 9), A7(0, 9), A7(1, 9));
    printf("%d %d\n", A8(0, 9), A10(1, 9));
    printf("%ld %d %d %d\n", A11(b, m, 7), A12(0, 9), A12(1, 9), A13(1, 9));
    printf("%d %d %d %d %d\n", A13(0, 9), A14(0, 9), A14(1, 9), A15(0, 9), A15(1, 9));
    printf("%d\n", A16("hello world", 5));
    return 0;
}
