// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// In place of Lua's lundump.c and ldump.c, which read and write bytecode. SOS loads text only and has no
// string.dump (lua_sandbox.h), so neither is ever asked for; the core still calls the two functions by
// name (ldo.c, lapi.c). They refuse, for a caller that would come to them all the same.

#include "lua/lua_port.h"               // first: Lua's headers take their settings from it

#include "lua.h"

#include "ldebug.h"
#include "ldo.h"
#include "lobject.h"
#include "lundump.h"

// Only reached for a chunk loaded without mode "t": the message is the one that mode gives.
LClosure *luaU_undump(lua_State *L, ZIO *Z, Table *anchor, const char *name, int fixed) {
    (void)Z;
    (void)anchor;
    (void)name;
    (void)fixed;
    luaO_pushfstring(L, "attempt to load a binary chunk (mode is 't')");
    luaD_throw(L, LUA_ERRSYNTAX);
}

int luaU_dump(lua_State *L, const Proto *f, lua_Writer w, void *data, int strip) {
    (void)f;
    (void)w;
    (void)data;
    (void)strip;
    luaG_runerror(L, "unable to dump given function");
}
