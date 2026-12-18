// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Read-ahead for the card layer (#1007, #357 option 1), made when FatFs read a directory, the FAT
// and the allocation bitmap one sector per call through its one-sector window. The card answers
// each read with a command of its own: on dev-1 a sector read alone costs 0.78 ms (encrypted), one
// of 8 read together 0.46 ms. When a single-sector read follows on from the one before, the next
// READAHEAD_SECTORS are read in one command and kept; the reads after it come from RAM. A read that
// doesn't follow on (a jump elsewhere) still reads just its sector, so random access costs what it
// did.
//
// The buffer holds what the volume's sectors read as, after decryption: the layer reads through
// it, and tells it about every write it makes (readahead_wrote()), so it never holds an old copy.
// No hardware here: the card is reached through the caller's fetch function (tests/
// test_readahead.c drives it with a fake card).

#ifndef SOS_READAHEAD_H
#define SOS_READAHEAD_H

#include <stdbool.h>
#include <stdint.h>

#define READAHEAD_SECTOR  512
#define READAHEAD_SECTORS 8                 // 16 measured only 0.03 ms a sector faster (#357)
#define READAHEAD_BYTES   (READAHEAD_SECTORS * READAHEAD_SECTOR)

// Reads `count` sectors from `sector` into buf; false on any error.
typedef bool (*readahead_fetch_t)(void *ctx, uint8_t *buf, uint32_t sector, uint32_t count);

typedef struct {
    uint8_t *buf;           // READAHEAD_BYTES, or NULL: no read-ahead (every read goes through)
    uint32_t start, count;  // the sectors held: [start, start + count); count 0: none
    uint32_t next;          // the sector after the last single-sector read (UINT32_MAX: none)
    uint32_t limit;         // the volume's sectors: nothing at or past it is read ahead
    uint32_t hits, fetches; // reads answered from the buffer; read-aheads made
    bool failed;            // a read-ahead failed: none until the next mount (the caller clears it)
} readahead_t;

// Starts empty, with no buffer and no reads seen.
void readahead_init(readahead_t *ra);

// Forgets what is held and the last read (the buffer stays; a failed read-ahead stays failed).
void readahead_drop(readahead_t *ra);

// Whether a single-sector read of `sector` now would read ahead, given a buffer: for the caller
// to take the buffer's memory only when it would be used.
bool readahead_would_fetch(const readahead_t *ra, uint32_t sector);

// Reads `count` sectors at `sector` into out, from the buffer or through fetch. A read the buffer
// doesn't hold reads only what was asked for, unless it is a single sector that follows on from
// the last one: then up to READAHEAD_SECTORS are read in one fetch (fewer near `limit`), and if
// that fetch fails, the one sector is read alone, so a read-ahead never makes a read fail that
// would have worked, and no read-ahead is tried again until `failed` is cleared (the layer does at
// the next mount): a card with a bad sector isn't asked for it at every read that follows. The
// buffer is wiped then (it may hold decrypted sectors). False if the sectors couldn't be read;
// nothing is held then.
bool readahead_read(readahead_t *ra, uint8_t *out, uint32_t sector, uint32_t count,
                    readahead_fetch_t fetch, void *ctx);

// `count` sectors from `sector` were written with `data` (what they read as now): held copies are
// brought up to date. After a failed write, call readahead_drop(): the card may hold either.
void readahead_wrote(readahead_t *ra, const uint8_t *data, uint32_t sector, uint32_t count);

#endif
