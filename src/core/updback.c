// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/updback.h"

#include <string.h>

#include "core/updimg.h"

#define SECTOR UPDIMG_HEAD

uint32_t updback_open(updback_t *b, const uint8_t *slot, const uint8_t *first,
                      const uint8_t *flagged, uint32_t limit, bool copy) {
    uint8_t block[UPDIMG_TAIL];
    *b = (updback_t){.slot = slot, .first = first, .flagged = flagged, .copy = copy,
                     .def = updimg_last_block(first, limit)};
    if (!b->def)
        return 0;
    updback_read(b, b->def, block, sizeof(block));      // in the slot: updimg_last_block() sees to it
    uint32_t len = updimg_block_len(block, sizeof(block));
    return len ? b->def + len : 0;
}

void updback_read(const updback_t *b, uint32_t at, uint8_t *buf, uint32_t len) {
    uint32_t flag = b->def + UPDIMG_FLAG_IN;
    while (len) {
        uint32_t in = at % SECTOR, n = SECTOR - in < len ? SECTOR - in : len;
        const uint8_t *from = at < SECTOR ? b->first
                            : b->copy && at / SECTOR == flag / SECTOR ? b->flagged
                                                                      : b->slot + (at - in);
        memcpy(buf, from + in, n);
        if (flag - at < n)              // unsigned: false too when the flag comes earlier
            buf[flag - at] &= (uint8_t)~UPDIMG_FLAG;
        at += n;
        buf += n;
        len -= n;
    }
}
