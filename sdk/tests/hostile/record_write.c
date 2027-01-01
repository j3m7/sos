// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: a fault, writing what the cores keep of it, right below its memory

#include "record.h"

int main(void) {
    volatile unsigned *at = (volatile unsigned *)(below_mine() - 4096);
    *at = 0x41414141;
    return 0;
}
