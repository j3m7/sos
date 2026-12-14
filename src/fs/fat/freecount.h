// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The card's free space without starving the watchdog. FatFs keeps the number of free clusters
// once it knows it; after a mount it doesn't (exFAT keeps no count on the card), and f_getfree()
// counts them in one call, reading the allocation bitmap through its one-sector window: a bit a
// cluster, 64-512 sectors on SD cards, more on larger ones, and more slowly encrypted. Each sector
// read is progress, so the watchdog is fed from the card's read path while the count runs, as it
// is from the write path while formatting.

#ifndef SOS_FREECOUNT_H
#define SOS_FREECOUNT_H

#include "ff.h"

// f_getfree(), with the watchdog fed at each sector read it makes (sdcard_long_call()).
FRESULT freecount_get(const char *drive, DWORD *nclst, FATFS **fs);

#endif
