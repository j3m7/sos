// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
typedef long long ll; typedef unsigned long long ull; typedef unsigned u;
static u h = 1; static void T(u x) { h = h * 31u + x; } static void T2(ull x) { T((u)x); T((u)(x >> 32)); }
#define NI __attribute__((noinline))
#define SHOW(s) do { printf("%s %u\n", s, h); h = 1; } while (0)
int main(void) { u x = 12345; unsigned char *p[64] = { 0 }; int n[64] = { 0 }; for (int i = 0; i < 6000; i++) { x = x * 1664525u + 1013904223u; int k = x >> 26, s = (x >> 8) % (i % 50 ? 300 : 9000) + 1; if (!p[k]) { p[k] = i & 1 ? malloc(s) : calloc(s, 1); if (!p[k]) { puts("no memory"); return 1; } if (!(i & 1)) for (int j = 0; j < s; j++) if (p[k][j]) { puts("not cleared"); return 1; } memset(p[k], k, s); n[k] = s; if ((size_t)p[k] & 7) { puts("not aligned"); return 1; } } else { for (int j = 0; j < n[k]; j++) if (p[k][j] != k) { printf("damaged %d %d\n", i, k); return 1; } if (x & 512) { p[k] = realloc(p[k], s); for (int j = 0; j < s && j < n[k]; j++) if (p[k][j] != k) { puts("realloc"); return 1; } memset(p[k], k, s); n[k] = s; } else { free(p[k]); p[k] = 0; } } T(n[k]); } for (int k = 0; k < 64; k++) free(p[k]); SHOW("heap"); return 0; }
