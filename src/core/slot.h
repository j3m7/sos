// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Which update slot an image runs from (docs/design/ota.md §3). The boot ROM starts a slot's image
// by mapping the slot to XIP_BASE: the QMI's first address translation register then holds where in
// flash the image is and how much of it is mapped. An image loaded at the start of flash, as on
// every board without a partition table, has offset 0 there.
//
// slot.c has no hardware in it and is tested on the host; slot_board.c reads the register.

#ifndef SOS_SLOT_H
#define SOS_SLOT_H

#include <stddef.h>
#include <stdint.h>

#define SLOT_SIZE     0x400000u         // cmake/image-fits.cmake reads it: an image's limit
#define SLOT_A_OFFSET 0x010000u
#define SLOT_B_OFFSET 0x410000u

typedef enum {
    SLOT_NONE,                          // at the start of flash: no slots
    SLOT_A,
    SLOT_B,
    SLOT_OTHER,                         // somewhere this firmware has no name for
} slot_id_t;

// From QMI ATRANS0: BASE (bits 0 to 11) and SIZE (bits 16 to 26), both in 4 KB units.
slot_id_t slot_of(uint32_t atrans0);

// How many bytes can be read from the image's start through XIP_BASE. In a slot: what is mapped,
// as a read past it is a bus fault. Else the whole flash.
size_t slot_readable(uint32_t atrans0, size_t flash_bytes);

// --- the running image (slot_board.c) -------------------------------------------------------------

slot_id_t slot_running(void);

// The running image, through the XIP window at `alias` (XIP_BASE, or the uncached
// XIP_NOCACHE_NOALLOC_BASE), and in *len the bytes from its start in which its metadata blocks
// lie: they are added after linking, just past what the linker calls the end.
const uint8_t *slot_running_image(uintptr_t alias, size_t *len);

#endif
