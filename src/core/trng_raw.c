// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Raw TRNG samples: see trng_raw.h. Moved out of core/health_board.c unchanged (#936), so the
// master DRBG's seed can share it.

#include "core/trng_raw.h"

#include "hardware/clocks.h"
#include "hardware/resets.h"
#include "hardware/structs/trng.h"
#include "hardware/sync.h"
#include "pico/stdlib.h"

const trng_cfg_t trng_check_cfg = {256, false, false};

void trng_raw_collect(const trng_cfg_t *cfg, unsigned max_blocks, uint32_t timeout_us,
                      unsigned err_max, hwtest_trng_t *t, uint32_t *words) {
    spin_lock_t *lock = spin_lock_instance(PICO_SPINLOCK_ID_RAND);
    uint32_t save = spin_lock_blocking(lock);
    reset_unreset_block_num_wait_blocking(RESET_TRNG);
    trng_hw->trng_config = 0;
    // The samples were chosen, and their entropy measured, at 150 MHz: a faster clk_sys (`clocks
    // sys`) takes more cycles for the same time between two, rounded up.
    trng_hw->sample_cnt1 = (uint32_t)(((uint64_t)cfg->sample * clock_get_hz(clk_sys) + 149999999u) /
                                      150000000u);
    uint32_t bypass = 0;
    if (!cfg->vn)
        bypass |= TRNG_TRNG_DEBUG_CONTROL_VNC_BYPASS_BITS;
    if (!cfg->autocorr)
        bypass |= TRNG_TRNG_DEBUG_CONTROL_AUTO_CORRELATE_BYPASS_BITS;
    trng_hw->trng_debug_control = bypass;
    trng_hw->rng_icr = TRNG_RNG_ICR_BITS;
    trng_hw->rnd_source_enable = TRNG_RND_SOURCE_ENABLE_RND_SRC_EN_BITS;
    uint64_t t0 = time_us_64();
    while (t->blocks < max_blocks && time_us_64() - t0 < timeout_us) {
        uint32_t isr = trng_hw->rng_isr;
        if (isr & TRNG_RNG_ISR_AUTOCORR_ERR_BITS) {
            t->autocorr_error = true;   // stopped until a reset
            break;
        }
        if (isr & (TRNG_RNG_ISR_CRNGT_ERR_BITS | TRNG_RNG_ISR_VN_ERR_BITS)) {
            // The block is thrown away: start the next one.
            if (isr & TRNG_RNG_ISR_CRNGT_ERR_BITS)
                t->crngt_errors++;
            if (isr & TRNG_RNG_ISR_VN_ERR_BITS)
                t->vn_errors++;
            if (t->crngt_errors + t->vn_errors > err_max)
                break;
            trng_hw->rng_icr = TRNG_RNG_ICR_CRNGT_ERR_BITS | TRNG_RNG_ICR_VN_ERR_BITS;
            trng_hw->rnd_source_enable = 0;
            trng_hw->rnd_source_enable = TRNG_RND_SOURCE_ENABLE_RND_SRC_EN_BITS;
            continue;
        }
        if (isr & TRNG_RNG_ISR_EHR_VALID_BITS) {
            // Reading the last word clears the block and starts the next.
            uint32_t *w = words + t->blocks * HWTEST_TRNG_BLOCK_WORDS;
            for (unsigned i = 0; i < HWTEST_TRNG_BLOCK_WORDS; i++)
                w[i] = trng_hw->ehr_data[i];
            trng_hw->rng_icr = TRNG_RNG_ICR_EHR_VALID_BITS;
            t->blocks++;
        }
    }
    t->us = (uint32_t)(time_us_64() - t0);
    trng_hw->rnd_source_enable = 0;
    reset_unreset_block_num_wait_blocking(RESET_TRNG);
    spin_unlock(lock, save);
}
