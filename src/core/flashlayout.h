// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What SOS keeps at the end of flash, one 4 KB sector each, counted from the end (docs/system.md,
// "Memory layout"). The image grows from the start of flash; every store checks at boot that the
// image ends below its sector, and reads or writes nothing if not.
//
//   -1  settings, the first copies: the network record (core/settings.c, core/setrecords.h)
//   -2  the system record
//   -3  the identity: owner secret, console password, SSH host key
//   -4  the root secret, open boards (core/rootflash.c)
//   -5  wrong console passwords (core/failflash.c)
//   -6  reset history and the RTC drift baseline (core/history_board.c)
//   -7  settings, the second copies: network,
//   -8  system,
//   -9  identity
//  -10  a `shred` under way, or its report (core/shred_board.c)
//
// Older firmware knows only the sectors it had; a new store goes below the lowest, so older
// firmware never reads or writes it. Board code only: it needs the SDK's flash sizes.

#ifndef SOS_FLASHLAYOUT_H
#define SOS_FLASHLAYOUT_H

#include <stdbool.h>
#include <stdint.h>

#include "hardware/flash.h"
#include "pico/stdlib.h"

#define FLASHLAYOUT_SECTOR_FROM_END(n) (PICO_FLASH_SIZE_BYTES - (n) * FLASH_SECTOR_SIZE)

// The settings (-1 to -3, -7 to -9): SETREC_SECTOR_FROM_END(), core/setrecords.h.
#define FLASHLAYOUT_ROOT_OFFSET     FLASHLAYOUT_SECTOR_FROM_END(4)
#define FLASHLAYOUT_FAIL_OFFSET     FLASHLAYOUT_SECTOR_FROM_END(5)
#define FLASHLAYOUT_HISTORY_OFFSET  FLASHLAYOUT_SECTOR_FROM_END(6)
#define FLASHLAYOUT_SHRED_OFFSET    FLASHLAYOUT_SECTOR_FROM_END(10)
// The lowest store: an image ends below it (cmake/image-fits.cmake reads the number here).
#define FLASHLAYOUT_LOWEST_OFFSET   FLASHLAYOUT_SHRED_OFFSET

// Where a store is read: `offset` from the start of flash, through the uncached window the QMI
// doesn't translate. An image started from an update slot (docs/design/ota.md) finds only its slot
// at XIP_BASE, and a read of a store there would be a bus fault. Without a partition table both
// windows show the same bytes. Being uncached, it also never shows a sector as it was before a
// write. (Whether the image ends below a store is still asked with XIP_BASE: that compares the
// linker's addresses, and reads nothing.)
static inline const uint8_t *flashlayout_ptr(uint32_t offset) {
    return (const uint8_t *)(XIP_NOCACHE_NOALLOC_NOTRANSLATE_BASE + offset);
}

// Whether an address is in flash, through any of its windows: such data can't be the source of a
// program, as flash can't be read meanwhile.
static inline bool flashlayout_in_flash(uintptr_t at) {
    return (at >= XIP_BASE && at - XIP_BASE < PICO_FLASH_SIZE_BYTES) ||
           (at >= XIP_NOCACHE_NOALLOC_BASE &&
            at - XIP_NOCACHE_NOALLOC_BASE < PICO_FLASH_SIZE_BYTES) ||
           (at >= XIP_NOCACHE_NOALLOC_NOTRANSLATE_BASE &&
            at - XIP_NOCACHE_NOALLOC_NOTRANSLATE_BASE < PICO_FLASH_SIZE_BYTES);
}

// Each store below the one before it, none overlapping: a change to one offset that broke the
// order fails the build.
_Static_assert(FLASHLAYOUT_FAIL_OFFSET + FLASH_SECTOR_SIZE <= FLASHLAYOUT_ROOT_OFFSET,
               "the failcount sector below the root secret");
_Static_assert(FLASHLAYOUT_HISTORY_OFFSET + FLASH_SECTOR_SIZE <= FLASHLAYOUT_FAIL_OFFSET,
               "the history sector below the failcount sector");
_Static_assert(FLASHLAYOUT_LOWEST_OFFSET % FLASH_SECTOR_SIZE == 0, "sectors are aligned");

#endif
