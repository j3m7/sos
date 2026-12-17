// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/lua/lua_mem.c in PSRAM mode (`lua -p`, docs/design/psram.md §6, #1111 phase
// 2c), over a PSRAM pool (core/psheap.c on a buffer): every block of the script's state comes
// from the pool and stays there, growth is judged against the pool (no reserve) and refused past
// the script's limit or the pool's room, a real Lua state runs in it, and the start check asks
// SRAM for the stack and block, the pool for the state. test_lua_mem.c is SRAM mode.

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/psheap.h"
#include "lua/lua_bridge.h"
#include "core/core1.h"
#include "lua/lua_mem.h"
#include "test.h"

#define POOL (512 * 1024)
static _Alignas(16) uint64_t region[POOL / sizeof(uint64_t)];

// SRAM: plenty, so only the pool decides (weak in heaptag.c and lua_mem.c).
size_t heap_free(void) {
    return 400 * 1024;
}
size_t heap_largest_free(void) {
    return 400 * 1024;
}

static void fresh(void) {
    psheap_reset_for_test();
    CHECK(psheap_init(region, POOL));
}

TEST(every_block_is_in_the_pool_and_stays_there) {
    fresh();
    lua_mem_t m;
    lua_mem_begin(&m, 128 * 1024, true);
    char *a = lua_mem_alloc(&m, NULL, 0, 1000);
    CHECK(a != NULL && heap_pool_of(a) == HEAP_POOL_PSRAM);
    memset(a, 7, 1000);
    char *b = lua_mem_alloc(&m, a, 1000, 20000);          // grows: still the pool's, data kept
    CHECK(b != NULL && heap_pool_of(b) == HEAP_POOL_PSRAM);
    CHECK(b[0] == 7 && b[999] == 7);
    CHECK_EQ(heap_tag_used_in(HEAP_LUA, HEAP_POOL_SRAM), 0);
    CHECK(heap_tag_used_in(HEAP_LUA, HEAP_POOL_PSRAM) >= 20000);
    CHECK_EQ(m.used, 20000);
    b = lua_mem_alloc(&m, b, 20000, 100);                  // shrinks
    CHECK(b != NULL && heap_pool_of(b) == HEAP_POOL_PSRAM);
    CHECK(lua_mem_alloc(&m, b, 100, 0) == NULL);
    CHECK_EQ(m.used, 0);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
}

TEST(the_limit_and_the_pools_room_refuse) {
    fresh();
    lua_mem_t m;
    lua_mem_begin(&m, 64 * 1024, true);
    CHECK(lua_mem_alloc(&m, NULL, 0, 64 * 1024 + 1) == NULL);  // its own limit
    lua_mem_begin(&m, 8u * 1024 * 1024, true);                 // a limit above the pool
    void *big = lua_mem_alloc(&m, NULL, 0, POOL / 2);
    CHECK(big != NULL);
    CHECK(lua_mem_alloc(&m, NULL, 0, POOL / 2) == NULL);        // the pool's room
    CHECK(heap_bulk_fallbacks() == 0);                          // nothing went to SRAM
    CHECK_EQ(heap_tag_used_in(HEAP_LUA, HEAP_POOL_SRAM), 0);
    lua_mem_alloc(&m, big, POOL / 2, 0);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
}

TEST(a_lua_state_runs_in_the_pool) {
    fresh();
    lua_mem_t m;
    lua_mem_begin(&m, 400 * 1024, true);
    lua_State *L = lua_newstate(lua_mem_alloc, &m, 0);
    CHECK(L != NULL);
    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);
    luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1);
    lua_settop(L, 0);
    CHECK_EQ(luaL_dostring(L, "local t = {} for i = 1, 2000 do t[i] = ('x'):rep(i % 50) end "
                              "s = table.concat(t) return #s"), LUA_OK);
    CHECK(lua_tointeger(L, -1) > 40000);
    CHECK_EQ(heap_tag_used_in(HEAP_LUA, HEAP_POOL_SRAM), 0);
    CHECK(heap_tag_used_in(HEAP_LUA, HEAP_POOL_PSRAM) > 40000);
    // Past its limit: "not enough memory", and the state is still usable.
    CHECK(luaL_dostring(L, "local t = {} for i = 1, 1e6 do t[i] = ('y'):rep(64) .. i end") !=
          LUA_OK);
    CHECK(strstr(lua_tostring(L, -1), "not enough memory") != NULL);
    lua_close(L);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
    CHECK(m.peak <= 400 * 1024);
}

TEST(the_start_check_splits_the_pools) {
    size_t sram = LUA_REQ_DATA + LUA_OUT_SIZE + HEAP_RESERVE;  // no LUA_START_MIN in SRAM
    CHECK(lua_mem_start_check(true, sram, 0, true, LUA_START_MIN) == NULL);
    CHECK(!strcmp(lua_mem_start_check(true, sram, 0, true, LUA_START_MIN - 1),
                  LUA_START_REFUSED_PSRAM));
    CHECK(!strcmp(lua_mem_start_check(true, sram - 1, 0, true, POOL), LUA_START_REFUSED));
    CHECK(lua_mem_start_check(true, sram, 0, false, POOL) != NULL);   // SRAM mode wants it there
    CHECK(lua_mem_start_check(false, sram + CORE1_STACK, CORE1_STACK, true,
                              LUA_START_MIN) == NULL);
}

TEST(a_start_short_of_pool_is_refused) {
    fresh();
    CHECK(lua_mem_start_admit(true, true) == NULL);
    void *fill[64] = {0};
    for (int i = 0; i < 64 && psheap_largest_free(); i++)
        fill[i] = heap_alloc_from(HEAP_HEALTH, HEAP_POOL_PSRAM, psheap_largest_free());
    const char *why = lua_mem_start_admit(true, true);
    CHECK(why != NULL && !strcmp(why, LUA_START_REFUSED_PSRAM));
    for (int i = 0; i < 64; i++)
        heap_release(HEAP_HEALTH, fill[i]);
}

// Free bytes enough, but only in holes: may_grow_psram() says yes, the pool can't place the
// block, for a new block or for a growth that would move; the old block is kept (#1131 review).
TEST(a_fragmented_pool_refuses_and_keeps_the_old_block) {
    fresh();
    enum { N = 1100 };
    static void *c[N];
    lua_mem_t m;
    lua_mem_begin(&m, 8u * 1024 * 1024, true);
    char *old = lua_mem_alloc(&m, NULL, 0, 1000);
    CHECK(old != NULL);
    memset(old, 5, 1000);
    int n = 0;
    while (n < N && (c[n] = heap_alloc_from(HEAP_HEALTH, HEAP_POOL_PSRAM, 512)) != NULL)
        n++;
    for (int i = 0; i < n; i += 2) {
        heap_release(HEAP_HEALTH, c[i]);
        c[i] = NULL;
    }
    CHECK(heap_pool_free(HEAP_POOL_PSRAM) > 200 * 1024);
    CHECK(heap_pool_largest_free(HEAP_POOL_PSRAM) < 64 * 1024);
    CHECK(lua_mem_alloc(&m, NULL, 0, 64 * 1024) == NULL);
    CHECK(lua_mem_alloc(&m, old, 1000, 64 * 1024) == NULL);    // a growth that would move
    CHECK(old[0] == 5 && old[999] == 5);
    CHECK_EQ(m.used, 1000);
    for (int i = 0; i < n; i++)
        heap_release(HEAP_HEALTH, c[i]);
    lua_mem_alloc(&m, old, 1000, 0);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
}

TEST_MAIN(
    RUN(every_block_is_in_the_pool_and_stays_there);
    RUN(the_limit_and_the_pools_room_refuse);
    RUN(a_lua_state_runs_in_the_pool);
    RUN(the_start_check_splits_the_pools);
    RUN(a_start_short_of_pool_is_refused);
    RUN(a_fragmented_pool_refuses_and_keeps_the_old_block);
)
