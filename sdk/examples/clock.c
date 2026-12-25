// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// clock: sleeps of three lengths by the board's clock, the time, and the directory. "good", or what isn't.

#include "sos.h"

static void number(unsigned v) {
    char s[12];
    int i = sizeof s;
    s[--i] = '\n';
    do
        s[--i] = '0' + v % 10;
    while (v /= 10);
    write(1, s + i, sizeof s - i);
}

int main(void) {
    static const unsigned US[] = {100, 5000, 300000};
    char dir[300];
    long long a, b, t = 0;
    int bad = 0;
    for (int i = 0; i < 3; i++) {
        bad |= clock_us(&a) | sleep_us(US[i]) | clock_us(&b);
        unsigned took = (unsigned)b - (unsigned)a;
        number(took);
        bad |= took < US[i] || took > US[i] + 20000;
    }
    int e = now(&t);
    if (e != -SOS_EAGAIN && (e || (int)(t >> 32) < 390000))         // 2023 at the least
        bad = 1;
    int n = getcwd(dir, sizeof dir);
    if (n < 2 || dir[0] != '/' || getcwd(dir, 1) != -SOS_ERANGE)
        bad = 1;
    write(1, bad ? "bad\n" : "good\n", bad ? 4 : 5);
    return bad;
}
