// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Firmware signing keys (docs/design/signing.md): making one, its public half, and a signature.
// secp256k1, as the RP2350's boot ROM and picotool have it, with wolfCrypt's curve, which SOS's patch
// keeps out of TLS (src/tls/patches/wolfssl-ecc-k1.patch). A signature is checked with core/k256.h,
// which shares no curve code with this.
//
// Each call holds core 0 for up to 0.4 s, with some 32 KB of heap, all of it in SRAM. What holds the key
// here is wiped; wolfCrypt's own temporaries aren't all (its multiplication leaves a product on the stack
// that, with the signature, would give the key). Numbers are big-endian. The caller asks
// health_keys_ready(HEALTH_GATE_KEYS) before k1key_make() and k1key_sign(): both draw random numbers
// that must stay secret. After wolfCrypt_Init().

#ifndef SOS_K1KEY_H
#define SOS_K1KEY_H

#include <stdint.h>

#define K1KEY_PRIVATE 32
#define K1KEY_PUBLIC  64                // x, y

typedef enum {
    K1KEY_OK,
    K1KEY_BAD,                          // not a private key: 0, or not below the curve's order
    K1KEY_FAILED,                       // no memory, or no random numbers
} k1key_result_t;

// On anything but K1KEY_OK what they were to fill in is zeroed.
k1key_result_t k1key_make(uint8_t priv[K1KEY_PRIVATE], uint8_t pub[K1KEY_PUBLIC]);
k1key_result_t k1key_public(const uint8_t priv[K1KEY_PRIVATE], uint8_t pub[K1KEY_PUBLIC]);
// Not checked here: a faulty signature can give the key away, so nobody may see `sig` before
// k256_verify() has accepted it.
k1key_result_t k1key_sign(const uint8_t priv[K1KEY_PRIVATE], const uint8_t hash[32], uint8_t sig[64]);

#endif
