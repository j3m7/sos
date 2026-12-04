// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/netrand.h"

#include <stdint.h>
#include <string.h>

#include "core/random.h"
#include "lwipopts.h"         // sos_net_rand()
#include "hardware/sync.h"
#include "pico/platform.h"
#include "pico/time.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/chacha.h>

static uint8_t key[CHACHA_MAX_KEY_SZ];        // sos_net_rand()'s
static uint8_t isn_key[CHACHA_MAX_KEY_SZ];    // sos_tcp_isn()'s, drawn separately
static uint64_t counter;
static bool keyed;

bool net_rand_init(void) {
    keyed = random_bytes(NULL, key, sizeof(key)) && random_bytes(NULL, isn_key, sizeof(isn_key));
    return keyed;
}

// The first 4 bytes of ChaCha20 block 0 under `k` and `iv`, little-endian.
static unsigned int chacha_word(const uint8_t *k, const uint8_t iv[CHACHA_IV_BYTES]) {
    ChaCha c;
    uint8_t out[4] = {0};
    if (wc_Chacha_SetKey(&c, k, CHACHA_MAX_KEY_SZ) != 0 || wc_Chacha_SetIV(&c, iv, 0) != 0 ||
        wc_Chacha_Process(&c, out, out, sizeof(out)) != 0)
        panic("network random numbers: ChaCha20 failed");
    memset(&c, 0, sizeof(c));
    return (unsigned int)out[0] | (unsigned int)out[1] << 8 | (unsigned int)out[2] << 16 |
           (unsigned int)out[3] << 24;
}

unsigned int sos_net_rand(void) {
    if (!keyed)
        panic("network random numbers asked for before their key was drawn");
    uint32_t irq = save_and_disable_interrupts();
    uint64_t n = counter++;
    restore_interrupts(irq);
    uint8_t iv[CHACHA_IV_BYTES] = {0};
    memcpy(iv, &n, sizeof(n));
    return chacha_word(key, iv);
}

unsigned int sos_tcp_isn(unsigned int local_ip, unsigned short local_port, unsigned int remote_ip,
                         unsigned short remote_port) {
    if (!keyed)
        panic("network random numbers asked for before their key was drawn");
    // The connection's addresses and ports, 12 bytes: exactly a ChaCha20 nonce.
    uint8_t iv[CHACHA_IV_BYTES];
    memcpy(iv, &local_ip, 4);
    memcpy(iv + 4, &local_port, 2);
    memcpy(iv + 6, &remote_ip, 4);
    memcpy(iv + 10, &remote_port, 2);
    uint32_t ticks = (uint32_t)(time_us_64() / 4);     // RFC 6528's M: a 4 us clock
    return ticks + chacha_word(isn_key, iv);
}
