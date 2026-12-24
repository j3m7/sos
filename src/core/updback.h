// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The image `update back` goes back to (docs/design/ota.md §6), read as the file it once was, for
// updwrite.h to check and to put right. Its body lies in the idle slot. Its first sector was copied
// elsewhere before the running image was confirmed, as the boot ROM may erase it then. The sector
// with its trial flag is rewritten in going back, and copied elsewhere before that: after a power
// cut in the middle, only the copy is whole.
//
// Pure: given where all that can be read, and tested on the host with the power cut at every point.

#ifndef SOS_UPDBACK_H
#define SOS_UPDBACK_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    const uint8_t *slot, *first, *flagged;      // the slot, and the two copies, a sector each
    bool copy;                                  // take the sector with the flag from its copy
    uint32_t def;                               // where the last block starts
} updback_t;

// The image's size, or 0: there is none. Whether it is whole only its hash says. `copy`: false
// first; if that image isn't whole, true.
uint32_t updback_open(updback_t *b, const uint8_t *slot, const uint8_t *first,
                      const uint8_t *flagged, uint32_t limit, bool copy);
// Its bytes, the trial flag clear.
void updback_read(const updback_t *b, uint32_t at, uint8_t *buf, uint32_t len);

#endif
