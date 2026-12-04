// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/netrand.h"

#include <stdint.h>
#include <string.h>

#include "core/random.h"
#include "lwipopts.h"         // sos_net_rand()
#include "hardware/sync.h"
#include "pico/platform.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/chacha.h>

static uint8_t key[CHACHA_MAX_KEY_SZ];
static uint64_t counter;
static bool keyed;

bool net_rand_init(void) {
    keyed = random_bytes(NULL, key, sizeof(key));
    return keyed;
}

unsigned int sos_net_rand(void) {
    if (!keyed)
        panic("network random numbers asked for before their key was drawn");
    uint32_t irq = save_and_disable_interrupts();
    uint64_t n = counter++;
    restore_interrupts(irq);
    uint8_t iv[CHACHA_IV_BYTES] = {0};
    memcpy(iv, &n, sizeof(n));
    ChaCha c;
    uint8_t out[4] = {0};
    if (wc_Chacha_SetKey(&c, key, sizeof(key)) != 0 || wc_Chacha_SetIV(&c, iv, 0) != 0 ||
        wc_Chacha_Process(&c, out, out, sizeof(out)) != 0)
        panic("network random numbers: ChaCha20 failed");
    memset(&c, 0, sizeof(c));
    return (unsigned int)out[0] | (unsigned int)out[1] << 8 | (unsigned int)out[2] << 16 |
           (unsigned int)out[3] << 24;
}
