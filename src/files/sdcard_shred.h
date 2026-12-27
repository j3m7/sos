// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `shred` and the SD card (docs/security/shred.md §7). THIS DESTROYS WHAT IS ON THE CARD.

#ifndef SOS_SDCARD_SHRED_H
#define SOS_SDCARD_SHRED_H

#include <stdbool.h>

#include "core/shredrun.h"

// At once, in the running system: the card is taken from whatever uses it, its key forgotten, and on an
// encrypted card both headers are overwritten. False if it couldn't be. The caller restarts the board.
bool sdcard_shred_headers(void);

// All of it, on core 0, with nothing else running: `full`, every sector is overwritten with random
// bytes first, which takes hours; then the headers, then the card's own erase, then sectors
// spread over it are read back.
shred_card_t sdcard_shred(bool full, void (*say)(const char *text));

#endif
