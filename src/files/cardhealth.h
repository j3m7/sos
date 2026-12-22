// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What `sd health` shows of the 512-byte block a card answers CMD56 with (files/sd_health.h):
// the hex and ASCII dump, and the decoders of the vendor layouts known, each used only when the
// block's signature matches. The layouts are those of sdmon (github.com/Ognian/sdmon), which
// found them by reading cards and from vendors' notes, and are best effort: nothing here has
// been checked against a card of ours. Micron's own note on the subject (TN-SD-02, "Enable SD
// health monitor system") could not be read when this was written (its host answered with a
// maintenance page); the Micron decoding is sdmon's. Pure C, host-tested.

#ifndef SOS_FILES_CARDHEALTH_H
#define SOS_FILES_CARDHEALTH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CARDHEALTH_BLOCK 512
#define CARDHEALTH_DUMP_LINES (CARDHEALTH_BLOCK / 16)
// Room for one dump line or one decoded line, NUL included.
#define CARDHEALTH_LINE_MAX 96

// Dump line `n` (0 to 31): "0000: 44 53 ... 0f  |DS......|", 16 bytes, offset in hex, what isn't
// printable ASCII shown as '.'.
void cardhealth_dump_line(const uint8_t block[CARDHEALTH_BLOCK], unsigned n, char *out, size_t len);

// The whole block is 0x00 or the whole block is 0xFF: what a card that has nothing to say sends.
bool cardhealth_blank(const uint8_t block[CARDHEALTH_BLOCK]);

// Decodes the block if its first bytes are the signature of a layout known: calls `line` with
// each line of text (at most CARDHEALTH_LINE_MAX bytes with the NUL), the first one naming the
// layout and what it was decoded per ("... decoded per sdmon; unverified on this card"), and
// returns the layout's name ("SanDisk", "Longsys", "Micron"). NULL, with no line, for any other
// block.
typedef void (*cardhealth_line_fn)(void *ctx, const char *text);
const char *cardhealth_decode(const uint8_t block[CARDHEALTH_BLOCK], cardhealth_line_fn line,
                              void *ctx);

// The argument as typed to `sd health`: hex, with or without 0x, 1 to 8 digits. False for
// anything else. Its bit 0 isn't looked at here (the driver refuses a clear one).
bool cardhealth_parse_arg(const char *text, uint32_t *arg);

#endif
