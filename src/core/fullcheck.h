// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The pure half of phase 5's health checks, the full tier (core/health.h,
// docs/design/health.md §9.7): `ram`, `image` and `sd-check`, run only by `health full` or
// `health run <name>`. fullcheck_board.c does the work on the board (the march test of
// core/memtest.h, the image's hash) and hands what it found here;
// tests/test_fullcheck.c runs these with made-up inputs, one test per status path at least.
//
// `ram` and `image` hold KEYS and CRYPTO (health_board.c), closed by their FAILs only; a WARN
// holds nothing. `sd-check` holds no gate. None repairs anything.

#ifndef SOS_FULLCHECK_H
#define SOS_FULLCHECK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/bootkey.h"
#include "core/health.h"

// --- ram -----------------------------------------------------------------------------------------

#define FULLCHECK_RAM_BLOCK   4096u     // bytes of heap tested a step
#define FULLCHECK_RAM_RESERVE HEALTH_HEAP_CLEAR     // free heap the test never takes

typedef enum {
    FULLCHECK_RAM_CLEAN,                // every read gave what was written
    FULLCHECK_RAM_ONCE,                 // a mismatch the second test didn't repeat
    FULLCHECK_RAM_TWICE,                // the same address wrong in both tests
} fullcheck_ram_fault_t;

typedef struct {
    size_t heap_bytes;                  // free heap tested
    size_t free_before;                 // heap_free() when the test began
    // The test writes only heap blocks it allocated, and never core 0's stack (in SCRATCH_X and
    // SCRATCH_Y, config/ld/; #787). Neither case below can happen with the linker's layout; each
    // stops the test before anything is written.
    bool heap_reaches_stack;            // __HeapLimit above __StackBottom: nothing tested
    uint32_t block_on_stack;            // a block allocated over the stack (its address), or 0
    uint32_t ms;                        // the test's time
    fullcheck_ram_fault_t fault;
    uint32_t addr, wrote, read;         // the (first) mismatch
} fullcheck_ram_t;

// FAIL a mismatch that repeated at the same address, or a block found over the stack; WARN a
// mismatch that didn't repeat; SKIP when the heap reaches the stack, or the free heap was under
// the reserve; PASS otherwise.
void fullcheck_judge_ram(const fullcheck_ram_t *in, health_result_t *out);

// --- image ---------------------------------------------------------------------------------------

typedef struct {
    bootkey_hash_kind_t boot;           // the image's hash items as found at boot
    bootkey_hash_kind_t now;            // and as found in flash now
    const bootkey_hash_t *at_boot;      // the HASH_VALUE copied at boot (boot == OK)
    const bootkey_hash_t *in_flash;     // the items in flash now (now == OK)
    const uint8_t *computed;            // the SHA-256 the check computed (32 bytes); NULL if none
    size_t bytes;                       // bytes hashed
    uint32_t ms;
} fullcheck_image_t;

// In this order: SKIP no hash at boot and none now; WARN items not understood (at boot or now,
// the same both times); FAIL the hash items changed since boot (judged before the body: a
// different finding); FAIL the computed hash differs from the copy taken at boot; PASS.
void fullcheck_judge_image(const fullcheck_image_t *in, health_result_t *out);

// What the hash covers, a piece at a time: each load map entry's stored bytes (or, for a
// zero-fill entry, its size as one little-endian word), then the block's own words. A piece is
// at most `max` bytes. False when there is nothing left.
typedef struct {
    unsigned entry;                     // the load map entry; h->loads: the block's words
    uint32_t done;                      // bytes of it already given
} fullcheck_hash_cursor_t;

typedef struct {
    uint32_t off, len;                  // bytes from the image's start
    bool size_word;                     // a zero-fill entry: hash `size` as a word instead
    uint32_t size;
} fullcheck_piece_t;

bool fullcheck_hash_next(const bootkey_hash_t *h, fullcheck_hash_cursor_t *c, uint32_t max,
                         fullcheck_piece_t *p);
size_t fullcheck_hash_bytes(const bootkey_hash_t *h);

// Does the computed SHA-256 match the HASH_VALUE (its first value_words words, little-endian)?
bool fullcheck_hash_matches(const bootkey_hash_t *h, const uint8_t computed[32]);

// --- sd-check ------------------------------------------------------------------------------------

// What `sd check` last found on the card in the socket (files/sd_check.c, docs/design/card-jobs.md
// §8). The row repeats it: the check itself needs the card unmounted, which no health run does.
typedef struct {
    enum { FULLCHECK_SD_NONE, FULLCHECK_SD_DONE } state;
    bool error_flag;                    // the volume's error flag was set
    uint8_t cid[16];                    // the card's own identity (its CID register)
    uint32_t problems, inodes;
    uint64_t end_us;                    // since boot
} fullcheck_sd_t;

// SKIP when there was no check since boot, else FAIL (damage), WARN (the error flag alone) or
// PASS, with its age.
void fullcheck_judge_sd(const fullcheck_sd_t *last, uint64_t now_us, health_result_t *out);

#endif
