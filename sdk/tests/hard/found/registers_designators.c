// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdio.h>
#define NI __attribute__((noinline))
struct w { int *a[2]; int *b; int k[2]; };
NI int D1(int n) { int x = n, y = n + 1, i; int *a[2] = { [0] &x, [1] &y }; for (i = 0; i < 3; i++) { x += i; y += x; *a[i & 1] += 2; } return x * 100 + y; }
NI int D2(int n) { int x = n, y = 3, i, s = 0; int *a[2][2] = { [1] { [0] &x }, [0] { 0, [1] &y } }; for (i = 0; i < 3; i++) { x += i; y += x; *a[1][0] += 1; s += *a[0][1]; } return x * 100 + y + s; }
NI int D3(int n) { int x = n, y = 2, z = 5, i, s = 0; int t[4] = { 1, 2, 3, 4 }; struct w v = { .a = { [1] &x }, .b = &y, .k = { [0] t[1] & z, [1] t[z & 3] & x } };
  for (i = 0; i < 3; i++) { x += i; y += x; z += y; *v.a[1] += 1; *v.b += 2; s += v.k[0] + v.k[1] + (t[i] & z) + (t[i] &x); } return x * 100 + y + s + z; }
NI int D4(int n) { int x = n, y = 7, z = 1, i, s = 0; int t[3] = { 1, 2, 3 };
  for (i = 0; i < 3; i++) { int *q[3] = { [2] &z, [ sizeof t & 1 ] = &y, [ 3 & 1 ] &x }; x += t[i] & y; y += (int[]){ [1] x & 3, [0] 9 }[i & 1] & z + 14; *q[2] += x; if (q[1]) *q[1] += 1; if (q[0]) *q[0] += 3; s += x + y + z; } return s; }
NI int D5(int n) { int x = n, y = 1, z = 2, i, s = 0; int t[2] = { 4, 6 }; for (i = 0; i < 4; i++) { s += t[i & 1] & x; s += (t[0], t[1] & y + z); x += s & 7; y++; z += y; } return s + x + y + z; }
int main(void) { printf("%d %d %d %d %d\n", D1(3), D2(4), D3(5), D4(6), D5(7)); return 0; }
