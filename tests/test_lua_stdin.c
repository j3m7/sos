// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/lua/lua_stdin.c: sos.stdin's table, read() passed through and lines() over
// it, with a real Lua state and a fake read that hands out chunks (lines split across them, a
// "\r\n", a last line without "\n") and can fail partway.

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#include "lua/lua_stdin.h"
#include "test.h"

static const char *const *chunks;   // what read() hands out, one per call; NULL ends
static int next_chunk;
static bool fail_at_end;            // the end is a failure (nil, "input failed")

static int fake_read(lua_State *L) {
    lua_Integer n = luaL_optinteger(L, 1, 4096);
    CHECK(n >= 1 && n <= 4096);
    const char *c = chunks[next_chunk];
    if (!c) {
        lua_pushnil(L);
        if (!fail_at_end)
            return 1;
        lua_pushstring(L, "input failed");
        return 2;
    }
    next_chunk++;
    lua_pushstring(L, c);
    return 1;
}

// An allocator that adds up all that was ever allocated: what is copied shows.
static size_t heap_taken;

static void *count_alloc(void *ud, void *p, size_t osize, size_t nsize) {
    (void)ud;
    (void)osize;
    if (!nsize) {
        free(p);
        return NULL;
    }
    heap_taken += nsize;
    return realloc(p, nsize);
}

// same(s): is it `whole`?
static const char *whole;

static int same(lua_State *L) {
    lua_pushboolean(L, !strcmp(luaL_checkstring(L, 1), whole));
    return 1;
}

// Run `code` with sos.stdin set up over `in`; the result is the global `out` as a string (or the
// error message when it raised one, with *raised set).
static char result[512];
static const char *run(const char *code, const char *const *in, bool fails, bool *raised) {
    chunks = in;
    next_chunk = 0;
    fail_at_end = fails;
    heap_taken = 0;
    lua_State *L = lua_newstate(count_alloc, NULL, 0);
    lua_register(L, "same", same);
    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1);
    luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1);
    lua_pop(L, 3);
    lua_newtable(L);
    lua_stdin_push(L, fake_read);
    lua_setfield(L, -2, "stdin");
    lua_setglobal(L, "sos");
    int r = luaL_dostring(L, code);
    *raised = r != LUA_OK;
    if (*raised)
        snprintf(result, sizeof(result), "%s", lua_tostring(L, -1));
    else {
        lua_getglobal(L, "out");
        snprintf(result, sizeof(result), "%s", lua_tostring(L, -1) ? lua_tostring(L, -1) : "(nil)");
    }
    lua_close(L);
    return result;
}

static const char *const lines_code =
    "local t = {} for l in sos.stdin.lines() do t[#t + 1] = '[' .. l .. ']' end "
    "out = table.concat(t)";

TEST(lines_join_chunks_and_keep_the_last_line) {
    static const char *const in[] = {"ab", "c\nde", "f\n\ng\r\n", "last", NULL};
    bool raised;
    CHECK(!strcmp(run(lines_code, in, false, &raised), "[abc][def][][g\r][last]"));
    CHECK(!raised);
    static const char *const none[] = {NULL};
    CHECK(!strcmp(run("out = tostring(sos.stdin.lines()())", none, false, &raised), "nil"));
}

TEST(read_passes_through_and_ends_with_nil) {
    static const char *const in[] = {"xyz", NULL};
    bool raised;
    CHECK(!strcmp(run("local a = sos.stdin.read(10) local b = sos.stdin.read() "
                      "out = a .. tostring(b)", in, false, &raised), "xyznil"));
    static const char *const empty[] = {NULL};
    CHECK(!strcmp(run("local s, e = sos.stdin.read() out = tostring(s) .. ',' .. tostring(e)",
                      empty, true, &raised), "nil,input failed"));
}

// A failed input raises from lines(): the loop doesn't end as if the data were complete.
TEST(lines_raise_when_the_input_failed) {
    static const char *const in[] = {"one\ntw", NULL};
    bool raised;
    const char *r = run(lines_code, in, true, &raised);
    CHECK(raised);
    CHECK(strstr(r, "input failed") != NULL);
}

// Lines of 0 to 300 bytes, 80 KB of them, the last without its "\n". Each comes back whole from pieces of
// up to 1000 bytes.
TEST(lines_of_every_length_come_back_whole) {
    static char text[20 * 4096 + 1];
    size_t at = 0;
    for (unsigned n = 0; at < sizeof(text) - 1; n++) {
        for (unsigned k = 0; k < n * 37 % 301 && at < sizeof(text) - 1; k++)
            text[at++] = (char)('a' + (n + k) % 26);
        if (at < sizeof(text) - 1)
            text[at++] = '\n';
    }
    text[at - 1] = 'z';
    static char piece[256][1024];
    static const char *in[257];
    size_t off = 0;
    int pieces = 0;
    for (; off < at; pieces++) {
        CHECK(pieces < 256);
        size_t n = (size_t)(pieces * 211 % 1000 + 1);
        if (n > at - off)
            n = at - off;
        memcpy(piece[pieces], text + off, n);
        piece[pieces][n] = '\0';
        in[pieces] = piece[pieces];
        off += n;
    }
    in[pieces] = NULL;
    whole = text;
    bool raised;
    const char *r = run("local b = {} for l in sos.stdin.lines() do b[#b + 1] = l end "
                        "out = tostring(same(table.concat(b, '\\n')))", in, false, &raised);
    CHECK(!raised);
    CHECK(!strcmp(r, "true"));
}

// Going through the input copies each byte a few times, not the rest of its piece at every line.
TEST(lines_copy_no_more_than_they_give) {
    static char piece[4096 + 1];
    memset(piece, 'x', 4096);
    for (int i = 63; i < 4096; i += 64)
        piece[i] = '\n';
    static const char *in[257];
    for (int i = 0; i < 256; i++)
        in[i] = piece;
    bool raised;
    const char *r = run("local n = 0 for l in sos.stdin.lines() do n = n + 1 end out = n", in, false, &raised);
    CHECK(!raised);
    CHECK(!strcmp(r, "16384"));
    CHECK(heap_taken < 8u << 20);               // 1 MB went through; 35 with a copy at every line
}

TEST_MAIN(
    RUN(lines_of_every_length_come_back_whole);
    RUN(lines_copy_no_more_than_they_give);
    RUN(lines_join_chunks_and_keep_the_last_line);
    RUN(read_passes_through_and_ends_with_nil);
    RUN(lines_raise_when_the_input_failed);
)
