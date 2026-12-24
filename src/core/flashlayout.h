// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What SOS keeps at the end of flash, one 4 KB sector each, counted from the end (docs/system.md,
// "Memory layout"). The image grows from the start of flash; every store checks at boot that the
// image ends below its sector, and reads or writes nothing if not.
//
//   -1  keys: the SSH host key, its first copy (core/keysector.c)
//   -2  configuration slot B (core/settings.c)
//   -3  configuration slot A
//   -4  the root secret, open boards (core/rootflash.c)
//   -5  wrong console passwords (core/failflash.c)
//   -6  reset history and the RTC drift baseline (core/history_board.c)
//   -7  the SSH host key's second copy (core/keysector.c, #410): its own sector, so that one
//       erase (a rewrite of -1) can't take both copies
//   -8  feature settings, slot B (core/featstore.c, docs/design/wireguard.md §5.5)
//   -9  feature settings, slot A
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

#define FLASHLAYOUT_KEYS_OFFSET     FLASHLAYOUT_SECTOR_FROM_END(1)
#define FLASHLAYOUT_CONFIG_OFFSET(slot) FLASHLAYOUT_SECTOR_FROM_END(3 - (slot))   // slot 0 = A
#define FLASHLAYOUT_ROOT_OFFSET     FLASHLAYOUT_SECTOR_FROM_END(4)
#define FLASHLAYOUT_FAIL_OFFSET     FLASHLAYOUT_SECTOR_FROM_END(5)
#define FLASHLAYOUT_HISTORY_OFFSET  FLASHLAYOUT_SECTOR_FROM_END(6)
#define FLASHLAYOUT_HOSTKEY_COPY_OFFSET FLASHLAYOUT_SECTOR_FROM_END(7)
#define FLASHLAYOUT_FEATURES_A_OFFSET FLASHLAYOUT_SECTOR_FROM_END(9)
#define FLASHLAYOUT_FEATURES_OFFSET(slot) (FLASHLAYOUT_FEATURES_A_OFFSET + (slot) * FLASH_SECTOR_SIZE)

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
_Static_assert(FLASHLAYOUT_CONFIG_OFFSET(1) + FLASH_SECTOR_SIZE <= FLASHLAYOUT_KEYS_OFFSET,
               "config B below the keys");
_Static_assert(FLASHLAYOUT_CONFIG_OFFSET(0) + FLASH_SECTOR_SIZE <= FLASHLAYOUT_CONFIG_OFFSET(1),
               "config A below config B");
_Static_assert(FLASHLAYOUT_ROOT_OFFSET + FLASH_SECTOR_SIZE <= FLASHLAYOUT_CONFIG_OFFSET(0),
               "the root secret below the configuration");
_Static_assert(FLASHLAYOUT_FAIL_OFFSET + FLASH_SECTOR_SIZE <= FLASHLAYOUT_ROOT_OFFSET,
               "the failcount sector below the root secret");
_Static_assert(FLASHLAYOUT_HISTORY_OFFSET + FLASH_SECTOR_SIZE <= FLASHLAYOUT_FAIL_OFFSET,
               "the history sector below the failcount sector");
_Static_assert(FLASHLAYOUT_HOSTKEY_COPY_OFFSET + FLASH_SECTOR_SIZE <= FLASHLAYOUT_HISTORY_OFFSET,
               "the host key's second copy below the history sector");
_Static_assert(FLASHLAYOUT_FEATURES_OFFSET(1) + FLASH_SECTOR_SIZE <= FLASHLAYOUT_HOSTKEY_COPY_OFFSET,
               "the feature settings below the host key's second copy");
_Static_assert(FLASHLAYOUT_HOSTKEY_COPY_OFFSET % FLASH_SECTOR_SIZE == 0, "sectors are aligned");

#endif
