// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host tests for src/core/heaptag.c on a board with a PSRAM pool (core/psheap.c over a buffer):
// classes, pools, counters per pool and the fallback to SRAM (docs/design/psram.md §4).
// test_heaptag.c is the board without one.

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/psheap.h"
#include "fs/fs.h"

#include <stdint.h>
#include <stdlib.h>

#include "test.h"

#define POOL (256 * 1024)
static _Alignas(16) uint64_t region[POOL / sizeof(uint64_t)];

// SRAM's free bytes as the board's heap would say them (weak in heaptag.c), and how often
// they were asked: a reserve check reads them.
static size_t free_now = SIZE_MAX;
static unsigned free_asks;
size_t heap_free(void) {
    free_asks++;
    return free_now;
}

// SRAM's whole heap, for heaptag.c's "more than SRAM could ever give" (weak there).
static size_t sram_total = 512 * 1024;
heap_info_t heap_info(void) {
    return (heap_info_t){.total = sram_total};
}

// psheap's lock, counted: each call takes it on its own, never nested, never held between calls
// (a move's copy runs without it, psram.md §4.6).
static unsigned lock_depth, lock_max, lock_takes;
void psheap_lock_enter(void) {
    lock_takes++;
    if (++lock_depth > lock_max)
        lock_max = lock_depth;
}
void psheap_lock_exit(void) {
    CHECK(lock_depth > 0);
    lock_depth--;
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
    void *beside = heap_alloc_in(HEAP_HEALTH, HEAP_BULK, 500);  // fits beside the reserve
    CHECK(beside != NULL && !psheap_owns(beside));
    free_now = SIZE_MAX;
    heap_release(HEAP_HEALTH, beside);
    drain();
    CHECK_EQ(heap_tag_used(HEAP_HEALTH), 0);
}

// The unreserved form: the pool first; a full pool sends it to SRAM, counted, into the reserve if
// need be, as the plain heap_alloc() it replaces.
TEST(unreserved_bulk_uses_the_pool_then_sram) {
    fresh();
    char *p = heap_alloc_bulk_unreserved(HEAP_HEALTH, 1000);
    CHECK(p != NULL && psheap_owns(p));
    memset(p, 0x5a, 1000);
    heap_release(HEAP_HEALTH, p);
    char *zp = heap_zalloc_bulk_unreserved(HEAP_HEALTH, 1000);   // the same block, likely
    CHECK(zp != NULL && psheap_owns(zp));
    for (int i = 0; i < 1000; i++)
        if (zp[i])
            CHECK(!"not zeroed");
    heap_release(HEAP_HEALTH, zp);
    fill_pool();
    size_t fb = heap_bulk_fallbacks();
    free_now = HEAP_RESERVE + 1000;                         // SRAM short of n beyond the reserve
    void *a = heap_alloc_bulk_unreserved(HEAP_HEALTH, 2000);
    void *z = heap_zalloc_bulk_unreserved(HEAP_HEALTH, 2000);
    CHECK(a != NULL && !psheap_owns(a));
    CHECK(z != NULL && !psheap_owns(z));
    CHECK_EQ(heap_bulk_fallbacks(), fb + 2);
    free_now = SIZE_MAX;
    heap_release(HEAP_HEALTH, a);
    heap_release(HEAP_HEALTH, z);
    drain();
    CHECK_EQ(heap_tag_used(HEAP_HEALTH), 0);
}

// fs/fs.h's FS_HEAP_FILES for a block no start check counts (fs_files_alloc(): cp, du, tail, the
// checksums, man's jobs, mail drafts): the pool first; a full pool sends it to SRAM with no reserve
// kept, as the plain allocation it was before; heap_alloc_in(FS_HEAP_FILES) keeps the reserve.
// Built as the Plus 2 W (tests/CMakeLists.txt), where FS_HEAP_FILES is HEAP_BULK.
TEST(fs_files_blocks_fall_back_without_the_reserve) {
    CHECK(SOS_BOARD_PLUS2);
    fresh();
    char *p = fs_files_zalloc(HEAP_FILES, 3000);
    CHECK(p != NULL && psheap_owns(p) && p[0] == 0 && p[2999] == 0);
    heap_release(HEAP_FILES, p);
    fill_pool();
    size_t fb = heap_bulk_fallbacks();
    free_now = HEAP_RESERVE / 2;                            // SRAM already inside the reserve
    void *a = fs_files_alloc(HEAP_FILES, 3000);
    void *z = fs_files_zalloc(HEAP_FILES, 3000);
    CHECK(a != NULL && !psheap_owns(a));
    CHECK(z != NULL && !psheap_owns(z));
    CHECK_EQ(heap_bulk_fallbacks(), fb + 2);
    CHECK(heap_alloc_in(HEAP_FILES, FS_HEAP_FILES, 3000) == NULL);
    CHECK_EQ(heap_bulk_fallbacks(), fb + 3);
    free_now = SIZE_MAX;
    heap_release(HEAP_FILES, a);
    heap_release(HEAP_FILES, z);
    drain();
    CHECK_EQ(heap_tag_used(HEAP_FILES), 0);
}

// A PSRAM block grown past the pool is refused, and stays: SRAM's reserve isn't looked at, and
// nothing falls back to SRAM.
TEST(a_pool_refusal_leaves_sram_alone) {
    fresh();
    size_t fb = heap_bulk_fallbacks();
    void *all = heap_alloc_in(HEAP_HEALTH, HEAP_BULK, psheap_largest_free());
    CHECK(psheap_owns(all));
    size_t used = heap_tag_used(HEAP_HEALTH);
    free_asks = 0;
    char *grow = heap_realloc_reserved(HEAP_HEALTH, all, POOL * 2);
    CHECK(grow == NULL);
    grow = heap_realloc_or_reclaim(HEAP_HEALTH, all, POOL * 2);
    CHECK(grow == NULL);
    CHECK_EQ(free_asks, 0);
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    CHECK_EQ(heap_tag_used(HEAP_HEALTH), used);
    CHECK_EQ(heap_tag_used_in(HEAP_HEALTH, HEAP_POOL_SRAM), 0);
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

TEST(a_move_takes_the_lock_step_by_step) {
    fresh();
    char *p = heap_alloc_in(HEAP_LUA, HEAP_BULK, 1000);
    char *wall = heap_alloc_in(HEAP_LUA, HEAP_BULK, 100);  // p can't grow in place
    CHECK(psheap_owns(p) && psheap_owns(wall));
    memset(p, 'm', 1000);
    lock_depth = lock_max = lock_takes = 0;
    char *q = heap_realloc(HEAP_LUA, p, 50000);
    CHECK(q != NULL && q != p && psheap_owns(q) && q[999] == 'm');
    CHECK_EQ(lock_depth, 0);                // released: not held across the copy
    CHECK_EQ(lock_max, 1);                  // one call at a time, never nested
    CHECK(lock_takes >= 3);                 // the try in place, the allocation, the release
    // A move counts the net change: the peak never holds both blocks.
    CHECK(heap_tag_peak(HEAP_LUA) < psheap_usable(q) + 1000 + psheap_usable(wall));
    heap_release(HEAP_LUA, q);
    heap_release(HEAP_LUA, wall);
    CHECK_EQ(heap_tag_used(HEAP_LUA), 0);
}

TEST(alloc_or_reclaim_in) {
    fresh();
    void *p = heap_alloc_or_reclaim_in(HEAP_FILES, HEAP_BULK, 4000);
    CHECK(p != NULL && psheap_owns(p));
    void *s = heap_alloc_or_reclaim_in(HEAP_FILES, HEAP_INTERNAL, 4000);
    CHECK(s != NULL && !psheap_owns(s));
    fill_pool();
    size_t fb = heap_bulk_fallbacks();
    void *f = heap_alloc_or_reclaim_in(HEAP_FILES, HEAP_BULK, 4000);   // full: SRAM
    CHECK(f != NULL && !psheap_owns(f));
    CHECK_EQ(heap_bulk_fallbacks(), fb + 1);
    free_now = HEAP_RESERVE + 1000;
    CHECK(heap_alloc_or_reclaim_in(HEAP_FILES, HEAP_BULK, 4000) == NULL);  // keeps the reserve
    free_now = SIZE_MAX;
    heap_release(HEAP_FILES, f);
    heap_release(HEAP_FILES, s);
    heap_release(HEAP_FILES, p);
    drain();
    CHECK_EQ(heap_tag_used(HEAP_FILES), 0);
}

// A HEAP_BULK block that fell back to SRAM keeps the reserve as it grows through
// heap_realloc_in (§4.3); shrinking needs no room.
TEST(a_fallen_back_block_grows_keeping_the_reserve) {
    fresh();
    fill_pool();
    char *p = heap_alloc_in(HEAP_EDIT, HEAP_BULK, 4096);
    CHECK(p != NULL && !psheap_owns(p));
    free_now = HEAP_RESERVE + 6000;         // the growth fits, the new block (8 KB) doesn't
    CHECK(heap_realloc_in(HEAP_EDIT, HEAP_BULK, p, 8192) == NULL);
    char *q = heap_realloc_in(HEAP_EDIT, HEAP_BULK, p, 1024);
    CHECK(q != NULL);
    free_now = SIZE_MAX;
    q = heap_realloc_in(HEAP_EDIT, HEAP_BULK, q, 8192);
    CHECK(q != NULL && !psheap_owns(q));
    heap_release(HEAP_EDIT, q);
    drain();
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// More than SRAM's whole heap: refused.
TEST(beyond_sram_is_refused) {
    fresh();
    fill_pool();
    CHECK(heap_alloc_in(HEAP_HEALTH, HEAP_BULK, 7 * 1024 * 1024) == NULL);
    CHECK(heap_alloc_or_reclaim_in(HEAP_HEALTH, HEAP_BULK, 7 * 1024 * 1024) == NULL);
    CHECK(heap_alloc_in(HEAP_HEALTH, HEAP_BULK, SIZE_MAX) == NULL);
    CHECK(heap_zalloc_in(HEAP_HEALTH, HEAP_BULK, SIZE_MAX - 3) == NULL);
    drain();
    CHECK_EQ(heap_tag_used(HEAP_HEALTH), 0);
}

// From one pool only (psram.md §9: the checks, `mem hold psram`): never a fallback.
TEST(alloc_from_one_pool) {
    fresh();
    size_t fb = heap_bulk_fallbacks();
    void *p = heap_alloc_from(HEAP_HEALTH, HEAP_POOL_PSRAM, 1000);
    void *s = heap_alloc_from(HEAP_HEALTH, HEAP_POOL_SRAM, 1000);
    CHECK(p != NULL && psheap_owns(p));
    CHECK(s != NULL && !psheap_owns(s));
    CHECK(heap_tag_used_in(HEAP_HEALTH, HEAP_POOL_PSRAM) >= 1000);
    CHECK(heap_tag_used_in(HEAP_HEALTH, HEAP_POOL_SRAM) >= 1000);
    fill_pool();
    CHECK(heap_alloc_from(HEAP_HEALTH, HEAP_POOL_PSRAM, 1000) == NULL);    // full: no fallback
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    CHECK(heap_alloc_from(HEAP_NET, HEAP_POOL_PSRAM, 64) == NULL);  // never in PSRAM
    drain();
    heap_release(HEAP_HEALTH, p);
    heap_release(HEAP_HEALTH, s);
    CHECK_EQ(heap_tag_used(HEAP_HEALTH), 0);
}

// Blocks taken only to see whether they could be had: the pool, then SRAM, in no figure.
TEST(tried_blocks_are_not_counted) {
    fresh();
    size_t fb = heap_bulk_fallbacks(), used = psheap_used_bytes();
    void *p = heap_try(HEAP_BULK, 1000), *s = heap_try(HEAP_FAST, 1000);
    CHECK(p != NULL && psheap_owns(p));
    CHECK(s != NULL && !psheap_owns(s));
    heap_try_done(p);
    heap_try_done(s);
    CHECK_EQ(psheap_used_bytes(), used);
    fill_pool();
    p = heap_try(HEAP_BULK, 1000);
    CHECK(p != NULL && !psheap_owns(p));
    heap_try_done(p);
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    drain();
}

TEST(pool_info) {
    fresh();
    heap_pool_info_t i = heap_pool_info(HEAP_POOL_PSRAM);
    CHECK_EQ(i.total, psheap_size());
    CHECK_EQ(i.used, 0);
    CHECK_EQ(i.free, i.total);
    CHECK_EQ(i.largest, psheap_largest_free());
    void *p = heap_alloc_in(HEAP_FILES, HEAP_BULK, 30000);
    i = heap_pool_info(HEAP_POOL_PSRAM);
    CHECK_EQ(i.used, psheap_used_bytes());
    CHECK(i.used >= 30000 && i.free == i.total - i.used);
    heap_pool_info_t sr = heap_pool_info(HEAP_POOL_SRAM);
    CHECK_EQ(sr.total, sram_total);             // heap_info()'s here
    heap_release(HEAP_FILES, p);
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

// What an admission check counts in SRAM for HEAP_BULK bytes: none while the pool's largest block
// holds them with the slack, all of them once it doesn't (#1111 phase 2).
TEST(bulk_sram_part) {
    fresh();
    CHECK_EQ(heap_bulk_sram(0), 0);
    CHECK_EQ(heap_bulk_sram(40000), 0);
    size_t big = psheap_largest_free();
    CHECK_EQ(heap_bulk_sram(big - HEAP_BULK_SLACK), 0);
    CHECK_EQ(heap_bulk_sram(big - HEAP_BULK_SLACK + 1), big - HEAP_BULK_SLACK + 1);
    fill_pool();
    CHECK_EQ(heap_bulk_sram(16), 16);
    drain();
    CHECK_EQ(heap_bulk_sram(40000), 0);
}

TEST_MAIN(
    RUN(bulk_sram_part);
    RUN(bulk_goes_to_the_pool_and_counts_there);
    RUN(fast_and_internal_stay_in_sram);
    RUN(net_never_goes_to_the_pool);
    RUN(zalloc_in_the_pool_is_zero);
    RUN(a_full_pool_falls_back_keeping_the_reserve);
    RUN(a_pool_refusal_leaves_sram_alone);
    RUN(realloc_stays_in_the_pool);
    RUN(sram_blocks_keep_their_rules);
    RUN(a_move_takes_the_lock_step_by_step);
    RUN(alloc_or_reclaim_in);
    RUN(a_fallen_back_block_grows_keeping_the_reserve);
    RUN(beyond_sram_is_refused);
    RUN(alloc_from_one_pool);
    RUN(tried_blocks_are_not_counted);
    RUN(pool_info);
    RUN(pool_figures);
    RUN(unreserved_bulk_uses_the_pool_then_sram);
    RUN(fs_files_blocks_fall_back_without_the_reserve);
)
