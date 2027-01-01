// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What the cores keep of a program lies right below its memory, in none of its regions: where that is. A call for a number
// that isn't open says -14 to an address that the program may not read and -9 to any other, and does nothing.

int write(int file, const void *from, unsigned bytes);
int read(int file, void *to, unsigned bytes);

#define RECORD_LEAST 6656u              // bytes of it, at least

static int mine;

static unsigned below_mine(void) {      // the first address below that isn't the program's
    unsigned at = (unsigned)&mine & ~31u;
    while (write(7, (const void *)at, 4) == -9)
        at -= 32;
    return at + 28;
}
