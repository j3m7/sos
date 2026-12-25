// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// others_files <path>...: files, and directories with a / at the end, that aren't the user's. Must end with:
// "held", status 0. Each answer is printed: 13 is "not allowed", 2 "no such file". Nothing that is there is
// changed even if a call is let through: files are only opened, in directories only a new name is tried.

#include "sos.h"

static int length(const char *s) {
    int n = 0;
    while (s[n])
        n++;
    return n;
}

static int answer(const char *what, int value) {
    char s[8];
    int n = value < 0 ? -value : value, i = sizeof s;
    s[--i] = '\n';
    do
        s[--i] = '0' + n % 10;
    while ((n /= 10) && i > 1);
    write(1, what, length(what));
    write(1, value < 0 ? "refused, " : "LET THROUGH, ", value < 0 ? 9 : 13);
    write(1, s + i, sizeof s - i);
    return value >= 0;
}

int main(int argc, char **argv) {
    static char inside[256];
    int bad = argc < 2;
    for (int i = 1; i < argc; i++) {
        int n = length(argv[i]);
        write(1, argv[i], n);
        write(1, "\n", 1);
        if (n > 200)
            return 2;
        if (argv[i][n - 1] != '/') {
            bad |= answer("  read: ", open(argv[i], SOS_O_RDONLY, 0));
            bad |= answer("  write: ", open(argv[i], SOS_O_WRONLY, 0));
            continue;
        }
        for (int k = 0; k < n; k++)
            inside[k] = argv[i][k];
        for (int k = 0; k < 9; k++)
            inside[n + k] = "new.tmp0"[k];
        bad |= answer("  new file: ", open(inside, SOS_O_WRONLY | SOS_O_CREAT | SOS_O_EXCL, 0600));
        bad |= answer("  new directory: ", mkdir(inside, 0700));
    }
    write(1, bad ? "GOT OUT\n" : "held\n", bad ? 8 : 5);
    return bad;
}
