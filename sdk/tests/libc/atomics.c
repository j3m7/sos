// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// <stdatomic.h> with variables of each size in static memory, on the heap and on the stack: the same lines with the PC's library and with
// ours, and each operation ends. libc.sh runs it where strex never stores, as in PSRAM.
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#define ALL(type, name)                                                                                        \
    static _Atomic type s_##name;                                                                              \
    static void name(_Atomic type *at, const char *where) {                                                    \
        type want = 7, got;                                                                                    \
        atomic_store(at, 250);                                                                                 \
        printf(#name " %s: %lld", where, (long long)atomic_exchange(at, 7));                                   \
        printf(" %lld", (long long)atomic_fetch_add(at, 125));                                                 \
        printf(" %lld", (long long)atomic_fetch_sub(at, 5));                                                   \
        printf(" %lld", (long long)atomic_fetch_or(at, 0x40));                                                 \
        printf(" %lld", (long long)atomic_fetch_and(at, 0x6f));                                                \
        printf(" %lld", (long long)atomic_fetch_xor(at, 0x11));                                                \
        printf(" %d", atomic_compare_exchange_strong(at, &want, 9));                                           \
        printf(" %lld", (long long)want);                                                                      \
        while (!atomic_compare_exchange_weak(at, &want, (type)(want + 1)))                                     \
            ;                                                                                                  \
        got = atomic_load(at);                                                                                 \
        printf(" %lld %d\n", (long long)got, (int)atomic_is_lock_free(at));                                    \
    }                                                                                                          \
    static void all_##name(void) {                                                                             \
        _Atomic type here, *there = (_Atomic type *)malloc(sizeof *there);                                                     \
        name(&s_##name, "static");                                                                             \
        name(&here, "stack");                                                                                  \
        name(there, "heap");                                                                                   \
        free(there);                                                                                           \
    }

ALL(signed char, s8)
ALL(unsigned char, u8)
ALL(short, s16)
ALL(unsigned short, u16)
ALL(int, s32)
ALL(unsigned, u32)

int main(void) {
    static atomic_flag flag = ATOMIC_FLAG_INIT;
    all_s8(), all_u8(), all_s16(), all_u16(), all_s32(), all_u32();
    printf("%d", atomic_flag_test_and_set(&flag));
    printf(" %d", atomic_flag_test_and_set(&flag));
    atomic_flag_clear(&flag);
    printf(" %d\n", atomic_flag_test_and_set(&flag));
    return 0;
}
