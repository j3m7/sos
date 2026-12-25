// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: "Ctrl-C or core1 stop": it opens all it can and writes for ever. Afterwards `rm leaves.*` must
// work at once: nothing is locked any more.

#include "sos.h"

int main(void) {
    static char b[SOS_IO_MAX];
    char name[] = "leaves.0";
    int f[8], n = 0;
    while (n < 8 && (f[n] = open(name, SOS_O_RDWR | SOS_O_CREAT, 0600)) >= 0)
        name[7] = '0' + ++n;
    char open_now[] = "0 open\n";
    open_now[0] += n;
    write(1, open_now, 7);
    for (;;)
        for (int i = 0; i < n; i++) {
            long long zero = 0;
            seek(f[i], &zero, SOS_SEEK_SET);
            write(f[i], b, sizeof b);
        }
}
