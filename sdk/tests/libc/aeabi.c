// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The memory functions of the run-time ABI (libc/aeabi.S), each by its name: every length to 70 at every alignment it allows, against a
// byte at a time; nothing written beside it, and the registers kept that a call has to keep. The PC has none: there they are made of its own.
#include <setjmp.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

typedef void copy_t(void *, const void *, size_t);
typedef void set_t(void *, size_t, int);
typedef void clear_t(void *, size_t);
#ifdef __arm__
copy_t __aeabi_memcpy, __aeabi_memcpy4, __aeabi_memcpy8, __aeabi_memmove, __aeabi_memmove4, __aeabi_memmove8;
set_t __aeabi_memset, __aeabi_memset4, __aeabi_memset8;
clear_t __aeabi_memclr, __aeabi_memclr4, __aeabi_memclr8;
#else
#define COPY(name, f) static void name(void *d, const void *s, size_t n) { f(d, s, n); }
#define SET(name) static void name(void *d, size_t n, int c) { memset(d, c, n); }
#define CLEAR(name) static void name(void *d, size_t n) { memset(d, 0, n); }
COPY(__aeabi_memcpy, memcpy) COPY(__aeabi_memcpy4, memcpy) COPY(__aeabi_memcpy8, memcpy)
COPY(__aeabi_memmove, memmove) COPY(__aeabi_memmove4, memmove) COPY(__aeabi_memmove8, memmove)
SET(__aeabi_memset) SET(__aeabi_memset4) SET(__aeabi_memset8)
CLEAR(__aeabi_memclr) CLEAR(__aeabi_memclr4) CLEAR(__aeabi_memclr8)
#endif

enum { MOST = 70, SIZE = 128 };
static _Alignas(8) unsigned char from[SIZE], is[SIZE], want[SIZE];
static unsigned wrong, calls;

static void fill(void) {
    for (int i = 0; i < SIZE; i++)
        from[i] = (unsigned char)(i * 7 + 3), is[i] = want[i] = (unsigned char)(i * 5 + 129);
}

static void look(void) {
    calls++;
    for (int i = 0; i < SIZE; i++)
        if (is[i] != want[i]) {
            wrong++;
            return;
        }
}

static void said(const char *name) {
    printf("%-9s %6u calls, %u wrong\n", name, calls, wrong);
    calls = wrong = 0;
}

static void copies(const char *name, copy_t *f, int step) {
    for (int n = 0; n <= MOST; n++)
        for (int d = 8; d < 16; d += step)
            for (int s = 0; s < 8; s += step) {
                fill();
                for (int i = 0; i < n; i++)
                    want[d + i] = from[s + i];
                f(is + d, from + s, (size_t)n);
                look();
            }
    said(name);
}

static void moves(const char *name, copy_t *f, int step) {         // within one piece of memory, to both sides
    for (int n = 0; n <= MOST; n++)
        for (int d = 0; d < 32; d += step)
            for (int s = 0; s < 32; s += step) {
                fill();
                for (int i = 0; i < n; i++)
                    want[d + i] = (unsigned char)((s + i) * 5 + 129);
                f(is + d, is + s, (size_t)n);
                look();
            }
    said(name);
}

static void sets(const char *name, set_t *f, clear_t *clear, int step) {
    static const int C[] = { 0, 1, 0x80, 0xff, 0x1a5, -2 };         // the last byte of it counts
    for (int n = 0; n <= MOST; n++)
        for (int d = 8; d < 16; d += step)
            for (int c = 0; c < (f ? 6 : 1); c++) {
                fill();
                for (int i = 0; i < n; i++)
                    want[d + i] = (unsigned char)C[c];
                if (f)
                    f(is + d, (size_t)n, C[c]);
                else
                    clear(is + d, (size_t)n);
                look();
            }
    said(name);
}

// Lengths that need more than one byte, and more than two.
static unsigned char big[2][70000];
static int long_ones_wrong(void) {
    static copy_t *const COPY[] = { __aeabi_memcpy, __aeabi_memcpy4, __aeabi_memcpy8, __aeabi_memmove, __aeabi_memmove4, __aeabi_memmove8 };
    static set_t *const SET[] = { __aeabi_memset, __aeabi_memset4, __aeabi_memset8 };
    static clear_t *const CLEAR[] = { __aeabi_memclr, __aeabi_memclr4, __aeabi_memclr8 };
    static const int N[] = { 256, 65536 + 5 };
    int bad = 0;
    for (int k = 0; k < 2; k++)
        for (int f = 0; f < 12; f++) {
            int n = N[k];
            for (int i = 0; i < n + 1; i++)
                big[0][i] = (unsigned char)(i * 7 + i / 256), big[1][i] = 0x55;
            if (f < 6)
                COPY[f](big[1], big[0], (size_t)n);
            else if (f < 9)
                SET[f - 6](big[1], (size_t)n, 3);
            else
                CLEAR[f - 9](big[1], (size_t)n);
            int as_it_was = big[1][n] == 0x55, same = 1;
            for (int i = 0; i < n; i++)
                same &= big[1][i] == (f < 6 ? big[0][i] : f < 9 ? 3 : 0);
            bad += !(as_it_was && same);
        }
    return bad;
}

// r4 to r11 and the stack pointer, as setjmp() writes them down: its first nine words.
static int registers_changed(void) {
#ifdef __arm__
    static jmp_buf before, after;
#define KEPT(call) (setjmp(before), call, setjmp(after), memcmp(before, after, 36) != 0)
    return KEPT(__aeabi_memcpy(is, from, 70)) + KEPT(__aeabi_memcpy4(is, from, 70)) + KEPT(__aeabi_memcpy8(is, from, 70)) +
           KEPT(__aeabi_memmove(is, is + 8, 70)) + KEPT(__aeabi_memmove4(is + 8, is, 70)) + KEPT(__aeabi_memmove8(is, is + 8, 70)) +
           KEPT(__aeabi_memset(is, 70, 1)) + KEPT(__aeabi_memset4(is, 70, 1)) + KEPT(__aeabi_memset8(is, 70, 1)) +
           KEPT(__aeabi_memclr(is, 70)) + KEPT(__aeabi_memclr4(is, 70)) + KEPT(__aeabi_memclr8(is, 70));
#else
    return 0;
#endif
}

int main(void) {
    copies("memcpy", __aeabi_memcpy, 1);
    copies("memcpy4", __aeabi_memcpy4, 4);
    copies("memcpy8", __aeabi_memcpy8, 8);
    copies("memmove", __aeabi_memmove, 1);
    moves("memmove", __aeabi_memmove, 1);
    moves("memmove4", __aeabi_memmove4, 4);
    moves("memmove8", __aeabi_memmove8, 8);
    sets("memset", __aeabi_memset, NULL, 1);
    sets("memset4", __aeabi_memset4, NULL, 4);
    sets("memset8", __aeabi_memset8, NULL, 8);
    sets("memclr", NULL, __aeabi_memclr, 1);
    sets("memclr4", NULL, __aeabi_memclr4, 4);
    sets("memclr8", NULL, __aeabi_memclr8, 8);
    printf("long ones: %d wrong\n", long_ones_wrong());
    printf("registers: %d calls changed one\n", registers_changed());
    return 0;
}
