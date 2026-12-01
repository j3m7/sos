// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for the stop check in src/lua/lstrlib_sos.c (#483): a pattern that backtracks for
// ever ends with "interrupted" once the tick says the script is being stopped, and a long match
// nobody stops is unaffected by the tick.

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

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

TEST_MAIN(
    L = luaL_newstate();
    luaL_requiref(L, "_G", luaopen_base, 1);
    luaL_requiref(L, "string", luaopen_string, 1);
    lua_pop(L, 2);
    RUN(a_backtracking_match_is_stopped);
    RUN(a_long_match_nobody_stops_is_unaffected);
    lua_close(L);
)
