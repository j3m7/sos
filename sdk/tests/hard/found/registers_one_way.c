// SPDX-License-Identifier: GPL-3.0-or-later
/* Register variables changed on one way only, where C says in which order things happen. */
#include <stdio.h>
int G[8] = { 3, 1, 4, 1, 5, 9, 2, 6 };
int r1(int x, int c) { return x ?: (x = 5, x + 1); }
int r2(int x, int c) { int y = c ? x : (x = 5, 7); return y + x; }
int r3(int x, int c) { int y = (c && (x = 9)) ? x : x + 1; return y * 100 + x; }
int r5(int x, int c) { int i = x; int r = (c ? i++ : --i) + 0; return r * 10 + i; }
int r6(int x, int c) { int i = x; return (i++, c) ? i : (i += 2, i); }
int r7(int x, int c) { int i = x, j = c, n = 0; for (;;) { int r = (i > j) ? ({ if (j++ > 2) break; i; }) : ({ if (i++ > 3) break; j; }); if (r > 5 || n++ > 20) return r + n * 1000; } return i * 10 + j; }
int r8(int x, int c) { int i = x, r = 0; r = (i > c) + ({ int w = i; if (c > 1) { i = 40; goto out; } w; }); i += 100; out: return r * 1000 + i; }
int r9(int x, int c) { int i = x & 7, r = 0; r = G[i] + ({ int w = 2; if (c > 1) { i = 0; goto out; } if (c < 0) return i; w; }); i += 100; out: return r * 1000 + i; }
int r10(int x, int c) { int i = x, j = c; return (i ?: (j = 8)) + (j ?: (i = 7)) * 10 + i * 100 + j * 1000; }
int r11(int x, int c) { int i = x, j = 0, k; for (k = 0; k < 4; k++) j += (k == c) ? (i = k, 5) : (i > k ? i : ({ if (k == x) continue; i += 1; }));  return i * 100 + j; }
int main(void)
{
    int x, c; unsigned h;
#define RUN(f) for (h = 0, x = -1; x < 7; x++) for (c = -1; c < 5; c++) { int v = f(x, c); h = h * 31 + v; if (x < 2 && c < 2) printf("%d ", v); } printf(#f " %u\n", h);
    RUN(r1) RUN(r2) RUN(r3) RUN(r5) RUN(r6) RUN(r7) RUN(r8) RUN(r9) RUN(r10) RUN(r11)
    return 0;
}
