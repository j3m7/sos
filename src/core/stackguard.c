// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See stackguard.h. Compiled without -fstack-protector (CMakeLists.txt), and every function here
// says so too: this code runs while the guard changes.

#include "core/stackguard.h"

#include "core/core1_statics.h"

#include "hardware/regs/trng.h"
#include "hardware/resets.h"
#include "hardware/structs/rosc.h"
#include "hardware/structs/timer.h"
#include "hardware/structs/trng.h"
#include "pico/runtime.h"

// When: one of the SDK's runtime initialisers (pico/runtime_init.h), which crt0's runtime_init()
// runs in the order of these strings before main(). After PICO_RUNTIME_INIT_CLOCKS ("00500"), so
// clk_sys runs at its full speed and the TRNG's samples come in well under a millisecond. Every
// initialiser before this one is the SDK's, and the SDK is built without canaries
// (CMakeLists.txt), as are runtime_init() and the loop that calls this: no frame that holds the
// old guard (zero, from .bss) is checked against the new one. Core 1 starts later
// (multicore_launch_core1_with_stack), with the guard already seeded; both cores share it.
#define STACKGUARD_INIT_PRIORITY "00510"

// The TRNG as health_board.c's `trng` check sets it up (docs/design/health.md §9.2): one sample
// every 256 clk_sys cycles, the shortest inverter chain, the von Neumann corrector and the
// block's autocorrelation test bypassed (on raw bits that test stopped the TRNG on dev-1, #242),
// the CRNGT on: a block that repeats the one before is thrown away. Four blocks of 192 raw bits
// (about 1.3 ms at 150 MHz) are folded into 32 bits; raw ring-oscillator bits carry less than
// one bit of entropy each, so 768 of them for 24 bits of guard leaves a wide margin.
#define SEED_SAMPLE_CYCLES 256u
#define SEED_BLOCKS        4u
#define SEED_ERRORS_MAX    8u           // CRNGT or von Neumann errors before giving up
#define SEED_POLLS         2000000u     // ~25 ms at 150 MHz: the bound if the TRNG stalls

CORE1_READS uintptr_t __stack_chk_guard;       // every guarded function reads it, a task's too
static bool from_trng;

// One step of a 32-bit mixing function (MurmurHash3's finaliser applied per word).
static inline __attribute__((always_inline, no_stack_protector)) uint32_t mix(uint32_t h,
                                                                              uint32_t w) {
    h ^= w;
    h *= 0x85ebca6bu;
    h ^= h >> 13;
    h *= 0xc2b2ae35u;
    h ^= h >> 16;
    return h;
}

// The TRNG's blocks folded into h; sets from_trng if all SEED_BLOCKS came. Resets the block
// before and after, as health_board.c does, so pico_rand finds it the way it would after a reset.
static __attribute__((noinline, no_stack_protector)) uint32_t seed_from_trng(uint32_t h) {
    reset_unreset_block_num_wait_blocking(RESET_TRNG);
    trng_hw->trng_config = 0;
    trng_hw->sample_cnt1 = SEED_SAMPLE_CYCLES;
    trng_hw->trng_debug_control = TRNG_TRNG_DEBUG_CONTROL_VNC_BYPASS_BITS |
                                  TRNG_TRNG_DEBUG_CONTROL_AUTO_CORRELATE_BYPASS_BITS;
    trng_hw->rng_icr = TRNG_RNG_ICR_BITS;
    trng_hw->rnd_source_enable = TRNG_RND_SOURCE_ENABLE_RND_SRC_EN_BITS;
    unsigned blocks = 0, errors = 0;
    for (uint32_t polls = 0; polls < SEED_POLLS && blocks < SEED_BLOCKS; polls++) {
        uint32_t isr = trng_hw->rng_isr;
        if (isr & TRNG_RNG_ISR_AUTOCORR_ERR_BITS)
            break;                      // stopped until a reset (bypassed, so not expected)
        if (isr & (TRNG_RNG_ISR_CRNGT_ERR_BITS | TRNG_RNG_ISR_VN_ERR_BITS)) {
            if (++errors > SEED_ERRORS_MAX)
                break;
            trng_hw->rng_icr = TRNG_RNG_ICR_CRNGT_ERR_BITS | TRNG_RNG_ICR_VN_ERR_BITS;
            trng_hw->rnd_source_enable = 0;
            trng_hw->rnd_source_enable = TRNG_RND_SOURCE_ENABLE_RND_SRC_EN_BITS;
            continue;
        }
        if (isr & TRNG_RNG_ISR_EHR_VALID_BITS) {
            // Reading the last word clears the block and starts the next.
            for (unsigned i = 0; i < 6; i++)
                h = mix(h, trng_hw->ehr_data[i]);
            trng_hw->rng_icr = TRNG_RNG_ICR_EHR_VALID_BITS;
            blocks++;
        }
    }
    trng_hw->rnd_source_enable = 0;
    reset_unreset_block_num_wait_blocking(RESET_TRNG);
    from_trng = blocks == SEED_BLOCKS;
    return h;
}

// Not a good source, only a changing one: the ring oscillator's random bit (pico_rand uses it
// too) and timer 0's low word, sampled 256 times.
static __attribute__((noinline, no_stack_protector)) uint32_t seed_fallback(uint32_t h) {
    for (unsigned i = 0; i < 256; i++)
        h = mix(h, (timer0_hw->timerawl << 1) ^ (rosc_hw->randombit & 1u));
    return h;
}

static void __attribute__((no_stack_protector)) stackguard_seed(void) {
    uint32_t h = seed_from_trng(0x811c9dc5u);
    if (!from_trng)
        h = seed_fallback(h);
    // The lowest byte is the first one an overrun from a buffer below reaches (little-endian):
    // 0 there means a string copy can't rewrite the guard, and a string read can't go past it.
    h &= ~0xffu;
    if (!h)
        h = 0x5aa55a00u;                // never the all-zero guard .bss starts with
    __stack_chk_guard = h;
}
PICO_RUNTIME_INIT_FUNC_RUNTIME(stackguard_seed, STACKGUARD_INIT_PRIORITY);

bool stackguard_from_trng(void) {
    return from_trng;
}
