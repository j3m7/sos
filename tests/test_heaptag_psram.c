// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host tests for src/core/heaptag.c on a board with a PSRAM pool (core/psheap.c over a buffer):
// classes, pools, counters per pool and the fallback to SRAM (docs/design/psram.md §4).
// test_heaptag.c is the board without one.

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/psheap.h"

#include <stdint.h>
#include <stdlib.h>

#include "test.h"

#define POOL (256 * 1024)
static _Alignas(16) uint64_t region[POOL / sizeof(uint64_t)];

// SRAM's free bytes as the board's heap would say them (weak in heaptag.c).
static size_t free_now = SIZE_MAX;
size_t heap_free(void) {
    return free_now;
}

static unsigned pressures;
void dirtable_pressure(void);
void dirtable_pressure(void) {
    pressures++;
}

// Take all the pool will give, under HEAP_HEALTH; give it back with drain().
static void *fill[64];
static void fill_pool(void) {
    int i = 0;
    for (size_t big; (big = psheap_largest_free()) && i < 64; i++) {
        fill[i] = heap_alloc_in(HEAP_HEALTH, HEAP_BULK, big);
        CHECK(fill[i] != NULL && psheap_owns(fill[i]));
    }
    CHECK(psheap_largest_free() == 0);
}

static void drain(void) {
    for (int i = 0; i < 64; i++) {
        heap_release(HEAP_HEALTH, fill[i]);
        fill[i] = NULL;
    }
}

static void fresh(void) {
    psheap_reset_for_test();
    CHECK(psheap_init(region, POOL));
    free_now = SIZE_MAX;
    pressures = 0;
}

TEST(bulk_goes_to_the_pool_and_counts_there) {
    fresh();
    CHECK(heap_pool_ready(HEAP_POOL_SRAM) && heap_pool_ready(HEAP_POOL_PSRAM));
    size_t fb = heap_bulk_fallbacks();
    char *p = heap_alloc_in(HEAP_FILES, HEAP_BULK, 10000);
    CHECK(p != NULL && psheap_owns(p));
    CHECK_EQ(heap_pool_of(p), HEAP_POOL_PSRAM);
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    CHECK(heap_tag_used(HEAP_FILES) >= 10000);
    CHECK_EQ(heap_tag_used_in(HEAP_FILES, HEAP_POOL_PSRAM), heap_tag_used(HEAP_FILES));
    CHECK_EQ(heap_tag_used_in(HEAP_FILES, HEAP_POOL_SRAM), 0);
    char *s = heap_alloc(HEAP_FILES, 500);                  // HEAP_FAST: SRAM
    CHECK(s != NULL && !psheap_owns(s));
    CHECK(heap_tag_used_in(HEAP_FILES, HEAP_POOL_SRAM) >= 500);
    CHECK_EQ(heap_tag_used(HEAP_FILES), heap_tag_used_in(HEAP_FILES, HEAP_POOL_SRAM) +
             heap_tag_used_in(HEAP_FILES, HEAP_POOL_PSRAM));
    heap_release(HEAP_FILES, p);                            // the address says which pool
    CHECK_EQ(heap_tag_used_in(HEAP_FILES, HEAP_POOL_PSRAM), 0);
    CHECK_EQ(psheap_used_bytes(), 0);
    heap_release(HEAP_FILES, s);
    CHECK_EQ(heap_tag_used(HEAP_FILES), 0);
}

TEST(fast_and_internal_stay_in_sram) {
    fresh();
    void *a = heap_alloc_in(HEAP_EDIT, HEAP_FAST, 1000);
    void *b = heap_alloc_in(HEAP_EDIT, HEAP_INTERNAL, 1000);
    void *c = heap_zalloc_in(HEAP_EDIT, HEAP_INTERNAL, 1000);
    CHECK(a && b && c && !psheap_owns(a) && !psheap_owns(b) && !psheap_owns(c));
    CHECK_EQ(psheap_used_bytes(), 0);
    heap_release(HEAP_EDIT, a);
    heap_release(HEAP_EDIT, b);
    heap_release(HEAP_EDIT, c);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// HEAP_NET is wolfSSL's: a release build keeps it in SRAM (a test build stops, §4.5).
TEST(net_never_goes_to_the_pool) {
    fresh();
    void *p = heap_alloc_in(HEAP_NET, HEAP_BULK, 1000);
    CHECK(p != NULL && !psheap_owns(p));
    heap_release(HEAP_NET, p);
    CHECK_EQ(heap_tag_used(HEAP_NET), 0);
}

TEST(zalloc_in_the_pool_is_zero) {
    fresh();
    char *p = heap_alloc_in(HEAP_HEALTH, HEAP_BULK, 4096);
    memset(p, 0xa5, 4096);
    heap_release(HEAP_HEALTH, p);
    char *z = heap_zalloc_in(HEAP_HEALTH, HEAP_BULK, 4096);  // likely the same block again
    CHECK(z != NULL && psheap_owns(z));
    for (int i = 0; i < 4096; i++)
        if (z[i])
            CHECK(!"not zeroed");
    heap_release(HEAP_HEALTH, z);
}

// A full pool: SRAM, counted, and never into the reserve (§4.3).
TEST(a_full_pool_falls_back_keeping_the_reserve) {
    fresh();
    fill_pool();
    size_t fb = heap_bulk_fallbacks();
    void *p = heap_alloc_in(HEAP_HEALTH, HEAP_BULK, POOL);
    CHECK(p != NULL && !psheap_owns(p));                    // SRAM had room
    CHECK_EQ(heap_bulk_fallbacks(), fb + 1);
    CHECK(heap_tag_used_in(HEAP_HEALTH, HEAP_POOL_SRAM) >= POOL);
    heap_release(HEAP_HEALTH, p);
    free_now = HEAP_RESERVE + 1000;                         // SRAM short of n beyond the reserve
    CHECK(heap_alloc_in(HEAP_HEALTH, HEAP_BULK, 2000) == NULL);
    CHECK(heap_zalloc_in(HEAP_HEALTH, HEAP_BULK, 2000) == NULL);
    CHECK(heap_alloc_reserved_in(HEAP_HEALTH, HEAP_BULK, 2000) == NULL);
    CHECK_EQ(heap_bulk_fallbacks(), fb + 4);
    CHECK(pressures >= 1);                                  // an SRAM refusal: SRAM's tables
    void *beside = heap_alloc_in(HEAP_HEALTH, HEAP_BULK, 500);  // fits beside the reserve
    CHECK(beside != NULL && !psheap_owns(beside));
    free_now = SIZE_MAX;
    heap_release(HEAP_HEALTH, beside);
    drain();
    CHECK_EQ(heap_tag_used(HEAP_HEALTH), 0);
}

// The pool refusing raises no pressure: SRAM's tables giving memory back doesn't help it.
TEST(a_pool_refusal_raises_no_pressure) {
    fresh();
    void *all = heap_alloc_in(HEAP_HEALTH, HEAP_BULK, psheap_largest_free());
    CHECK(psheap_owns(all));
    char *grow = heap_realloc_reserved(HEAP_HEALTH, all, POOL * 2);
    CHECK(grow == NULL);
    grow = heap_realloc_or_reclaim(HEAP_HEALTH, all, POOL * 2);
    CHECK(grow == NULL);
    CHECK_EQ(pressures, 0);
    heap_release(HEAP_HEALTH, all);
    CHECK_EQ(heap_tag_used(HEAP_HEALTH), 0);
}

// A block stays in its pool: grown in place, or moved within the pool; never to SRAM (§4.2).
TEST(realloc_stays_in_the_pool) {
    fresh();
    char *p = heap_realloc_in(HEAP_LUA, HEAP_BULK, NULL, 100);
    CHECK(p != NULL && psheap_owns(p));
    memset(p, 'x', 100);
    char *wall = heap_alloc_in(HEAP_LUA, HEAP_BULK, 100);  // after p: p must move to grow
    CHECK(psheap_owns(wall));
    char *q = heap_realloc(HEAP_LUA, p, 20000);
    CHECK(q != NULL && psheap_owns(q));
    CHECK(q[0] == 'x' && q[99] == 'x');
    CHECK_EQ(heap_tag_used_in(HEAP_LUA, HEAP_POOL_PSRAM), heap_tag_used(HEAP_LUA));
    CHECK_EQ(heap_tag_used(HEAP_LUA), psheap_usable(q) + psheap_usable(wall));
    q = heap_realloc(HEAP_LUA, q, 50);                      // shrink
    CHECK(q != NULL && psheap_owns(q) && q[49] == 'x');
    CHECK_EQ(heap_tag_used(HEAP_LUA), psheap_usable(q) + psheap_usable(wall));
    CHECK(heap_realloc(HEAP_LUA, q, POOL * 2) == NULL);    // too big: kept, not moved to SRAM
    CHECK(q[49] == 'x');
    CHECK(heap_realloc_in(HEAP_LUA, HEAP_BULK, q, 0) == NULL);  // releases
    heap_release(HEAP_LUA, wall);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
    CHECK_EQ(psheap_used_bytes(), 0);
    CHECK(heap_tag_peak(HEAP_LUA) >= 20000);
}

// An SRAM block's resize is SRAM's as before, reserve included, with a pool present.
TEST(sram_blocks_keep_their_rules) {
    fresh();
    char *p = heap_alloc(HEAP_EDIT, 16 * 1024);
    free_now = HEAP_RESERVE + 20 * 1024;
    CHECK(heap_realloc_reserved(HEAP_EDIT, p, 32 * 1024) == NULL);
    free_now = SIZE_MAX;
    char *q = heap_realloc(HEAP_EDIT, p, 32 * 1024);
    CHECK(q != NULL && !psheap_owns(q));
    heap_release(HEAP_EDIT, q);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

TEST(pool_figures) {
    fresh();
    CHECK_EQ(heap_pool_free(HEAP_POOL_PSRAM), psheap_free_bytes());
    CHECK_EQ(heap_pool_largest_free(HEAP_POOL_PSRAM), psheap_largest_free());
    CHECK_EQ(heap_pool_free(HEAP_POOL_SRAM), SIZE_MAX);      // heap_free()
    CHECK_EQ(heap_pool_largest_free(HEAP_POOL_SRAM), 0);     // no heap_largest_free() here
    void *p = heap_alloc_in(HEAP_FILES, HEAP_BULK, 30000);
    CHECK(heap_pool_free(HEAP_POOL_PSRAM) <= psheap_size() - 30000);
    heap_release(HEAP_FILES, p);
}

TEST_MAIN(
    RUN(bulk_goes_to_the_pool_and_counts_there);
    RUN(fast_and_internal_stay_in_sram);
    RUN(net_never_goes_to_the_pool);
    RUN(zalloc_in_the_pool_is_zero);
    RUN(a_full_pool_falls_back_keeping_the_reserve);
    RUN(a_pool_refusal_raises_no_pressure);
    RUN(realloc_stays_in_the_pool);
    RUN(sram_blocks_keep_their_rules);
    RUN(pool_figures);
)
