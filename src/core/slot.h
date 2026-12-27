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

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Where the slots are, by the flash's size. SOS_SLOTS_4MB is defined for a Pico 2 W with SOS_OTA
// (cmake/board.cmake), and SOS_HAVE_SLOTS says whether the build has any.
#if defined(SOS_SLOTS_4MB) && SOS_SLOTS_4MB
#include "core/slots_4mb.h"
#else
#include "core/slots_16mb.h"
#endif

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

// The text after `mark` in an image, as "v0.2.0" after "SOS-VERSION=" (cmake/version.cmake): letters,
// digits and ". + - _ /", ended by a NUL. The mark alone, as in code that looks for it, doesn't
// count. False if there is none, or none that fits. It reads `image` in order and in pieces.
bool slot_find_record(const uint8_t *image, size_t len, const char *mark, char *out, size_t cap);

// --- the running image (slot_board.c) -------------------------------------------------------------

slot_id_t slot_running(void);

// This image can run from a slot, and says so in a record that tools/flash.sh and `update` look
// for: "SOS-UPDATE=<board>/<carrier>/<level>". Level 0: it finds its stores from a slot. 1: it
// also confirms itself (core/updrun.h), so that it can be installed on trial. NULL on a board without slots.
const char *slot_update_record(void);

// A slot's bytes, wherever the running image is: through the uncached window that isn't
// translated.
const uint8_t *slot_bytes(slot_id_t slot);

// The running image, through the XIP window at `alias` (XIP_BASE, or the uncached
// XIP_NOCACHE_NOALLOC_BASE), and in *len the bytes from its start in which its metadata blocks
// lie: they are added after linking, just past what the linker calls the end.
const uint8_t *slot_running_image(uintptr_t alias, size_t *len);

#endif
