// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Lua's string-to-float conversion, for numerals of a bounded length (see lua_numeral.h). Not one
// of the Lua sources: lua_port.h's strtod isn't in effect here.

#include "lua/lua_numeral.h"
#include "lua/lua_fp.h"
#include "lua/lua_mem.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

double sos_lua_strtod(const char *s, char **end) {
    if (strnlen(s, LUA_NUMERAL_MAX + 1) > LUA_NUMERAL_MAX) {
        if (end)
            *end = (char *)(uintptr_t)s;     // strtod's own signature drops the const
        return 0;
    }
#if LUA_ARENA
    return sos_lua_fp_strtod(s, end);       // on the script's own state and memory
#else
    return strtod(s, end);
#endif
}
