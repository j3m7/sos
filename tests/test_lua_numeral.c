// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/lua/lua_numeral.c: the float conversion the Lua sources use (lua_port.h)
// converts numerals of up to LUA_NUMERAL_MAX characters, as strtod does, and nothing longer.

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "lua/lua_numeral.h"
#include "test.h"

static char text[LUA_NUMERAL_MAX + 64];

// "0." followed by digits, `len` characters in all.
static const char *numeral(size_t len) {
    memset(text, '1', len);
    text[0] = '0';
    text[1] = '.';
    text[len] = '\0';
    return text;
}

TEST(short_numerals_convert_as_strtod_does) {
    char *end;
    CHECK(sos_lua_strtod("1.5", &end) == 1.5);
    CHECK_EQ(*end, '\0');
    CHECK(sos_lua_strtod("  2e3  ", &end) == 2000.0);
    CHECK(!strcmp(end, "  "));
    CHECK(sos_lua_strtod("0x1p4", &end) == 16.0);
    CHECK_EQ(*end, '\0');
    const char *s = "abc";
    CHECK(sos_lua_strtod(s, &end) == 0);
    CHECK(end == s);
}

TEST(up_to_the_limit_converts) {
    char *end;
    const char *s = numeral(LUA_NUMERAL_MAX);
    double v = sos_lua_strtod(s, &end);
    CHECK(v > 0.111 && v < 0.112);
    CHECK(end == s + LUA_NUMERAL_MAX);
}

TEST(longer_is_not_converted) {
    char *end;
    for (size_t len = LUA_NUMERAL_MAX + 1; len < sizeof(text); len += 7) {
        const char *s = numeral(len);
        CHECK(sos_lua_strtod(s, &end) == 0);
        CHECK(end == s);                            // as for text that isn't a number
    }
    CHECK(sos_lua_strtod(numeral(LUA_NUMERAL_MAX + 1), NULL) == 0);
}

TEST_MAIN(
    RUN(short_numerals_convert_as_strtod_does);
    RUN(up_to_the_limit_converts);
    RUN(longer_is_not_converted);
)
