// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Where the area for copies of programs' code (core/codearea.h) lies in the Plus 2 W's flash, and the window that programs run
// from there through. The window shows the area and nothing else; the image's own is another one and isn't touched.

#ifndef SOS_CODEFLASH_H
#define SOS_CODEFLASH_H

#include <stdbool.h>
#include <stdint.h>

#include "core/codearea.h"

#define CODEFLASH_WINDOW 0x10800000u    // the area's first byte, as a program sees it: the chip's translations 2 and 3

extern const codearea_flash_t codeflash_chip;

// Before anything is read through the window. False: it wasn't as it has to be though it had been set, so what was read since may
// have been anything. It is right again now. Core 0 only, as everybody who starts a program is.
bool codeflash_map(void);

#endif
