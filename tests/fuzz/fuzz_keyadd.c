// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/keyadd.c: the lines pasted for `bootkey add`, a public key and a signature in base64 of DER.

#include <string.h>

#include "core/keyadd.h"
#include "fuzz.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    char line[200];
    uint8_t key[BOOTKEY_PUBKEY_LEN], sig[64];
    if (size >= sizeof(line))
        size = sizeof(line) - 1;
    memcpy(line, data, size);
    line[size] = '\0';
    volatile uint8_t sink = 0;
    if (keyadd_pubkey(line, key))
        sink ^= key[0] ^ key[63];       // filled in, all of it
    if (keyadd_sig(line, sig)) {
        for (unsigned i = 0; i < sizeof(sig); i++)
            sink ^= sig[i];
        static const uint8_t zero[32];
        if (!memcmp(sig, zero, 32) || !memcmp(sig + 32, zero, 32))
            __builtin_trap();           // never zero: refused
    }
    (void)sink;
    return 0;
}
