// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A decimal number without floats (see decimal.h).

#include "core/decimal.h"

bool decimal_milli(const char *s, uint32_t max, uint32_t *out) {
    if (!s || *s < '0' || *s > '9')
        return false;
    uint64_t v = 0;
    for (; *s >= '0' && *s <= '9'; s++) {
        v = v * 10 + (uint64_t)(*s - '0');
        if (v > max)                            // also keeps v small enough to scale
            return false;
    }
    v *= 1000;
    if (*s == '.') {
        s++;
        uint64_t scale = 100;
        if (*s < '0' || *s > '9')
            return false;                       // "5."
        for (; *s >= '0' && *s <= '9'; s++) {
            if (!scale)
                return false;                   // a fourth decimal
            v += (uint64_t)(*s - '0') * scale;
            scale /= 10;
        }
    }
    if (*s || v > max)
        return false;
    *out = (uint32_t)v;
    return true;
}
