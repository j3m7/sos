// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.http's response headers as a Lua table (see lua_headers.h).

#include "lua/lua_headers.h"

#include <string.h>

void lua_push_headers(lua_State *L, const char *s, size_t len) {
    lua_newtable(L);
    const char *end = s + len;
    while (s < end) {
        const char *nl = memchr(s, '\n', (size_t)(end - s));
        if (!nl)
            break;                              // a last line without its newline (#518)
        const char *colon = memchr(s, ':', (size_t)(nl - s));
        if (!colon)
            break;
        lua_pushlstring(L, s, (size_t)(colon - s));
        lua_pushvalue(L, -1);
        if (lua_rawget(L, -3) == LUA_TSTRING) {
            lua_pushliteral(L, ", ");
            lua_pushlstring(L, colon + 1, (size_t)(nl - colon - 1));
            lua_concat(L, 3);
        } else {
            lua_pop(L, 1);
            lua_pushlstring(L, colon + 1, (size_t)(nl - colon - 1));
        }
        lua_rawset(L, -3);
        s = nl + 1;
    }
}
