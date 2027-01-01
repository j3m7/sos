// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
typedef long long ll; typedef unsigned long long ull; typedef unsigned u;
static u h = 1; static void T(u x) { h = h * 31u + x; } static void T2(ull x) { T((u)x); T((u)(x >> 32)); }
#define NI __attribute__((noinline))
#define SHOW(s) do { printf("%s %u\n", s, h); h = 1; } while (0)
#include <stdarg.h>
struct s3 { char c[3]; }; struct s8 { int a, b; }; struct s12 { int a[3]; }; struct sd { double d; char c; };
NI static u va(const char *f, ...) { va_list a, b; va_start(a, f); va_copy(b, a); for (int k = 0; k < 2; k++) { const char *p; for (p = f; *p; p++) { va_list *q = k ? &b : &a; switch (*p) { case 'i': T(va_arg(*q, int)); break; case 'l': T2(va_arg(*q, ll)); break; case 'd': T((int)(va_arg(*q, double) * 64)); break; case 's': T(strlen(va_arg(*q, char *))); break;
 case '3': T(va_arg(*q, struct s3).c[2]); break; case '8': T(va_arg(*q, struct s8).b); break; case 'c': T(va_arg(*q, struct s12).a[1]); break; case 'D': T((int)va_arg(*q, struct sd).d); break; case 'p': T(*va_arg(*q, int *)); } } } va_end(a); va_end(b); return h; }
NI static int pr(char *o, int n, const char *f, ...) { va_list a; va_start(a, f); int r = vsnprintf(o, n, f, a); va_end(a); return r; } NI static int after(int a, ll b, int c, ...) { va_list v; va_start(v, c); ll x = va_arg(v, ll); int y = va_arg(v, int); va_end(v); return (int)(a + b + c + x * 2 + y * 3); } NI static int af(double d, ...) { va_list v; va_start(v, d); int r = va_arg(v, int); double e = va_arg(v, double); va_end(v); return r + (int)(d * e); }
int main(void) { struct s3 a = { { 1, 2, 3 } }; struct s8 b = { 8, 9 }; struct s12 c = { { 5, 6, 7 } }; struct sd d = { 2.5, 1 }; int n = 42; char o[200]; float f = 1.5f; char ch = -3; unsigned short us = 65535;
 va("iildi", 1, 2, 3ll << 33, 2.5, 4); va("lil", 1ll, 2, 3ll); va("idids", 1, f, ch, 3.25, "hello"); SHOW("plain"); va("3i8lc", a, 1, b, 5ll, c); va("i8i8", 1, b, 2, b); va("iiic", 1, 2, 3, c); va("Did3", d, us, 1.0, a); va("iDpl", 1, d, &n, 1ll << 62); SHOW("structures");
 printf("%d\n", pr(o, 200, "%d %lld %5.2f %s %c %x %-6d| %06u %e %g", -5, -1ll << 40, 3.14159, "str", 'x', 255u, 7, 123u, 12345.678, 1e-5)); puts(o); printf("%d %s\n", pr(o, 10, "%s%s", "abcdefgh", "ijklm"), o); printf("%d %d\n", after(1, 2, 3, 4ll, 5), af(1.5, 3, 4.0)); printf("%d %d %d %d %d %d %d %d %d %lld %d %f\n", 1, 2, 3, 4, 5, 6, 7, 8, 9, 10ll, 11, 12.0); return 0; }
