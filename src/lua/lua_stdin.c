// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.stdin's table (lua_stdin.h).

#include "lua/lua_stdin.h"

#include "lauxlib.h"

static const char lines_src[] =
    "local read = ...\n"
    "return function()\n"
    "  local buf, done = '', false\n"
    "  return function()\n"
    "    while true do\n"
    "      local i = buf:find('\\n', 1, true)\n"
    "      if i then local line = buf:sub(1, i - 1); buf = buf:sub(i + 1); return line end\n"
    "      if done then\n"
    "        if buf ~= '' then local line = buf; buf = ''; return line end\n"
    "        return nil\n"
    "      end\n"
    "      local s, err = read(4096)\n"
    "      if s then buf = buf .. s elseif err then error(err, 2) else done = true end\n"
    "    end\n"
    "  end\n"
    "end\n";

void lua_stdin_push(lua_State *L, lua_CFunction read) {
    lua_newtable(L);
    lua_pushcfunction(L, read);
    lua_setfield(L, -2, "read");
    if (luaL_loadbuffer(L, lines_src, sizeof(lines_src) - 1, "=sos.stdin") != LUA_OK) {
        lua_pop(L, 1);                          // the message: no lines() (can't happen)
        return;
    }
    lua_pushcfunction(L, read);
    if (lua_pcall(L, 1, 1, 0) == LUA_OK)
        lua_setfield(L, -2, "lines");
    else
        lua_pop(L, 1);
}
