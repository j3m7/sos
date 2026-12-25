// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// ask: a question to the person and what they typed, in brackets, until Ctrl-D. From a pipe the same, without
// the question.

#include "sos.h"

int main(void) {
    static char buf[300];
    int person = isatty(0), n;
    for (;;) {
        if (person)
            write(1, "name? ", 6);
        n = read(0, buf, sizeof buf);
        if (n <= 0)
            break;
        write(1, "[", 1);
        write(1, buf, n);
        write(1, "]\n", 2);
    }
    write(1, n ? "failed\n" : "end\n", n ? 7 : 4);
    return n != 0;
}
