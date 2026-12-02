// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.stdin's table (lua_stdin.h).

#include "lua/lua_stdin.h"

#include <stdbool.h>
#include <string.h>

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

// sos.read (#698): whole(path) without an offset (the closure's upvalue); else up to n bytes
// from it, in chunks that carry the first one's identity, so the range is one file's.
static lua_read_chunk_fn read_chunk;

static bool int_arg(lua_State *L, int arg, lua_Integer lo, lua_Integer hi, lua_Integer *v) {
    int ok = 0;
    if (lua_type(L, arg) == LUA_TNUMBER)
        *v = lua_tointegerx(L, arg, &ok);       // a float with no fraction counts
    return ok && *v >= lo && *v <= hi;
}

static int read_range(lua_State *L) {
    if (lua_isnoneornil(L, 2)) {                // the whole file
        lua_settop(L, 1);
        lua_pushvalue(L, lua_upvalueindex(1));
        lua_insert(L, 1);
        lua_call(L, 1, LUA_MULTRET);
        return lua_gettop(L);
    }
    if (lua_type(L, 1) != LUA_TSTRING)
        return luaL_error(L, "bad argument #1 to 'read' (string expected, got %s)",
                          luaL_typename(L, 1));
    lua_Integer off, n = LUA_READ_RANGE_MAX;
    if (!int_arg(L, 2, 0, 0xffffffff, &off))
        return luaL_error(L, "bad argument #2 to 'read' (from 0 to 4294967295)");
    if (!lua_isnoneornil(L, 3) && !int_arg(L, 3, 0, LUA_READ_RANGE_MAX, &n))
        return luaL_error(L, "bad argument #3 to 'read' (from 0 to %d bytes)",
                          LUA_READ_RANGE_MAX);
    lua_settop(L, 1);                           // the path stays at 1 for chunk()
    luaL_Buffer b;
    char *dst = luaL_buffinitsize(L, &b, (size_t)n);
    size_t got = 0;
    uint32_t id = 0;
    for (;;) {                                  // one request even for n 0 (its failure shows)
        const char *data;
        size_t len;
        if (read_chunk(L, (uint32_t)(off + (lua_Integer)got), id, &data, &len, &id) < 0)
            return 2;                           // chunk() pushed nil and why
        size_t take = len < (size_t)n - got ? len : (size_t)n - got;
        memcpy(dst + got, data, take);
        got += take;
        if (got >= (size_t)n || len < LUA_READ_CHUNK || off + (lua_Integer)got > 0xffffffff)
            break;
    }
    luaL_pushresultsize(&b, got);
    return 1;
}

void lua_read_push(lua_State *L, lua_CFunction whole, lua_read_chunk_fn chunk) {
    read_chunk = chunk;
    lua_pushcfunction(L, whole);
    lua_pushcclosure(L, read_range, 1);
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
