// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `health trng-dump` (test builds only): raw samples of the TRNG, printed for measuring their
// entropy on the host with NIST's SP 800-90B tool (#936). A measurement tool: the samples are
// fresh draws, read in the master DRBG's seed setup (core/rngmaster_board.c: the `trng` check's
// trng_check_cfg, 4 blocks per read) but never fed to any DRBG and never used for a key.
//
// The output, which tools/board/trng-dump.py reads back:
//   trng dump: <samples> samples in <lines> lines of 384 (...)
//   trng 000000 <96 hex digits>
//   trng 000001 <96 hex digits>
//   ...
//   trng dump: done: <samples> samples in <lines> lines; blocks thrown away: <c> by the CRNGT,
//   <v> by the corrector; <ms> ms sampling
// Each data line holds two blocks: 384 samples as 48 bytes in hex, sample k being bit (k % 8)
// of byte k / 8 (bit 0 first, as core/trng_raw.h collects them). A run that stops early ends
// with "trng dump: stopped: ..." instead of the done line.
//
// This half is pure (tests/test_trng_dump.c); core/health_board.c reads the TRNG.

#ifndef SOS_TRNG_DUMP_H
#define SOS_TRNG_DUMP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TRNG_DUMP_LINE_BLOCKS  2
#define TRNG_DUMP_LINE_SAMPLES (TRNG_DUMP_LINE_BLOCKS * 192)
#define TRNG_DUMP_LINE_BYTES   (TRNG_DUMP_LINE_SAMPLES / 8)
// Blocks per read, as the master DRBG's seed reads them (SEED_CHUNK_BLOCKS): interrupts are off
// for about 1.3 ms per read at 150 MHz.
#define TRNG_DUMP_READ_BLOCKS  4
#define TRNG_DUMP_READ_US      10000    // the bound if the TRNG stalls
#define TRNG_DUMP_DEFAULT      1000000u // SP 800-90B's minimum for one sequence
#define TRNG_DUMP_MAX          16000000u
// "trng 000000 " and the hex, without the newline, and its NUL.
#define TRNG_DUMP_LINE_MAX     (12 + 2 * TRNG_DUMP_LINE_BYTES + 1)
#define TRNG_DUMP_TEXT_MAX     200      // the header and the last line

typedef struct trng_dump {
    uint32_t lines;                     // data lines to print
    uint32_t done;                      // printed so far
    uint32_t crngt;                     // blocks the TRNG's CRNGT threw away
    uint32_t vn;                        // blocks its corrector threw away (it's off: 0)
    uint64_t us;                        // time spent sampling
    bool started;                       // the header printed
    bool running;                       // between trng_dump_start() and trng_dump_end()
} trng_dump_t;

// A run of at least `samples` samples, rounded up to whole lines, marked running. False if out of
// range (0 or over TRNG_DUMP_MAX), and false with nothing changed while one runs (a second
// `health trng-dump` must not restart the first's counters): check trng_dump_running() first.
bool trng_dump_start(trng_dump_t *d, uint32_t samples);
bool trng_dump_running(const trng_dump_t *d);
// The run ended: done, stopped, or cancelled.
void trng_dump_end(trng_dump_t *d);

// The blocks to read next: TRNG_DUMP_READ_BLOCKS, fewer for the last lines, 0 when done.
unsigned trng_dump_next_blocks(const trng_dump_t *d);

// A read of `blocks` blocks (2 per line) counted in: its thrown-away blocks and time.
void trng_dump_count(trng_dump_t *d, unsigned crngt, unsigned vn, uint32_t us);

// Data line `index` from TRNG_DUMP_LINE_BYTES bytes of samples, without a newline.
void trng_dump_line(char *buf, size_t cap, uint32_t index, const uint8_t *bytes);

void trng_dump_header(char *buf, size_t cap, const trng_dump_t *d);
void trng_dump_summary(char *buf, size_t cap, const trng_dump_t *d);

#endif
