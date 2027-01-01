// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: a fault, writing the lowest 32 bytes of what the cores keep of it

#include "record.h"

int main(void) {
    volatile unsigned *at = (volatile unsigned *)(below_mine() + 4 - RECORD_BYTES);
    *at = 0x41414141;
    return 0;
}
