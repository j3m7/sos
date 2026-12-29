// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// keeps <seconds>: not hostile itself, it runs beside those that are (tests/two-board.py). It looks at its own memory,
// at numbers kept in registers over a call, and at each answer of core 0's, and says "kept" if all stayed right.

#include "sos.h"

#define WORDS 32768u

static unsigned all[WORDS];

int main(int argc, char **argv) {
    static char first[200], again[200];
    unsigned key = 1, seconds = 0, bad = 0;
    long long from, us;
    for (const char *s = argc > 1 ? argv[1] : "5"; *s >= '0' && *s <= '9'; s++)
        seconds = seconds * 10 + (unsigned)(*s - '0');
    int n = getcwd(first, sizeof first);
    clock_us(&from);
    for (unsigned i = 0; i < WORDS; i++)
        all[i] = i * 2654435761u ^ key;
    do {
        float a = (float)(key & 0xffff), b = 0.5f;
        unsigned x = key * 3, y = key ^ 0x55aa55aa;
        sleep_us(key % 4 * 500);
        bad += a != (float)(key & 0xffff) || b != 0.5f || x != key * 3 || y != (key ^ 0x55aa55aa);
        if (getcwd(again, sizeof again) != n)
            bad++;
        for (int i = 0; i < n; i++)
            bad += again[i] != first[i];
        for (unsigned i = key % 16; i < WORDS; i += 16) {       // a sixteenth at a time
            bad += all[i] != (i * 2654435761u ^ (key > 16 ? key - 16 : 1));
            all[i] = i * 2654435761u ^ key;
        }
        key++;
        clock_us(&us);
    } while (us - from < (long long)seconds * 1000000);
    write(1, bad ? "LOST\n" : "kept\n", 5);
    return bad != 0;
}
