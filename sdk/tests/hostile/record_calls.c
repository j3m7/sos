// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: "held": no call reads or writes what the cores keep of it, as bytes to take or as a place for an answer

#include "record.h"

int main(void) {
    unsigned top = below_mine();
    int bad = read(0, (void *)(top + 2), 4) != -14;     // half in, half out
    for (unsigned at = top; at > top - RECORD_LEAST; at -= 4)
        bad |= write(1, (const void *)at, 4) != -14 || read(0, (void *)at, 4) != -14;
    write(1, bad ? "LOST\n" : "held\n", 5);
    return bad;
}
