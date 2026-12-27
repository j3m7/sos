// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See card_erase.h.

#include "files/card_erase.h"

#define PIECE   8192u                   // 4 MB
#define GIVE_UP 8u                      // failed pieces in a row

card_erased_t card_erase_all(const card_erase_io_t *io, uint64_t sectors, uint32_t au_sectors) {
    uint32_t piece = au_sectors > PIECE ? au_sectors : PIECE;
    unsigned in_a_row = 0;
    bool failed = false;
    for (uint64_t at = 0; at < sectors && in_a_row < GIVE_UP; at += piece) {
        uint32_t n = sectors - at < piece ? (uint32_t)(sectors - at) : piece;
        io->beat(io->ctx, at);
        card_erased_t r = io->erase(io->ctx, at, n);
        if (r == CARD_ERASE_LATE)
            return r;
        in_a_row = r == CARD_ERASED ? 0 : in_a_row + 1;
        failed |= r != CARD_ERASED;
    }
    io->beat(io->ctx, sectors);
    return failed ? CARD_ERASE_FAILED : CARD_ERASED;
}

static bool erased(const uint8_t *buf) {
    if (buf[0] != 0 && buf[0] != 0xff)
        return false;
    for (unsigned k = 1; k < 512; k++)
        if (buf[k] != buf[0])
            return false;
    return true;
}

card_empty_t card_erase_check(const card_erase_io_t *io, uint64_t sectors, uint64_t also,
                              uint8_t *buf, uint64_t *where) {
    for (unsigned i = 0; i < CARD_ERASE_SAMPLES + 2; i++) {
        *where = i < CARD_ERASE_SAMPLES ? sectors * i / CARD_ERASE_SAMPLES
               : i == CARD_ERASE_SAMPLES ? sectors - 1 : also;
        io->beat(io->ctx, sectors);
        if (!io->read(io->ctx, *where, buf))
            return CARD_UNREADABLE;
        if (!erased(buf))
            return CARD_NOT_EMPTY;
    }
    return CARD_EMPTY;
}
