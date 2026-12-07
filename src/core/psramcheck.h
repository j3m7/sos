// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The PSRAM pool's health checks (docs/design/psram.md §9), the pure half: core/psramcheck_board.c
// does the work on the Plus 2 W and hands what it found here; tests/test_psramcheck.c runs these
// with made-up inputs. Neither check holds a gate (nothing secret lives in PSRAM): a FAIL is
// shown and logged.
//
//   psram        at boot: the detected size, a pattern over a few cache lines written through
//                the cache and read back from the chip (and the other way), and TLSF's own
//                consistency checks over the pool.
//   psram-march  in `health full`: March C- (core/memtest.h) over the pool's free memory,
//                taken a chunk at a time, tested through the uncached window (the cache would
//                otherwise answer), then TLSF's checks again.

#ifndef SOS_PSRAMCHECK_H
#define SOS_PSRAMCHECK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/health.h"

#define PSRAMCHECK_LINES       32u          // the boot pattern: 32 cache lines of 8 bytes
#define PSRAMCHECK_STEP        2048u        // bytes marched a step: about 5 ms uncached
#define PSRAMCHECK_CHUNK       (512u * 1024u)   // the most taken from the pool at once
#define PSRAMCHECK_CHUNKS      64u          // chunks held at once: 32 MB at most

// A wrong word.
typedef struct {
    uintptr_t addr;                         // its address in the cached window
    uint32_t wrote, read;
} psramcheck_fault_t;

typedef struct {
    bool available;                         // the SDK found PSRAM (its ID read answered)
    bool pool;                              // and the pool was set up over it
    size_t size;                            // what the SDK detected
    size_t pool_size;                       // what the pool manages
    bool got_block;                         // the pattern's block came from the pool
    bool pattern_ok;
    psramcheck_fault_t fault;               // !pattern_ok: the first wrong word
    bool to_chip;                           // !pattern_ok: written cached, read from the chip
    bool tlsf_ok;
    bool at_boot;                           // the boot run, not a later `health run psram`
} psramcheck_boot_t;

// SKIP: no pool and no PSRAM found (WARN on a board that should have it: `expected`). FAIL: a
// wrong word or TLSF's checks. No block for the pattern: WARN at boot (the pool full then is
// odd), SKIP later (`health run psram` while something fills the pool). PASS otherwise.
void psramcheck_judge_boot(const psramcheck_boot_t *in, bool expected, health_result_t *out);

typedef struct {
    bool pool;                              // there is a pool
    size_t free_before;                     // its free bytes when the check started
    size_t tested;                          // bytes marched without a wrong read
    size_t kept;                            // free bytes left untaken (a `lua -p` script's limit)
    unsigned chunks;                        // chunks taken
    uint32_t ms;
    bool faulted;
    psramcheck_fault_t fault;               // faulted: the first wrong read
    bool tlsf_ok;                           // after the chunks went back
} psramcheck_march_t;

// SKIP: no pool, or nothing could be taken. FAIL: a wrong read, or TLSF's checks. PASS: the
// bytes tested and the time.
void psramcheck_judge_march(const psramcheck_march_t *in, health_result_t *out);

// The words of the boot pattern: a different one per word and per pass, so that a line written
// to the wrong place or not at all shows.
uint32_t psramcheck_word(unsigned pass, size_t i);

#endif
