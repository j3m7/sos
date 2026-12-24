// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Text-only loading for scripts (lua_sandbox.h).

#include "lua/lua_port.h"            // first: Lua's headers take their settings from it

#include "lua/lua_sandbox.h"

#include <string.h>

#include "lauxlib.h"
#include "lstate.h"                     // allowhook, which the C API doesn't reach
#include "lualib.h"

// A reader that is a C function, with a stop check at each call. Upvalue 1: the reader.
static int l_reader(lua_State *L) {
    sos_lua_match_tick(L);
    lua_settop(L, 0);
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_call(L, 0, 1);
    return 1;
}

// load(chunk [, chunkname [, mode [, env]]]) with the mode always "t". Upvalue 1: Lua's load.
static int l_load(lua_State *L) {
    const char *mode = luaL_optstring(L, 3, "t");
    if (strcmp(mode, "t") != 0) {
        luaL_pushfail(L);
        lua_pushfstring(L, "only text chunks can be loaded (mode is '%s')", mode);
        return 2;
    }
    if (lua_gettop(L) < 3)
        lua_settop(L, 3);               // an env (argument 4) stays absent, as the caller left it
    lua_pushliteral(L, "t");
    lua_replace(L, 3);
    if (lua_iscfunction(L, 1)) {
        lua_pushvalue(L, 1);
        lua_pushcclosure(L, l_reader, 1);
        lua_replace(L, 1);
    }
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);
    lua_call(L, lua_gettop(L) - 1, LUA_MULTRET);
    return lua_gettop(L);
}

void lua_sandbox_text_only(lua_State *L) {
    lua_getglobal(L, "load");
    lua_pushcclosure(L, l_load, 1);
    lua_setglobal(L, "load");
    // string.dump turns a function into bytecode a script could edit. The string metatable's
    // __index is this same table, so ("").dump goes too.
    if (lua_getglobal(L, LUA_STRLIBNAME) == LUA_TTABLE) {
        lua_pushnil(L);
        lua_setfield(L, -2, "dump");
    }
    lua_pop(L, 1);
}

// getmetatable(object), false for a userdata that has one. Upvalue 1: Lua's getmetatable.
static int l_getmetatable(lua_State *L) {
    if (lua_type(L, 1) == LUA_TUSERDATA && lua_getmetatable(L, 1)) {
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);
    lua_call(L, lua_gettop(L) - 1, 1);
    return 1;
}

void lua_sandbox_metatables(lua_State *L) {
    lua_getglobal(L, "getmetatable");
    lua_pushcclosure(L, l_getmetatable, 1);
    lua_setglobal(L, "getmetatable");
}

void lua_sandbox_hooks_on(lua_State *co) {
    co->allowhook = 1;
}
