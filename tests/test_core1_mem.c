// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/core1_mem.c: where the parts of a task's memory lie, what fits, and that the end gives
// all of it back.

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "core/core1.h"
#include "core/core1_mem.h"
#include "core/core1_user.h"
#include "core/heap.h"
#include "core/heaptag.h"
#include "core/psheap.h"
#include "native/box_check.h"
#include "test.h"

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

// In PSRAM they all start at the same place in the cache, whatever their size and whoever came first, and the largest
// one that is said to fit does.
TEST(arenas_start_at_one_place_in_the_cache) {
    fresh();
    core1_mem_t a[3];
    core1_mem_want_t w = {.tag = HEAP_NATIVE, .block = 1024, .arena = 100 * 1024, .pool = HEAP_POOL_PSRAM};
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
    CHECK_EQ(heap_tag_used(HEAP_NATIVE), 0);
}

// What lies aside is in the same piece of PSRAM, below all that a task may touch, whole regions' lines of its own; it is
// wiped when it goes back, and nothing of a task's reaches it.
TEST(what_lies_aside) {
    fresh();
    for (int stack = 0; stack < 2; stack++) {
        core1_mem_t a, b;
        core1_mem_want_t w = {.tag = HEAP_NATIVE, .block = 1024, .stack = stack ? 5000 : 0, .stack_psram = stack, .aside = 7001,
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
        CHECK_EQ(heap_tag_used(HEAP_NATIVE), 0);
    }
    // It counts in what is asked of the pool, and the largest arena that is said to fit does, with it.
    core1_mem_t a;
    core1_mem_want_t w = {.tag = HEAP_NATIVE, .block = 64, .aside = 7001, .arena = 1u << 30, .pool = HEAP_POOL_PSRAM};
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
    CHECK_EQ(heap_tag_used(HEAP_NATIVE), 0);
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

// With the stack there the largest arena that is said to fit does, and it is smaller by just that stack.
TEST(the_largest_arena_beside_a_stack_in_psram) {
    fresh();
    core1_mem_want_t w = {.tag = HEAP_NATIVE, .block = 1024, .stack = CORE1_STACK, .stack_psram = true, .pool = HEAP_POOL_PSRAM};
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
    CHECK_EQ(heap_tag_used(HEAP_NATIVE), 0);
    CHECK(psheap_check());
}

// The taking can still fail after the check said yes: nothing is held then.
TEST(a_take_that_fails_holds_nothing) {
    fresh();
    core1_mem_want_t want = {.tag = HEAP_NATIVE, .stack = 8000, .block = 1000, .arena = POOL, .pool = HEAP_POOL_PSRAM};
    CHECK(!core1_mem_take(&want, &mem));
    CHECK(mem.block == NULL);
    CHECK_EQ(heap_tag_used(HEAP_NATIVE), 0);
    sram_free = HEAP_RESERVE;
    want.arena = 4096;
    CHECK(!core1_mem_take(&want, &mem));
    CHECK_EQ(heap_tag_used(HEAP_NATIVE), 0);
    core1_mem_give(&mem);                   // nothing to give: nothing happens
    // No pool at all (a Plus 2 W whose PSRAM doesn't answer): an SRAM arena is still had.
    psheap_reset_for_test();
    sram_free = 400 * 1024;
    CHECK(!core1_mem_take(&want, &mem));
    want.pool = HEAP_POOL_SRAM;
    CHECK(core1_mem_take(&want, &mem));
    core1_mem_give(&mem);
    CHECK_EQ(heap_tag_used(HEAP_NATIVE), 0);
}

static void parts(bool psram) {
    core1_mem_want_t want = {.tag = HEAP_NATIVE, .priv = 100, .told = 33, .stack = 8000, .block = 1000, .arena = 4096,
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
    CHECK_EQ(heap_tag_used(HEAP_NATIVE), 0);
    CHECK(psheap_check());
}
TEST(parts_lie_side_by_side_on_borders_of_their_own) {
    fresh();
    parts(true);
    parts(false);
}

TEST_MAIN(
    RUN(arenas_start_at_one_place_in_the_cache);
    RUN(what_lies_aside);
    RUN(the_largest_arena_beside_a_stack_in_psram);
    RUN(a_take_that_fails_holds_nothing);
    RUN(parts_lie_side_by_side_on_borders_of_their_own);
)
