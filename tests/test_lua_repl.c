// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/lua/lua_repl.c (a line at the Lua prompt) and src/lua/lua_guard.c (an error
// outside any protected call as a return). A real Lua state allocates through a counting
// allocator with a limit, as a script's does on the board (lua_mem.c); output is collected.

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#include "lua/lua_guard.h"
#include "lua/lua_repl.h"
#include "test.h"

static char out[4096];
static size_t out_len;

void sos_lua_write(const char *s, size_t len);   // lua_repl.c
void sos_lua_write(const char *s, size_t len) {
    if (len > sizeof(out) - 1 - out_len)
        len = sizeof(out) - 1 - out_len;
    memcpy(out + out_len, s, len);
    out_len += len;
    out[out_len] = '\0';
}

void sos_lua_match_tick(lua_State *L);   // lstrlib_sos.c
void sos_lua_match_tick(lua_State *L) {
    (void)L;
}

static void out_clear(void) {
    out_len = 0;
    out[0] = '\0';
}

static size_t used, limit;

static void *alloc(void *ud, void *p, size_t osize, size_t nsize) {
    (void)ud;
    size_t old = p ? osize : 0;
    if (nsize == 0) {
        free(p);
        used -= old;
        return NULL;
    }
    if (used - old + nsize > limit)
        return NULL;
    void *q = realloc(p, nsize);
    if (q)
        used = used - old + nsize;
    return q;
}

static int l_print(lua_State *L) {
    int n = lua_gettop(L);
    for (int i = 1; i <= n; i++) {
        size_t len;
        const char *s = luaL_tolstring(L, i, &len);
        if (i > 1)
            sos_lua_write("\t", 1);
        sos_lua_write(s, len);
        lua_pop(L, 1);
    }
    sos_lua_write("\n", 1);
    return 0;
}

static int traceback(lua_State *L) {
    const char *msg = lua_tostring(L, 1);
    luaL_traceback(L, L, msg ? msg : "(error object is not a string)", 1);
    return 1;
}

static bool stopping;
static bool is_stopping(void) { return stopping; }

// A prompt session's state: the libraries, 1 = message handler, 2 = no unfinished statement.
static lua_State *session(size_t cap) {
    used = 0;
    limit = cap;
    stopping = false;
    lua_State *L = lua_newstate(alloc, NULL, 0);
    CHECK(L != NULL);
    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1);
    luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1);
    lua_settop(L, 0);
    lua_register(L, "print", l_print);             // the base library's writes to stdout here
    lua_pushcfunction(L, traceback);
    lua_pushnil(L);
    out_clear();
    return L;
}

static bool line(lua_State *L, const char *text) {
    bool more = lua_repl_line(L, text, l_print, is_stopping);
    CHECK_EQ(lua_gettop(L), 2);
    return more;
}

TEST(an_expression_prints_its_values) {
    lua_State *L = session(1 << 20);
    CHECK(!line(L, "1 + 1, 'x'"));
    CHECK(!strcmp(out, "2\tx\n"));
    lua_close(L);
}

TEST(a_statement_goes_on_over_lines) {
    lua_State *L = session(1 << 20);
    CHECK(line(L, "for i = 1, 2 do"));
    CHECK(line(L, "print(i)"));
    CHECK(!line(L, "end"));
    CHECK(!strcmp(out, "1\n2\n"));
    CHECK(lua_isnil(L, 2));
    lua_close(L);
}

TEST(errors_are_printed_and_the_session_goes_on) {
    lua_State *L = session(1 << 20);
    CHECK(!line(L, "error('boom')"));
    CHECK(strstr(out, "boom") != NULL);
    out_clear();
    CHECK(!line(L, "x = = 1"));
    CHECK(strstr(out, "unexpected symbol") != NULL);
    out_clear();
    stopping = true;                                // a line being stopped: not printed
    CHECK(!line(L, "error('quiet')"));
    CHECK_EQ(out_len, 0);
    stopping = false;
    CHECK(!line(L, "7"));
    CHECK(!strcmp(out, "7\n"));
    lua_close(L);
}

// Memory filled by a global that stays: the next line's own text can't be allocated. It says so,
// and once the memory is given back the session works again.
TEST(a_line_with_no_memory_for_its_text_says_so) {
    lua_State *L = session(128 * 1024);
    CHECK(!line(L, "function f() while true do b = {b} end end"));
    CHECK(!line(L, "f()"));
    CHECK(strstr(out, "not enough memory") != NULL);
    const char *lines[] = {"x", "local a = 'a much longer line than the first one'", "for i = 1, 2 do"};
    for (unsigned i = 0; i < 3; i++) {
        out_clear();
        CHECK(!line(L, lines[i]));
        CHECK(strstr(out, "not enough memory") != NULL);
        CHECK(lua_isnil(L, 2));                     // nothing left unfinished
    }
    limit = 1 << 20;                                // give it room: the same state goes on
    out_clear();
    CHECK(!line(L, "b = nil"));
    CHECK(!line(L, "collectgarbage()"));
    CHECK(!line(L, "6 * 7"));
    CHECK(strstr(out, "42") != NULL);
    lua_close(L);
}

// An unfinished statement when memory runs out: dropped, not kept half-joined.
TEST(an_unfinished_statement_is_dropped_when_memory_runs_out) {
    lua_State *L = session(128 * 1024);
    CHECK(!line(L, "function f() while true do b = {b} end end"));
    CHECK(!line(L, "f()"));
    limit = used + 16 * 1024;                       // room for a short line, then none
    CHECK(line(L, "if true then"));
    lua_gc(L, LUA_GCCOLLECT);
    limit = used;                                   // not a byte more
    out_clear();
    CHECK(!line(L, "print('a line long enough to need a new string for the two joined')"));
    CHECK(strstr(out, "not enough memory") != NULL);
    CHECK(lua_isnil(L, 2));
    lua_close(L);
}

static void fill_unprotected(lua_State *L, void *ud) {
    (void)ud;
    lua_newtable(L);
    for (int i = 1;; i++) {                         // ends in the panic
        lua_pushfstring(L, "%d: a string that takes some room", i);
        lua_rawseti(L, -2, i);
    }
}

static void quiet(lua_State *L, void *ud) {
    *(int *)ud = lua_gettop(L);
}

static int some_panic(lua_State *L) {
    (void)L;
    return 0;
}

TEST(an_error_outside_any_protected_call_ends_the_run) {
    used = 0;
    limit = 64 * 1024;
    lua_State *L = lua_newstate(alloc, NULL, 0);
    CHECK(L != NULL);
    lua_atpanic(L, some_panic);
    char msg[64];
    CHECK(!lua_guard_run(L, fill_unprotected, NULL, msg, sizeof(msg)));
    CHECK(!strcmp(msg, "not enough memory"));
    CHECK(lua_atpanic(L, some_panic) == some_panic);    // the earlier panic function is back
    int top = -1;
    CHECK(lua_guard_run(L, quiet, &top, msg, sizeof(msg)));  // and the state is usable again
    CHECK_EQ(msg[0], '\0');
    lua_close(L);
    CHECK_EQ(used, 0);                              // everything given back
}

static void raise_number(lua_State *L, void *ud) {
    (void)ud;
    lua_pushinteger(L, 42);
    lua_error(L);
}

static void raise_long(lua_State *L, void *ud) {
    (void)ud;
    lua_pushstring(L, "0123456789abcdefghij");
    lua_error(L);
}

TEST(the_message_is_copied_cut_or_replaced) {
    used = 0;
    limit = 1 << 20;
    lua_State *L = lua_newstate(alloc, NULL, 0);
    char msg[8];
    CHECK(!lua_guard_run(L, raise_long, NULL, msg, sizeof(msg)));
    CHECK(!strcmp(msg, "0123456"));
    char big[64];
    CHECK(!lua_guard_run(L, raise_number, NULL, big, sizeof(big)));
    CHECK(!strcmp(big, "error (not a string)"));
    lua_close(L);
}

TEST_MAIN(
    RUN(an_expression_prints_its_values);
    RUN(a_statement_goes_on_over_lines);
    RUN(errors_are_printed_and_the_session_goes_on);
    RUN(a_line_with_no_memory_for_its_text_says_so);
    RUN(an_unfinished_statement_is_dropped_when_memory_runs_out);
    RUN(an_error_outside_any_protected_call_ends_the_run);
    RUN(the_message_is_copied_cut_or_replaced);
)
