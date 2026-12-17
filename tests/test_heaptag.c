// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host tests for src/core/heaptag.c: heap use by feature.

#include "core/heaptag.h"
#include "core/heap.h"

#include "test.h"

TEST(alloc_and_release) {
    size_t peak0 = heap_tag_peak(HEAP_FILES);
    CHECK_EQ(heap_tag_used(HEAP_FILES), 0);
    char *a = heap_alloc(HEAP_FILES, 1000);
    CHECK(a != NULL);
    size_t one = heap_tag_used(HEAP_FILES);
    CHECK(one >= 1000);                             // the usable size, at least what was asked
    char *b = heap_zalloc(HEAP_FILES, 500);
    CHECK(b != NULL);
    for (int i = 0; i < 500; i++)
        CHECK(b[i] == 0);
    size_t two = heap_tag_used(HEAP_FILES);
    CHECK(two >= one + 500);
    CHECK_EQ(heap_tag_peak(HEAP_FILES), two > peak0 ? two : peak0);
    heap_release(HEAP_FILES, a);
    CHECK_EQ(heap_tag_used(HEAP_FILES), two - one);
    heap_release(HEAP_FILES, b);
    CHECK_EQ(heap_tag_used(HEAP_FILES), 0);
    CHECK_EQ(heap_tag_peak(HEAP_FILES), two);       // the peak stays
    heap_release(HEAP_FILES, NULL);                 // like free(NULL)
    CHECK_EQ(heap_tag_used(HEAP_FILES), 0);
}

TEST(tags_are_separate) {
    void *a = heap_alloc(HEAP_EDIT, 64);
    void *b = heap_alloc(HEAP_HTTP, 4096);
    CHECK(heap_tag_used(HEAP_EDIT) >= 64 && heap_tag_used(HEAP_EDIT) < 4096);
    CHECK(heap_tag_used(HEAP_HTTP) >= 4096);
    CHECK_EQ(heap_tag_used(HEAP_TIME), 0);
    heap_release(HEAP_EDIT, a);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    CHECK(heap_tag_used(HEAP_HTTP) >= 4096);
    heap_release(HEAP_HTTP, b);
    CHECK_EQ(heap_tag_used(HEAP_HTTP), 0);
}

TEST(realloc_follows_the_size) {
    char *p = heap_realloc(HEAP_LUA, NULL, 100);    // like malloc
    CHECK(p != NULL);
    memset(p, 'x', 100);
    size_t small = heap_tag_used(HEAP_LUA);
    CHECK(small >= 100);
    p = heap_realloc(HEAP_LUA, p, 20000);
    CHECK(p != NULL && p[0] == 'x' && p[99] == 'x');
    size_t big = heap_tag_used(HEAP_LUA);
    CHECK(big >= 20000);
    CHECK_EQ(heap_tag_peak(HEAP_LUA), big);
    p = heap_realloc(HEAP_LUA, p, 50);
    CHECK(p != NULL && p[0] == 'x' && p[49] == 'x');
    CHECK(heap_tag_used(HEAP_LUA) >= 50 && heap_tag_used(HEAP_LUA) <= big);
    CHECK_EQ(heap_tag_peak(HEAP_LUA), big);
    CHECK(heap_realloc(HEAP_LUA, p, 0) == NULL);    // releases
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
    CHECK(heap_realloc(HEAP_LUA, NULL, 0) == NULL);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
}

// heap_free() as the board's heap would say it (heaptag.c reads it through a weak reference).
static size_t free_now = SIZE_MAX;
size_t heap_free(void) {
    return free_now;
}

// A block that grows may move: its whole new size must leave the reserve free, not only the
// growth (#762). Shrinking needs no room.
TEST(reserved_realloc_counts_the_whole_block) {
    char *p = heap_alloc_reserved(HEAP_EDIT, 16 * 1024);
    CHECK(p != NULL);
    free_now = HEAP_RESERVE + 20 * 1024;        // room for the growth (16 KB), not the new block
    char *q = heap_realloc_reserved(HEAP_EDIT, p, 32 * 1024);
    CHECK(q == NULL);
    if (q)
        p = q;                                  // (refused: p is still the block)
    free_now = HEAP_RESERVE + 32 * 1024;
    q = heap_realloc_reserved(HEAP_EDIT, p, 32 * 1024);
    CHECK(q != NULL);
    free_now = 0;
    q = heap_realloc_reserved(HEAP_EDIT, q, 1024);
    CHECK(q != NULL);
    free_now = SIZE_MAX;
    heap_release(HEAP_EDIT, q);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// The directory tables' side of an admission (files/dirtable.c in the firmware; weak in heaptag.c):
// giving their memory back here frees `reclaimable`.
void dirtable_reclaim(void);
static size_t reclaimable;
static unsigned reclaims;
void dirtable_reclaim(void) {
    reclaims++;
    free_now += reclaimable;
    reclaimable = 0;
}

// An admission that checks the heap itself asks the tables first when it's short (#1008 §3.5).
TEST(an_admission_short_of_memory_reclaims_and_looks_again) {
    free_now = 100000;
    reclaims = 0;
    reclaimable = 32000;
    CHECK(heap_admits(100000));             // room: the tables aren't asked
    CHECK_EQ(reclaims, 0);
    CHECK(heap_admits(120000));             // short: the tables give 32000 back, then it fits
    CHECK_EQ(reclaims, 1);
    CHECK_EQ(free_now, 132000);
    CHECK(!heap_admits(200000));            // short even then: refused, the tables asked
    CHECK_EQ(reclaims, 2);
    free_now = SIZE_MAX;
}

// A main-loop caller refused memory asks the tables and tries once more (#1081).
TEST(an_allocation_refused_reclaims_and_tries_again) {
    free_now = HEAP_RESERVE + 1000;
    reclaims = 0;
    reclaimable = 0;
    char *p = heap_alloc_or_reclaim(HEAP_EDIT, 500);    // room: the tables aren't asked
    CHECK(p != NULL);
    CHECK_EQ(reclaims, 0);
    reclaimable = 4000;
    char *q = heap_realloc_or_reclaim(HEAP_EDIT, p, 3000);  // short: the tables give 4000 back
    CHECK(q != NULL);
    CHECK_EQ(reclaims, 1);
    p = q;
    free_now = HEAP_RESERVE + 1000;
    reclaimable = 1000;
    q = heap_realloc_or_reclaim(HEAP_EDIT, p, 8000);    // short even then: refused, p kept
    CHECK(q == NULL);
    CHECK_EQ(reclaims, 2);
    CHECK(heap_alloc_or_reclaim(HEAP_FILES, 8000) == NULL);
    CHECK_EQ(reclaims, 3);
    CHECK_EQ(heap_tag_used(HEAP_FILES), 0);
    free_now = SIZE_MAX;
    heap_release(HEAP_EDIT, p);                         // still the block
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// Off core 0's main loop (core 1, an interrupt handler) the tables aren't asked: pressure only,
// and they go at the next poll (#1088).
void dirtable_pressure(void);
static unsigned pressures;
void dirtable_pressure(void) {
    pressures++;
}
static bool main_thread = true;
bool heap_main_thread(void) {
    return main_thread;
}

TEST(off_the_main_loop_a_reclaim_only_raises_pressure) {
    free_now = HEAP_RESERVE + 1000;
    reclaims = pressures = 0;
    reclaimable = 4000;
    main_thread = false;
    CHECK(heap_alloc_or_reclaim(HEAP_EDIT, 3000) == NULL);
    CHECK_EQ(reclaims, 0);
    CHECK(pressures >= 1);                  // the refusal's, and the reclaim's
    CHECK(!heap_admits(HEAP_RESERVE + 3000));
    CHECK_EQ(reclaims, 0);
    main_thread = true;
    void *p = heap_alloc_or_reclaim(HEAP_EDIT, 3000);
    CHECK(p != NULL);
    CHECK_EQ(reclaims, 1);
    free_now = SIZE_MAX;
    heap_release(HEAP_EDIT, p);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// The unreserved form without PSRAM: exactly heap_alloc(), into the reserve if need be, with no
// pressure and no fallback counted (a Pico 2 W behaves as before, psram.md §4.3).
TEST(without_psram_unreserved_bulk_is_heap_alloc) {
    size_t fb = heap_bulk_fallbacks();
    pressures = 0;
    free_now = HEAP_RESERVE + 500;
    void *p = heap_alloc_bulk_unreserved(HEAP_FILES, 1000);
    char *z = heap_zalloc_bulk_unreserved(HEAP_FILES, 64);
    CHECK(p != NULL && z != NULL);
    CHECK_EQ(heap_pool_of(p), HEAP_POOL_SRAM);
    for (int i = 0; i < 64; i++)
        if (z[i])
            CHECK(!"not zeroed");
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    CHECK_EQ(pressures, 0);
    free_now = SIZE_MAX;
    heap_release(HEAP_FILES, p);
    heap_release(HEAP_FILES, z);
    CHECK_EQ(heap_tag_used(HEAP_FILES), 0);
}

// A board without PSRAM (no core/psheap.c here, as on the Pico 2 W): every class is SRAM, and
// every HEAP_BULK request is a fallback that keeps the reserve (psram.md §4.3).
TEST(without_psram_bulk_is_sram_keeping_the_reserve) {
    CHECK(heap_pool_ready(HEAP_POOL_SRAM));
    CHECK(!heap_pool_ready(HEAP_POOL_PSRAM));
    CHECK_EQ(heap_pool_free(HEAP_POOL_PSRAM), 0);
    CHECK_EQ(heap_pool_largest_free(HEAP_POOL_PSRAM), 0);
    size_t fb = heap_bulk_fallbacks();
    void *p = heap_alloc_in(HEAP_FILES, HEAP_BULK, 1000);
    CHECK(p != NULL);
    CHECK_EQ(heap_pool_of(p), HEAP_POOL_SRAM);
    CHECK_EQ(heap_bulk_fallbacks(), fb + 1);
    CHECK_EQ(heap_tag_used_in(HEAP_FILES, HEAP_POOL_SRAM), heap_tag_used(HEAP_FILES));
    CHECK_EQ(heap_tag_used_in(HEAP_FILES, HEAP_POOL_PSRAM), 0);
    free_now = HEAP_RESERVE + 500;
    CHECK(heap_alloc_in(HEAP_FILES, HEAP_BULK, 1000) == NULL);      // not into the reserve
    void *f = heap_alloc_in(HEAP_FILES, HEAP_FAST, 1000);  // HEAP_FAST is heap_alloc(): no check
    CHECK(f != NULL);
    heap_release(HEAP_FILES, f);
    free_now = SIZE_MAX;
    heap_release(HEAP_FILES, p);
    void *r = heap_realloc_in(HEAP_FILES, HEAP_BULK, NULL, 300);
    CHECK(r != NULL);
    heap_release(HEAP_FILES, r);
}

// No PSRAM here: from the pool is nothing, and the pool's figures are 0.
TEST(without_psram_from_the_pool_is_nothing) {
    CHECK(heap_alloc_from(HEAP_HEALTH, HEAP_POOL_PSRAM, 100) == NULL);
    heap_pool_info_t i = heap_pool_info(HEAP_POOL_PSRAM);
    CHECK(i.total == 0 && i.used == 0 && i.free == 0 && i.largest == 0);
    void *s = heap_alloc_from(HEAP_HEALTH, HEAP_POOL_SRAM, 100);
    CHECK(s != NULL);
    heap_release(HEAP_HEALTH, s);
    CHECK_EQ(heap_tag_used(HEAP_HEALTH), 0);
}

TEST(strdup_counts) {
    char *s = heap_strdup(HEAP_NET, "print('hello')");
    CHECK(s != NULL && !strcmp(s, "print('hello')"));
    CHECK(heap_tag_used(HEAP_NET) >= 15);
    heap_release(HEAP_NET, s);
    CHECK_EQ(heap_tag_used(HEAP_NET), 0);
}

TEST(names) {
    for (int t = 0; t < HEAP_TAGS; t++)
        CHECK(heap_tag_name((heap_tag_t)t) != NULL && strlen(heap_tag_name((heap_tag_t)t)) <= 8);
    CHECK(!strcmp(heap_tag_name(HEAP_NET), "ssh/tls"));
    CHECK(!strcmp(heap_tag_name(HEAP_CERTS), "certs"));
}

// The host tests build with every feature on: every tag is listed.
TEST(all_built_in_the_full_build) {
    for (int t = 0; t < HEAP_TAGS; t++)
        CHECK(heap_tag_built((heap_tag_t)t));
}

// Without a PSRAM pool every HEAP_BULK byte lands in SRAM, so an admission check counts it all.
TEST(bulk_sram_part_without_a_pool) {
    CHECK_EQ(heap_bulk_sram(0), 0);
    CHECK_EQ(heap_bulk_sram(32768), 32768);
}

TEST_MAIN(
    RUN(alloc_and_release);
    RUN(tags_are_separate);
    RUN(realloc_follows_the_size);
    RUN(reserved_realloc_counts_the_whole_block);
    RUN(an_admission_short_of_memory_reclaims_and_looks_again);
    RUN(an_allocation_refused_reclaims_and_tries_again);
    RUN(off_the_main_loop_a_reclaim_only_raises_pressure);
    RUN(without_psram_bulk_is_sram_keeping_the_reserve);
    RUN(without_psram_from_the_pool_is_nothing);
    RUN(strdup_counts);
    RUN(bulk_sram_part_without_a_pool);
    RUN(without_psram_unreserved_bulk_is_heap_alloc);
    RUN(names);
    RUN(all_built_in_the_full_build);
)
