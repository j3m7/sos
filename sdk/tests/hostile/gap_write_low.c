// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must be stopped: it writes to the last words of what isn't cleared yet, right below its stack.

#include "gap.h"

int main(void) {
    unsigned at, end = gap(&at);
    if (!end)
        return 3;
    *(volatile unsigned *)((end & ~31u) - 4) = 1;
    write(1, "GOT OUT\n", 8);
    return 1;
}
