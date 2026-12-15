// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Card sectors through an SRAM buffer (docs/design/ext4.md §5.3). The card's transfers reach SRAM
// only (psram.md §3.2), but lwext4 hands the card layer any buffer: its cache blocks, which are
// in PSRAM on the Plus 2 W, and a caller's own pointer for whole blocks of file data. A buffer in
// PSRAM goes through an SRAM buffer, a chunk at a time, in both directions; the caller decides by
// the buffer's address and calls these only for one that needs it.
//
// No hardware here: the card is reached through the caller's functions (tests/test_bounce.c
// drives them with a fake card).

#ifndef SOS_BOUNCE_H
#define SOS_BOUNCE_H

#include <stdbool.h>
#include <stdint.h>

#define BOUNCE_SECTOR 512u

// Read or write `count` sectors from `sector`, with the buffer the card reaches; false on any
// error.
typedef bool (*bounce_read_t)(void *ctx, uint8_t *buf, uint32_t sector, uint32_t count);
typedef bool (*bounce_write_t)(void *ctx, const uint8_t *buf, uint32_t sector, uint32_t count);

// `count` sectors from `sector` into `dst`, read into `sram` (`sram_sectors` of it) a chunk at a
// time and copied out. Stops at the first chunk that fails: `dst` then holds the chunks before it.
bool bounce_read(uint8_t *dst, uint32_t sector, uint32_t count, uint8_t *sram,
                 uint32_t sram_sectors, bounce_read_t read, void *ctx);

// `count` sectors from `src` to `sector`, copied into `sram` a chunk at a time and written from
// there. Stops at the first chunk that fails: the card then holds the chunks before it.
bool bounce_write(const uint8_t *src, uint32_t sector, uint32_t count, uint8_t *sram,
                  uint32_t sram_sectors, bounce_write_t write, void *ctx);

#endif
