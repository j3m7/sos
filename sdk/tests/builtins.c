/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Julio Martinez
 *
 * The compiler's own functions with constants, which it computes, and with values it doesn't know, for which there must be
 * something to call: it links, and gives the same, at each level (names.sh).
 */
#include <stdio.h>
#include <string.h>
#include <strings.h>

static char size[__builtin_bswap16(0x0300)];
static int swapped = __builtin_bswap32(0x01020304), plain = __builtin_abs(-5);

#define SUM(v, w, s)                                                                                                               \
    (__builtin_ffs(v) + 100 * __builtin_ffsll(w) + 10000 * ffs(v) + __builtin_popcount(v) + 3 * __builtin_clz(v) +                 \
     5 * __builtin_ctz(v) + 7 * __builtin_popcountll(w) + 11 * __builtin_clzll(w) + 13 * __builtin_ctzll(w) +                      \
     17 * __builtin_parity(v) + 19 * (int)__builtin_strlen(s) + 23 * (int)strlen(s))

__attribute__((noinline)) static int unknown(int v, long long w, const char *s) { return SUM(v, w, s); }

int main(void) {
    printf("%zu %x %d\n", sizeof size, (unsigned)swapped, plain);
    printf("%d %d\n", SUM(40, 1LL << 35 | 1LL << 50, "some"), unknown(40, 1LL << 35 | 1LL << 50, "some"));
    printf("%d %d %d %d %d %d\n", ffs(0), __builtin_ffs(0), __builtin_ffs(size[0]), ffs(-1), ffsl(1L << 30), __builtin_ffsl(6 + size[0]));
    for (int i = 0; i < 64; i += 9)
        printf("%d %d ", ffsll(1LL << i), __builtin_ffsll(-1LL << i));
    printf("\n");
    return 0;
}
