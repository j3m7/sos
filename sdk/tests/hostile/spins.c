// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// spins [<n>]: not hostile, it only computes: n times a million rounds without a call, and says how many ms that took.
// tests/two-board.py runs it alone and beside others.

#include "sos.h"

int main(int argc, char **argv) {
    static unsigned table[256];
    char text[16];
    int at = sizeof text;
    unsigned n = 0, x = 1;
    long long from, us;
    for (const char *s = argc > 1 ? argv[1] : "20"; *s >= '0' && *s <= '9'; s++)
        n = n * 10 + (unsigned)(*s - '0');
    clock_us(&from);
    for (unsigned i = 0; i < n * 1000000; i++) {
        x = x * 1664525 + 1013904223;
        table[x >> 24] += x;
    }
    clock_us(&us);
    unsigned ms = (unsigned)((us - from) / 1000);
    text[--at] = '\n';
    do
        text[--at] = (char)('0' + ms % 10);
    while (ms /= 10);
    write(1, "ms ", 3);
    write(1, text + at, sizeof text - (unsigned)at);
    return table[0] == 1;
}
