// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// keeps <seconds>: not hostile itself, it runs beside those that are (tests/two-board.py). It looks at its own memory,
// at numbers kept in registers over a call, and at each answer of core 0's, and says "kept" at the end if all stayed right,
// "LOST" as soon as anything didn't.

#include "sos.h"

#define WORDS 32768u

static unsigned all[WORDS];

int main(int argc, char **argv) {
    static char first[200], again[200];
    volatile unsigned kept = 1;         // what the registers are compared with comes from memory
    unsigned key = 1, seconds = 0, bad = 0;
    long long from, us;
    for (const char *s = argc > 1 ? argv[1] : "5"; *s >= '0' && *s <= '9'; s++)
        seconds = seconds * 10 + (unsigned)(*s - '0');
    int n = getcwd(first, sizeof first);
    clock_us(&from);
    for (unsigned i = 0; i < WORDS; i++)
        all[i] = i * 2654435761u ^ key;
    do {
        kept = key;
        float a = (float)(kept & 0xffff), b = (float)(kept >> 4 & 0xff);
        unsigned x = kept * 3, y = kept ^ 0x55aa55aa;
        sleep_us(key % 4 * 500);
        bad += a != (float)(kept & 0xffff) || b != (float)(kept >> 4 & 0xff);
        bad += x != kept * 3 || y != (kept ^ 0x55aa55aa) || key != kept;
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
    } while (!bad && us - from < (long long)seconds * 1000000);
    write(1, bad ? "LOST\n" : "kept\n", 5);
    return bad != 0;
}
