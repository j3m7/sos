// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Where the area for copies of programs' code (core/codearea.h) lies in the Plus 2 W's flash, and the window that programs run
// from there through. The window shows the area and nothing else; the image's own is another one and isn't touched.

#ifndef SOS_CODEFLASH_H
#define SOS_CODEFLASH_H

#include <stdint.h>

#include "core/codearea.h"

#define CODEFLASH_WINDOW 0x10800000u    // the area's first byte, as a program sees it: the chip's translations 2 and 3

// In the flash. The end is fixed: 24 KB below the lowest store stay free, for new ones. The size is CODEAREA_BYTES, and nothing else.
#define CODEFLASH_END    0xff0000u
#define CODEFLASH_OFFSET (CODEFLASH_END - CODEAREA_BYTES)

extern const codearea_flash_t codeflash_chip;

// At each start of a program, and before anything is read through the window: it is right from here on. Returns how often it was
// found lost since the boot: if that is more than before, what was read in between may have been anything. Core 0 only, as
// everybody who starts a program is.
uint32_t codeflash_map(void);

#endif
