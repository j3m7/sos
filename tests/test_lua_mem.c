// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/lua/lua_mem.c (#710): a script's allocator keeps the heap's reserve free, and
// a script starts only with room for core 1's stack, its block and a state above the reserve.
// The heap is faked: heap_free() is `heap_size` less what HEAP_LUA holds, so a test sets how close
// to the reserve a script starts; a real Lua state allocates through lua_mem_alloc().

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#include "core/heap.h"
#include "core/heaptag.h"
#include "lua/lua_bridge.h"
#include "lua/lua_core1.h"
#include "lua/lua_mem.h"
#include "test.h"

static size_t heap_size;            // the fake heap: HEAP_LUA's blocks are all that's in it
static size_t least_free;           // the least heap_free() has answered since the test began

size_t heap_free(void) {
    size_t used = heap_tag_used(HEAP_LUA);
    size_t f = heap_size > used ? heap_size - used : 0;
    if (f < least_free)
        least_free = f;
    return f;
}

// The directory tables' pressure flag (files/dirtable.c in the firmware; weak in heaptag.c).
void dirtable_pressure(void);
static unsigned pressured;
void dirtable_pressure(void) {
    pressured++;
}

// One block: the largest free one is all that's free (core/heap.c's on the board).
size_t heap_largest_free(void) {
    return heap_free();
}

// The directory tables giving their memory back for an admission (heap_reclaim()): the fake heap
// grows by `reclaimable`.
void dirtable_reclaim(void);
static size_t reclaimable;
static unsigned reclaims;
void dirtable_reclaim(void) {
    reclaims++;
    heap_size += reclaimable;
    reclaimable = 0;
}

static void fake_heap(size_t size) {
    heap_size = size;
    least_free = (size_t)-1;
}

TEST(growth_past_the_reserve_is_refused_shrinking_is_not) {
    lua_mem_t m;
    lua_mem_begin(&m, 128 * 1024, false);
    fake_heap(HEAP_RESERVE + 10000);
    char *a = lua_mem_alloc(&m, NULL, 0, 8000);
    CHECK(a != NULL);
    CHECK_EQ(m.used, 8000);
    // 4,000 more would leave less than the reserve: refused, nothing changes.
    CHECK(lua_mem_alloc(&m, NULL, 0, 4000) == NULL);
    CHECK_EQ(m.used, 8000);
    CHECK(lua_mem_alloc(&m, a, 8000, 12000) == NULL);   // growing a block in place, likewise
    CHECK_EQ(m.used, 8000);
    // Shrinking is always allowed, even with the heap at the edge.
    fake_heap(HEAP_RESERVE);
    char *b = lua_mem_alloc(&m, a, 8000, 1000);
    CHECK(b != NULL);
    CHECK_EQ(m.used, 1000);
    CHECK_EQ(m.peak, 8000);
    CHECK(lua_mem_alloc(&m, b, 1000, 0) == NULL);       // freed
    CHECK_EQ(m.used, 0);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
}

// A block that grows may move: realloc holds the old and the new at once. A 48 KB table doubling
// near the edge needs 96 KB free above the reserve, not 48 KB.
TEST(a_growing_block_is_counted_at_its_whole_new_size) {
    lua_mem_t m;
    lua_mem_begin(&m, 1024 * 1024, false);
    fake_heap((size_t)-1 / 2);
    char *a = lua_mem_alloc(&m, NULL, 0, 48 * 1024);
    CHECK(a != NULL);
    size_t held = heap_tag_used(HEAP_LUA);
    // The net growth (48 KB) fits above the reserve, old + new (96 KB more) doesn't: refused.
    fake_heap(held + HEAP_RESERVE + 60 * 1024);
    m.room = 0;
    CHECK(lua_mem_alloc(&m, a, 48 * 1024, 96 * 1024) == NULL);
    CHECK_EQ(m.used, 48 * 1024);
    // With room for the new block beside the old, it grows.
    fake_heap(held + HEAP_RESERVE + 100 * 1024);
    char *b = lua_mem_alloc(&m, a, 48 * 1024, 96 * 1024);
    CHECK(b != NULL);
    CHECK_EQ(m.used, 96 * 1024);                        // the net, as Lua counts it
    lua_mem_alloc(&m, b, 96 * 1024, 0);
    CHECK_EQ(m.used, 0);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
}

TEST(the_scripts_own_limit_still_holds) {
    lua_mem_t m;
    lua_mem_begin(&m, 10000, false);
    fake_heap(HEAP_RESERVE + 1000000);
    char *a = lua_mem_alloc(&m, NULL, 0, 9000);
    CHECK(a != NULL);
    CHECK(lua_mem_alloc(&m, NULL, 0, 2000) == NULL);
    lua_mem_alloc(&m, a, 9000, 0);
    CHECK_EQ(m.used, 0);
}

// The heap is looked at again after LUA_MEM_LOOK bytes of growth: what core 0 takes meanwhile is
// seen at the next look.
TEST(the_heap_is_looked_at_again_after_some_growth) {
    lua_mem_t m;
    lua_mem_begin(&m, 1024 * 1024, false);
    fake_heap(HEAP_RESERVE + 100000);
    void *a = lua_mem_alloc(&m, NULL, 0, 100);
    CHECK(a != NULL);
    fake_heap(HEAP_RESERVE + 200);          // core 0 took most of it since
    void *b = lua_mem_alloc(&m, NULL, 0, 100);
    CHECK(b != NULL);                       // within the room the last look gave
    void *c = lua_mem_alloc(&m, NULL, 0, LUA_MEM_LOOK);
    CHECK(c == NULL);                       // past it: looked again, and refused
    lua_mem_alloc(&m, a, 100, 0);
    lua_mem_alloc(&m, b, 100, 0);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
}

// The libraries the tests' scripts use (the host's Lua library has no linit.c).
static int open_all(lua_State *L) {
    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);
    luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1);
    luaL_requiref(L, LUA_MATHLIBNAME, luaopen_math, 1);
    lua_settop(L, 0);
    return 0;
}

// A state as core 1 makes one: the libraries opened under lua_pcall. False if that failed.
static lua_State *new_state(lua_mem_t *m) {
    lua_State *L = lua_newstate(lua_mem_alloc, m, 0);
    if (!L)
        return NULL;
    lua_pushcfunction(L, open_all);
    if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
        lua_close(L);
        return NULL;
    }
    return L;
}

// A chunk's status: loading's, or running's (luaL_dostring only says whether it failed).
static int run(lua_State *L, const char *code) {
    int r = luaL_loadstring(L, code);
    return r != LUA_OK ? r : lua_pcall(L, 0, 0, 0);
}

TEST(a_growing_script_stops_with_not_enough_memory_and_the_reserve_holds) {
    lua_mem_t m;
    lua_mem_begin(&m, 128 * 1024, false);
    fake_heap(HEAP_RESERVE + 64 * 1024);    // the script's limit is more than the heap has
    lua_State *L = new_state(&m);
    CHECK(L != NULL);
    int r = run(L, "local t = {}\n"
                   "for i = 1, 1e7 do t[i] = string.rep('x', 100) .. i end\n");
    CHECK_EQ(r, LUA_ERRMEM);
    CHECK(strstr(lua_tostring(L, -1), "not enough memory") != NULL);
    CHECK(m.peak < 64 * 1024);              // stopped by the heap, not by its own limit
    // The reserve held, give or take one look's worth (malloc's rounding counts, Lua's doesn't).
    CHECK(least_free + 2 * LUA_MEM_LOOK >= HEAP_RESERVE);
    // What it holds now is its own business; the state still works once the table has gone.
    CHECK_EQ(run(L, "collectgarbage() local s = string.rep('y', 1000)"), LUA_OK);
    lua_close(L);
    CHECK_EQ(m.used, 0);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
}

TEST(a_state_that_cant_open_its_libraries_fails_cleanly) {
    lua_mem_t m;
    lua_mem_begin(&m, 128 * 1024, false);
    fake_heap(HEAP_RESERVE + 6000);         // a bare state fits; its libraries don't
    lua_State *L = lua_newstate(lua_mem_alloc, &m, 0);
    CHECK(L != NULL);
    lua_pushcfunction(L, open_all);
    CHECK_EQ(lua_pcall(L, 0, 0, 0), LUA_ERRMEM);   // an error, not Lua's panic
    CHECK(strstr(lua_tostring(L, -1), "not enough memory") != NULL);
    lua_close(L);
    CHECK_EQ(m.used, 0);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
}

TEST(a_normal_script_with_room_runs) {
    lua_mem_t m;
    lua_mem_begin(&m, 128 * 1024, false);
    fake_heap(300 * 1024);
    lua_State *L = new_state(&m);
    CHECK(L != NULL);
    CHECK_EQ(run(L, "local t = {} for i = 1, 500 do t[i] = ('x'):rep(50) .. i end"), LUA_OK);
    lua_close(L);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
}

// table.create (new in Lua 5.5) asks for a table's whole array at once: a size past the script's
// limit is "not enough memory" like any other growth, and one that fits is counted in full.
TEST(table_create_is_held_to_the_limit) {
    lua_mem_t m;
    lua_mem_begin(&m, 128 * 1024, false);
    fake_heap(600 * 1024);
    lua_State *L = new_state(&m);
    CHECK(L != NULL);
    CHECK_EQ(run(L, "local t = table.create(1 << 20)"), LUA_ERRMEM);
    CHECK(strstr(lua_tostring(L, -1), "not enough memory") != NULL);
    lua_settop(L, 0);
    size_t before = m.used;
    // 9 bytes a slot (the value and its tag apart), not 5.4's 16: 4,096 floats in under 40 KB.
    CHECK_EQ(run(L, "T = table.create(4096) for i = 1, 4096 do T[i] = i + 0.5 end"), LUA_OK);
    CHECK(m.used - before >= 4096 * 9);
    CHECK(m.used - before < 40 * 1024);
    lua_close(L);
    CHECK_EQ(m.used, 0);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
}

#define BLOCK ((size_t)LUA_REQ_DATA + LUA_OUT_SIZE)

TEST(start_check_with_core1_up) {
    size_t need = BLOCK + LUA_START_MIN + HEAP_RESERVE;
    CHECK(lua_mem_start_check(true, need, 0, false, 0) == NULL);      // no stack: largest doesn't matter
    CHECK(lua_mem_start_check(true, need - 1, need, false, 0) != NULL);
}

TEST(start_check_with_core1_parked) {
    size_t need = LUA_CORE1_STACK + BLOCK + LUA_START_MIN + HEAP_RESERVE;
    CHECK(lua_mem_start_check(false, need, LUA_CORE1_STACK, false, 0) == NULL);
    CHECK(lua_mem_start_check(false, need - 1, need, false, 0) != NULL);
    // Enough free in all, but no single block for the stack.
    const char *why = lua_mem_start_check(false, need * 2, LUA_CORE1_STACK - 1, false, 0);
    CHECK(why != NULL);
    CHECK(strcmp(why, LUA_START_REFUSED) == 0);
}

// The measured board figures (dev-1, 2026-12-02): three SSH sessions leave 171,768 B free, and a
// script must still start then; with the heap at the reserve it must not.
TEST(start_check_against_the_board) {
    CHECK(lua_mem_start_check(false, 171768, 150000, false, 0) == NULL);
    CHECK(lua_mem_start_check(true, 171768, 150000, false, 0) == NULL);
    CHECK(lua_mem_start_check(true, HEAP_RESERVE + 8000, 8000, false, 0) != NULL);
}

// A connection still opening was promised HEAP_RESERVE for its handshake (tls_admit), so a
// script waits for it to be through rather than start in that room (#914, D5).
TEST(start_check_keeps_the_room_of_connections_opening) {
    size_t need = BLOCK + LUA_START_MIN + HEAP_RESERVE;
    heap_reserve_opening(1);
    CHECK(lua_mem_start_check(true, need, 0, false, 0) != NULL);
    CHECK(lua_mem_start_check(true, need + HEAP_RESERVE, 0, false, 0) == NULL);
    heap_reserve_opening(0);
    CHECK(lua_mem_start_check(true, need, 0, false, 0) == NULL);
}

// While TLS connections are opening, the reserve is HEAP_RESERVE more for each of them (#763),
// for a script and for a shell's buffers alike; back to HEAP_RESERVE once they're through.
TEST(connections_opening_raise_the_reserve) {
    lua_mem_t m;
    lua_mem_begin(&m, 128 * 1024, false);
    fake_heap(2 * HEAP_RESERVE + 10000);
    CHECK_EQ(heap_reserve(), HEAP_RESERVE);
    heap_reserve_opening(1);
    CHECK_EQ(heap_reserve(), 2 * HEAP_RESERVE);
    CHECK(lua_mem_alloc(&m, NULL, 0, 12000) == NULL);   // would leave less than 2 x the reserve
    CHECK_EQ(m.used, 0);
    CHECK(heap_alloc_reserved(HEAP_EDIT, 12000) == NULL);
    char *a = lua_mem_alloc(&m, NULL, 0, 8000);         // leaves it: allowed
    CHECK(a != NULL);
    heap_reserve_opening(2);
    m.room = 0;
    CHECK(lua_mem_alloc(&m, NULL, 0, 100) == NULL);
    CHECK(heap_alloc_reserved(HEAP_EDIT, 100) == NULL);
    heap_reserve_opening(0);                            // through their handshakes
    CHECK_EQ(heap_reserve(), HEAP_RESERVE);
    char *b = lua_mem_alloc(&m, NULL, 0, 12000);
    CHECK(b != NULL);
    lua_mem_alloc(&m, a, 8000, 0);
    lua_mem_alloc(&m, b, 12000, 0);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
}

// Refusals tell the directory tables to give their memory back (#1008, dir-table.md §3.5):
// Lua's, and heap_alloc_reserved()'s for any tag but the tables' own.
TEST(refusals_raise_the_directory_tables_pressure) {
    lua_mem_t m;
    lua_mem_begin(&m, 128 * 1024, false);
    fake_heap(HEAP_RESERVE + 10000);
    pressured = 0;
    char *a = lua_mem_alloc(&m, NULL, 0, 8000);
    CHECK(a != NULL);
    CHECK_EQ(pressured, 0);
    CHECK(lua_mem_alloc(&m, NULL, 0, 4000) == NULL);
    CHECK_EQ(pressured, 1);
    CHECK(heap_alloc_reserved(HEAP_FILES, 4000) == NULL);
    CHECK_EQ(pressured, 2);
    char *f = NULL;
    CHECK(heap_realloc_reserved(HEAP_FILES, f, 4000) == NULL);
    CHECK_EQ(pressured, 3);
    CHECK(heap_alloc_reserved(HEAP_DIRTABLE, 4000) == NULL);    // the tables' own: no
    CHECK_EQ(pressured, 3);
    void *ok = heap_alloc_reserved(HEAP_FILES, 100);            // granted: no
    CHECK(ok != NULL);
    CHECK_EQ(pressured, 3);
    heap_release(HEAP_FILES, ok);
    heap_pressure();
    CHECK_EQ(pressured, 4);
    lua_mem_alloc(&m, a, 8000, 0);
}

// A script's start short of memory asks the directory tables first (#1008 §3.5): with core 1
// parked, its stack and the rest fit once their 32 KB is back.
TEST(a_start_short_of_memory_reclaims_the_directory_tables_first) {
    size_t need = LUA_CORE1_STACK + BLOCK + LUA_START_MIN + HEAP_RESERVE;
    fake_heap(need - 20000);
    reclaims = 0;
    reclaimable = 0;
    CHECK(lua_mem_start_admit(false, false) != NULL);              // nothing to give: refused
    CHECK_EQ(reclaims, 1);
    reclaimable = 32 * 1024;
    CHECK(lua_mem_start_admit(false, false) == NULL);              // the tables' 32 KB: it starts
    CHECK_EQ(reclaims, 2);
    CHECK(lua_mem_start_admit(false, false) == NULL);              // room now: not asked again
    CHECK_EQ(reclaims, 2);
}

TEST_MAIN(
    RUN(growth_past_the_reserve_is_refused_shrinking_is_not);
    RUN(a_start_short_of_memory_reclaims_the_directory_tables_first);
    RUN(refusals_raise_the_directory_tables_pressure);
    RUN(a_growing_block_is_counted_at_its_whole_new_size);
    RUN(the_scripts_own_limit_still_holds);
    RUN(the_heap_is_looked_at_again_after_some_growth);
    RUN(a_growing_script_stops_with_not_enough_memory_and_the_reserve_holds);
    RUN(a_state_that_cant_open_its_libraries_fails_cleanly);
    RUN(a_normal_script_with_room_runs);
    RUN(table_create_is_held_to_the_limit);
    RUN(start_check_with_core1_up);
    RUN(start_check_with_core1_parked);
    RUN(start_check_against_the_board);
    RUN(start_check_keeps_the_room_of_connections_opening);
    RUN(connections_opening_raise_the_reserve);
)
