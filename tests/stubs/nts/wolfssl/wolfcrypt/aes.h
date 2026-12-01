// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host stand-in for what src/time/nts.c uses of wolfCrypt's aes.h: AES-SIV, which
// tests/test_nts_sync.c defines as a stand-in AEAD (keyed checksum tag, XOR "cipher").
#pragma once

#include <stdint.h>

typedef unsigned char byte;
typedef uint32_t word32;

int wc_AesSivEncrypt(const byte *key, word32 keySz, const byte *assoc, word32 assocSz,
                     const byte *nonce, word32 nonceSz, const byte *in, word32 inSz, byte *siv,
                     byte *out);
int wc_AesSivDecrypt(const byte *key, word32 keySz, const byte *assoc, word32 assocSz,
                     const byte *nonce, word32 nonceSz, const byte *in, word32 inSz, byte *siv,
                     byte *out);
