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

// sos.lines(path) (#698): the same line rules over chunk(path, offset, id) (lua_stdin.h). The
// identity of the first chunk goes with every later one, so a file replaced or cut between
// chunks raises instead of splicing; a line over LUA_LINE_CAP bytes raises instead of growing.
static const char file_lines_src[] =
    "local chunk, cap = ...\n"
    "return function(path)\n"
    "  if type(path) ~= 'string' then\n"
    "    error(\"bad argument #1 to 'lines' (string expected, got \" .. type(path) .. ')', 2)\n"
    "  end\n"
    "  local buf, off, id, done = '', 0, 0, false\n"
    "  return function()\n"
    "    while true do\n"
    "      local i = buf:find('\\n', 1, true)\n"
    "      if i then local line = buf:sub(1, i - 1); buf = buf:sub(i + 1); return line end\n"
    "      if done then\n"
    "        if buf ~= '' then local line = buf; buf = ''; return line end\n"
    "        return nil\n"
    "      end\n"
    "      if #buf > cap then error(path .. ': a line longer than ' .. cap .. ' bytes', 2) end\n"
    "      local s, nid = chunk(path, off, id)\n"
    "      if not s then error(path .. ': ' .. nid, 2) end\n"
    "      if s == '' then done = true else buf = buf .. s; off = off + #s; id = nid end\n"
    "    end\n"
    "  end\n"
    "end\n";

void lua_lines_push(lua_State *L, lua_CFunction chunk) {
    if (luaL_loadbuffer(L, file_lines_src, sizeof(file_lines_src) - 1, "=sos.lines") == LUA_OK) {
        lua_pushcfunction(L, chunk);
        lua_pushinteger(L, LUA_LINE_CAP);
        if (lua_pcall(L, 2, 1, 0) == LUA_OK)
            return;
    }
    lua_pop(L, 1);                              // the message (can't happen): no sos.lines
    lua_pushnil(L);
}

// sos.read (#698): whole(path) without an offset; else up to n bytes from it, in chunks that
// carry the first one's identity, so the range is one file's.
static const char read_src[] =
    "local whole, chunk, max = ...\n"
    "local function int(v) return type(v) == 'number' and v % 1 == 0 end\n"
    "return function(path, off, n)\n"
    "  if off == nil then return whole(path) end\n"
    "  if type(path) ~= 'string' then\n"
    "    error(\"bad argument #1 to 'read' (string expected, got \" .. type(path) .. ')', 2)\n"
    "  end\n"
    "  if not int(off) or off < 0 or off > 0xffffffff then\n"
    "    error(\"bad argument #2 to 'read' (from 0 to 4294967295)\", 2)\n"
    "  end\n"
    "  if n == nil then n = max end\n"
    "  if not int(n) or n < 0 or n > max then\n"
    "    error(\"bad argument #3 to 'read' (from 0 to \" .. max .. ' bytes)', 2)\n"
    "  end\n"
    "  local t, got, id = {}, 0, 0\n"
    "  repeat\n"
    "    local s, nid = chunk(path, off + got, id)\n"
    "    if not s then return nil, nid end\n"
    "    id = nid\n"
    "    local full = #s\n"
    "    if full > n - got then s = s:sub(1, n - got) end\n"
    "    t[#t + 1] = s\n"
    "    got = got + #s\n"
    "  until got >= n or full < 4096 or off + got > 0xffffffff\n"
    "  return table.concat(t)\n"
    "end\n";

void lua_read_push(lua_State *L, lua_CFunction whole, lua_CFunction chunk) {
    if (luaL_loadbuffer(L, read_src, sizeof(read_src) - 1, "=sos.read") == LUA_OK) {
        lua_pushcfunction(L, whole);
        lua_pushcfunction(L, chunk);
        lua_pushinteger(L, LUA_READ_RANGE_MAX);
        if (lua_pcall(L, 3, 1, 0) == LUA_OK)
            return;
    }
    lua_pop(L, 1);                              // the message (can't happen): the whole-file read
    lua_pushcfunction(L, whole);
}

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
