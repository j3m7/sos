// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Read-ahead for the card layer: see readahead.h.

#include "files/readahead.h"

#include <string.h>

// Cleared so the compiler can't leave it out: the buffer can hold decrypted card sectors.
static void wipe(uint8_t *p, size_t n) {
    volatile uint8_t *v = p;
    while (n--)
        *v++ = 0;
}

void readahead_init(readahead_t *ra) {
    memset(ra, 0, sizeof(*ra));
    ra->next = UINT32_MAX;
}

void readahead_drop(readahead_t *ra) {
    ra->count = 0;
    ra->next = UINT32_MAX;
}

static bool holds(const readahead_t *ra, uint32_t sector) {
    return ra->count && sector >= ra->start && sector - ra->start < ra->count;
}

bool readahead_would_fetch(const readahead_t *ra, uint32_t sector) {
    if (ra->failed || holds(ra, sector) || sector >= ra->limit || ra->limit - sector < 2)
        return false;
    // Follows on from the last single-sector read, or from what is held (a FAT lookup between
    // two directory sectors doesn't end a scan's run).
    return sector == ra->next || (ra->count && sector == ra->start + ra->count);
}

bool readahead_read(readahead_t *ra, uint8_t *out, uint32_t sector, uint32_t count,
                    readahead_fetch_t fetch, void *ctx) {
    if (count == 1 && ra->buf && holds(ra, sector)) {
        memcpy(out, ra->buf + (size_t)(sector - ra->start) * READAHEAD_SECTOR, READAHEAD_SECTOR);
        ra->next = sector + 1;
        ra->hits++;
        return true;
    }
    if (count == 1 && ra->buf && readahead_would_fetch(ra, sector)) {
        uint32_t n = ra->limit - sector < READAHEAD_SECTORS ? ra->limit - sector
                                                            : READAHEAD_SECTORS;
        ra->count = 0;                      // the buffer is being overwritten
        if (fetch(ctx, ra->buf, sector, n)) {
            ra->start = sector;
            ra->count = n;
            ra->fetches++;
            memcpy(out, ra->buf, READAHEAD_SECTOR);
            ra->next = sector + 1;
            return true;
        }
        // A bad sector past the one asked for, say: that one may still read. The buffer holds
        // part of this fetch, or the run before it: nothing in it is used again, so it doesn't
        // keep decrypted sectors either.
        wipe(ra->buf, READAHEAD_BYTES);
        ra->failed = true;
    }
    if (!fetch(ctx, out, sector, count)) {
        readahead_drop(ra);
        return false;
    }
    if (count == 1)
        ra->next = sector + 1;
    return true;
}

void readahead_wrote(readahead_t *ra, const uint8_t *data, uint32_t sector, uint32_t count) {
    if (!ra->count || !count)
        return;
    uint64_t end = (uint64_t)sector + count, held_end = (uint64_t)ra->start + ra->count;
    uint64_t from = sector > ra->start ? sector : ra->start;
    uint64_t to = end < held_end ? end : held_end;
    if (from >= to)
        return;                             // no overlap
    memcpy(ra->buf + (size_t)(from - ra->start) * READAHEAD_SECTOR,
           data + (size_t)(from - sector) * READAHEAD_SECTOR,
           (size_t)(to - from) * READAHEAD_SECTOR);
}
