// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Raw samples of the RP2350's TRNG block, read directly rather than through pico_rand (which
// mixes the TRNG with other sources). The `trng` health check reads them to test the noise
// source (core/health_board.c, docs/design/health.md §9.2); seeding wolfCrypt's master DRBG
// will read them in the same setup (#936). Board only.
//
// pico_rand reads the same block (on either core, under PICO_SPINLOCK_ID_RAND, with all checks
// bypassed and one sample per cycle): a read here takes the same lock, which also keeps
// interrupts off, resets the block before and after, and so leaves it as pico_rand finds it
// after a reset. Its next refill sets every register it relies on.

#ifndef SOS_TRNG_RAW_H
#define SOS_TRNG_RAW_H

#include <stdbool.h>
#include <stdint.h>

#include "core/hwtest.h"

typedef struct {
    uint32_t sample;                    // clk_sys cycles between samples (SAMPLE_CNT1), at 150 MHz
    bool autocorr;                      // the block's autocorrelation test on
    bool vn;                            // the von Neumann corrector on
} trng_cfg_t;

// The `trng` check's setup (core/health_board.c explains the choice): one sample every 256
// clk_sys cycles, the von Neumann corrector and the autocorrelation test both bypassed.
extern const trng_cfg_t trng_check_cfg;

// Collects up to `max_blocks` blocks of HWTEST_TRNG_BLOCK_WORDS words (192 samples each, bit 0
// first) into `words`, which holds that many. Stops early at `timeout_us`, on the block's
// autocorrelation error, or after more than `err_max` blocks thrown away by its CRNGT and von
// Neumann tests together. Fills t's blocks, crngt_errors, vn_errors, autocorr_error and us,
// counting from what t holds (zero it first). Interrupts are off on this core throughout, for
// at most `timeout_us`.
void trng_raw_collect(const trng_cfg_t *cfg, unsigned max_blocks, uint32_t timeout_us,
                      unsigned err_max, hwtest_trng_t *t, uint32_t *words);

#endif
