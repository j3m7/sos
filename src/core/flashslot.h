// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Rewriting one flash sector that holds a record (core/settings.c, core/featstore.c).

#ifndef SOS_FLASHSLOT_H
#define SOS_FLASHSLOT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/flashop.h"

// Erase the sector at `offset` (from the start of flash) and program len bytes there (NULL and
// 0: only erase). False if it failed, or if data that fills a page isn't in RAM. The caller has
// checked that the firmware's image ends below the sector.
bool flashslot_write(flashop_store_t store, uint32_t offset, const void *data, size_t len);

#endif
