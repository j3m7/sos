// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host tests for src/core/memhold.c's PSRAM side (`mem hold psram`, docs/design/psram.md §9,
// #1120): blocks from the pool only, under HEAP_HEALTH's psram column, released into the pool
// they came from, and the per-pool figures. The pool is core/psheap.c over a buffer.

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/memhold.h"
#include "core/psheap.h"

#include <stdint.h>
#include <stdlib.h>

#include "pico/time.h"
#include "test.h"

#define POOL (256 * 1024)
static _Alignas(16) uint64_t region[POOL / sizeof(uint64_t)];

static uint64_t now_us;
uint64_t time_us_64(void) {
    return now_us;
}

// SRAM as heaptag.c sees it (weak there): plenty, so nothing here is about SRAM's reserve.
size_t heap_free(void) {
    return 1u << 30;
}
heap_info_t heap_info(void) {
    return (heap_info_t){.total = 1u << 30};
}

void psheap_lock_enter(void) {}
void psheap_lock_exit(void) {}

static void fresh(void) {
    memhold_release();
    psheap_reset_for_test();
    CHECK(psheap_init(region, sizeof(region)));
}

TEST(block_comes_from_the_pool_under_health) {
    fresh();
    size_t pool_before = heap_pool_info(HEAP_POOL_PSRAM).used;
    CHECK(memhold_block_psram(10000));
    CHECK_EQ(memhold_count_in(HEAP_POOL_PSRAM), 1);
    CHECK_EQ(memhold_count_in(HEAP_POOL_SRAM), 0);
    CHECK_EQ(memhold_bytes_in(HEAP_POOL_PSRAM), 10000);
    CHECK_EQ(memhold_bytes_in(HEAP_POOL_SRAM), 0);
    CHECK_EQ(heap_tag_used_in(HEAP_HEALTH, HEAP_POOL_PSRAM), 10000);
    CHECK_EQ(heap_tag_used_in(HEAP_HEALTH, HEAP_POOL_SRAM), 0);
    CHECK(heap_pool_info(HEAP_POOL_PSRAM).used > pool_before);
    CHECK_EQ(memhold_release(), 10000);
    CHECK_EQ(heap_tag_used(HEAP_HEALTH), 0);
    CHECK_EQ(heap_pool_info(HEAP_POOL_PSRAM).used, pool_before);
    CHECK(psheap_check());
}

TEST(too_big_is_refused_not_taken_from_sram) {
    fresh();
    size_t fallbacks = heap_bulk_fallbacks();
    CHECK(!memhold_block_psram(POOL + 1));
    CHECK(!memhold_block_psram(0));
    CHECK_EQ(memhold_count(), 0);
    CHECK_EQ(heap_tag_used(HEAP_HEALTH), 0);
    CHECK_EQ(heap_bulk_fallbacks(), fallbacks);         // one pool, no fallback
}

TEST(leave_keeps_about_that_much_free) {
    fresh();
    size_t taken = memhold_leave_psram(16 * 1024);
    heap_pool_info_t p = heap_pool_info(HEAP_POOL_PSRAM);
    CHECK(taken > 0);
    CHECK(p.free + 16 >= 16 * 1024);                   // a block header or so either way, as in SRAM
    CHECK(p.free <= 16 * 1024 + 64 * (size_t)memhold_count_in(HEAP_POOL_PSRAM) + 64);
    CHECK_EQ(memhold_bytes_in(HEAP_POOL_PSRAM), taken);
    memhold_release();
    CHECK(memhold_leave_psram(0) > 0);                  // the whole pool
    CHECK(heap_pool_info(HEAP_POOL_PSRAM).largest < 64);
    memhold_release();
    CHECK_EQ(heap_tag_used(HEAP_HEALTH), 0);
    CHECK(psheap_check());
}

TEST(both_pools_released_each_into_its_own) {
    fresh();
    CHECK(memhold_block(4096));                         // SRAM: plain malloc, untagged
    CHECK(memhold_block_psram(8192));
    CHECK(memhold_block(100));
    CHECK_EQ(memhold_count(), 3);
    CHECK_EQ(memhold_count_in(HEAP_POOL_SRAM), 2);
    CHECK_EQ(memhold_bytes_in(HEAP_POOL_SRAM), 4196);
    CHECK_EQ(heap_tag_used_in(HEAP_HEALTH, HEAP_POOL_SRAM), 0);
    // The first is SRAM's; then the PSRAM block is first.
    CHECK_EQ(memhold_first_pool(), HEAP_POOL_SRAM);
    CHECK_EQ(memhold_release_first(0), 4096);
    CHECK_EQ(memhold_first_pool(), HEAP_POOL_PSRAM);
    CHECK_EQ(memhold_release_first(0), 8192);
    CHECK_EQ(heap_tag_used(HEAP_HEALTH), 0);
    CHECK_EQ(memhold_count_in(HEAP_POOL_PSRAM), 0);
    CHECK_EQ(memhold_first_pool(), HEAP_POOL_SRAM);
    CHECK_EQ(memhold_release(), 100);
    CHECK_EQ(memhold_first_pool(), HEAP_POOL_SRAM);     // none held
    CHECK(psheap_check());
}

TEST(delayed_release_frees_a_psram_block) {
    fresh();
    CHECK(memhold_block_psram(2048));
    now_us = 1000;
    CHECK_EQ(memhold_release_first(500), 2048);
    memhold_poll();
    CHECK_EQ(memhold_count(), 1);                       // not due yet
    now_us += 500 * 1000;
    memhold_poll();
    CHECK_EQ(memhold_count(), 0);
    CHECK_EQ(heap_tag_used(HEAP_HEALTH), 0);
}

TEST(full_list_gives_the_block_back) {
    fresh();
    for (int i = 0; i < MEMHOLD_MAX_BLOCKS; i++)
        CHECK(memhold_block_psram(64));
    size_t used = heap_tag_used(HEAP_HEALTH);
    CHECK(!memhold_block_psram(64));
    CHECK_EQ(heap_tag_used(HEAP_HEALTH), used);         // nothing leaked
    memhold_release();
    CHECK_EQ(heap_tag_used(HEAP_HEALTH), 0);
}

TEST_MAIN(
    RUN(block_comes_from_the_pool_under_health);
    RUN(too_big_is_refused_not_taken_from_sram);
    RUN(leave_keeps_about_that_much_free);
    RUN(both_pools_released_each_into_its_own);
    RUN(delayed_release_frees_a_psram_block);
    RUN(full_list_gives_the_block_back);
)
