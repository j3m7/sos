// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A file's bytes into a buffer that may be in the PSRAM pool (docs/design/psram.md §3.2). FatFs
// hands the caller's buffer to the card's DMA for whole sectors, and no DMA target may be in
// PSRAM, so a read into a pool block goes through a sector of SRAM on the stack, copied out.
// A read into SRAM, and every read on a board without a pool (the Pico 2 W), is one f_read()
// as before.
//
// Core 0's main loop, as every FatFs call (no lock here; the chunk is on the caller's stack).

#ifndef SOS_FILES_BOUNCE_H
#define SOS_FILES_BOUNCE_H

#include "ff.h"

// SRAM per step for a pool buffer: one sector, so each step is one whole-sector f_read() at a
// sector-aligned offset when the file is read from its start.
#define BOUNCE_CHUNK 512

// f_read(fp, dst, btr, br), for a dst in either pool. Through the chunk, *br counts the bytes
// copied into dst, those a failing step read included, so the file's position is *br on from
// where it was; it stops at the file's end (a short step, as f_read) or the first error, which
// it returns.
FRESULT bounce_read(FIL *fp, void *dst, UINT btr, UINT *br);

#endif
