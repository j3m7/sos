// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_FATTIME_H
#define SOS_FATTIME_H

#include <stdbool.h>
#include <stdint.h>

// The date FatFs gives what it writes, pinned for one call (#681). FatFs dates a file when
// f_sync()/f_close() writes its directory entry, from get_fattime(). Pinning a date around the
// file's last f_close() stores that date in the same write, where f_utime() afterwards would look
// the name up again: a full scan of a directory FatFs has no index for. Core 0 only (all FatFs
// calls are), and only around a single call: nothing else may write the card while it's pinned.
//
// get_fattime() is the SD library's (my_rtc.c); the linker sends FatFs's calls to the wrapper in
// fattime.c (-Wl,--wrap=get_fattime in CMakeLists.txt and tests/CMakeLists.txt).

// FAT's packed date and time (date << 16 | time) for `t` (seconds since 1970, UTC); false when
// FAT can't hold it (before 1980 or after 2107), and *out is left alone.
bool fattime_from_unix(int64_t t, uint32_t *out);

// Pin `packed` (from fattime_from_unix(); 0 unpins) as every get_fattime() answer.
void fattime_pin(uint32_t packed);

// What is pinned (0: nothing).
uint32_t fattime_pinned(void);

#endif
