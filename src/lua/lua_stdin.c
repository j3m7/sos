// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.stdin's table (lua_stdin.h).

#include "lua/lua_stdin.h"

#include <stdbool.h>
#include <string.h>

#include "lauxlib.h"

#include "core/core1_statics.h"

// `at` is where the next line starts in buf: what is before it is cut off once for each piece read,
// not at every line, which would copy the rest of the piece each time.
static const char lines_src[] =
    "local read = ...\n"
    "return function()\n"
    "  local buf, at, done = '', 1, false\n"
    "  return function()\n"
    "    while true do\n"
    "      local i = buf:find('\\n', at, true)\n"
    "      if i then local line = buf:sub(at, i - 1); at = i + 1; return line end\n"
    "      if at > 1 then buf, at = buf:sub(at), 1 end\n"
    "      if done then\n"
    "        if buf ~= '' then local line = buf; buf = ''; return line end\n"
    "        return nil\n"
    "      end\n"
    "      local s, err = read(4096)\n"
    "      if s then buf = buf .. s elseif err then error(err, 2) else done = true end\n"
    "    end\n"
    "  end\n"
    "end\n";

// sos.lines(path) (#698): the same line rules over chunk(path, offset, id, stamp) (lua_stdin.h).
// Each chunk's mark goes with the next, so a file replaced, cut or rewritten in place between
// chunks raises instead of splicing; a line over LUA_LINE_CAP bytes raises instead of growing.
static const char file_lines_src[] =
    "local chunk, cap = ...\n"
    "return function(path)\n"
    "  if type(path) ~= 'string' then\n"
    "    error(\"bad argument #1 to 'lines' (string expected, got \" .. type(path) .. ')', 2)\n"
    "  end\n"
    "  local buf, at, off, id, stamp, done = '', 1, 0, 0, 0, false\n"
    "  return function()\n"
    "    while true do\n"
    "      local i = buf:find('\\n', at, true)\n"
    "      if i then local line = buf:sub(at, i - 1); at = i + 1; return line end\n"
    "      if at > 1 then buf, at = buf:sub(at), 1 end\n"
    "      if done then\n"
    "        if buf ~= '' then local line = buf; buf = ''; return line end\n"
    "        return nil\n"
    "      end\n"
    "      if #buf > cap then error(path .. ': a line longer than ' .. cap .. ' bytes', 2) end\n"
    "      local s, nid, nstamp = chunk(path, off, id, stamp)\n"
    "      if not s then error(path .. ': ' .. nid, 2) end\n"
    "      if s == '' then done = true\n"
    "      else buf = buf .. s; off = off + #s; id, stamp = nid, nstamp end\n"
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
// from it, in chunks that each carry the previous one's mark, so the range is one file's.
CORE1_STATIC_LUA static lua_read_chunk_fn read_chunk;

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
        return luaL_typeerror(L, 1, "string");
    lua_Integer off = 0, n = LUA_READ_RANGE_MAX;
    if (!int_arg(L, 2, 0, 0xffffffff, &off))
        return luaL_argerror(L, 2, "from 0 to 4294967295");
    if (!lua_isnoneornil(L, 3) && !int_arg(L, 3, 0, LUA_READ_RANGE_MAX, &n))
        return luaL_argerror(L, 3, lua_pushfstring(L, "from 0 to %d bytes", LUA_READ_RANGE_MAX));
    lua_settop(L, 1);                           // the path stays at 1 for chunk()
    luaL_Buffer b;
    char *dst = luaL_buffinitsize(L, &b, (size_t)n);
    size_t got = 0;
    script_file_mark_t mark = {.mode = SCRIPT_MARK_FRESH};     // the first chunk's: a new reading
    for (;;) {                                  // one request even for n 0 (its failure shows)
        const char *data;
        size_t len;
        if (read_chunk(L, (uint32_t)(off + (lua_Integer)got), &mark, &data, &len) < 0)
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

void lua_mark_push(lua_State *L, const script_file_mark_t *mark) {
    lua_pushinteger(L, (lua_Integer)((uint64_t)mark->gen << 32 | mark->ino));
    lua_pushinteger(L, (lua_Integer)((uint64_t)mark->mtime << 32 | mark->size));
}

script_file_mark_t lua_mark_check(lua_State *L, int arg) {
    uint64_t id = (uint64_t)luaL_checkinteger(L, arg);
    uint64_t stamp = (uint64_t)luaL_optinteger(L, arg + 1, 0);
    return (script_file_mark_t){(uint32_t)id, (uint32_t)(id >> 32), (uint32_t)stamp,
                             (uint32_t)(stamp >> 32), 0, 0};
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
