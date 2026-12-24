// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The stop check in the table library's loops and in require (lua_libtick.h).

#include "lua.h"

#include "core/core1_statics.h"
#include "lua/lua_libtick.h"

int sos_lua_lib_geti(lua_State *L, int idx, long long n) {
    CORE1_STATIC_LUA static unsigned reads;     // since the last check
    if (++reads >= SOS_GETI_TICK) {
        reads = 0;
        sos_lua_match_tick(L);
    }
    return (lua_geti)(L, idx, (lua_Integer)n);
}

int sos_lua_lib_rawgeti(lua_State *L, int idx, long long n) {
    sos_lua_match_tick(L);
    return (lua_rawgeti)(L, idx, (lua_Integer)n);
}
