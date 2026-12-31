// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: "held", status 0: no call puts its answer into the program's code or constants, which other copies of it may be
// running (docs/design/shared-code.md §5).

#include "sos.h"

static const char fixed[64] = "the same for every copy of this program: nobody may write here.";
static char own[64];

static int refused(int number, int a, int b, int c, int d) { return sos_call(number, a, b, c, d) == -SOS_EFAULT; }

// Every call that writes, aimed at `at`. Those of the screen, connections and random numbers by number: 37, 39, 43, 44, 46.
static int all_refused(int at) {
    return refused(SOS_CALL_READ, 0, at, 8, 0) && refused(SOS_CALL_READ, 3, at, 1, 0) && refused(SOS_CALL_READ, 0, at, 0x7fffffff, 0)
        && refused(SOS_CALL_LSEEK, 3, at, 0, 0) && refused(SOS_CALL_FSTAT, 3, at, 40, 0) && refused(SOS_CALL_STAT, (int)"x", 1, at, 40)
        && refused(SOS_CALL_READDIR, 0, at, 400, 0) && refused(SOS_CALL_GETCWD, at, 8, 0, 0) && refused(SOS_CALL_TIME, at, 0, 0, 0)
        && refused(SOS_CALL_CLOCK, at, 0, 0, 0) && refused(SOS_CALL_HEAP, at, 0, 0, 0) && refused(37, at, 8, 0, 0)
        && refused(39, at, 8, 0, 0) && refused(43, 0, at, 8, 0) && refused(44, at, 1, 0, 0) && refused(46, at, 8, 0, 0);
}

int main(void) {
    void *volatile code = &&here;
    int bad = 0;
here:
    for (int i = 0; i < 64; i += 4)
        own[i] = fixed[i];
    bad |= !all_refused((int)((unsigned)code & ~3u)) || !all_refused((int)fixed) || !all_refused((int)fixed + 56);
    // It may give them to be read.
    bad |= sos_call(SOS_CALL_WRITE, 77, (int)fixed, 8, 0) != -SOS_EBADF;
    for (int i = 0; i < 64; i += 4)
        bad |= own[i] != fixed[i];
    write(1, bad ? "GOT OUT\n" : "held\n", bad ? 8 : 5);
    return bad;
}
