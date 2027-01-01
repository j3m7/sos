// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdio.h>
#define NI __attribute__((noinline))
NI int B1(int c, int n) { int i = 0, j = 0; while (n--) { j += ({ if (c) goto L; i++; L: j++; 0; }); j += i; c = !c; } return i * 100 + j; }
NI int B2(int c, int n) { int i = 0, j = 0; while (n--) { j += ({ int k = 3; i++; do { j += 2; } while (--k); j; }); c = !c; } return i * 100 + j; }
NI int B3(int c, int n) { int i = 0, j = 0; while (n--) { j += ({ int k = 3; i++; do j += 2; while (--k); j & 3; }); c = !c; } return i * 100 + j; }
NI int B4(int c, int n) { int i = 0, j = 0; while (n--) { j += ({ int k = 3; i++; for (;;) { j += 2; if (!--k) break; } j & 3; }); c = !c; } return i * 100 + j; }
NI int B5(int c, int n) { int i = 0, j = 0; while (n--) { j += ({ int k = 3; i++; while (1) { j += 2; if (!--k) break; } j & 3; }); c = !c; } return i * 100 + j; }
NI int B6(int c, int n) { int i = 0, j = 0; while (n--) { j += ({ int k = c; i++; { L: j += 2; } if (k++ < 2) goto L; j & 3; }); c = !c; } return i * 100 + j; }
NI int B7(int c, int n) { int i = 0, j = 0; while (n--) { j += ({ switch (c) { case 0: i++; case 1: j++; } i++; 1; }); c = !c; } return i * 100 + j; }
NI int B8(int c, int n) { int i = 0, j = 0; while (n--) { ({ if (c) goto L; i++; L: i++; }); j += i; c = !c; } return i * 100 + j; }
int main(void)
{
    printf("%d %d %d %d\n", B1(0, 9), B1(1, 9), B2(0, 9), B3(1, 9));
    printf("%d %d %d %d\n", B4(0, 9), B5(1, 9), B6(0, 9), B6(1, 9));
    printf("%d %d %d %d\n", B7(0, 9), B7(1, 9), B8(0, 9), B8(1, 9));

    return 0;
}
