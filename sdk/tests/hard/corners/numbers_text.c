// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
typedef long long ll; typedef unsigned long long ull; typedef unsigned u;
static u h = 1; static void T(u x) { h = h * 31u + x; } static void T2(ull x) { T((u)x); T((u)(x >> 32)); }
#define NI __attribute__((noinline))
#define SHOW(s) do { printf("%s %u\n", s, h); h = 1; } while (0)
#include <math.h>
static int up(const void *a, const void *b) { double x = *(double *)a, y = *(double *)b; return (x > y) - (x < y); }
int main(void) { static const double V[] = { 0.1, 1.0 / 3, 2.5, 3.5, 0.5, 1e21, 1e22, 1e23, 123456789012345678.0, 5e-324, 2.2250738585072014e-308, 1.7976931348623157e308, 9.995, 0.045, 1e-7, 999999.5, 0.000099995 }; for (int i = 0; i < 17; i++) { printf("%.17g %g %.2f %.0f %e\n", V[i], V[i], V[i] < 1e30 ? V[i] : 1, V[i] < 1e30 ? V[i] : 1, V[i]); char b[40]; sprintf(b, "%.17g", V[i]); if (strtod(b, 0) != V[i]) printf("comes back wrong: %s\n", b); }
 static const char *const S[] = { "1e400", "-1e-400", "0x1.8p3", "9007199254740993", "9007199254740992.9999", "2.2250738585072011e-308", "4.9e-324", "1.00000000000000011102230246251565", "1.00000000000000011102230246251566", "  -12.5e1x" }; for (int i = 0; i < 10; i++) { char *e; double d = strtod(S[i], &e); ull x; memcpy(&x, &d, 8); printf("%016llx %d\n", x, (int)(e - S[i])); }
 for (int i = -20; i < 21; i++) { double x = i * 0.37, k; int e; T((int)(floor(x) * 2 + ceil(x) * 3 + trunc(x) * 5)); T((int)(modf(x, &k) * 1024)); T((int)(frexp(x, &e) * 4096) + e); T((int)(ldexp(x, 5))); T((int)(fmod(x * 1e6, 7.25) * 64)); T((int)lround(x)); } SHOW("rounding"); double a[60]; for (int i = 0; i < 60; i++) a[i] = (i * 7919 % 101) / 8.0 - 5; qsort(a, 60, 8, up); for (int i = 0; i < 60; i++) T((int)(a[i] * 8)); double k = a[17]; T((double *)bsearch(&k, a, 60, 8, up) != 0); SHOW("sorted"); printf("%lld %llu %d %lx\n", strtoll("-9223372036854775808", 0, 10), strtoull("18446744073709551615", 0, 10), atoi(" -42z"), strtoul("ffFF", 0, 16)); return 0; }
