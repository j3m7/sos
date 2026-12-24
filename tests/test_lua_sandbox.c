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

// What a script written for Lua 5.4 meets in 5.5 (docs/lua.md, "The language").
TEST(the_language_is_lua_5_5) {
    CHECK(!strcmp(run("out = _VERSION"), "Lua 5.5"));
    // A for loop's control variable can't be assigned.
    CHECK(!strcmp(run(LOAD("'for i = 1, 2 do i = 3 end', '=c'")),
                  "nil|c:1: attempt to assign to const variable 'i'"));
    // `global` declares globals, and is still an ordinary name where a script used it as one.
    CHECK(!strcmp(run("out = load('global x; x = 8 return x')()"), "8"));
    CHECK(!strcmp(run("out = load('local global = 9 return global')()"), "9"));
    // Floats are written with the digits it takes to read them back.
    CHECK(!strcmp(run("out = tostring(0.1 + 0.2) .. ' ' .. tostring(2^53) .. ' ' .. tostring(0.5)"),
                  "0.30000000000000004 9007199254740992.0 0.5"));
    // error(nil) arrives as a message, not as nil.
    CHECK(!strcmp(run("local ok, e = pcall(error, nil) out = tostring(e)"), "<no error object>"));
    // pairs gives a fourth value, the to-be-closed one.
    CHECK(!strcmp(run("out = tostring(select('#', pairs({})))"), "4"));
    // The collector's tuning is "param"; the 5.4 names are gone.
    CHECK(!strcmp(run("out = type(collectgarbage('param', 'pause'))"), "number"));
    CHECK(!strcmp(run("out = tostring(pcall(collectgarbage, 'setpause', 200))"), "false"));
}

// lua_core1.c's stop check, as the test sees it.
static unsigned ticks, stop_after;
void sos_lua_match_tick(lua_State *L);
void sos_lua_match_tick(lua_State *L) {
    if (++ticks >= stop_after && stop_after)
        luaL_error(L, "interrupted");
}

TEST(a_reader_in_c_is_stopped) {
    ticks = 0;
    stop_after = 100;
    // A reader that always has another piece: load() reads on for as long as it is let.
    CHECK(strstr(run("local f, e = load(collectgarbage) out = tostring(f) .. '|' .. tostring(e)"),
                 "interrupted") != NULL);
    CHECK_EQ(ticks, 100u);
    stop_after = 0;
    // One that ends, or gives something else, does as before.
    CHECK(!strcmp(run("local f, e = load(string.char) out = tostring(f) ~= 'nil' and 'ok'"), "ok"));
    CHECK(strstr(run("local f, e = load(math and rawlen or type) out = tostring(e)"), "expected") != NULL);
}

static unsigned hooked;
static void counting(lua_State *L, lua_Debug *ar) {
    (void)L;
    (void)ar;
    hooked++;
}
static void failing(lua_State *L, lua_Debug *ar) {
    (void)ar;
    lua_sethook(L, counting, LUA_MASKCOUNT, 1);
    luaL_error(L, "interrupted");
}

// A coroutine ended by an error from a hook, then closed: its __close code runs with hooks.
TEST(hooks_run_while_a_failed_coroutine_is_closed) {
    lua_State *L = luaL_newstate();
    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);
    lua_pop(L, 1);
    lua_State *co = lua_newthread(L);
    CHECK(luaL_loadstring(co, "local x <close> = setmetatable({}, {__close = function() "
                              "for i = 1, 100 do n = i end end}) while true do end") == LUA_OK);
    lua_sethook(co, failing, LUA_MASKCOUNT, 50);
    int n;
    CHECK(lua_resume(co, L, 0, &n) == LUA_ERRRUN);
    hooked = 0;
    lua_sandbox_hooks_on(co);
    CHECK(lua_closethread(co, L) == LUA_ERRRUN);        // the coroutine's own error
    CHECK(hooked > 100);
    lua_getglobal(L, "n");
    CHECK_EQ((int)lua_tointeger(L, -1), 100);
    lua_close(L);
}

// SOS's objects are userdata: a script doesn't get their metatables. Tables and strings as in Lua.
TEST(userdata_keep_their_metatables) {
    lua_State *L = luaL_newstate();
    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1);
    lua_pop(L, 2);
    lua_sandbox_metatables(L);
    lua_newuserdatauv(L, 8, 0);
    luaL_newmetatable(L, "an object");
    lua_setmetatable(L, -2);
    lua_setglobal(L, "object");
    lua_newuserdatauv(L, 8, 0);
    lua_setglobal(L, "bare");
    int r = luaL_dostring(L,
        "assert(getmetatable(object) == false and getmetatable(bare) == nil) "
        "local mt = {} assert(getmetatable(setmetatable({}, mt)) == mt and getmetatable({}) == nil) "
        "assert(getmetatable(setmetatable({}, {__metatable = 'locked'})) == 'locked') "
        "assert(getmetatable('').__index == string and getmetatable(1) == nil) "
        "local ok, e = pcall(getmetatable) assert(not ok and e:find('value expected'))");
    if (r != LUA_OK)
        printf("%s\n", lua_tostring(L, -1));
    CHECK(r == LUA_OK);
    lua_close(L);
}

TEST_MAIN(
    RUN(the_language_is_lua_5_5);
    RUN(binary_chunks_are_refused);
    RUN(modes_other_than_text_are_refused);
    RUN(string_dump_is_gone);
    RUN(text_still_loads);
    RUN(userdata_keep_their_metatables);
    RUN(a_reader_in_c_is_stopped);
    RUN(hooks_run_while_a_failed_coroutine_is_closed);
)
