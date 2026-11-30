// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/lua/lua_sandbox.c (#476): after lua_sandbox_text_only(), `load` refuses
// bytecode however it's offered (a string, a reader function, any mode) and string.dump is gone,
// while text still loads, with or without an env. The bytecode is real: dumped with Lua's own
// string.dump before the restriction.

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#include "lua/lua_sandbox.h"
#include "test.h"

// Run `code` in a state as core 1 sets one up (base and string, then the restriction), with the
// global `bc` holding a real binary chunk. The result is the global `out` as a string, or the
// error message when the code raised one.
static char result[512];
static const char *run(const char *code) {
    lua_State *L = luaL_newstate();
    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1);
    lua_pop(L, 2);
    CHECK(luaL_dostring(L, "bc = string.dump(function() return 42 end)") == LUA_OK);
    lua_sandbox_text_only(L);
    if (luaL_dostring(L, code) != LUA_OK)
        snprintf(result, sizeof(result), "raised: %s", lua_tostring(L, -1));
    else {
        lua_getglobal(L, "out");
        const char *out = lua_tostring(L, -1);
        snprintf(result, sizeof(result), "%s", out ? out : "(nil)");
    }
    lua_close(L);
    return result;
}

// out = "<first result>|<second result>" of load(...) with the given arguments.
#define LOAD(args) "local f, e = load(" args ") out = tostring(f) .. '|' .. tostring(e)"

TEST(binary_chunks_are_refused) {
    // The test's own premise: bc is a binary chunk.
    CHECK(!strcmp(run("out = bc:sub(1, 4) == '\\27Lua' and 'ok' or 'no'"), "ok"));
    CHECK(!strcmp(run(LOAD("bc")), "nil|attempt to load a binary chunk (mode is 't')"));
    CHECK(!strcmp(run(LOAD("bc, 'x', nil")), "nil|attempt to load a binary chunk (mode is 't')"));
    CHECK(!strcmp(run(LOAD("bc, 'x', 't'")), "nil|attempt to load a binary chunk (mode is 't')"));
    CHECK(!strcmp(run(LOAD("bc, 'x', 't', {}")),
                  "nil|attempt to load a binary chunk (mode is 't')"));
    // From a reader function, in pieces.
    CHECK(!strcmp(run("local i = 0 local f, e = load(function() i = i + 1 "
                      "return i == 1 and bc:sub(1, 3) or i == 2 and bc:sub(4) or nil end) "
                      "out = tostring(f) .. '|' .. tostring(e)"),
                  "nil|attempt to load a binary chunk (mode is 't')"));
}

TEST(modes_other_than_text_are_refused) {
    CHECK(!strcmp(run(LOAD("'\\27Lua', nil, 'b'")),
                  "nil|only text chunks can be loaded (mode is 'b')"));
    CHECK(!strcmp(run(LOAD("bc, nil, 'bt'")), "nil|only text chunks can be loaded (mode is 'bt')"));
    CHECK(!strcmp(run(LOAD("'return 1', nil, 'b'")),
                  "nil|only text chunks can be loaded (mode is 'b')"));
    CHECK(!strcmp(run(LOAD("bc, nil, ''")), "nil|only text chunks can be loaded (mode is '')"));
}

TEST(string_dump_is_gone) {
    CHECK(!strcmp(run("out = tostring(string.dump) .. ',' .. tostring(('').dump)"), "nil,nil"));
    CHECK(!strncmp(run("out = string.dump(print)"), "raised: ", 8));
}

TEST(text_still_loads) {
    CHECK(!strcmp(run("out = load('return 1 + 1')()"), "2"));
    CHECK(!strcmp(run("out = load('return 3', 'c', nil)()"), "3"));
    CHECK(!strcmp(run("out = load('return 4', 'c', 't')()"), "4"));
    CHECK(!strcmp(run("out = load('return x', 'c', 't', {x = 5})()"), "5"));
    CHECK(!strcmp(run("x = 6 out = load('return x')()"), "6"));          // no env: the globals
    CHECK(!strcmp(run("local p = {'return ', '7'} local i = 0 "
                      "out = load(function() i = i + 1 return p[i] end)()"), "7"));
    // A syntax error is still nil and Lua's message, with the chunk name.
    CHECK(!strcmp(run(LOAD("'(', '=chunk'")), "nil|chunk:1: unexpected symbol near <eof>"));
}

TEST_MAIN(
    RUN(binary_chunks_are_refused);
    RUN(modes_other_than_text_are_refused);
    RUN(string_dump_is_gone);
    RUN(text_still_loads);
)
