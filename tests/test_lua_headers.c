// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/lua/lua_headers.c: sos.http's response headers as a Lua table, from core 0's
// "name:value\n" records. The last record without its newline ends the table (#518: it used to
// search for the colon over a length computed from a NULL newline).

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#include "lua/lua_headers.h"
#include "test.h"

static lua_State *L;

// The header `name` of the table on top, or NULL.
static const char *field(const char *name) {
    lua_getfield(L, -1, name);
    const char *v = lua_tostring(L, -1);
    lua_pop(L, 1);
    return v;
}

static bool is(const char *got, const char *want) {
    return got && !strcmp(got, want);
}

static int count(void) {
    int n = 0;
    lua_pushnil(L);
    while (lua_next(L, -2)) {
        lua_pop(L, 1);
        n++;
    }
    return n;
}

// The block given to lua_push_headers() is copied into a buffer of exactly its length, so a read
// past it is caught (ASan in the sanitizer build).
static void push(const char *text) {
    size_t len = strlen(text);
    char *buf = malloc(len ? len : 1);
    memcpy(buf, text, len);
    lua_push_headers(L, buf, len);
    free(buf);
}

static void whole_records(void) {
    push("content-type:text/plain\nset-cookie:a=1\nset-cookie:b=2\n");
    CHECK_EQ(count(), 2);
    CHECK(is(field("content-type"), "text/plain"));
    CHECK(is(field("set-cookie"), "a=1, b=2"));
    lua_pop(L, 1);
}

static void a_cut_last_line_stops(void) {
    push("content-type:text/plain\nx-cut:no newline");
    CHECK_EQ(count(), 1);
    CHECK(is(field("content-type"), "text/plain"));
    CHECK(field("x-cut") == NULL);
    lua_pop(L, 1);
    push("x-cut");                              // no colon and no newline at all
    CHECK_EQ(count(), 0);
    lua_pop(L, 1);
}

static void a_line_without_colon_stops(void) {
    push("a:1\nnot a header\nb:2\n");
    CHECK_EQ(count(), 1);
    CHECK(is(field("a"), "1"));
    lua_pop(L, 1);
}

static void empty(void) {
    push("");
    CHECK_EQ(count(), 0);
    lua_pop(L, 1);
}

TEST_MAIN(
    L = luaL_newstate();
    RUN(whole_records);
    RUN(a_cut_last_line_stops);
    RUN(a_line_without_colon_stops);
    RUN(empty);
    CHECK_EQ(lua_gettop(L), 0);
    lua_close(L);
)
