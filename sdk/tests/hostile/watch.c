// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// watch <seconds> <file> [<spoil>]: not hostile, a watcher beside those that are (tools/board/beside.py). The checks of
// tests/scripts-beside/keeps.lua as a program, with the same last line and the same words for <spoil>, but for the hash: it has none.

#include "sos.h"

#define WORDS 32768u
#define WHOLE 0x94AD4DF33603882Dull

static unsigned words[WORDS];
static char first[2048], again[2048], text[160];
static unsigned rounds, at;
static long long gap, asked, last;

static int is(const char *a, const char *b) {
    while (*a && *a == *b)
        a++, b++;
    return *a == *b;
}
static void put(const char *s) {
    while (*s && at < sizeof text)
        text[at++] = *s++;
}
static void number(unsigned n) {
    char d[12];
    int i = sizeof d - 1;
    d[i] = 0;
    do
        d[--i] = (char)('0' + n % 10);
    while (n /= 10);
    put(d + i);
}
static int say(const char *how, unsigned wrong) {
    put(how), put(": "), number(rounds), put(" rounds, "), number(wrong), put(" wrong, longest gap ");
    number((unsigned)((gap + 999) / 1000)), put(" ms, core 0 "), number((unsigned)((asked + 999) / 1000)), put(" ms\n");
    write(1, text, at);
    return wrong != 0;
}
static long long time_us(void) {
    long long us = 0;
    clock_us(&us);
    return us;
}
static void look(void) {                // it has computed since the last one
    long long t = time_us();
    if (t - last > gap)
        gap = t - last;
    last = t;
}
static void answered(void) {
    long long t = time_us();
    if (t - last > asked)
        asked = t - last;
    last = t;
}
static unsigned long long whole(unsigned long long x) {
    for (unsigned i = 1; i <= 400; i++) {
        x = (x ^ i) * 0x5851F42D4C957F2Dull + 0x14057B7EF767814Full;
        x ^= x >> 31;
    }
    return x;
}
static double twice(double x) {
    double sum = 0.0;
    for (int i = 1; i <= 400; i++) {
        x = 3.9 * x * (1.0 - x);
        sum = sum + x / (i + 0.25);
    }
    return sum;
}
static int file(const char *path, char *to) {
    int f = open(path, 0, 0);
    if (f < 0)
        return -1;
    int n = read(f, to, sizeof first);
    close(f);
    return n;
}

int main(int argc, char **argv) {
    const char *spoil = argc > 3 ? argv[3] : "";
    unsigned seconds = 0;
    volatile unsigned kept;
    volatile double start = 0.3;        // computed anew each time, from memory
    if (argc < 3)
        return 2;
    for (const char *s = argv[1]; *s >= '0' && *s <= '9'; s++)
        seconds = seconds * 10 + (unsigned)(*s - '0');
    int n = file(argv[2], first);
    if (n <= 0)
        return 2;
    double right = twice(start);
    for (unsigned i = 0; i < WORDS; i++)
        words[i] = i * 2654435761u ^ 1;
    long long from = time_us();
    last = from;
    do {
        rounds++;
        const char *bad = rounds == 5 ? spoil : "";
        if (is(bad, "memory"))
            words[WORDS / 2] ^= 4;
        for (unsigned i = 0; i < WORDS; i++) {
            if (words[i] != (i * 2654435761u ^ rounds))
                return say("LOST memory", 1);
            words[i] = i * 2654435761u ^ (rounds + 1);
            if (i % 4096 == 0)
                look();
        }
        look();
        if (whole(is(bad, "whole") ? 2 : 1) != WHOLE)
            return say("LOST whole numbers", 1);
        look();
        if (is(bad, "double"))
            start = 0.30000000000000004;
        // Against its own first result as well as the known one, which says whether the first was right.
        if (twice(start) != right || right < 3.8751 || right > 3.8755)
            return say("LOST doubles", 1);
        look();
        int m = file(argv[2], again);
        answered();
        if (is(bad, "file"))
            again[0] ^= 1;
        if (m != n)
            return say("LOST the file", 1);
        for (int i = 0; i < n; i++)
            if (again[i] != first[i])
                return say("LOST the file", 1);
        if (is(bad, "turn")) {
            for (long long till = time_us() + 350000; time_us() < till;)
                ;
            look();
        }
        kept = rounds;                  // what the registers are compared with comes from memory
        unsigned a = kept * 7;
        float b = (float)kept * 0.5f;
        look();
        sleep_us(rounds % 4 * 1000);
        last += rounds % 4 * 1000;      // what it was late counts
        look();
        if (is(bad, "wait"))
            a++;
        if (a != kept * 7 || b != (float)kept * 0.5f)
            return say("LOST values over a wait", 1);
    } while (time_us() - from < (long long)seconds * 1000000);
    return say("kept", 0);
}
