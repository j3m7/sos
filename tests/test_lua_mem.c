// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/lua/lua_mem.c on the shared heap (the Pico 2 W, #710; test_lua_mem_arena.c
// is the Plus 2 W's form): a script's allocator keeps the heap's reserve free, and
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

#include "core/core1.h"
#include "core/heap.h"
#include "core/heaptag.h"
#include "lua/lua_mem.h"
#include "script/script_bridge.h"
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

static size_t largest;              // the largest free block; 0: all that's free is one block

size_t heap_largest_free(void) {
    return largest ? largest : heap_free();
}

static void fake_heap(size_t size) {
    heap_size = size;
    largest = 0;
    least_free = (size_t)-1;
}

TEST(growth_past_the_reserve_is_refused_shrinking_is_not) {
    lua_mem_t m;
    lua_mem_begin(&m, 128 * 1024, NULL);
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
    lua_mem_begin(&m, 1024 * 1024, NULL);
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
    lua_mem_begin(&m, 10000, NULL);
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
    lua_mem_begin(&m, 1024 * 1024, NULL);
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
    lua_mem_begin(&m, 128 * 1024, NULL);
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
    lua_mem_begin(&m, 128 * 1024, NULL);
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
    lua_mem_begin(&m, 128 * 1024, NULL);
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
    lua_mem_begin(&m, 128 * 1024, NULL);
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

script_told_t script_told_static;       // the Pico 2 W's form: statics, none of it in the block
script_own_t script_own_static;
#define BLOCK core1_mem_piece((size_t)SCRIPT_REQ_DATA + SCRIPT_OUT_SIZE)

// The start is asked about with core 1's stack taken already: the heap here is without it.
static bool starts(size_t free_now, size_t largest_free) {
    fake_heap(free_now);
    largest = largest_free;
    const char *why = lua_mem_start_admit(128 * 1024, false);
    CHECK(!why || !strcmp(why, SCRIPT_START_REFUSED));
    return !why;
}

TEST(start_check) {
    size_t need = BLOCK + LUA_START_MIN + HEAP_RESERVE;
    CHECK(starts(need, BLOCK));               // a piece for the block will do
    CHECK(!starts(need, BLOCK - 1));
    CHECK(!starts(need - 1, need));
}

// The measured board figures (dev-1, 2026-12-02): three SSH sessions leave 171,768 B free, and a
// script must still start then; with the heap at the reserve it must not.
TEST(start_check_against_the_board) {
    CHECK(starts(171768 - CORE1_STACK, 150000 - CORE1_STACK));
    CHECK(starts(171768, 150000));
    CHECK(!starts(HEAP_RESERVE + 8000, 8000));
}

// A connection still opening was promised HEAP_RESERVE for its handshake (tls_admit), so a
// script waits for it to be through rather than start in that room (#914, D5).
TEST(start_check_keeps_the_room_of_connections_opening) {
    size_t need = BLOCK + LUA_START_MIN + HEAP_RESERVE;
    heap_reserve_opening(1);
    CHECK(!starts(need, 0));
    CHECK(starts(need + HEAP_RESERVE, 0));
    heap_reserve_opening(0);
    CHECK(starts(need, 0));
}

// The memory asked of the runner is the block alone: no arena here.
TEST(the_block_holds_the_payload_and_the_ring) {
    fake_heap(300 * 1024);
    core1_mem_want_t want = lua_mem_want(128 * 1024, false);
    CHECK_EQ(want.arena, 0);
    core1_mem_t mem;
    CHECK(core1_mem_take(&want, &mem));
    memset(lua_mem_req_data(&mem), 1, SCRIPT_REQ_DATA);
    memset(lua_mem_out_buf(&mem), 2, SCRIPT_OUT_SIZE);
    CHECK_EQ(lua_mem_req_data(&mem)[SCRIPT_REQ_DATA - 1], 1);
    CHECK((uint8_t *)lua_mem_out_buf(&mem) + SCRIPT_OUT_SIZE <= mem.block + mem.block_len);
    core1_mem_give(&mem);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
}

// While TLS connections are opening, the reserve is HEAP_RESERVE more for each of them (#763),
// for a script and for a shell's buffers alike; back to HEAP_RESERVE once they're through.
TEST(connections_opening_raise_the_reserve) {
    lua_mem_t m;
    lua_mem_begin(&m, 128 * 1024, NULL);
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

// With a script holding the heap near the reserve, a new block from heap_realloc_reserved()
// (p NULL) is refused like heap_alloc_reserved()'s, and one that leaves the reserve is not.
TEST(a_new_block_by_realloc_reserved_keeps_the_reserve) {
    lua_mem_t m;
    lua_mem_begin(&m, 128 * 1024, NULL);
    fake_heap(HEAP_RESERVE + 10000);
    char *a = lua_mem_alloc(&m, NULL, 0, 8000);
    CHECK(a != NULL);
    CHECK(heap_alloc_reserved(HEAP_FILES, 4000) == NULL);
    char *f = NULL;
    CHECK(heap_realloc_reserved(HEAP_FILES, f, 4000) == NULL);
    CHECK_EQ(heap_tag_used(HEAP_FILES), 0);
    void *ok = heap_realloc_reserved(HEAP_FILES, NULL, 100);
    CHECK(ok != NULL);
    heap_release(HEAP_FILES, ok);
    lua_mem_alloc(&m, a, 8000, 0);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
}

// Where core 0 looks for them: always as the counters are, also after a refusal and when all is given back.
TEST(what_it_holds_is_told) {
    lua_mem_t m;
    uint32_t told[3] = {9, 9, 9};
    lua_mem_begin(&m, 10000, NULL);
    fake_heap(HEAP_RESERVE + 100000);
    m.told = told;
    char *a = lua_mem_alloc(&m, NULL, 0, 8000);
    CHECK(a && told[0] == 8000 && told[1] == 8000);
    CHECK(!lua_mem_alloc(&m, NULL, 0, 4000) && told[0] == 8000 && told[1] == 8000);
    a = lua_mem_alloc(&m, a, 8000, 1000);
    CHECK(a && told[0] == 1000 && told[1] == 8000);
    CHECK(!lua_mem_alloc(&m, a, 1000, 0) && told[0] == 0 && told[1] == 8000 && told[2] == 9);
}

TEST_MAIN(
    RUN(what_it_holds_is_told);
    RUN(growth_past_the_reserve_is_refused_shrinking_is_not);
    RUN(a_new_block_by_realloc_reserved_keeps_the_reserve);
    RUN(the_block_holds_the_payload_and_the_ring);
    RUN(a_growing_block_is_counted_at_its_whole_new_size);
    RUN(the_scripts_own_limit_still_holds);
    RUN(the_heap_is_looked_at_again_after_some_growth);
    RUN(a_growing_script_stops_with_not_enough_memory_and_the_reserve_holds);
    RUN(a_state_that_cant_open_its_libraries_fails_cleanly);
    RUN(a_normal_script_with_room_runs);
    RUN(table_create_is_held_to_the_limit);
    RUN(start_check);
    RUN(start_check_against_the_board);
    RUN(start_check_keeps_the_room_of_connections_opening);
    RUN(connections_opening_raise_the_reserve);
)
