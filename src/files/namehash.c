// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The FNV-1a hash of an up-cased exFAT name: see namehash.h.

#include "files/namehash.h"

#define FNV_PRIME 16777619u

uint32_t namehash_step(uint32_t h, uint16_t u) {
    h = (h ^ (u & 0xFFu)) * FNV_PRIME;
    return (h ^ (uint32_t)(u >> 8)) * FNV_PRIME;
}

uint32_t namehash(const uint16_t *s, size_t n) {
    uint32_t h = NAMEHASH_INIT;
    for (size_t i = 0; i < n; i++) h = namehash_step(h, s[i]);
    return h;
}
