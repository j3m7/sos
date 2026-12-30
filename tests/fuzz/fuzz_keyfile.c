// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/keyfile.c: a signing key's file, from anywhere.

#include "core/keyfile.h"

#include <stdlib.h>
#include <string.h>

#include "fuzz.h"

#define MUST(x) do { if (!(x)) __builtin_trap(); } while (0)

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static const keyfile_t none;
    if (size > KEYFILE_MAX)
        return 0;
    uint8_t *text = malloc(size ? size : 1);
    if (!text)
        return 0;
    if (size)
        memcpy(text, data, size);
    keyfile_t k;
    keyfile_result_t r = keyfile_parse(text, size, &k);
    MUST(r == KEYFILE_OK ? k.has_private || k.has_public : !memcmp(&k, &none, sizeof(k)));
    free(text);
    return 0;
}
