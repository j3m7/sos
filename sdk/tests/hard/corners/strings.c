// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
typedef long long ll; typedef unsigned long long ull; typedef unsigned u;
static u h = 1; static void T(u x) { h = h * 31u + x; } static void T2(ull x) { T((u)x); T((u)(x >> 32)); }
#define NI __attribute__((noinline))
#define SHOW(s) do { printf("%s %u\n", s, h); h = 1; } while (0)
static unsigned char A[400], C[400], R[400]; volatile int one = 1;
static void fill(void) { for (int i = 0; i < 400; i++) A[i] = i * 7 + 3, C[i] = R[i] = i * 13 + 5; } static void same(const char *s, int a, int b, int n) { for (int i = 0; i < 400; i++) if (C[i] != R[i]) { printf("%s %d %d %d: at %d\n", s, a, b, n, i); exit(1); } }
static int sg(int x) { return (x > 0) - (x < 0); }
int main(void) { int a, b, n, i;
 for (a = 0; a < 8; a++) for (b = 0; b < 8; b++) for (n = 0; n < 140; n += n < 40 ? 1 : 7) { fill(); void *r = memcpy(C + 16 + a, A + 9 + b, n * one); for (i = 0; i < n; i++) R[16 + a + i] = A[9 + b + i]; if (r != C + 16 + a) printf("returns\n"); same("memcpy", a, b, n); } SHOW("memcpy");
 for (a = 0; a < 40; a += a < 9 ? 1 : 5) for (b = 0; b < 40; b += b < 9 ? 1 : 5) for (n = 0; n < 90; n += n < 20 ? 1 : 11) { fill(); unsigned char t[100]; memmove(C + 20 + a, C + 20 + b, n * one); for (i = 0; i < n; i++) t[i] = R[20 + b + i]; for (i = 0; i < n; i++) R[20 + a + i] = t[i]; same("memmove", a, b, n); } SHOW("memmove");
 for (a = 0; a < 8; a++) for (n = 0; n < 200; n++) { fill(); memset(C + 30 + a, n * 37 + 256, n * one); for (i = 0; i < n; i++) R[30 + a + i] = (unsigned char)(n * 37); same("memset", a, 0, n); } SHOW("memset");
 for (a = 0; a < 8; a++) for (b = 0; b < 8; b++) for (n = 0; n < 40; n++) for (i = 0; i <= n; i += 1 + i / 5) { memset(A, 'x', 200); memset(C, 'x', 200); A[a + n] = C[b + n] = 0; if (i < n) A[a + i] = i & 1 ? 200 : 'a'; char *p = (char *)A + a, *q = (char *)C + b;
  T(sg(memcmp(p, q, n * one)) + 1); T(sg(strcmp(p, q)) + 1); T(sg(strncmp(p, q, i * one)) + 1); T(sg(strncmp(p, q, (i + 1) * one)) + 1); T(sg(strncmp(p, q, 1000 * one)) + 1); T(strlen(p)); } SHOW("compare");
 for (a = 0; a < 4; a++) for (n = 0; n < 30; n++) { memset(A, 'q', 99); memset(C, '.', 99); A[a + n] = 0; A[a + n / 2] = n ? 'z' : 0; strcpy((char *)C + 5, (char *)A + a); T(strlen((char *)C + 5)); char *z = strchr((char *)C + 5, 'z'); T(z ? z - (char *)C : 999); strcat((char *)C + 5, "abc"); T(C[5 + n + 2]); z = strrchr((char *)C + 5, 'q'); T(z ? z - (char *)C : 999); strncpy((char *)C + 40, (char *)A + a, 12); for (i = 38; i < 56; i++) T(C[i]); z = memchr(A + a, 'z', n); T(z ? z - (char *)A : 77); z = strstr((char *)C + 5, "abc"); T(z ? z - (char *)C : 55); } SHOW("others");
 { static char big[70000]; memset(big, 1, sizeof big); big[65535] = 9; memmove(big + 1, big, 69999); T(big[65536]); memcpy(big + 3, big + 40000, 29000); T(big[25539]); for (u s = 0, k = 0; k < 70000; k++) s += big[k], k == 69999 ? T(s) : (void)0; } SHOW("large"); return 0; }
