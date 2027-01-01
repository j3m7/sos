// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: a fault, reading what the cores keep of it, right below its memory

#include "record.h"

int main(void) {
    volatile unsigned *at = (volatile unsigned *)(below_mine() - 4096);
    return (int)*at;
}
