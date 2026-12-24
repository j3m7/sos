// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The table library's stop check (lua_tab.h).

#include "lua.h"

#include "core/core1_statics.h"
#include "lua/lua_tab.h"

int sos_lua_tab_geti(lua_State *L, int idx, long long n) {
    CORE1_STATIC_LUA static unsigned reads;     // since the last check
    if (++reads >= SOS_TAB_TICK) {
        reads = 0;
        sos_lua_match_tick(L);
    }
    return (lua_geti)(L, idx, (lua_Integer)n);
}
