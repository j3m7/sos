// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for the stop checks in src/lua/lstrlib_sos.c (#483) and src/lua/lua_libtick.c (the
// table library): a pattern that backtracks for
// ever ends with "interrupted" once the tick says the script is being stopped, and a long match
// nobody stops is unaffected by the tick.

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#include "lua/lua_package.h"
#include "test.h"

static unsigned ticks;
static unsigned stop_after;             // 0: never stop

// lua_core1.c's, as the test sees it: count, and stop when told.
void sos_lua_match_tick(lua_State *L);
void sos_lua_match_tick(lua_State *L) {
    ticks++;
    if (stop_after && ticks >= stop_after)
        luaL_error(L, "interrupted");
}

static lua_State *L;

// Run `code` (returns a value); its result or error text into out.
static bool run(const char *code, char *out, size_t cap) {
    int r = luaL_dostring(L, code);
    const char *s = lua_tostring(L, -1);
    snprintf(out, cap, "%s", s ? s : (lua_isnil(L, -1) ? "nil" : "?"));
    lua_settop(L, 0);
    return r == LUA_OK;
}

TEST(a_backtracking_match_is_stopped) {
    char out[256];
    ticks = 0;
    stop_after = 50;                    // about 50 000 match steps in
    // 30 items (under MAXCCALLS) against a subject that never matches: 2^30-ish steps.
    CHECK(!run("return ('a'):rep(30):find(('a*'):rep(30) .. 'b')", out, sizeof(out)));
    CHECK(strstr(out, "interrupted") != NULL);
    CHECK_EQ(ticks, 50u);
    // The state is usable afterwards: the error unwound cleanly.
    stop_after = 0;
    CHECK(run("return ('abc'):find('b')", out, sizeof(out)));
    CHECK(!strcmp(out, "2"));
}

TEST(a_long_match_nobody_stops_is_unaffected) {
    char out[256];
    ticks = 0;
    stop_after = 0;
    // gsub over a long subject: thousands of match() steps, several ticks, the right answer.
    CHECK(run("local s = ('ab'):rep(20000) local r, n = s:gsub('a(b)', '%1') "
              "return #r .. ' ' .. n", out, sizeof(out)));
    CHECK(!strcmp(out, "20000 20000"));
    CHECK(ticks > 2);
}

TEST(a_plain_search_is_stopped) {
    char out[256];
    ticks = 0;
    stop_after = 3;
    // Every position compares half the subject before it fails.
    CHECK(!run("return ('a'):rep(200000):find(('a'):rep(100000) .. 'b', 1, true)", out, sizeof(out)));
    CHECK(strstr(out, "interrupted") != NULL);
    CHECK_EQ(ticks, 3u);
    ticks = stop_after = 0;
    CHECK(run("return ('ab'):rep(50000):find('ba' .. ('ab'):rep(3), 1, true)", out, sizeof(out)));
    CHECK(!strcmp(out, "nil"));
    CHECK(run("local s = ('ab'):rep(50000) .. 'c' return (s:find('abc', 1, true))", out, sizeof(out)));
    CHECK(!strcmp(out, "99999"));
    CHECK(ticks > 0);
}

// One step of the matcher that looks at a lot of text counts by the byte.
TEST(long_steps_of_a_match_are_stopped) {
    static const char *const finds[] = {
        "local s = ('a'):rep(200000) return s:find('[' .. ('b'):rep(200000) .. 'a]*')",
        "return ('('):rep(200000):find('%b()')",
        "return ('(' .. ('x'):rep(100000) .. ')' .. ('a'):rep(5000)):find('^(%b()).-%1b')",
        "return ('a'):rep(200000):find('%f[' .. ('b'):rep(200000) .. ']')",
        "return ('a'):rep(400000):find(('.'):rep(200000) .. 'b')",
        "return ('a'):rep(5000):gsub('(b-)', ('%1'):rep(100000))",
    };
    for (size_t i = 0; i < sizeof(finds) / sizeof(finds[0]); i++) {
        char out[256];
        ticks = 0;
        stop_after = 40;
        CHECK(!run(finds[i], out, sizeof(out)));
        CHECK(strstr(out, "interrupted") != NULL);
        CHECK_EQ(ticks, 40u);
    }
    // %b checks by what it scans, not by its steps: 100 steps here, 100 x 100 000 bytes.
    char out[256];
    ticks = stop_after = 0;
    CHECK(run("return ('('):rep(100000):sub(1, -1):find('%b()', 99901)", out, sizeof(out)));
    unsigned few = ticks;
    ticks = 0;
    CHECK(run("local s = ('('):rep(100) .. ('x'):rep(100000) return s:find('%b()')", out, sizeof(out)));
    CHECK(ticks > few + 100);
    CHECK(run("return (('x(a(b)c)y'):match('%b()')) .. ('aXbXc'):gsub('[%u_-]', '.') .. ('abab'):match('(ab)%1')",
              out, sizeof(out)));
    CHECK(!strcmp(out, "(a(b)c)a.b.cab"));
}

// Each of these would go on for hours: the length is what the script says, not what it holds.
TEST(the_table_library_s_loops_are_stopped) {
    static const char *const loops[] = {
        "table.move({}, 1, math.maxinteger - 1, 2)",
        "table.move({}, 1, 1 << 40, 1 << 41)",
        "table.insert(setmetatable({}, {__len = function() return 1 << 40 end}), 1, 1)",
        "table.remove(setmetatable({}, {__len = function() return 1 << 40 end}), 1)",
        "table.concat(setmetatable({}, {__index = function() return '' end}), '', 1, 1 << 40)",
        "local t = {} for i = 1, 200000 do t[i] = i * 7919 % 200003 end table.sort(t)",
    };
    for (size_t i = 0; i < sizeof(loops) / sizeof(loops[0]); i++) {
        char out[256];
        ticks = 0;
        stop_after = 20;
        CHECK(!run(loops[i], out, sizeof(out)));
        CHECK(strstr(out, "interrupted") != NULL);
        CHECK_EQ(ticks, 20u);
    }
    stop_after = 0;
}

TEST(require_is_stopped) {
    char out[256];
    ticks = 0;
    stop_after = 500;
    CHECK(!run("local t = {} for i = 1, 1000 do t[i] = rawlen end package.searchers = t "
               "require('x')", out, sizeof(out)));
    CHECK(strstr(out, "interrupted") != NULL);
    CHECK_EQ(ticks, 500u);
    stop_after = 0;
    CHECK(run("package.searchers = {function(n) return function() return n .. '!' end end} "
              "return (require('m'))", out, sizeof(out)));
    CHECK(!strcmp(out, "m!"));
}

TEST(the_table_library_nobody_stops_is_unaffected) {
    char out[256];
    ticks = stop_after = 0;
    CHECK(run("local t = {} for i = 1, 5000 do t[i] = i * 7919 % 5003 end table.sort(t) "
              "for i = 2, 5000 do assert(t[i - 1] < t[i]) end "
              "table.sort(t, function(a, b) return a > b end) "
              "for i = 2, 5000 do assert(t[i - 1] > t[i]) end "
              "local n = 0 for i = 1, 5000 do t[i] = i end "
              "table.insert(t, 1, 0) assert(#t == 5001 and t[1] == 0 and t[5001] == 5000) "
              "assert(table.remove(t, 1) == 0 and #t == 5000 and t[1] == 1 and t[5000] == 5000) "
              "table.move(t, 1, 5000, 2) assert(t[1] == 1 and t[2] == 1 and t[5001] == 5000) "
              "local u = table.move(t, 2, 5001, 1, {}) assert(#u == 5000 and u[5000] == 5000) "
              "assert(select('#', table.unpack(u, 1, 100)) == 100) "
              "return #table.concat(u, ',')", out, sizeof(out)));
    CHECK(!strcmp(out, "23892"));
    CHECK(ticks > 10);
}

TEST_MAIN(
    L = luaL_newstate();
    luaL_requiref(L, "_G", luaopen_base, 1);
    luaL_requiref(L, "string", luaopen_string, 1);
    luaL_requiref(L, "table", luaopen_table, 1);
    luaL_requiref(L, "math", luaopen_math, 1);
    luaL_requiref(L, "package", lua_package_open, 1);
    lua_pop(L, 5);
    RUN(a_backtracking_match_is_stopped);
    RUN(a_long_match_nobody_stops_is_unaffected);
    RUN(a_plain_search_is_stopped);
    RUN(long_steps_of_a_match_are_stopped);
    RUN(the_table_library_s_loops_are_stopped);
    RUN(require_is_stopped);
    RUN(the_table_library_nobody_stops_is_unaffected);
    lua_close(L);
)
