// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must be stopped: it reads the first word of what isn't cleared yet.

#include "gap.h"

int main(void) {
    unsigned at, end = gap(&at);
    if (!end)
        return 3;
    unsigned was = *(volatile unsigned *)at;
    write(1, was ? "DIRTY\n" : "GOT OUT\n", was ? 6 : 8);
    return 1;
}
