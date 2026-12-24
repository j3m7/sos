// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for sos.health()'s paging (src/script/script_health_table.c, #1120): a full registry with
// the longest texts is more than one SCRIPT_REQ_DATA page, so core 0 writes it in pages that core 1
// joins. Here with the real writer (lua_info.c) and real Lua tables, as core 1 reads them.

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "lauxlib.h"
#include "lualib.h"
#include "core/health.h"
#include "core/log.h"
#include "script/script_bridge.h"
#include "script/script_health_table.h"
#include "lua/lua_info.h"
#include "test.h"

void log_msg(int priority, const char *fmt, ...) { (void)priority; (void)fmt; }

static uint64_t fake_clock(void) { return 5000000; }

static health_step_t step(void **s, bool c, health_result_t *o) {
    (void)s; (void)c;
    o->status = HEALTH_PASS;
    snprintf(o->text, sizeof(o->text), "ok");
    return HEALTH_DONE;
}

static char names[HEALTH_MAX][24];
static health_check_t table[HEALTH_MAX];
static uint8_t page[SCRIPT_REQ_DATA];

// HEALTH_MAX checks with long names, every one run with a text of the longest length.
static void setup(void) {
    for (unsigned i = 0; i < HEALTH_MAX; i++) {
        snprintf(names[i], sizeof(names[i]), "check-%02u-longname", i);
        table[i] = (health_check_t){names[i], HEALTH_BACKGROUND, 60, 0, 0, step};
    }
    health_init(table, HEALTH_MAX, fake_clock);
    char text[HEALTH_TEXT_MAX];
    memset(text, 'x', sizeof(text) - 1);
    text[sizeof(text) - 1] = '\0';
    for (unsigned i = 0; i < HEALTH_MAX; i++)
        health_inject(names[i], HEALTH_WARN, text);
}

// Write the page from `from` and push it as a Lua table; false if it didn't fit or isn't well formed.
static bool push_page(lua_State *L, unsigned from) {
    script_info_t w;
    script_info_begin(&w, page, sizeof(page));
    script_health_table(&w, from);
    size_t len = script_info_end(&w);
    return len && lua_info_push(L, page, len);
}

static lua_Integer field_int(lua_State *L, int t, const char *name) {
    lua_getfield(L, t, name);
    lua_Integer v = lua_tointeger(L, -1);
    lua_pop(L, 1);
    return v;
}

TEST(full_registry_takes_pages_and_joins_whole) {
    setup();
    lua_State *L = luaL_newstate();
    unsigned seen = 0, pages = 0, from = 0;
    bool more = true;
    while (more && pages < HEALTH_MAX) {
        CHECK(push_page(L, from));
        int t = lua_gettop(L);
        lua_getfield(L, t, "checks");
        lua_Integer k = (lua_Integer)lua_rawlen(L, -1);
        CHECK(k > 0);                                   // a page always holds a check
        for (lua_Integer i = 1; i <= k; i++) {          // in order, none skipped or repeated
            lua_rawgeti(L, -1, i);
            lua_getfield(L, -1, "name");
            CHECK(!strcmp(lua_tostring(L, -1), names[seen]));
            lua_getfield(L, -2, "text");
            CHECK_EQ(lua_rawlen(L, -1), HEALTH_TEXT_MAX - 1);
            lua_pop(L, 3);
            seen++;
        }
        lua_pop(L, 1);
        CHECK_EQ(field_int(L, t, "next"), seen);
        lua_getfield(L, t, "more");
        more = lua_toboolean(L, -1);
        lua_settop(L, 0);
        from = seen;
        pages++;
    }
    CHECK(!more);
    CHECK_EQ(seen, HEALTH_MAX);
    CHECK(pages > 1);                                   // the case the paging is for
    lua_close(L);
}

TEST(small_registry_is_one_page) {
    setup();
    health_init(table, 3, fake_clock);
    lua_State *L = luaL_newstate();
    CHECK(push_page(L, 0));
    lua_getfield(L, 1, "checks");
    CHECK_EQ(lua_rawlen(L, -1), 3);
    lua_getfield(L, 1, "more");
    CHECK(!lua_toboolean(L, -1));
    CHECK_EQ(field_int(L, 1, "next"), 3);
    lua_close(L);
}

TEST_MAIN(RUN(full_registry_takes_pages_and_joins_whole); RUN(small_registry_is_one_page);)
