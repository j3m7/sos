// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 1's attribution unit behind the box: see core1_box.h.

#include "core/core1_box.h"

#include "hardware/structs/sau.h"
#include "hardware/sync.h"

bool box_sau_ok(uint32_t *seen) {
    uint32_t ctrl = sau_hw->ctrl, regions = 0;
    bool ok = !(ctrl & M33_SAU_CTRL_ALLNS_BITS);
    for (uint32_t i = 0; i < (sau_hw->type & 0xff); i++) {
        sau_hw->rnr = i;
        __dsb();
        uint32_t limit = sau_hw->rlar;
        if (!(limit & M33_SAU_RLAR_ENABLE_BITS))
            continue;
        regions |= 1u << i;
        if ((limit | 31) > 0x7fff)
            ok = false;
    }
    if (seen)
        *seen = ctrl | regions << 8;
    return ok;
}
