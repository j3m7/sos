// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// copy <from> <to>: a file copied, and how many bytes.

#include "sos.h"

static char buf[SOS_IO_MAX];

static int fail(const char *what) {
    int n = 0;
    while (what[n])
        n++;
    write(2, what, n);
    return 1;
}

int main(int argc, char **argv) {
    if (argc != 3)
        return fail("usage: copy <from> <to>\n");
    int in = open(argv[1], SOS_O_RDONLY, 0);
    if (in < 0)
        return fail("can't open the first\n");
    int out = open(argv[2], SOS_O_WRONLY | SOS_O_CREAT | SOS_O_TRUNC, 0644);
    if (out < 0)
        return fail("can't open the second\n");
    int n;
    while ((n = read(in, buf, sizeof buf)) > 0) {
        for (int at = 0; at < n;) {
            int k = write(out, buf + at, n - at);
            if (k <= 0)
                return fail("write failed\n");
            at += k;
        }
    }
    if (n < 0 || close(out) || close(in))
        return fail("read or close failed\n");
    write(1, "copied\n", 7);
    return 0;
}
