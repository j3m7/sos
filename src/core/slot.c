// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/slot.h"

#define UNIT 4096u

static uint32_t base_of(uint32_t atrans0) {
    return (atrans0 & 0xfffu) * UNIT;
}

slot_id_t slot_of(uint32_t atrans0) {
    switch (base_of(atrans0)) {
    case 0:
        return SLOT_NONE;
    case SLOT_A_OFFSET:
        return SLOT_A;
    case SLOT_B_OFFSET:
        return SLOT_B;
    default:
        return SLOT_OTHER;
    }
}

size_t slot_readable(uint32_t atrans0, size_t flash_bytes) {
    uint32_t base = base_of(atrans0);
    if (!base)
        return flash_bytes;
    size_t mapped = ((atrans0 >> 16) & 0x7ffu) * UNIT;
    size_t left = base < flash_bytes ? flash_bytes - base : 0;
    return mapped < left ? mapped : left;
}
