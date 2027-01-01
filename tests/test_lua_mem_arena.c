// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/lua/lua_mem.c with an arena (LUA_ARENA, the Plus 2 W; docs/design/lua-arena.md
// §5.1) and for core/core1_mem.c, which takes it: every block of a script's state is in its arena,
// in the PSRAM pool or in SRAM, the shared allocators are never entered meanwhile, the arena is
// the limit, a start that doesn't fit is refused with the size that would, and the end gives all
// of it back, whatever the script left. test_lua_mem.c is the shared heap's form.

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#include "core/core1.h"
#include "core/core1_mem.h"
#include "core/heap.h"
#include "core/heaptag.h"
#include "core/psheap.h"
#include "lua/lua_mem.h"
#include "core/core1_user.h"
#include "native/box_check.h"
#include "script/script_bridge.h"
#include "script/script_mem.h"
#include "test.h"
#include "tlsf.h"

size_t core1_user_priv(void) { return sizeof(core1_user_t); }     // (core1_user.c)

#define POOL (3 * 1024 * 1024)
static _Alignas(16) uint64_t region[POOL / sizeof(uint64_t)];

static size_t sram_free, sram_largest;      // the fake heap's figures (weak in heaptag.c)
size_t heap_free(void) {
    return sram_free;
}
size_t heap_largest_free(void) {
    return sram_largest;
}

static void fresh(void) {
    psheap_reset_for_test();
    CHECK(psheap_init(region, POOL));
    sram_free = sram_largest = 400 * 1024;
}

static core1_mem_t mem;
static lua_mem_t m;

static void begin(uint32_t limit, bool psram) {
    core1_mem_want_t want = lua_mem_want(limit, psram);
    CHECK_EQ(lua_mem_start_admit(limit, psram) == NULL, true);
    CHECK(core1_mem_take(&want, &mem));
    lua_mem_begin(&m, limit, &mem);
    CHECK(m.tlsf != NULL);
}

static void end(void) {
    core1_mem_give(&mem);
    CHECK(mem.block == NULL && mem.arena == NULL);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
    CHECK(psheap_check());
}

static bool in_arena(const void *p, size_t n) {
    const uint8_t *b = p;
    return b >= mem.arena && b + n <= mem.arena + mem.arena_len;
}

static void both(void (*fn)(bool psram)) {
    fresh();
    fn(true);
    fn(false);
}

static void pieces(bool psram) {
    begin(64 * 1024, psram);
    CHECK_EQ((uintptr_t)mem.block % CORE1_MEM_ALIGN, 0);
    CHECK_EQ((uintptr_t)mem.arena % CORE1_MEM_ALIGN, 0);
    CHECK_EQ(mem.block_len % CORE1_MEM_ALIGN, 0);
    CHECK_EQ(mem.arena_len, 64 * 1024);
    CHECK_EQ(heap_pool_of(mem.block), HEAP_POOL_SRAM);
    CHECK_EQ(heap_pool_of(mem.arena), psram ? HEAP_POOL_PSRAM : HEAP_POOL_SRAM);
    CHECK_EQ(mem.arena == mem.block + mem.block_len, !psram);       // one piece in SRAM
    CHECK((uint8_t *)lua_mem_out_buf(&mem) + SCRIPT_OUT_SIZE <= mem.block + mem.block_len);
    // The payload and the ring aren't the allocator's: filling them leaves it working.
    memset(lua_mem_req_data(&mem), 0xff, SCRIPT_REQ_DATA);
    memset(lua_mem_out_buf(&mem), 0xff, SCRIPT_OUT_SIZE);
    void *a = lua_mem_alloc(&m, NULL, 0, 100);
    CHECK(a && in_arena(a, 100));
    end();                                  // `a` still held, as after a script that was cut off
}
TEST(the_block_and_the_arena) {
    both(pieces);
}

// In PSRAM they all start at the same place in the cache, whatever their size and whoever came first, and the largest
// one that is said to fit does.
TEST(arenas_start_at_one_place_in_the_cache) {
    fresh();
    core1_mem_t a[3];
    core1_mem_want_t w = {.tag = HEAP_LUA, .block = 1024, .arena = 100 * 1024, .pool = HEAP_POOL_PSRAM};
    for (unsigned i = 0; i < 3; i++, w.arena += 1000) {
        CHECK(core1_mem_take(&w, &a[i]));
        CHECK_EQ((uintptr_t)a[i].arena % CORE1_ARENA_WAY, CORE1_ARENA_AT);
        CHECK(a[i].arena >= (uint8_t *)a[i].raw[1] &&
              a[i].arena + a[i].arena_len <= (uint8_t *)a[i].raw[1] + psheap_usable(a[i].raw[1]));
        CHECK(!i || a[i].arena + a[i].arena_len <= a[i - 1].arena);
    }
    for (unsigned i = 0; i < 3; i++)
        core1_mem_give(&a[i]);
    size_t most;
    w.arena = 1u << 30;
    CHECK_EQ(core1_mem_fits(&w, 0, &most), CORE1_MEM_NO_PSRAM);
    CHECK(most > 0);
    w.arena = most;
    CHECK_EQ(core1_mem_fits(&w, 0, NULL), CORE1_MEM_FITS);
    CHECK(core1_mem_take(&w, &a[0]));
    CHECK_EQ((uintptr_t)a[0].arena % CORE1_ARENA_WAY, CORE1_ARENA_AT);
    core1_mem_give(&a[0]);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
}

// What lies aside is in the same piece of PSRAM, below all that a task may touch, whole regions' lines of its own; it is
// wiped when it goes back, and nothing of a task's reaches it.
TEST(what_lies_aside) {
    fresh();
    for (int stack = 0; stack < 2; stack++) {
        core1_mem_t a, b;
        core1_mem_want_t w = {.tag = HEAP_LUA, .block = 1024, .stack = stack ? 5000 : 0, .stack_psram = stack, .aside = 7001,
                              .arena = 100 * 1024, .pool = HEAP_POOL_PSRAM};
        CHECK(core1_mem_take(&w, &a) && core1_mem_take(&w, &b));
        const core1_mem_t *one = &a;
        for (int i = 0; i < 2; i++, one = &b) {
            const uint8_t *low = stack ? one->stack : one->arena;
            CHECK_EQ((uintptr_t)one->arena % CORE1_ARENA_WAY, CORE1_ARENA_AT);
            CHECK(one->aside_len == 7008 && (uintptr_t)one->aside % CORE1_MEM_ALIGN == 0 && one->aside + one->aside_len == low);
            CHECK(one->aside >= (uint8_t *)one->raw[1] && heap_pool_of(one->aside) == HEAP_POOL_PSRAM && heap_pool_of(one->block) == HEAP_POOL_SRAM);
            CHECK(!core1_mem_owns(one, one->aside, 1) && !core1_mem_owns(one, low - 1, 2) && core1_mem_owns(one, low, 1));
            CHECK(!core1_mem_owns(one, one == &a ? b.aside : a.aside, 1));
            // A native program's memory is its arena: no address of the part is in what a call may name.
            box_mem_t box = {.data = {(uint32_t)(uintptr_t)one->arena, (uint32_t)((uintptr_t)one->arena + one->arena_len)}};
            for (size_t at = 0; at < one->aside_len; at += 4)
                CHECK(!box_may(&box, (uint32_t)(uintptr_t)(one->aside + at), 4, false) && !box_may(&box, (uint32_t)(uintptr_t)(one->aside + at), 4, true));
        }
        memset(a.aside, 0x5a, a.aside_len);
        memset(b.aside, 0x5b, b.aside_len);
        uint8_t *was = a.aside;
        core1_mem_give(&a);
        unsigned left = 0;
        for (size_t i = 0; i < 7008; i++)
            left += was[i] == 0x5a;
        CHECK_EQ(left, 0);
        CHECK(b.aside[0] == 0x5b && b.aside[b.aside_len - 1] == 0x5b);
        core1_mem_give(&b);
        CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
    }
    // It counts in what is asked of the pool, and the largest arena that is said to fit does, with it.
    core1_mem_t a;
    core1_mem_want_t w = {.tag = HEAP_LUA, .block = 64, .aside = 7001, .arena = 1u << 30, .pool = HEAP_POOL_PSRAM};
    size_t most;
    CHECK_EQ(core1_mem_fits(&w, 0, &most), CORE1_MEM_NO_PSRAM);
    w.arena = most;
    CHECK_EQ(core1_mem_fits(&w, 0, NULL), CORE1_MEM_FITS);
    CHECK(core1_mem_take(&w, &a));
    core1_mem_give(&a);
    // No arena in PSRAM, nowhere to put it.
    w.arena = 4096, w.pool = HEAP_POOL_SRAM;
    CHECK(!core1_mem_take(&w, &a));
    w.arena = 0;
    CHECK(!core1_mem_take(&w, &a));
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
}

// `-f` never takes from the room for one more TLS connection, where a script without it does: with a PSRAM arena so large
// that the stack finds no place beside it, and with an arena in SRAM (-s).
TEST(a_fast_stack_leaves_the_spare_room) {
    fresh();
    core1_mem_want_t w = {.tag = HEAP_LUA, .block = 1024, .arena = 1u << 30, .pool = HEAP_POOL_PSRAM}, small = lua_mem_want(64 * 1024, false);
    size_t most;
    CHECK_EQ(core1_mem_fits(&w, 0, &most), CORE1_MEM_NO_PSRAM);
    for (w.arena = most; core1_mem_fits(&w, 0, NULL) == CORE1_MEM_FITS;)
        w.arena += 1024;
    w.arena -= 1024;
    CHECK(!script_mem_no_fast_stack(script_mem_want(w)) && !script_mem_no_fast_stack(small));
    sram_free = heap_reserve() + 60 * 1024;             // enough for the stack, but only from that room
    CHECK(!script_mem_want(w).stack_psram && script_mem_no_fast_stack(script_mem_want(w)));
    sram_free = heap_reserve() + SCRIPT_STACK_SPARE + 60 * 1024;
    CHECK(!script_mem_no_fast_stack(script_mem_want(w)));
    CHECK_EQ(core1_mem_fits(&small, 0, NULL), CORE1_MEM_FITS);
    CHECK(script_mem_no_fast_stack(small));             // its arena too: 64 KB more
    sram_free += 64 * 1024;
    CHECK(!script_mem_no_fast_stack(small));
}

// A script's stack is in SRAM while room for one more TLS connection is left above the reserve, and else in PSRAM right below
// the arena, which starts at its place all the same. One in SRAM (-s) never has it there.
TEST(a_stack_goes_to_psram_when_sram_is_short) {
    fresh();
    const uint32_t limit = 256 * 1024;
    core1_mem_want_t w = lua_mem_want(limit, true);
    CHECK(!w.stack_psram && w.stack == CORE1_STACK);
    size_t fast = core1_mem_piece(w.priv + w.told + w.stack + w.block + 3 * CORE1_MEM_ALIGN);
    sram_free = heap_reserve() + SCRIPT_STACK_SPARE + fast;
    CHECK(!lua_mem_want(limit, true).stack_psram);
    begin(limit, true);
    CHECK(!script_mem_slow_stack(&mem) && heap_pool_of(mem.priv) == HEAP_POOL_SRAM && mem.stack == mem.told + mem.told_len);
    end();

    sram_free = heap_reserve() + SCRIPT_STACK_SPARE + fast - 6 * CORE1_MEM_ALIGN;
    w = lua_mem_want(limit, true);
    CHECK(w.stack_psram);
    CHECK(!lua_mem_want(64 * 1024, false).stack_psram);
    char said[96];                              // to `-f`: the same figures, a piece of `fast` bytes and what there is for it
    snprintf(said, sizeof(said), "no fast stack (-f): %u KB of SRAM needed in one piece, %u KB free beside the reserve",
             (unsigned)((core1_mem_piece(w.priv + w.told + w.stack + w.block) + 1023) / 1024), (unsigned)((fast - 6 * CORE1_MEM_ALIGN) / 1024));
    const char *why = script_mem_no_fast_stack(w);
    CHECK(why && !strcmp(why, said));
    begin(limit, true);
    CHECK(script_mem_slow_stack(&mem));
    CHECK_EQ(mem.stack_len, CORE1_STACK);
    CHECK_EQ((uintptr_t)mem.stack % CORE1_MEM_ALIGN, 0);
    CHECK_EQ((uintptr_t)mem.arena % CORE1_ARENA_WAY, CORE1_ARENA_AT);
    CHECK(mem.stack >= (uint8_t *)mem.raw[1] && mem.stack + mem.stack_len == mem.arena);
    CHECK(mem.arena + mem.arena_len <= (uint8_t *)mem.raw[1] + psheap_usable(mem.raw[1]));
    CHECK(mem.block == mem.told + mem.told_len);
    CHECK(core1_mem_owns(&mem, mem.stack, mem.stack_len + 1) == false && core1_mem_owns(&mem, mem.stack, mem.stack_len));
    CHECK(!core1_mem_owns(&mem, mem.stack - 1, 1));
    memset(mem.stack, 0xff, mem.stack_len);     // nothing of the allocator's is there
    CHECK(lua_mem_alloc(&m, NULL, 0, 100) != NULL);
    end();

    // Short of SRAM for the rest too: refused, whatever the PSRAM holds.
    sram_free = heap_reserve() + 1024;
    CHECK(lua_mem_start_admit(limit, true) != NULL);
}

// The largest arena that fits, to 1 KB: `most` is a bound that holds, and may be 3 % below it (psheap.h).
static uint32_t largest_arena(core1_mem_want_t w) {
    size_t most;
    w.arena = 1u << 30;
    CHECK_EQ(core1_mem_fits(&w, 0, &most), CORE1_MEM_NO_PSRAM);
    CHECK(most > 0);
    w.arena = most;
    CHECK_EQ(core1_mem_fits(&w, 0, NULL), CORE1_MEM_FITS);
    while (core1_mem_fits(&w, 0, NULL) == CORE1_MEM_FITS)
        w.arena += 1024;
    return (uint32_t)w.arena - 1024;
}

// An arena that leaves no room for the stack beside it: in SRAM then, below the spare room but above the reserve; and refused
// if that isn't there either.
TEST(a_large_arena_keeps_the_stack_in_sram) {
    fresh();
    const uint32_t limit = largest_arena((core1_mem_want_t){.tag = HEAP_LUA, .block = 1024, .pool = HEAP_POOL_PSRAM});
    sram_free = heap_reserve() + SCRIPT_STACK_SPARE;        // enough for the stack, but not with the spare room
    CHECK(lua_mem_want(64 * 1024, true).stack_psram);
    CHECK(!lua_mem_want(limit, true).stack_psram);
    begin(limit, true);
    CHECK(!script_mem_slow_stack(&mem) && heap_pool_of(mem.stack) == HEAP_POOL_SRAM);
    end();
    sram_free = heap_reserve() + 24 * 1024;
    CHECK(lua_mem_want(limit, true).stack_psram && lua_mem_start_admit(limit, true) != NULL);
    CHECK(lua_mem_start_admit(64 * 1024, true) == NULL);
}

// With the stack there the largest arena that is said to fit does, and it is smaller by just that stack.
TEST(the_largest_arena_beside_a_stack_in_psram) {
    fresh();
    core1_mem_want_t w = {.tag = HEAP_LUA, .block = 1024, .stack = CORE1_STACK, .stack_psram = true, .pool = HEAP_POOL_PSRAM};
    core1_mem_want_t without = w;
    without.stack = 0;
    w.arena = largest_arena(w);
    CHECK_EQ(largest_arena(without), w.arena + CORE1_STACK);
    CHECK(core1_mem_take(&w, &mem));
    CHECK(mem.stack + mem.stack_len == mem.arena && mem.stack >= (uint8_t *)mem.raw[1]);
    CHECK(mem.arena + mem.arena_len <= (uint8_t *)mem.raw[1] + psheap_usable(mem.raw[1]));
    core1_mem_give(&mem);
    w.pool = HEAP_POOL_SRAM;            // a stack can't be there without an arena there
    w.arena = 1024;
    CHECK(!core1_mem_take(&w, &mem) && !mem.block);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
    CHECK(psheap_check());
}

static void blocks(bool psram) {
    begin(64 * 1024, psram);
    size_t held = heap_tag_used(HEAP_LUA);
    char *a = lua_mem_alloc(&m, NULL, LUA_TSTRING, 1000);  // osize is a type for a new block
    CHECK(a && in_arena(a, 1000) && (uintptr_t)a % 8 == 0);
    memset(a, 7, 1000);
    char *wall = lua_mem_alloc(&m, NULL, 0, 10);            // so `a` has to move
    char *b = lua_mem_alloc(&m, a, 1000, 20000);
    CHECK(b && in_arena(b, 20000) && b[0] == 7 && b[999] == 7);
    CHECK_EQ(m.used, 20010);
    b = lua_mem_alloc(&m, b, 20000, 100);
    CHECK(b && b[99] == 7);
    CHECK_EQ(m.used, 110);
    CHECK_EQ(m.peak, 20010);
    CHECK(lua_mem_alloc(&m, b, 100, 0) == NULL);
    CHECK(lua_mem_alloc(&m, wall, 10, 0) == NULL);
    CHECK(lua_mem_alloc(&m, NULL, 0, 0) == NULL);
    CHECK_EQ(m.used, 0);
    CHECK_EQ(heap_tag_used(HEAP_LUA), held);                // the arena whole, all along
    // All of it is free again: a block of half the arena can still double, but not past it.
    b = lua_mem_alloc(&m, NULL, 0, 30 * 1024);
    CHECK(b != NULL);
    b = lua_mem_alloc(&m, b, 30 * 1024, 60 * 1024);
    CHECK(b && in_arena(b, 60 * 1024));
    CHECK(lua_mem_alloc(&m, b, 60 * 1024, 65 * 1024) == NULL);
    CHECK(lua_mem_alloc(&m, NULL, 0, SIZE_MAX) == NULL);
    CHECK(lua_mem_alloc(&m, NULL, 0, SIZE_MAX - 4) == NULL);
    CHECK_EQ(m.used, 60 * 1024);
    end();
}
TEST(every_block_is_in_the_arena) {
    both(blocks);
}

// Free bytes enough, but only in holes: refused, and the old block kept.
static void holes(bool psram) {
    begin(64 * 1024, psram);
    char *old = lua_mem_alloc(&m, NULL, 0, 1000);
    CHECK(old != NULL);
    memset(old, 5, 1000);
    static void *c[200];
    int n = 0;
    while (n < 200 && (c[n] = lua_mem_alloc(&m, NULL, 0, 512)) != NULL)
        n++;
    CHECK(n > 100 && n < 200);
    for (int i = 0; i < n; i += 2)
        lua_mem_alloc(&m, c[i], 512, 0);
    uint32_t used = m.used;
    CHECK(m.limit - used > 25 * 1024);
    CHECK(lua_mem_alloc(&m, NULL, 0, 8 * 1024) == NULL);
    CHECK(lua_mem_alloc(&m, old, 1000, 8 * 1024) == NULL);
    CHECK(old[0] == 5 && old[999] == 5);
    CHECK_EQ(m.used, used);
    end();
}
TEST(a_fragmented_arena_refuses_and_keeps_the_old_block) {
    both(holes);
}

// A freed block serves the next request of its size, whatever the size: a script makes and drops
// small objects all the time, and an arena that can't use their holes again fills up with them.
static void reuse(bool psram) {
    for (size_t n = 1; n <= 3000; n += n < 600 ? 1 : 37) {
        begin(64 * 1024, psram);
        static void *b[4096];
        int all = 0;
        while (all < 4096 && (b[all] = lua_mem_alloc(&m, NULL, 0, n)) != NULL) {
            CHECK_EQ((uintptr_t)b[all] % (2 * sizeof(size_t)), 0);
            all++;
        }
        CHECK(all > 10 && all < 4096);
        // What a block costs beside its bytes: its header and the rounding to the alignment.
        CHECK((size_t)all * (n + 4 * sizeof(size_t)) + n > 63 * 1024);
        for (int i = 0; i < all; i += 2)
            lua_mem_alloc(&m, b[i], n, 0);
        int again = 0;
        for (int i = 0; i < all; i += 2)
            again += lua_mem_alloc(&m, NULL, 0, n) != NULL;
        CHECK_EQ(again, (all + 1) / 2);
        end();
    }
}
TEST(a_freed_block_is_used_again) {
    both(reuse);
}

// The only block that fits is the last of its size class's list, behind six shorter ones, and
// nothing larger is free: it is still found, and a second request is refused.
static void deep(bool psram) {
    begin(64 * 1024, psram);
    void *x = lua_mem_alloc(&m, NULL, 0, 1048);
    lua_mem_alloc(&m, NULL, 0, 24);                 // (keeps the free ones apart)
    void *shorter[6];
    for (int i = 0; i < 6; i++) {
        shorter[i] = lua_mem_alloc(&m, NULL, 0, 1032);
        lua_mem_alloc(&m, NULL, 0, 24);
    }
    for (size_t n = 8192; n >= 8; n /= 2)
        while (lua_mem_alloc(&m, NULL, 0, n)) {}
    lua_mem_alloc(&m, x, 1048, 0);                  // freed first: last in the list
    for (int i = 0; i < 6; i++)
        lua_mem_alloc(&m, shorter[i], 1032, 0);
    CHECK(lua_mem_alloc(&m, NULL, 0, 1048) == x);
    CHECK(lua_mem_alloc(&m, NULL, 0, 1048) == NULL);
    end();
}
TEST(the_one_block_that_fits_is_found) {
    both(deep);
}

// Mixed sizes made, grown and dropped for long, with up to 88 of the arena's 128 KB held: no
// request is refused, and no block's bytes are touched by another.
static void churn(bool psram) {
    begin(128 * 1024, psram);
    static struct { uint8_t *at; size_t n; uint8_t v; } h[400];
    memset(h, 0, sizeof(h));
    uint32_t r = 7;
    size_t held = 0;
    int refused = 0;
    for (int k = 0; k < 300000; k++) {
        r = r * 1103515245u + 12345u;
        unsigned i = (r >> 16) % 400;
        r = r * 1103515245u + 12345u;
        size_t n = 1 + (r >> 12) % ((r >> 28) ? 200 : 2500);
        if (h[i].at) {
            CHECK(h[i].at[0] == h[i].v && h[i].at[h[i].n - 1] == h[i].v);
            if ((r >> 8) & 1) {
                lua_mem_alloc(&m, h[i].at, h[i].n, 0);
                held -= h[i].n;
                h[i].at = NULL;
                continue;
            }
        }
        size_t was = h[i].at ? h[i].n : 0;
        if (held - was + n > 88 * 1024)
            continue;
        uint8_t *p = lua_mem_alloc(&m, h[i].at, was, n);
        if (!p) {
            refused++;
            continue;
        }
        CHECK(in_arena(p, n));
        CHECK(!was || (p[0] == h[i].v && p[(was < n ? was : n) - 1] == h[i].v));
        h[i].at = p, h[i].n = n, h[i].v = (uint8_t)k;
        memset(p, h[i].v, n);
        held += n - was;
    }
    CHECK_EQ(refused, 0);
    CHECK_EQ(m.used, held);
    CHECK_EQ(tlsf_check(m.tlsf), 0);
    end();
}
TEST(long_churn_leaves_the_arena_usable) {
    both(churn);
}

static lua_State *state(void) {
    lua_State *L = lua_newstate(lua_mem_alloc, &m, 0);
    CHECK(L != NULL);
    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);
    luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1);
    lua_settop(L, 0);
    return L;
}

static void script(bool psram) {
    begin(200 * 1024, psram);
    size_t held = heap_tag_used(HEAP_LUA);
    lua_State *L = state();
    CHECK_EQ(luaL_dostring(L, "local t = {} for i = 1, 2000 do t[i] = ('x'):rep(i % 50) end "
                              "s = table.concat(t) return #s"), LUA_OK);
    CHECK(lua_tointeger(L, -1) > 40000);
    // Past its limit: "not enough memory", and the state is still usable.
    CHECK(luaL_dostring(L, "local t = {} for i = 1, 1e6 do t[i] = ('y'):rep(64) .. i end") !=
          LUA_OK);
    CHECK(strstr(lua_tostring(L, -1), "not enough memory") != NULL);
    CHECK_EQ(luaL_dostring(L, "t = nil collectgarbage() return #('z'):rep(50000)"), LUA_OK);
    CHECK_EQ(heap_tag_used(HEAP_LUA), held);
    CHECK_EQ(heap_bulk_fallbacks(), 0);
    lua_close(L);
    CHECK_EQ(m.used, 0);
    CHECK(m.peak <= 200 * 1024 && m.peak > 100 * 1024);
    end();
}
TEST(a_lua_state_runs_in_the_arena) {
    both(script);
}

// What `w` takes in SRAM, with `arena` more bytes of it: each part on a border of its own.
static size_t sram_of(const core1_mem_want_t *w, size_t arena) {
    size_t step = CORE1_MEM_ALIGN - 1;
    return core1_mem_piece(((w->priv + step) & ~step) + ((w->told + step) & ~step) + ((w->stack + step) & ~step) +
                           ((w->block + step) & ~step) + arena);
}

static const char *admit(uint32_t limit, bool psram) {
    return lua_mem_start_admit(limit, psram);
}

TEST(a_psram_start_asks_each_pool_for_its_part) {
    fresh();
    core1_mem_want_t want = lua_mem_want(2 * 1024 * 1024, true);
    want.stack = 0;                     // it is in PSRAM too when SRAM is as short as here
    size_t block = sram_of(&want, 0);
    sram_free = block + HEAP_RESERVE;
    sram_largest = block;
    CHECK(admit(2 * 1024 * 1024, true) == NULL);          // no SRAM for the arena
    sram_largest = block - 1;
    CHECK(!strcmp(admit(2 * 1024 * 1024, true), SCRIPT_START_REFUSED));
}

// The pool has the bytes, not the piece: refused, with the size that would start; and it does.
TEST(a_psram_start_that_doesnt_fit_says_what_would) {
    fresh();
    void *mid = heap_alloc_from(HEAP_HEALTH, HEAP_POOL_PSRAM, 1024 * 1024);
    void *wall = heap_alloc_from(HEAP_HEALTH, HEAP_POOL_PSRAM, 512 * 1024);
    heap_release(HEAP_HEALTH, mid);
    CHECK(heap_pool_free(HEAP_POOL_PSRAM) > 2200 * 1024);
    const char *why = admit(2 * 1024 * 1024, true);
    CHECK(why != NULL && strstr(why, "not enough free PSRAM for a script of 2 MB (-m "));
    unsigned long kb = why ? strtoul(strstr(why, "-m ") + 3, NULL, 10) : 0;
    CHECK(kb > 1200 && kb < 1600);
    begin((uint32_t)kb * 1024, true);
    end();
    void *fill[64] = {0};
    for (int i = 0; i < 64 && psheap_largest_free(); i++)
        fill[i] = heap_alloc_from(HEAP_HEALTH, HEAP_POOL_PSRAM, psheap_largest_free());
    CHECK(!strcmp(admit(64 * 1024, true), SCRIPT_START_REFUSED_PSRAM));
    for (int i = 0; i < 64; i++)
        heap_release(HEAP_HEALTH, fill[i]);
    heap_release(HEAP_HEALTH, wall);
}

// What core 0 takes while a script runs, and keeps, doesn't cost the next script its size.
TEST(a_script_starts_again_after_blocks_that_stay) {
    fresh();
    size_t kept = 0;
    void *stay[8];
    const uint32_t most = (uint32_t)(psheap_largest_free() * 3 / 4) & ~1023u;
    for (int i = 0; i < 8; i++) {
        CHECK(admit(most, true) == NULL);
        begin(most, true);
        stay[i] = heap_alloc_from(HEAP_HEALTH, HEAP_POOL_PSRAM, 2000);
        kept += stay[i] != NULL;
        end();
    }
    CHECK_EQ(kept, 8);
    for (int i = 0; i < 8; i++)
        heap_release(HEAP_HEALTH, stay[i]);
}

// Its own hole does for the next of its size, with nothing else as large: the check before must not refuse it.
TEST(a_script_starts_again_in_its_own_hole) {
    fresh();
    const uint32_t size = 1100 * 1024;
    begin(size, true);
    void *beside = heap_alloc_psram_top(HEAP_HEALTH, 2000);     // the hole doesn't grow into what is free below it
    CHECK(beside != NULL);
    void *fill[64] = {0};
    for (int i = 0; i < 64 && psheap_largest_free() >= size / 2; i++)
        fill[i] = heap_alloc_from(HEAP_HEALTH, HEAP_POOL_PSRAM, size / 2);
    CHECK(admit(size, true) != NULL);
    end();
    for (int i = 0; i < 3; i++) {
        CHECK(admit(size, true) == NULL);
        begin(size, true);
        end();
    }
    for (int i = 0; i < 64; i++)
        heap_release(HEAP_HEALTH, fill[i]);
    heap_release(HEAP_HEALTH, beside);
}

TEST(an_sram_start_that_doesnt_fit_says_what_would) {
    fresh();
    // The script's own stack is in the piece: 88 KB of it are left for the rest, and 112 KB free above the reserve.
    sram_free = 112 * 1024 + CORE1_STACK + HEAP_RESERVE;
    sram_largest = 88 * 1024 + CORE1_STACK;
    CHECK(admit(64 * 1024, false) == NULL);  // the default
    const char *why = admit(128 * 1024, false);
    CHECK(why != NULL && strstr(why, "not enough free memory for a script of 128 KB (-m "));
    unsigned long kb = why ? strtoul(strstr(why, "-m ") + 3, NULL, 10) : 0;
    CHECK(kb > 64 && kb < 88);
    CHECK(admit((uint32_t)kb * 1024, false) == NULL);
    CHECK(admit((uint32_t)(kb + 1) * 1024, false) != NULL);
    // The size it names can be taken, at once.
    begin((uint32_t)kb * 1024, false);
    end();
    // A largest piece of 88 KB, as dev-3 had under load (docs/system.md): 56 KB are left, and the size says so.
    sram_largest = 88 * 1024;
    why = admit(64 * 1024, false);
    kb = why && strstr(why, "-m ") ? strtoul(strstr(why, "-m ") + 3, NULL, 10) : 0;
    CHECK(kb > 40 && kb < 56);
    CHECK(admit((uint32_t)kb * 1024, false) == NULL);
    // The free bytes decide, not the piece.
    sram_free = HEAP_RESERVE + 50 * 1024 + CORE1_STACK;
    why = admit(64 * 1024, false);
    kb = why && strstr(why, "-m ") ? strtoul(strstr(why, "-m ") + 3, NULL, 10) : 0;
    CHECK(kb > 24 && kb < 50);
    CHECK(admit((uint32_t)kb * 1024, false) == NULL);
    sram_free = HEAP_RESERVE + 20 * 1024 + CORE1_STACK;
    CHECK(!strcmp(admit(64 * 1024, false), SCRIPT_START_REFUSED));
}

TEST(a_connection_opening_keeps_its_room) {
    fresh();
    core1_mem_want_t want = lua_mem_want(64 * 1024, false);
    sram_free = sram_of(&want, want.arena) + 64 + HEAP_RESERVE;
    CHECK(admit(64 * 1024, false) == NULL);
    heap_reserve_opening(1);
    CHECK(admit(64 * 1024, false) != NULL);
    heap_reserve_opening(0);
}

// The taking can still fail after the check said yes: nothing is held then.
TEST(a_take_that_fails_holds_nothing) {
    fresh();
    core1_mem_want_t want = lua_mem_want(POOL, true);
    CHECK(!core1_mem_take(&want, &mem));
    CHECK(mem.block == NULL);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
    sram_free = HEAP_RESERVE;
    want = lua_mem_want(64 * 1024, true);
    CHECK(!core1_mem_take(&want, &mem));
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
    core1_mem_give(&mem);                   // nothing to give: nothing happens
    // No pool at all (a Plus 2 W whose PSRAM doesn't answer): an SRAM arena is still had.
    psheap_reset_for_test();
    sram_free = 400 * 1024;
    CHECK(!strcmp(admit(64 * 1024, true), SCRIPT_START_REFUSED_PSRAM));
    CHECK(admit(64 * 1024, false) == NULL);
}

static void parts(bool psram) {
    core1_mem_want_t want = {.tag = HEAP_LUA, .priv = 100, .told = 33, .stack = 8000, .block = 1000, .arena = 4096,
                             .pool = psram ? HEAP_POOL_PSRAM : HEAP_POOL_SRAM};
    CHECK(core1_mem_take(&want, &mem));
    CHECK_EQ((uintptr_t)mem.priv % CORE1_MEM_ALIGN, 0);
    CHECK_EQ(mem.priv_len, 128);
    CHECK(mem.told == mem.priv + 128);
    CHECK_EQ(mem.told_len, 64);
    CHECK(mem.stack == mem.told + 64 && mem.stack_len == 8000);
    CHECK(mem.block == mem.stack + 8000);
    CHECK_EQ(mem.block_len, 1024);
    CHECK_EQ(mem.arena == mem.block + 1024, !psram);
    // All of it is the task's to fill: past its end the pool's check would find it.
    memset(mem.priv, 0xff, (size_t)(mem.block + mem.block_len - mem.priv));
    memset(mem.arena, 0xff, mem.arena_len);
    // What core 0 may read for the task: its own three, whole or in part, and nothing past them.
    const struct { const uint8_t *at; size_t len; } own[] = {
        {mem.stack, mem.stack_len}, {mem.block, mem.block_len}, {mem.arena, mem.arena_len}};
    for (unsigned i = 0; i < 3; i++) {
        CHECK(core1_mem_owns(&mem, own[i].at, own[i].len) && core1_mem_owns(&mem, own[i].at + own[i].len - 1, 1));
        CHECK(!core1_mem_owns(&mem, own[i].at, own[i].len + 1) && !core1_mem_owns(&mem, own[i].at + 4, SIZE_MAX));
    }
    CHECK(!core1_mem_owns(&mem, mem.stack - 1, 1) && !core1_mem_owns(&mem, mem.stack - 1, 2));
    CHECK(!core1_mem_owns(&mem, mem.told, 1) && !core1_mem_owns(&mem, mem.priv, 1));
    CHECK(!core1_mem_owns(&mem, mem.arena + mem.arena_len, 1));
    CHECK(!core1_mem_owns(&mem, &mem, 1) && !core1_mem_owns(&mem, NULL, 1) && core1_mem_owns(&mem, NULL, 0));
    core1_mem_give(&mem);
    CHECK(!mem.priv && !mem.told && !mem.stack && !mem.block);
    CHECK(!core1_mem_owns(&mem, own[1].at, 1) && !core1_mem_owns(&mem, NULL, 1));
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
    CHECK(psheap_check());
}
TEST(parts_lie_side_by_side_on_borders_of_their_own) {
    both(parts);
}

TEST_MAIN(
    RUN(the_block_and_the_arena);
    RUN(arenas_start_at_one_place_in_the_cache);
    RUN(what_lies_aside);
    RUN(a_fast_stack_leaves_the_spare_room); RUN(a_stack_goes_to_psram_when_sram_is_short);
    RUN(a_large_arena_keeps_the_stack_in_sram);
    RUN(the_largest_arena_beside_a_stack_in_psram);
    RUN(every_block_is_in_the_arena);
    RUN(a_fragmented_arena_refuses_and_keeps_the_old_block);
    RUN(a_freed_block_is_used_again);
    RUN(the_one_block_that_fits_is_found);
    RUN(long_churn_leaves_the_arena_usable);
    RUN(a_lua_state_runs_in_the_arena);
    RUN(a_psram_start_asks_each_pool_for_its_part);
    RUN(a_psram_start_that_doesnt_fit_says_what_would);
    RUN(a_script_starts_again_after_blocks_that_stay);
    RUN(a_script_starts_again_in_its_own_hole);
    RUN(an_sram_start_that_doesnt_fit_says_what_would);
    RUN(a_connection_opening_keeps_its_room);
    RUN(a_take_that_fails_holds_nothing);
    RUN(parts_lie_side_by_side_on_borders_of_their_own);
)
