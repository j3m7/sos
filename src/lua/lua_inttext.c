// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// An integer's decimal text for Lua (see lua_inttext.h).

#include "lua/lua_inttext.h"

#include <stdint.h>

int sos_lua_inttext(char *buf, long long n) {
    char digits[LUA_INTTEXT_MAX];               // the last one first
    int k = 0, len = 0;
    // Negated as an unsigned number: the smallest integer has no positive counterpart.
    unsigned long long u = n < 0 ? 0ull - (unsigned long long)n : (unsigned long long)n;
    while (u > UINT32_MAX) {
        digits[k++] = (char)('0' + (int)(u % 10));
        u /= 10;
    }
    uint32_t v = (uint32_t)u;                   // from here the chip divides in one instruction
    do {
        digits[k++] = (char)('0' + (int)(v % 10));
        v /= 10;
    } while (v);
    if (n < 0)
        buf[len++] = '-';
    while (k)
        buf[len++] = digits[--k];
    buf[len] = '\0';
    return len;
}
