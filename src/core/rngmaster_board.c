// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The master DRBG on the board (core/rngmaster.h): the WC_RNG itself, the raw TRNG and
// pico_rand as its seed sources, and sos_rng_seed(), wolfCrypt's seed source
// (CUSTOM_RAND_GENERATE_SEED in config/user_settings.h).

#include "core/rngmaster.h"

#include <string.h>

#include "core/health.h"
#include "core/hwtest.h"
#include "core/keyprov.h"
#include "core/trng_raw.h"
#include "hardware/sync.h"
#include "pico/platform.h"
#include "pico/time.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/error-crypt.h>
#include <wolfssl/wolfcrypt/random.h>
#include <wolfssl/wolfcrypt/port/rpi_pico/pico.h>

static WC_RNG master;

// The raw TRNG in the trng check's setup (core/trng_raw.h), a few blocks at a time so that
// interrupts are off for about 1.3 ms at most per read (4 blocks of 192 samples, 256 clk_sys
// cycles each, at 150 MHz), bit 0 of each word first. False if a read gave fewer blocks than
// asked for: the TRNG stalled, or its CRNGT threw away more than the check allows (at the
// check's rate per block).
#define SEED_CHUNK_BLOCKS 4u
#define SEED_CHUNK_US     10000u        // per read: 4 blocks take about 1.3 ms

static bool read_trng(uint8_t *out, size_t len) {
    uint32_t words[SEED_CHUNK_BLOCKS * HWTEST_TRNG_BLOCK_WORDS];
    bool ok = true;
    while (len && ok) {
        size_t chunk = len < sizeof(words) ? len : sizeof(words);
        unsigned blocks = (unsigned)((chunk + HWTEST_TRNG_BLOCK_WORDS * 4 - 1) /
                                     (HWTEST_TRNG_BLOCK_WORDS * 4));
        hwtest_trng_t t;
        memset(&t, 0, sizeof(t));
        // The check's allowance of blocks thrown away (its CRNGT and von Neumann tests), at the
        // check's rate: 8 per 16 blocks there, so 2 per read of 4 (at least 1).
        unsigned err_max = (HWTEST_TRNG_CRNGT_MAX * blocks + HWTEST_TRNG_BLOCKS - 1) /
                           HWTEST_TRNG_BLOCKS;
        trng_raw_collect(&trng_check_cfg, blocks, SEED_CHUNK_US, err_max, &t, words);
        ok = t.blocks == blocks;
        if (ok) {
            memcpy(out, words, chunk);
            out += chunk;
            len -= chunk;
        }
    }
    keyprov_wipe(words, sizeof(words));    // a plain memset of a dying buffer may be dropped
    return ok;
}

static bool read_fallback(uint8_t *out, size_t len) {
    return wc_pico_rng_gen_block(out, (unsigned)len) == 0;
}

static int instantiate(void) {
    return wc_InitRng(&master);
}

static int reseed(void) {
    return wc_RNG_DRBG_Reseed_Now(&master, NULL, 0);
}

static int generate(uint8_t *out, size_t len) {
    return wc_RNG_GenerateBlock(&master, out, (word32)len);
}

static void release(void) {
    wc_FreeRng(&master);
}

static bool usable(void) {
    return master.status == WC_DRBG_OK;
}

static bool trng_failing(void) {
    return health_failing("trng");
}

static bool main_thread(void) {
    return get_core_num() == 0 && __get_current_exception() == 0;
}

static const rngmaster_ops_t board_ops = {
    read_trng, read_fallback, instantiate, reseed, generate, release, usable, trng_failing,
    main_thread, time_us_64,
};

void rngmaster_board_init(void) {
    rngmaster_init(&board_ops);
}

int sos_rng_seed(unsigned char *output, unsigned int sz) {
    return rngmaster_hook(output, sz) ? 0 : RNG_FAILURE_E;
}
