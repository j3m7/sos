// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// ECDSA over secp256k1, checking only: the signature picotool puts on an image
// (docs/design/ota.md §8). wolfCrypt has the curve, but only with WOLFSSL_CUSTOM_CURVES, and that
// also makes TLS offer it and take certificates that bring their own curve parameters. So this is a
// check of its own on wolfCrypt's big numbers, with nothing in it for TLS or SSH to find.
//
// Everything here is public: it takes no care to hide what it computes. Don't use it with a secret.

#ifndef SOS_K256_H
#define SOS_K256_H

#include <stdbool.h>
#include <stdint.h>

// Whether sig (r, s) is the signature of `hash` (SHA-256) by `pubkey` (x, y); big-endian numbers of
// 32 bytes each. False too for a key that is no point of the curve, or without memory (some 2 KB of
// heap while it runs).
bool k256_verify(const uint8_t pubkey[64], const uint8_t sig[64], const uint8_t hash[32]);

#endif
