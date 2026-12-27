// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A whole card erased with its own erase command, and looked at afterwards: `sd format erase`
// (sdcard.c) and `shred` (sdcard_shred.c). Plain C over the caller's card, host tested.

#ifndef SOS_CARD_ERASE_H
#define SOS_CARD_ERASE_H

#include <stdbool.h>
#include <stdint.h>

#define CARD_ERASE_SAMPLES 256u         // sectors spread over the card that are read back

typedef enum {
    CARD_ERASED,
    CARD_ERASE_FAILED,                  // some of it wasn't; the rest was tried
    CARD_ERASE_LATE,                    // the card outlasted its time: stopped at once
} card_erased_t;

typedef enum {
    CARD_EMPTY,
    CARD_NOT_EMPTY,
    CARD_UNREADABLE,
} card_empty_t;

typedef struct {
    void *ctx;
    card_erased_t (*erase)(void *ctx, uint64_t first, uint32_t count);
    bool (*read)(void *ctx, uint64_t sector, uint8_t *buf);     // one sector of 512 bytes
    void (*beat)(void *ctx, uint64_t done);     // before each call: the sectors dealt with so far
} card_erase_io_t;

// Erases sectors 0 to `sectors` - 1, in pieces of 4 MB or the card's allocation unit `au_sectors`
// (0: not known), whichever is larger. Goes on past a piece that fails, but not past eight in a row.
card_erased_t card_erase_all(const card_erase_io_t *io, uint64_t sectors, uint32_t au_sectors);

// Do CARD_ERASE_SAMPLES sectors spread evenly over the card, its last one and sector `also` each
// read as erased, all 0x00 or all 0xff? If not, *where is the first that doesn't or can't be read.
// buf: 512 bytes the card's reads may go to.
card_empty_t card_erase_check(const card_erase_io_t *io, uint64_t sectors, uint64_t also,
                              uint8_t *buf, uint64_t *where);

#endif
