// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// ECDSA over secp256k1, checking only: the signature picotool puts on an image
// (docs/design/ota.md §8). wolfCrypt has the curve, but only with WOLFSSL_CUSTOM_CURVES, and that
// also makes TLS offer it and take certificates that bring their own curve parameters. So this is a
// check of its own on wolfCrypt's big numbers, with nothing in it for TLS or SSH to find. Signing
// (core/k1key.h) uses wolfCrypt's curve, patched to stay out of TLS; this checks what it made, and shares
// no curve code with it.
//
// Everything here is public: it takes no care to hide what it computes. Don't use it with a secret.

#ifndef SOS_K256_H
#define SOS_K256_H

#include <stdint.h>

// Whether sig (r, s) is the signature of `hash` (SHA-256) by `pubkey` (x, y); big-endian numbers of
// 32 bytes each. A key that is no point of the curve is K256_BAD. It takes some 4 KB of heap while it
// runs, most of it in one block, the rest in wolfCrypt's many short-lived ones. If one can't be had:
// K256_FAILED.
typedef enum { K256_BAD, K256_GOOD, K256_FAILED } k256_result_t;
k256_result_t k256_verify(const uint8_t pubkey[64], const uint8_t sig[64], const uint8_t hash[32]);

#endif
