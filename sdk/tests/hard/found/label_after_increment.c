// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdio.h>
__attribute__((noinline)) int A9(int c, int n) { int i = 0, j = 0; while (n--) { ({ if (c) goto L; i++; L:; }); j += i; c = !c; } return i * 100 + j; }
int main(void) { printf("%d %d\n", A9(1, 9), A9(0, 9)); return 0; }
