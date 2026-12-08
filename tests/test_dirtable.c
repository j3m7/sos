// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/files/dirtable.h (#1008, docs/design/dir-table.md §9.1): the directory
// tables' data structure alone, with a fake heap that counts blocks, reports what the test says
// is free and refuses chosen allocations, and a fake clock. Ends with a random comparison against
// a naive model (a plain array scanned linearly).
//
// Built a second time with SOS_TEST_COMMANDS (test_dirtable_big): every test again with a test
// build's DT_CHUNKS (255 chunk pointers, the bitmap growing down from the last), and the cases of
// a budget raised with `mem limit dirtable` (#1111 phase 1c).

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "files/dirtable.h"
#include "files/namehash.h"
#include "test.h"

// ---------------------------------------------------------------- the fake heap and clock

static struct {
    long blocks;                // allocated now
    long allocs;                // calls to alloc
    long fail_at;               // the alloc call that fails (1-based), 0: none
    bool fail_all;
    size_t largest, reserve;
    uint32_t now;
    unsigned busy_drops;
} fake;

static void *f_alloc(size_t n) {
    fake.allocs++;
    if (fake.fail_all || fake.allocs == fake.fail_at) return NULL;
    fake.blocks++;
    return malloc(n);
}
static void f_release(void *p) {
    if (p) fake.blocks--;
    free(p);
}
static size_t f_largest(void) { return fake.largest; }
static size_t f_reserve(void) { return fake.reserve; }
static uint32_t f_now(void) { return fake.now; }
static void f_busy(void) { fake.busy_drops++; }

static const dirtable_env_t env = {f_alloc, f_release, f_largest, f_reserve, f_now, f_busy,
                                   false};

#define PLENTY (1u << 20)

static void setup(void) {
    memset(&fake, 0, sizeof fake);
    fake.largest = PLENTY;
    fake.reserve = 64 * 1024;
    fake.now = 1000;
    dirtable_init(&env);
}

// Frees everything; the fake heap must be back to no blocks.
static void teardown(void) {
    dirtable_leave(DT_LEAVE_OK);
    dirtable_drop_all();
    CHECK_EQ(fake.blocks, 0);
    CHECK_EQ(dirtable_stats().bytes, 0);
}

// Builds a table for (fsid, sclust) of n sets of `len` entries each, laid out from entry 0,
// set i with key keyf(i). Returns whether it was kept.
static uint16_t key_of(uint32_t i) { return (uint16_t)(i * 40503u >> 3); }

// A scan feeding the build: its progress (16 entries a sector), then the set, as the glue does.
static void feed(uint16_t key, uint32_t pos, uint32_t n) {
    dirtable_build_progress((pos + n + 15) / 16);
    dirtable_build_set(key, pos, n);
}

static bool build(uint16_t fsid, uint32_t sclust, uint32_t n, uint32_t len) {
    if (!dirtable_build_begin(fsid, sclust, n * len)) return false;
    for (uint32_t i = 0; i < n; i++) feed(key_of(i), i * len, len);
    bool kept = dirtable_build_end(n * len, 64);
    dirtable_leave(DT_LEAVE_OK);
    return kept;
}

// ---------------------------------------------------------------- the key

TEST(the_key_is_the_name_hash_folded) {
    const uint16_t name[] = {'A', 'B', 0x00C9};
    uint32_t h = namehash(name, 3);
    CHECK_EQ(dirtable_key(name, 3), (uint16_t)(h ^ (h >> 16)));
    CHECK_EQ(dirtable_key_fold(h), dirtable_key(name, 3));
    // Digits that differ in a few places spread (the reason not to use NameHash, §6).
    const uint16_t a[] = {'f', '1', '2'}, b[] = {'f', '2', '1'};
    CHECK(dirtable_key(a, 3) != dirtable_key(b, 3));
}

// ---------------------------------------------------------------- lookups

TEST(a_build_answers_lookups_in_position_order) {
    setup();
    CHECK(dirtable_build_begin(1, 100, 1000));
    // Keys 7, 3, 7, 9, 7 at positions 0, 5, 10, 15, 20 (appended in scan order).
    const uint16_t keys[] = {7, 3, 7, 9, 7};
    for (int i = 0; i < 5; i++) feed(keys[i], (uint32_t)i * 5, 5);
    CHECK(dirtable_build_end(25, DT_MIN_SECTORS));
    dirtable_leave(DT_LEAVE_OK);
    uint32_t pos = 99;
    CHECK_EQ(dirtable_candidate(1, 100, 7, true, 0, &pos), DT_FOUND);
    CHECK_EQ(pos, 0);
    CHECK_EQ(dirtable_candidate(1, 100, 7, false, pos, &pos), DT_FOUND);
    CHECK_EQ(pos, 10);
    CHECK_EQ(dirtable_candidate(1, 100, 7, false, pos, &pos), DT_FOUND);
    CHECK_EQ(pos, 20);
    CHECK_EQ(dirtable_candidate(1, 100, 7, false, pos, &pos), DT_NONE);
    CHECK_EQ(dirtable_candidate(1, 100, 3, true, 0, &pos), DT_FOUND);
    CHECK_EQ(pos, 5);
    CHECK_EQ(dirtable_candidate(1, 100, 4, true, 0, &pos), DT_NONE);
    dirtable_lookup_end();
    // Another directory, or the same cluster under another mount: no table.
    CHECK_EQ(dirtable_candidate(1, 101, 7, true, 0, &pos), DT_NO_TABLE);
    CHECK_EQ(dirtable_candidate(2, 100, 7, true, 0, &pos), DT_NO_TABLE);
    dirtable_lookup_end();
    teardown();
}

TEST(a_short_scan_keeps_no_table) {
    setup();
    CHECK(dirtable_build_begin(1, 100, 100));
    feed(1, 0, 3);
    CHECK(!dirtable_build_end(3, DT_MIN_SECTORS - 1));
    CHECK_EQ(dirtable_stats().tables, 0);
    CHECK(!dirtable_marked(1, 100));
    CHECK_EQ(fake.blocks, 0);
    teardown();
}

TEST(a_build_never_starts_over_a_table_or_a_mark) {
    setup();
    CHECK(build(1, 100, 10, 3));
    CHECK(!dirtable_build_begin(1, 100, 30));
    dirtable_mark_offspec(1, 200);
    CHECK(!dirtable_build_begin(1, 200, 30));
    teardown();
}

TEST(a_build_ended_by_the_call_leaves_nothing) {
    setup();
    CHECK(dirtable_build_begin(1, 100, 100));
    feed(1, 0, 3);
    CHECK(dirtable_building());
    dirtable_leave(DT_LEAVE_OK);          // dir_find() returned with an error, say
    CHECK(!dirtable_building());
    CHECK_EQ(dirtable_stats().tables, 0);
    CHECK_EQ(fake.blocks, 0);
    CHECK(!dirtable_marked(1, 100));
    teardown();
}

TEST(the_scans_end_before_what_it_fed_keeps_nothing) {
    setup();
    CHECK(dirtable_build_begin(1, 100, 100));
    feed(1, 0, 3);
    dirtable_build_used(10);
    CHECK(!dirtable_build_end(5, DT_MIN_SECTORS));
    CHECK_EQ(dirtable_stats().tables, 0);
    teardown();
}

// ---------------------------------------------------------------- changes

TEST(inserts_and_removes_across_chunk_boundaries_stay_sorted) {
    setup();
    CHECK(build(1, 100, 300, 3));         // 3 record chunks
    size_t bytes = dirtable_stats().bytes;
    // Insert keys that land at the front, the middle and the end of the array.
    for (uint32_t i = 0; i < 120; i++)
        dirtable_insert(1, 100, (uint16_t)(i * 547u), 900 + i * 3, 3, 2000);
    CHECK_EQ(dirtable_stats().records, 420);
    CHECK(dirtable_stats().bytes > bytes);
    // Every record is found, in order.
    for (uint32_t i = 0; i < 120; i++) {
        uint16_t k = (uint16_t)(i * 547u);
        uint32_t pos;
        bool seen = false;
        dt_find_t r = dirtable_candidate(1, 100, k, true, 0, &pos);
        while (r == DT_FOUND) {
            seen |= pos == 900 + i * 3;
            uint32_t prev = pos;
            r = dirtable_candidate(1, 100, k, false, prev, &pos);
            if (r == DT_FOUND) CHECK(pos > prev);
        }
        CHECK(seen);
    }
    dirtable_lookup_end();
    for (uint32_t i = 0; i < 120; i++) dirtable_remove(1, 100, 900 + i * 3, 3, 2000);
    CHECK_EQ(dirtable_stats().records, 300);
    CHECK_EQ(dirtable_stats().tables, 1);
    // Bitmap chunks stay (the end never moves back); record chunks went back.
    CHECK(dirtable_stats().bytes >= bytes);
    for (uint32_t i = 0; i < 300; i++) dirtable_remove(1, 100, i * 3, 3, 2000);
    CHECK_EQ(dirtable_stats().records, 0);
    CHECK_EQ(dirtable_stats().tables, 1);
    teardown();
}

TEST(a_remove_finds_the_record_next_to_the_last_hit) {
    setup();
    CHECK(build(1, 100, 50, 5));
    uint32_t pos;
    CHECK_EQ(dirtable_candidate(1, 100, key_of(20), true, 0, &pos), DT_FOUND);
    CHECK_EQ(pos, 100);
    dirtable_lookup_end();
    // f_rename(): the new set inserted (with a key sorting before it), then the old removed.
    dirtable_insert(1, 100, 1, 250, 5, 300);
    dirtable_remove(1, 100, 100, 5, 300);
    CHECK_EQ(dirtable_stats().tables, 1);
    CHECK_EQ(dirtable_candidate(1, 100, key_of(20), true, 0, &pos), DT_NONE);
    CHECK_EQ(dirtable_candidate(1, 100, 1, true, 0, &pos), DT_FOUND);
    CHECK_EQ(pos, 250);
    dirtable_lookup_end();
    teardown();
}

TEST(a_remove_that_does_not_match_drops_the_table) {
    setup();
    CHECK(build(1, 100, 50, 5));
    dirtable_remove(1, 100, 3, 5, 300);   // no record at 3
    CHECK_EQ(dirtable_stats().tables, 0);
    CHECK(!dirtable_marked(1, 100));
    CHECK(build(1, 100, 50, 5));
    dirtable_remove(1, 100, 0, 6, 300);   // the caller's length: one entry of set 1 cleared too
    CHECK_EQ(dirtable_stats().tables, 1);
    dirtable_remove(1, 100, 5, 5, 300);   // entry 5 is already clear: out of step
    CHECK_EQ(dirtable_stats().tables, 0);
    teardown();
}

// ---------------------------------------------------------------- allocation

TEST(the_hint_is_the_first_run_that_fits) {
    setup();
    CHECK(build(1, 100, 100, 3));         // entries 0-299 in use, end 300
    uint32_t pos;
    CHECK(dirtable_hint(1, 100, 5, &pos));
    CHECK_EQ(pos, 300);                   // nothing free before the end
    dirtable_remove(1, 100, 30, 3, 300);  // a 3-entry hole at 30
    dirtable_remove(1, 100, 60, 3, 300);
    dirtable_remove(1, 100, 63, 3, 300);  // a 6-entry hole at 60
    CHECK(dirtable_hint(1, 100, 3, &pos));
    CHECK_EQ(pos, 30);
    CHECK(dirtable_hint(1, 100, 4, &pos));
    CHECK_EQ(pos, 60);
    CHECK(dirtable_hint(1, 100, 7, &pos));
    CHECK_EQ(pos, 300);
    CHECK_EQ(dirtable_entry(1, 100, 29), DT_ENTRY_USED);
    CHECK_EQ(dirtable_entry(1, 100, 30), DT_ENTRY_FREE);
    CHECK_EQ(dirtable_entry(1, 100, 299), DT_ENTRY_USED);
    CHECK_EQ(dirtable_entry(1, 100, 300), DT_ENTRY_PAST_END);
    CHECK_EQ(dirtable_entry(1, 100, 9000), DT_ENTRY_PAST_END);
    CHECK_EQ(dirtable_entry(1, 101, 0), DT_ENTRY_NO_TABLE);
    CHECK(!dirtable_hint(1, 101, 3, &pos));
    // A run that starts before the end and goes on past it.
    dirtable_remove(1, 100, 297, 3, 300);
    CHECK(dirtable_hint(1, 100, 7, &pos));
    CHECK_EQ(pos, 297);
    // An insert past the end moves it; across a bitmap chunk boundary too.
    dirtable_insert(1, 100, 5, 4094, 5, 5000);
    CHECK_EQ(dirtable_entry(1, 100, 4098), DT_ENTRY_USED);
    CHECK_EQ(dirtable_entry(1, 100, 4099), DT_ENTRY_PAST_END);
    CHECK_EQ(dirtable_entry(1, 100, 4000), DT_ENTRY_FREE);
    teardown();
}

TEST(an_entry_in_use_outside_a_set_is_used_for_allocation) {
    setup();
    CHECK(dirtable_build_begin(1, 100, 100));
    feed(1, 0, 3);
    dirtable_build_used(4);               // a stray secondary entry (hook 2)
    feed(2, 8, 3);
    CHECK(dirtable_build_end(11, DT_MIN_SECTORS));
    dirtable_leave(DT_LEAVE_OK);
    uint32_t pos;
    CHECK(dirtable_hint(1, 100, 1, &pos));
    CHECK_EQ(pos, 3);
    CHECK(dirtable_hint(1, 100, 2, &pos));
    CHECK_EQ(pos, 5);
    CHECK(dirtable_hint(1, 100, 4, &pos));
    CHECK_EQ(pos, 11);
    teardown();
}

// ---------------------------------------------------------------- the budget and eviction

TEST(the_budget_holds_and_the_oldest_table_goes_first) {
    setup();
    for (uint32_t d = 0; d < 6; d++) {
        CHECK(build(1, 100 + d, 400, 5));  // ~3 KB each: DT_MAX limits, not the budget
        CHECK(dirtable_stats().bytes <= DT_BUDGET);
        CHECK(dirtable_stats().tables <= DT_MAX);
    }
    CHECK_EQ(dirtable_stats().tables, DT_MAX);
    uint32_t pos;
    CHECK_EQ(dirtable_candidate(1, 100, key_of(0), true, 0, &pos), DT_NO_TABLE);
    CHECK_EQ(dirtable_candidate(1, 101, key_of(0), true, 0, &pos), DT_NO_TABLE);
    // Using 102 makes 103 the oldest.
    CHECK_EQ(dirtable_candidate(1, 102, key_of(0), true, 0, &pos), DT_FOUND);
    dirtable_lookup_end();
    CHECK(build(1, 110, 400, 5));
    CHECK_EQ(dirtable_candidate(1, 103, key_of(0), true, 0, &pos), DT_NO_TABLE);
    CHECK_EQ(dirtable_candidate(1, 102, key_of(0), true, 0, &pos), DT_FOUND);
    dirtable_lookup_end();
    teardown();
}

TEST(a_build_evicts_others_as_it_grows_and_never_passes_the_budget) {
    setup();
    CHECK(build(1, 100, 1500, 5));        // ~9.4 KB
    CHECK(build(1, 101, 1000, 5));        // ~6.8 KB
    CHECK_EQ(dirtable_stats().tables, 2);
    CHECK(dirtable_build_begin(1, 102, 20000));   // ~18 KB: one other table must go
    for (uint32_t i = 0; i < 3000; i++) {
        feed(key_of(i), i * 5, 5);
        CHECK(dirtable_stats().bytes <= DT_BUDGET);
    }
    CHECK(dirtable_build_end(15000, 800));
    dirtable_leave(DT_LEAVE_OK);
    CHECK(dirtable_stats().evictions >= 1);
    CHECK(dirtable_stats().bytes <= DT_BUDGET);
    uint32_t pos;
    CHECK_EQ(dirtable_candidate(1, 100, key_of(0), true, 0, &pos), DT_NO_TABLE);   // oldest
    CHECK_EQ(dirtable_candidate(1, 102, key_of(7), true, 0, &pos), DT_FOUND);
    dirtable_lookup_end();
    teardown();
}

TEST(a_small_directorys_build_never_evicts_a_large_table) {
    setup();
    CHECK(build(1, 100, 5500, 5));        // ~31.3 KB: no room for another build's chunks
    size_t big = dirtable_stats().bytes;
    dirtable_build_begin(1, 300, 200);
    for (uint32_t i = 0; i < 20; i++) feed(key_of(i), i * 3, 3);    // 4 sectors
    CHECK(!dirtable_building());          // waited for room it may not take
    dirtable_build_end(60, 4);
    dirtable_leave(DT_LEAVE_OK);
    CHECK_EQ(dirtable_stats().tables, 1);
    CHECK_EQ(dirtable_stats().bytes, big);
    CHECK_EQ(dirtable_stats().evictions, 0);
    CHECK_EQ(dirtable_stats().waits, 0);  // and isn't wanted: its scan stayed small
    CHECK(!dirtable_marked(1, 300));
    dirtable_build_begin(1, 300, 200);    // so the next build waits again
    for (uint32_t i = 0; i < 20; i++) feed(key_of(i), i * 3, 3);
    CHECK(!dirtable_building());
    dirtable_leave(DT_LEAVE_OK);
    CHECK_EQ(dirtable_stats().evictions, 0);
    teardown();
}

TEST(a_large_directory_that_waited_evicts_on_its_next_build) {
    setup();
    CHECK(build(1, 100, 5500, 5));
    dirtable_build_begin(1, 301, 4000);
    for (uint32_t i = 0; i < 800; i++) feed(key_of(i), i * 5, 5);  // the scan goes on: 250 sectors
    CHECK(!dirtable_building());
    CHECK(!dirtable_build_end(4000, 250));
    dirtable_leave(DT_LEAVE_OK);
    CHECK_EQ(dirtable_stats().waits, 1);
    CHECK_EQ(dirtable_stats().evictions, 0);
    CHECK(dirtable_build_begin(1, 301, 4000));   // wanted: evicts from its first chunk
    for (uint32_t i = 0; i < 800; i++) dirtable_build_set(key_of(i), i * 5, 5);
    CHECK(dirtable_building());
    CHECK(dirtable_build_end(4000, 250));
    dirtable_leave(DT_LEAVE_OK);
    CHECK_EQ(dirtable_stats().evictions, 1);
    uint32_t pos;
    CHECK_EQ(dirtable_candidate(1, 301, key_of(3), true, 0, &pos), DT_FOUND);
    CHECK_EQ(dirtable_candidate(1, 100, key_of(3), true, 0, &pos), DT_NO_TABLE);
    dirtable_lookup_end();
    teardown();
}

TEST(a_build_past_the_minimum_evicts_in_the_same_scan) {
    setup();
    CHECK(build(1, 100, 5200, 5));        // 30,728 B: room for a build's header and 2 chunks
    CHECK(dirtable_build_begin(1, 302, 4000));
    for (uint32_t i = 0; i < 800; i++) feed(key_of(i), i * 5, 5);
    CHECK(dirtable_building());           // its third chunk came after 32 sectors
    CHECK(dirtable_build_end(4000, 250));
    dirtable_leave(DT_LEAVE_OK);
    CHECK_EQ(dirtable_stats().evictions, 1);
    CHECK_EQ(dirtable_stats().waits, 0);
    teardown();
}

TEST(a_build_too_big_for_the_budget_marks_the_directory_with_its_count) {
    setup();
    CHECK(build(1, 100, 100, 5));
    CHECK(dirtable_build_begin(1, 200, 24000));
    uint32_t fed = 0;
    while (dirtable_building() && fed < 10000) {
        feed(key_of(fed), fed * 4, 4);
        fed++;
        CHECK(dirtable_stats().bytes <= DT_BUDGET);
    }
    CHECK(!dirtable_building());
    CHECK(!dirtable_build_end(fed * 4, 2000));
    dirtable_leave(DT_LEAVE_OK);
    CHECK(dirtable_marked(1, 200));
    CHECK_EQ(dirtable_stats().tables, 0); // the other table was evicted on the way
    CHECK(!dirtable_build_begin(1, 200, 24000));   // no retry while marked
    // Each insert raises the count, each remove lowers it; it clears at 3/4 of the budget.
    uint32_t count = fed;
    dirtable_insert(1, 200, 1, 50000, 4, 24000);
    count++;
    uint32_t removed = 0;
    while (dirtable_marked(1, 200) && removed < count) {
        dirtable_remove(1, 200, removed * 4, 4, 24000);
        removed++;
    }
    CHECK(!dirtable_marked(1, 200));
    // Cleared once count's records and a bitmap of 24,000 entries fit in 24 KB: about 4,000 sets
    // left (decision 2's "about 4,300 files" counted the bitmap smaller).
    uint32_t left = count - removed;
    CHECK(left > 3800 && left < 4400);
    teardown();
}

TEST(an_insert_at_a_full_budget_evicts_others_then_marks_too_big) {
    setup();
    dirtable_set_budget(8 * 1024);
    CHECK(build(1, 100, 200, 3));         // ~3 KB
    CHECK(build(1, 101, 200, 3));
    CHECK_EQ(dirtable_stats().tables, 2);
    uint32_t i = 0;
    while (dirtable_stats().tables == 2 && i < 2000) {
        dirtable_insert(1, 101, key_of(i), 600 + i * 3, 3, 9000);
        i++;
    }
    CHECK_EQ(dirtable_stats().tables, 1); // 100 evicted first
    uint32_t pos;
    CHECK_EQ(dirtable_candidate(1, 101, key_of(0), true, 0, &pos), DT_FOUND);
    dirtable_lookup_end();
    while (dirtable_stats().tables == 1 && i < 4000) {
        dirtable_insert(1, 101, key_of(i), 600 + i * 3, 3, 9000);
        i++;
        CHECK(dirtable_stats().bytes <= 8 * 1024);
    }
    CHECK_EQ(dirtable_stats().tables, 0);
    CHECK(dirtable_marked(1, 101));       // too big, not no-memory: room in the heap doesn't clear it
    fake.largest = PLENTY;
    dirtable_poll();
    CHECK(dirtable_marked(1, 101));
    teardown();
}

TEST(fits_is_the_size_check_before_a_build_on_a_hit) {
    setup();
    CHECK(dirtable_fits(0));
    CHECK(dirtable_fits(10000));
    CHECK(!dirtable_fits(25000));
    // The largest that fits, for §4.6.
    uint32_t lo = 0, hi = 100000;
    while (lo + 1 < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (dirtable_fits(mid)) lo = mid;
        else hi = mid;
    }
    CHECK(lo > 15000 && lo < 18000);
    printf("fits: up to %u entries (%u KB of directory)\n", lo, lo * 32 / 1024);
    teardown();
}

// ---------------------------------------------------------------- memory

TEST(a_block_needs_the_reserve_plus_the_margin_free_after_it) {
    setup();
    CHECK(build(1, 100, 102, 3));         // record chunk 0 full: the next insert takes a chunk
    fake.largest = fake.reserve + DT_MARGIN + DT_CHUNK - 1;
    dirtable_insert(1, 100, 1, 400, 3, 1000);
    CHECK_EQ(dirtable_stats().tables, 0);
    CHECK(dirtable_marked(1, 100));
    dirtable_drop_all();
    fake.largest = PLENTY;
    CHECK(build(1, 100, 102, 3));
    fake.largest = fake.reserve + DT_MARGIN + DT_CHUNK;
    dirtable_insert(1, 100, 1, 400, 3, 1000);
    CHECK_EQ(dirtable_stats().tables, 1);
    CHECK_EQ(dirtable_stats().records, 103);
    // A build's first block is its header: with less than the margin free, not even that.
    fake.largest = fake.reserve + DT_MARGIN - 1;
    CHECK(!dirtable_build_begin(1, 200, 100));
    CHECK(dirtable_marked(1, 200));
    teardown();
}

// A change to the directory being built ends the build: the scan may have passed the change.
static void start_build(void) {
    CHECK(dirtable_build_begin(1, 100, 1000));
    for (uint32_t i = 0; i < 100; i++) feed(key_of(i), i * 3, 3);
}

static void check_no_table_kept(void) {
    CHECK(!dirtable_building());
    CHECK(!dirtable_build_end(300, DT_MIN_SECTORS));
    dirtable_leave(DT_LEAVE_OK);
    CHECK_EQ(dirtable_entry(1, 100, 0), DT_ENTRY_NO_TABLE);
}

TEST(a_change_to_the_directory_being_built_ends_the_build) {
    setup();
    start_build();
    dirtable_insert(1, 100, 77, 10, 3, 1000);   // behind the scan: the table would miss it
    check_no_table_kept();
    CHECK(!dirtable_marked(1, 100));            // the next miss builds again
    start_build();
    dirtable_remove(1, 100, 0, 3, 1000);
    check_no_table_kept();
    start_build();
    dirtable_drop(1, 100);
    check_no_table_kept();
    start_build();
    dirtable_mark_offspec(1, 100);
    check_no_table_kept();
    CHECK(dirtable_marked(1, 100));             // a mark and no table, never both
    dirtable_drop_all();
    start_build();
    dirtable_forget(1, 100);
    check_no_table_kept();
    // A change elsewhere doesn't.
    start_build();
    dirtable_insert(1, 101, 77, 10, 3, 1000);
    dirtable_remove(1, 101, 0, 3, 1000);
    dirtable_drop(1, 101);
    dirtable_mark_offspec(1, 101);
    dirtable_insert(2, 100, 77, 10, 3, 1000);   // same cluster, another mount
    CHECK(dirtable_building());
    CHECK(dirtable_build_end(300, DT_MIN_SECTORS));
    dirtable_leave(DT_LEAVE_OK);
    teardown();
}

TEST(lookup_and_hint_edges) {
    setup();
    CHECK(build(1, 100, 10, 3));
    uint32_t pos = 7;
    CHECK_EQ(dirtable_candidate(1, 100, key_of(1), false, DT_MAX_POS, &pos), DT_NONE);
    CHECK_EQ(dirtable_candidate(1, 100, key_of(1), false, UINT32_MAX, &pos), DT_NONE);
    CHECK_EQ(pos, 7);
    dirtable_lookup_end();
    CHECK(!dirtable_hint(1, 100, 0, &pos));
    teardown();
}

TEST(a_refused_chunk_marks_no_memory_until_the_heap_has_room) {
    setup();
    CHECK(dirtable_build_begin(1, 100, 2000));
    for (uint32_t i = 0; i < 102; i++) feed(key_of(i), i * 3, 3);
    fake.largest = fake.reserve;          // the next chunk is refused
    feed(1, 306, 3);
    CHECK(!dirtable_building());
    CHECK(dirtable_marked(1, 100));
    CHECK_EQ(fake.blocks, 0);
    dirtable_leave(DT_LEAVE_OK);
    // Not enough room yet: the mark stays.
    fake.largest = fake.reserve + DT_CLEAR_MARGIN - 1;
    dirtable_poll();
    CHECK(dirtable_marked(1, 100));
    // Room, but pressure raised since the last poll: stays.
    fake.largest = fake.reserve + DT_CLEAR_MARGIN;
    dirtable_pressure();
    dirtable_poll();
    CHECK(dirtable_marked(1, 100));
    dirtable_poll();
    CHECK(!dirtable_marked(1, 100));
    teardown();
}

TEST(a_no_memory_mark_goes_after_ten_minutes_anyway) {
    setup();
    fake.fail_all = true;
    CHECK(!dirtable_build_begin(1, 100, 100));
    fake.fail_all = false;
    CHECK(dirtable_marked(1, 100));
    fake.largest = fake.reserve;          // never room
    fake.now += DT_IDLE_MS - 1;
    dirtable_poll();
    CHECK(dirtable_marked(1, 100));
    fake.now += 1;
    dirtable_poll();
    CHECK(!dirtable_marked(1, 100));
    teardown();
}

TEST(every_allocation_failing_in_turn_leaves_no_table_and_no_leak) {
    for (long k = 1; k < 40; k++) {
        setup();
        CHECK(build(1, 50, 300, 3));      // something to evict, built before the failures
        fake.fail_at = fake.allocs + k;
        bool began = dirtable_build_begin(1, 100, 6000);
        for (uint32_t i = 0; began && i < 1500; i++) feed(key_of(i), i * 4, 4);
        bool kept = began && dirtable_build_end(6000, 400);
        dirtable_leave(DT_LEAVE_OK);
        uint32_t pos;
        if (kept) {
            CHECK_EQ(dirtable_candidate(1, 100, key_of(1499), true, 0, &pos), DT_FOUND);
        } else {
            CHECK(dirtable_marked(1, 100));
            CHECK_EQ(dirtable_candidate(1, 100, key_of(1499), true, 0, &pos), DT_NO_TABLE);
        }
        dirtable_lookup_end();
        // Inserts into the surviving table, with one more failure among them.
        fake.fail_at = fake.allocs + k % 7 + 1;
        for (uint32_t i = 0; i < 400; i++) dirtable_insert(1, 50, key_of(i), 900 + i * 3, 3, 3000);
        CHECK(dirtable_stats().bytes <= DT_BUDGET);
        teardown();
    }
}

TEST(the_tables_own_failures_do_not_raise_the_pressure_flag) {
    setup();
    CHECK(build(1, 100, 300, 3));
    fake.fail_all = true;
    CHECK(!dirtable_build_begin(1, 200, 100));
    fake.fail_all = false;
    dirtable_poll();                      // no pressure: table 100 stays
    CHECK_EQ(dirtable_stats().tables, 1);
    teardown();
}

// ---------------------------------------------------------------- pressure, idle, drops

static void *raise_pressure(void *arg) {
    (void)arg;
    dirtable_pressure();
    return NULL;
}

TEST(pressure_from_another_core_drops_the_tables_at_the_next_poll_but_keeps_marks) {
    setup();
    CHECK(build(1, 100, 300, 3));
    CHECK(build(1, 101, 300, 3));
    dirtable_mark_offspec(1, 300);
    pthread_t th;
    CHECK_EQ(pthread_create(&th, NULL, raise_pressure, NULL), 0);
    pthread_join(th, NULL);
    CHECK_EQ(dirtable_stats().tables, 2); // nothing until the main loop polls
    dirtable_poll();
    CHECK_EQ(dirtable_stats().tables, 0);
    CHECK(dirtable_marked(1, 300));
    CHECK_EQ(fake.blocks, 0);
    // Once cleared, the next poll doesn't drop again.
    CHECK(build(1, 100, 300, 3));
    dirtable_poll();
    CHECK_EQ(dirtable_stats().tables, 1);
    teardown();
}

TEST(pressure_during_a_build_waits_for_a_poll_outside_it) {
    setup();
    CHECK(build(1, 100, 300, 3));
    CHECK(dirtable_build_begin(1, 200, 1000));
    dirtable_pressure();
    dirtable_poll();                      // inside a FatFs call: kept for later
    CHECK(dirtable_building());
    CHECK_EQ(dirtable_stats().tables, 1);
    dirtable_leave(DT_LEAVE_OK);
    dirtable_poll();
    CHECK_EQ(dirtable_stats().tables, 0);
    teardown();
}

// In a pool of their own (the PSRAM pool, dirtable_board.c, #1111 phase 2): SRAM's pressure and
// reclaims don't drop them, since that would free no SRAM; the idle timeout, the budget and a
// card change still do. With no reserve, they fit as long as the pool keeps DT_MARGIN.
TEST(in_their_own_pool_sram_pressure_leaves_the_tables) {
    static const dirtable_env_t own = {f_alloc, f_release, f_largest, f_reserve, f_now, f_busy,
                                       true};
    memset(&fake, 0, sizeof fake);
    fake.largest = DT_MARGIN + 64 * 1024;   // no reserve: the margin and the table are enough
    fake.now = 1000;
    dirtable_init(&own);
    CHECK(build(1, 100, 300, 3));
    CHECK(build(1, 101, 300, 3));
    dirtable_pressure();
    dirtable_poll();
    CHECK_EQ(dirtable_stats().tables, 2);
    dirtable_reclaim();
    CHECK_EQ(dirtable_stats().tables, 2);
    pthread_t th;
    CHECK_EQ(pthread_create(&th, NULL, raise_pressure, NULL), 0);
    pthread_join(th, NULL);
    dirtable_poll();
    CHECK_EQ(dirtable_stats().tables, 2);
    fake.now += DT_IDLE_MS;                 // unused long enough: freed as ever
    dirtable_poll();
    CHECK_EQ(dirtable_stats().tables, 0);
    CHECK_EQ(fake.blocks, 0);
    fake.largest = DT_MARGIN;               // the pool short: not made, nothing taken
    CHECK(!build(1, 100, 300, 3));
    CHECK_EQ(fake.blocks, 0);
    teardown();
}

// Their own pool's pressure (a `lua -p` script refused PSRAM, core/heaptag.c's heap_pressure_in())
// drops them at the next poll, and its reclaim at once; in SRAM the pool's pressure means nothing
// to them (SRAM's own reaches them).
TEST(their_own_pools_pressure_drops_them) {
    static const dirtable_env_t own = {f_alloc, f_release, f_largest, f_reserve, f_now, f_busy,
                                       true};
    memset(&fake, 0, sizeof fake);
    fake.largest = PLENTY;
    fake.now = 1000;
    dirtable_init(&own);
    CHECK(build(1, 100, 300, 3));
    dirtable_pool_pressure();
    CHECK_EQ(dirtable_stats().tables, 1);   // at the next poll
    dirtable_poll();
    CHECK_EQ(dirtable_stats().tables, 0);
    CHECK(build(1, 100, 300, 3));
    dirtable_pool_reclaim();                // at once
    CHECK_EQ(dirtable_stats().tables, 0);
    CHECK_EQ(fake.blocks, 0);
    teardown();
    setup();                                // in SRAM
    CHECK(build(1, 100, 300, 3));
    dirtable_pool_pressure();
    dirtable_pool_reclaim();
    dirtable_poll();
    CHECK_EQ(dirtable_stats().tables, 1);
    teardown();
}

// An admission short of memory (heap_reclaim() in core/heaptag.c): the tables go at once, marks
// stay; inside a FatFs call it waits for the next poll as pressure does.
TEST(a_reclaim_drops_the_tables_at_once_but_keeps_marks) {
    setup();
    CHECK(build(1, 100, 300, 3));
    dirtable_mark_offspec(1, 300);
    dirtable_reclaim();
    CHECK_EQ(dirtable_stats().tables, 0);
    CHECK(dirtable_marked(1, 300));
    CHECK_EQ(fake.blocks, 0);
    CHECK(build(1, 100, 300, 3));
    CHECK(dirtable_build_begin(1, 200, 1000));
    dirtable_reclaim();                   // inside a FatFs call: kept for later
    CHECK_EQ(dirtable_stats().tables, 1);
    dirtable_leave(DT_LEAVE_OK);
    dirtable_poll();
    CHECK_EQ(dirtable_stats().tables, 0);
    // During a lookup, the table it walks: a reclaim from a message printed inside the call
    // (#1088's output buffers) frees nothing until the call is over.
    CHECK(build(1, 100, 300, 3));
    uint32_t pos;
    CHECK_EQ(dirtable_candidate(1, 100, 0, true, 0, &pos), DT_FOUND);
    long blocks = fake.blocks;
    dirtable_reclaim();
    CHECK_EQ(dirtable_stats().tables, 1);
    CHECK_EQ(fake.blocks, blocks);
    CHECK(dirtable_candidate(1, 100, 0, false, pos, &pos) != DT_NO_TABLE);  // still there
    dirtable_leave(DT_LEAVE_OK);
    dirtable_poll();
    CHECK_EQ(dirtable_stats().tables, 0);
    teardown();
}

TEST(an_idle_table_goes_after_ten_minutes) {
    setup();
    CHECK(build(1, 100, 300, 3));
    fake.now += 5 * 60 * 1000;
    CHECK(build(1, 101, 300, 3));
    uint32_t pos;
    fake.now += 4 * 60 * 1000;
    CHECK_EQ(dirtable_candidate(1, 100, key_of(1), true, 0, &pos), DT_FOUND);   // used again
    dirtable_lookup_end();
    fake.now += DT_IDLE_MS - 1;           // 101 idle 14 minutes, 100 one ms short of ten
    dirtable_poll();
    CHECK_EQ(dirtable_stats().tables, 1);
    CHECK_EQ(dirtable_entry(1, 101, 0), DT_ENTRY_NO_TABLE);
    CHECK(dirtable_entry(1, 100, 0) != DT_ENTRY_NO_TABLE);
    fake.now += 1;
    dirtable_poll();
    CHECK_EQ(dirtable_stats().tables, 0);
    fake.now = 0xFFFFF000u;               // the clock wraps
    CHECK(build(1, 102, 300, 3));
    fake.now += 0x2000;
    dirtable_poll();
    CHECK_EQ(dirtable_stats().tables, 1);
    teardown();
}

TEST(drop_all_while_a_table_is_in_use_is_deferred_and_reported) {
    setup();
    CHECK(build(1, 100, 300, 3));
    dirtable_mark_offspec(1, 300);
    uint32_t pos;
    CHECK_EQ(dirtable_candidate(1, 100, key_of(1), true, 0, &pos), DT_FOUND);
    dirtable_drop_all();                  // between candidates (the busy rule, §5.4)
    CHECK_EQ(fake.busy_drops, 1);
    CHECK_EQ(dirtable_stats().busy_drops, 1);
    CHECK_EQ(dirtable_stats().tables, 1);
    CHECK(dirtable_leave(DT_LEAVE_OK));
    CHECK_EQ(dirtable_stats().tables, 0);
    CHECK(!dirtable_marked(1, 300));
    // During a build, the same.
    CHECK(dirtable_build_begin(1, 100, 1000));
    dirtable_drop_all();
    CHECK_EQ(fake.busy_drops, 2);
    dirtable_leave(DT_LEAVE_OK);
    // Outside a call: at once, nothing reported.
    CHECK(build(1, 100, 300, 3));
    dirtable_drop_all();
    CHECK_EQ(fake.busy_drops, 2);
    CHECK_EQ(dirtable_stats().tables, 0);
    teardown();
}

TEST(leave_drops_on_errors_and_on_denied_after_a_write) {
    setup();
    CHECK(build(1, 100, 300, 3));
    CHECK(!dirtable_leave(DT_LEAVE_OK));
    CHECK(!dirtable_leave(DT_LEAVE_DENIED));    // a full card, nothing written in this call
    CHECK_EQ(dirtable_stats().tables, 1);
    dirtable_wrote();
    CHECK(!dirtable_leave(DT_LEAVE_OK));        // the flag goes with the call
    CHECK(!dirtable_leave(DT_LEAVE_DENIED));
    CHECK_EQ(dirtable_stats().tables, 1);
    dirtable_wrote();
    CHECK(dirtable_leave(DT_LEAVE_DENIED));
    CHECK_EQ(dirtable_stats().tables, 0);
    CHECK(build(1, 100, 300, 3));
    dirtable_mark_offspec(1, 300);
    CHECK(dirtable_leave(DT_LEAVE_ERROR));
    CHECK_EQ(dirtable_stats().tables, 0);
    CHECK(dirtable_marked(1, 300));             // errors drop tables, not marks
    CHECK(!dirtable_leave(DT_LEAVE_ERROR));     // nothing left to drop
    teardown();
}

TEST(marks_offspec_forget_and_the_oldest_replaced) {
    setup();
    CHECK(build(1, 100, 300, 3));
    dirtable_mark_offspec(1, 100);
    CHECK_EQ(dirtable_stats().tables, 0);
    CHECK(dirtable_marked(1, 100));
    dirtable_poll();                            // off-spec waits for a mount
    CHECK(dirtable_marked(1, 100));
    dirtable_forget(1, 100);                    // the cluster freed or reused (§5.3)
    CHECK(!dirtable_marked(1, 100));
    CHECK(build(1, 100, 300, 3));
    dirtable_forget(1, 100);
    CHECK_EQ(dirtable_stats().tables, 0);
    for (uint32_t i = 0; i < DT_MARKS + 2; i++) dirtable_mark_offspec(1, 1000 + i);
    CHECK_EQ(dirtable_stats().marks, DT_MARKS);
    CHECK(!dirtable_marked(1, 1000));
    CHECK(!dirtable_marked(1, 1001));
    CHECK(dirtable_marked(1, 1002));
    CHECK(dirtable_marked(1, 1000 + DT_MARKS + 1));
    dirtable_drop_all();                        // a mount
    CHECK_EQ(dirtable_stats().marks, 0);
    teardown();
}

// ---------------------------------------------------------------- against a naive model

#define M_MAX 3000
static struct { uint16_t key; uint32_t pos, len; } model[M_MAX];
static unsigned m_n;
static uint8_t m_used[40000];

static uint32_t m_hint(uint32_t n) {
    uint32_t run = 0;
    for (uint32_t p = 0;; p++) {
        if (p < sizeof m_used && m_used[p]) run = 0;
        else if (++run == n) return p + 1 - n;
    }
}

static int cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

static void m_add(uint16_t key, uint32_t pos, uint32_t len) {
    model[m_n].key = key;
    model[m_n].pos = pos;
    model[m_n].len = len;
    m_n++;
    for (uint32_t i = 0; i < len; i++) m_used[pos + i] = 1;
}

static void m_del(unsigned i) {
    for (uint32_t j = 0; j < model[i].len; j++) m_used[model[i].pos + j] = 0;
    model[i] = model[--m_n];
}

// Rebuild the table from the model, as a scan of the directory would.
static int m_at[sizeof m_used];

static bool m_build(uint32_t end) {
    if (!dirtable_build_begin(1, 100, end)) return false;
    // In position order, as a scan meets them.
    for (uint32_t p = 0; p < end; p++) m_at[p] = -1;
    for (unsigned i = 0; i < m_n; i++) m_at[model[i].pos] = (int)i;
    for (uint32_t p = 0; p < end; p++)
        if (m_at[p] >= 0) feed(model[m_at[p]].key, p, model[m_at[p]].len);
    bool kept = dirtable_build_end(end, 200);
    dirtable_leave(DT_LEAVE_OK);
    return kept;
}

// ---------------------------------------------------------------- the cluster map (§4.7)

static uint32_t clu_of(uint32_t i) { return i ? 5000 + 37 * i : 100; }

// A build of 40 sets of 3 entries in directory 100, fed `ncl` clusters.
static bool build_mapped(uint32_t ncl) {
    if (!dirtable_build_begin(1, 100, 120)) return false;
    for (uint32_t i = 0; i < ncl; i++) dirtable_build_cluster(i, clu_of(i));
    for (uint32_t i = 0; i < 40; i++) feed(key_of(i), i * 3, 3);
    bool kept = dirtable_build_end(120, 64);
    dirtable_leave(DT_LEAVE_OK);
    return kept;
}

TEST(the_map_gives_the_nearest_known_cluster) {
    setup();
    CHECK(build_mapped(5));
    CHECK_EQ(dirtable_stats().maps, 1);
    uint32_t at = 0, c = 0;
    CHECK(!dirtable_cluster(1, 100, 0, &at, &c));          // the start needs no map
    CHECK(dirtable_cluster(1, 100, 3, &at, &c));
    CHECK_EQ(at, 3);
    CHECK_EQ(c, clu_of(3));
    CHECK(dirtable_cluster(1, 100, 99, &at, &c));          // past the known ones: the last
    CHECK_EQ(at, 4);
    CHECK_EQ(c, clu_of(4));
    CHECK(!dirtable_cluster(1, 101, 3, &at, &c));          // another directory
    CHECK(!dirtable_cluster(2, 100, 3, &at, &c));          // another mount
    teardown();
}

TEST(one_cluster_makes_no_map_and_the_map_counts_in_the_budget) {
    setup();
    CHECK(build_mapped(1));
    size_t without = dirtable_stats().bytes;
    uint32_t at, c;
    CHECK(!dirtable_cluster(1, 100, 1, &at, &c));
    CHECK_EQ(dirtable_stats().maps, 0);
    dirtable_drop_all();
    CHECK(build_mapped(2));
    CHECK_EQ(dirtable_stats().bytes, without + DT_CHUNK + DT_ALLOC_COST);
    teardown();
}

TEST(a_full_map_doubles_its_stride) {
    setup();
    CHECK(build_mapped(1000));                             // 128 slots: stride 8
    uint32_t at, c;
    for (uint32_t i = 1; i < 1000; i++) {
        CHECK(dirtable_cluster(1, 100, i, &at, &c) == (i >= 8));
        if (i < 8) continue;
        CHECK(at <= i && i - at < 8);
        CHECK_EQ(c, clu_of(at));
    }
    teardown();
}

TEST(clusters_out_of_sequence_leave_no_map) {
    setup();
    CHECK(dirtable_build_begin(1, 100, 120));
    dirtable_build_cluster(0, 100);
    dirtable_build_cluster(1, clu_of(1));
    dirtable_build_cluster(3, clu_of(3));                  // 2 skipped
    for (uint32_t i = 0; i < 40; i++) feed(key_of(i), i * 3, 3);
    CHECK(dirtable_build_end(120, 64));
    dirtable_leave(DT_LEAVE_OK);
    uint32_t at, c;
    CHECK(!dirtable_cluster(1, 100, 1, &at, &c));
    CHECK_EQ(dirtable_stats().maps, 0);
    dirtable_grew(1, 100, 4, clu_of(4));                   // and none later
    CHECK(!dirtable_cluster(1, 100, 4, &at, &c));
    dirtable_drop_all();
    CHECK(dirtable_build_begin(1, 100, 120));
    dirtable_build_cluster(0, 999);                        // not the start cluster
    dirtable_build_cluster(1, clu_of(1));
    for (uint32_t i = 0; i < 40; i++) feed(key_of(i), i * 3, 3);
    CHECK(dirtable_build_end(120, 64));
    dirtable_leave(DT_LEAVE_OK);
    CHECK(!dirtable_cluster(1, 100, 1, &at, &c));
    teardown();
}

TEST(a_stretch_extends_the_map_only_at_its_end) {
    setup();
    CHECK(build_mapped(3));
    uint32_t at, c;
    dirtable_grew(1, 100, 3, clu_of(3));                   // the next one: recorded
    CHECK(dirtable_cluster(1, 100, 3, &at, &c));
    CHECK_EQ(at, 3);
    CHECK_EQ(c, clu_of(3));
    dirtable_grew(1, 100, 6, clu_of(6));                   // past unknown ones: the prefix stays
    CHECK(dirtable_cluster(1, 100, 6, &at, &c));
    CHECK_EQ(at, 3);
    dirtable_grew(1, 100, 4, clu_of(4));                   // still the next: recorded
    CHECK(dirtable_cluster(1, 100, 9, &at, &c));
    CHECK_EQ(at, 4);
    dirtable_grew(1, 100, 2, 77);                          // inside the chain: the table goes
    CHECK_EQ(dirtable_stats().tables, 0);
    dirtable_drop_all();
    CHECK(build_mapped(1));                                // a one-cluster table grows a map
    dirtable_grew(1, 100, 1, clu_of(1));
    CHECK(dirtable_cluster(1, 100, 1, &at, &c));
    CHECK_EQ(c, clu_of(1));
    CHECK_EQ(dirtable_stats().maps, 1);
    teardown();
}

TEST(a_stretch_ends_a_build_of_the_directory) {
    setup();
    CHECK(dirtable_build_begin(1, 100, 120));
    dirtable_build_cluster(0, 100);
    dirtable_grew(1, 100, 1, clu_of(1));
    CHECK(!dirtable_building());
    dirtable_leave(DT_LEAVE_OK);
    teardown();
}

TEST(a_refused_map_chunk_keeps_the_table_without_a_map) {
    setup();
    CHECK(dirtable_build_begin(1, 100, 120));
    dirtable_build_cluster(0, 100);
    fake.fail_at = fake.allocs + 1;                        // the map's chunk
    dirtable_build_cluster(1, clu_of(1));
    dirtable_build_cluster(2, clu_of(2));
    for (uint32_t i = 0; i < 40; i++) feed(key_of(i), i * 3, 3);
    CHECK(dirtable_build_end(120, 64));
    dirtable_leave(DT_LEAVE_OK);
    uint32_t at, c;
    CHECK(!dirtable_cluster(1, 100, 2, &at, &c));
    CHECK_EQ(dirtable_stats().tables, 1);
    CHECK_EQ(dirtable_stats().marks, 0);
    teardown();
}

TEST(random_operations_agree_with_a_naive_model) {
    setup();
    dirtable_set_budget(12 * 1024);
    srand(1008);
    uint32_t end = 0;
    unsigned rebuilds = 0, failures = 0;
    for (unsigned step = 0; step < 60000; step++) {
        if (dirtable_entry(1, 100, 0) == DT_ENTRY_NO_TABLE) {
            dirtable_drop_all();          // a remount clears a too-big or no-memory mark
            rebuilds++;
            if (!m_build(end)) continue;
        }
        // Phases of 5,000 steps that grow and shrink the directory, so chunks come and go.
        int op = rand() % 100, creates = (step / 5000) % 2 ? 15 : 60;
        if (op < creates && m_n < 1200) {                 // create
            uint32_t len = 3 + (uint32_t)(rand() % 4);
            uint16_t key = (uint16_t)(rand() % 600);      // many shared keys
            uint32_t pos;
            CHECK(dirtable_hint(1, 100, len, &pos));
            CHECK_EQ(pos, m_hint(len));
            if (pos + len >= sizeof m_used) continue;
            fake.fail_all = rand() % 20 == 0;             // the heap refuses, if it's asked
            dirtable_insert(1, 100, key, pos, len, 40000);
            if (fake.fail_all && dirtable_entry(1, 100, 0) == DT_ENTRY_NO_TABLE) failures++;
            fake.fail_all = false;
            m_add(key, pos, len);
            if (pos + len > end) end = pos + len;
        } else if (op < 75 && m_n) {                      // delete a random set
            unsigned i = (unsigned)rand() % m_n;
            uint32_t pos;
            // Usually after a lookup of it, as f_unlink() does.
            if (rand() % 4) {
                dt_find_t r = dirtable_candidate(1, 100, model[i].key, true, 0, &pos);
                while (r == DT_FOUND && pos != model[i].pos)
                    r = dirtable_candidate(1, 100, model[i].key, false, pos, &pos);
                CHECK(r == DT_FOUND || r == DT_NO_TABLE);
                dirtable_lookup_end();
            }
            dirtable_remove(1, 100, model[i].pos, model[i].len, 40000);
            m_del(i);
        } else {                                          // look a key up
            uint16_t key = (uint16_t)(rand() % 700);
            uint32_t want[M_MAX], nw = 0;
            for (unsigned i = 0; i < m_n; i++)
                if (model[i].key == key) want[nw++] = model[i].pos;
            qsort(want, nw, sizeof want[0], cmp_u32);
            uint32_t pos = 0, got = 0;
            dt_find_t r = dirtable_candidate(1, 100, key, true, 0, &pos);
            if (r == DT_NO_TABLE) continue;
            bool same = true;
            while (r == DT_FOUND) {
                same &= got < nw && want[got] == pos;
                got++;
                r = dirtable_candidate(1, 100, key, false, pos, &pos);
            }
            dirtable_lookup_end();
            CHECK(same);
            CHECK_EQ(got, nw);
        }
        CHECK(dirtable_stats().bytes <= 12 * 1024);
        if (step % 1000 == 0 && dirtable_entry(1, 100, 0) != DT_ENTRY_NO_TABLE) {
            for (uint32_t p = 0; p < end + 10; p++) {
                dt_entry_t e = dirtable_entry(1, 100, p);
                dt_entry_t w = p >= end ? DT_ENTRY_PAST_END : m_used[p] ? DT_ENTRY_USED : DT_ENTRY_FREE;
                if (e != w) {
                    CHECK_EQ(e, w);
                    break;
                }
            }
            CHECK_EQ(dirtable_stats().records, m_n);
        }
    }
    CHECK(rebuilds > 1);                  // the small budget and the failures dropped it
    CHECK(failures > 0);
    printf("model: %u sets at the end, %u rebuilds, %u refused chunks\n", m_n, rebuilds, failures);
    teardown();
}


// ---------------------------------------------------------------- several directories, all events

#define MD 5                    // directories
#define MS 400                  // sets per directory at most
#define ME 3000                 // entries per directory at most

typedef struct { uint16_t key; uint32_t pos, len; } mset_t;
static struct {
    mset_t s[MS];
    unsigned n, cap;
    uint8_t used[ME];           // in use: a set's entry, or a stray (build_used)
    uint8_t stray[ME];
    uint32_t end;
} md[MD];

static uint32_t cl(unsigned d) { return 500 + d; }

static bool has_table(unsigned d) { return dirtable_entry(1, cl(d), 0) != DT_ENTRY_NO_TABLE; }

static uint32_t md_fit(unsigned d, uint32_t n) {
    uint32_t run = 0;
    for (uint32_t p = 0;; p++) {
        if (p < ME && md[d].used[p]) run = 0;
        else if (++run == n) return p + 1 - n;
    }
}

static void md_add(unsigned d, uint16_t key, uint32_t pos, uint32_t len) {
    md[d].s[md[d].n++] = (mset_t){key, pos, len};
    for (uint32_t i = 0; i < len; i++) md[d].used[pos + i] = 1;
    if (pos + len > md[d].end) md[d].end = pos + len;
}

static void md_del(unsigned d, unsigned i) {
    for (uint32_t j = 0; j < md[d].s[i].len; j++) md[d].used[md[d].s[i].pos + j] = 0;
    md[d].s[i] = md[d].s[--md[d].n];
}

// Walks the candidates of key until want, as dir_find() does before f_unlink() or f_rename();
// want UINT32_MAX: a name not in the directory (other names may share its key).
static void md_lookup(unsigned d, uint16_t key, uint32_t want) {
    uint32_t pos;
    dt_find_t r = dirtable_candidate(1, cl(d), key, true, 0, &pos);
    while (r == DT_FOUND && pos != want) r = dirtable_candidate(1, cl(d), key, false, pos, &pos);
    if (want != UINT32_MAX) CHECK(r == DT_FOUND || r == DT_NO_TABLE);   // a present name is found
    dirtable_lookup_end();
}

// A scan of directory d feeding a build; one time in 15 a change to d lands mid-scan.
static void md_build(unsigned d) {
    if (has_table(d)) return;
    bool marked = dirtable_marked(1, cl(d));
    uint32_t waits = dirtable_stats().waits;
    bool began = dirtable_build_begin(1, cl(d), md[d].end);
    dirtable_build_progress(64);    // these scans count as large (as build_end's 64 says)
    if (!began) {               // marked, or waited for room: then wanted, as the scan is large
        CHECK(marked || dirtable_marked(1, cl(d)) || dirtable_stats().waits == waits + 1);
        dirtable_leave(DT_LEAVE_OK);
        return;
    }
    CHECK(!marked);
    static int at[ME];
    for (uint32_t p = 0; p < md[d].end; p++) at[p] = -1;
    for (unsigned i = 0; i < md[d].n; i++) at[md[d].s[i].pos] = (int)i;
    uint32_t cut = rand() % 15 == 0 ? (uint32_t)rand() % (md[d].end + 1) : UINT32_MAX;
    for (uint32_t p = 0; p < md[d].end && dirtable_building(); p++) {
        if (p == cut && md[d].n < MS) {
            uint32_t f = md_fit(d, 3);
            if (f + 3 < ME) {
                dirtable_insert(1, cl(d), 9999 & 0xFFFF, f, 3, ME);
                md_add(d, 9999 & 0xFFFF, f, 3);
                CHECK(!dirtable_building());
            }
        }
        if (at[p] >= 0) feed(md[d].s[at[p]].key, p, md[d].s[at[p]].len);
        else if (md[d].stray[p]) dirtable_build_used(p);
    }
    dirtable_build_end(md[d].end, 64);
    dirtable_leave(DT_LEAVE_OK);
}

static int cmp_set(const void *a, const void *b) {
    const mset_t *x = a, *y = b;
    if (x->key != y->key) return x->key < y->key ? -1 : 1;
    return x->pos < y->pos ? -1 : x->pos > y->pos;
}

// Every present table answers exactly the model: each key's candidates, the bitmap and the end.
static void md_verify(bool bits) {
    uint32_t records = 0;
    for (unsigned d = 0; d < MD; d++) {
        if (!has_table(d)) continue;
        records += md[d].n;
        static mset_t sorted[MS];
        memcpy(sorted, md[d].s, md[d].n * sizeof sorted[0]);
        qsort(sorted, md[d].n, sizeof sorted[0], cmp_set);
        for (unsigned i = 0; i < md[d].n;) {
            uint32_t pos;
            dt_find_t r = dirtable_candidate(1, cl(d), sorted[i].key, true, 0, &pos);
            unsigned j = i;
            for (; j < md[d].n && sorted[j].key == sorted[i].key; j++) {
                if (r != DT_FOUND || pos != sorted[j].pos) {
                    CHECK_EQ(r, DT_FOUND);
                    CHECK_EQ(pos, sorted[j].pos);
                    dirtable_lookup_end();
                    return;
                }
                r = dirtable_candidate(1, cl(d), sorted[i].key, false, pos, &pos);
            }
            CHECK_EQ(r, DT_NONE);
            i = j;
        }
        dirtable_lookup_end();
        if (bits)
            for (uint32_t p = 0; p < md[d].end + 8; p++) {
                dt_entry_t w = p >= md[d].end ? DT_ENTRY_PAST_END
                               : md[d].used[p] ? DT_ENTRY_USED : DT_ENTRY_FREE;
                dt_entry_t e = dirtable_entry(1, cl(d), p);
                if (e != w) {
                    CHECK_EQ(e, w);
                    return;
                }
            }
    }
    CHECK_EQ(dirtable_stats().records, records);
}

TEST(random_events_on_several_directories_agree_with_a_model) {
    unsigned evictions = 0, refusals = 0, renames = 0, kept = 0, aborted = 0;
    int failures0 = test_failures;
    for (unsigned seed = 1; seed <= 3; seed++) {
        setup();
        srand(seed * 7919);
        memset(md, 0, sizeof md);
        dirtable_set_budget(3 * 1024 + (unsigned)rand() % (9 * 1024));
        for (unsigned d = 0; d < MD; d++) {
            md[d].cap = 50 + (unsigned)rand() % (MS - 50);
            for (unsigned k = 0; k < 3; k++) {         // a few strays near the front
                uint32_t p = (uint32_t)rand() % 40;
                md[d].stray[p] = md[d].used[p] = 1;
                if (p + 1 > md[d].end) md[d].end = p + 1;
            }
        }
        for (unsigned step = 0; step < 10000; step++) {
            unsigned d = (unsigned)rand() % MD;
            int op = rand() % 100;
            bool grow = (step / 1500) % 2 == 0;
            if (rand() % 25 == 0) fake.fail_all = true;
            else if (rand() % 25 == 0) fake.largest = fake.reserve + DT_MARGIN + (unsigned)rand() % 1100;
            if (op < 12) {
                uint32_t b0 = dirtable_stats().kept, e0 = dirtable_stats().builds;
                md_build(d);
                kept += dirtable_stats().kept - b0;
                aborted += (dirtable_stats().builds - e0) - (dirtable_stats().kept - b0);
            } else if (op < (grow ? 50 : 30) && md[d].n < md[d].cap) {      // create
                uint32_t len = 3 + (uint32_t)(rand() % 4), pos;
                uint16_t key = (uint16_t)(rand() % 300);
                uint32_t f = md_fit(d, len);
                if (dirtable_hint(1, cl(d), len, &pos)) CHECK_EQ(pos, f);
                if (f + len < ME) {
                    dirtable_insert(1, cl(d), key, f, len, ME);
                    md_add(d, key, f, len);
                }
            } else if (op < 62 && md[d].n) {                                // delete
                unsigned i = (unsigned)rand() % md[d].n;
                if (rand() % 4) md_lookup(d, md[d].s[i].key, md[d].s[i].pos);
                dirtable_remove(1, cl(d), md[d].s[i].pos, md[d].s[i].len, ME);
                md_del(d, i);
            } else if (op < 78 && md[d].n) {                                // rename
                unsigned to = rand() % 2 ? d : (unsigned)rand() % MD, i = (unsigned)rand() % md[d].n;
                mset_t old = md[d].s[i];
                uint32_t len = 3 + (uint32_t)(rand() % 4), f = md_fit(to, len);
                uint16_t key = (uint16_t)(rand() % 300);
                if (md[to].n >= MS || f + len >= ME) continue;
                md_lookup(d, old.key, old.pos);             // the old name found
                md_lookup(to, key, UINT32_MAX);             // the new name absent
                dirtable_insert(1, cl(to), key, f, len, ME);
                md_add(to, key, f, len);
                dirtable_remove(1, cl(d), old.pos, old.len, ME);
                for (unsigned k = 0; k < md[d].n; k++)
                    if (md[d].s[k].pos == old.pos) { md_del(d, k); break; }
                renames++;
            } else if (op < 82) {
                dirtable_pressure();
                dirtable_poll();
            } else if (op < 85) {
                fake.now += (uint32_t)rand() % (15u * 60u * 1000u);
                dirtable_poll();
            } else if (op < 86) {
                dirtable_drop_all();
            } else if (op < 87) {
                dirtable_set_budget(3 * 1024 + (unsigned)rand() % (9 * 1024));
            } else {
                dirtable_poll();
            }
            fake.fail_all = false;
            fake.largest = PLENTY;
            CHECK(dirtable_stats().bytes <= 12 * 1024);
            md_verify(step % 8 == 0);
            if (test_failures > failures0) break;
        }
        evictions += dirtable_stats().evictions;
        refusals += (unsigned)dirtable_stats().drops;
        teardown();
    }
    printf("several dirs: %u kept, %u builds ended without a table, %u evictions, %u drops, "
           "%u renames\n", kept, aborted, evictions, refusals, renames);
    CHECK(evictions > 50);
    CHECK(kept > 100);
    CHECK(aborted > 20);
}

#ifdef SOS_TEST_COMMANDS
// Whether set `i` (key_of(i), at i * len) is among its key's candidates.
static bool found_set(uint16_t fsid, uint32_t sclust, uint32_t i, uint32_t len) {
    uint32_t pos = 0;
    bool first = true;
    dt_find_t r;
    while ((r = dirtable_candidate(fsid, sclust, key_of(i), first, pos, &pos)) == DT_FOUND) {
        first = false;
        if (pos == i * len) {
            dirtable_lookup_end();
            return true;
        }
    }
    dirtable_lookup_end();
    return false;
}

// 8000 sets of 3: 79 record chunks and 6 bitmap chunks, past the default build's 64.
TEST(a_raised_budget_keeps_a_table_past_64_chunks) {
    setup();
    dirtable_set_budget(256 * 1024);
    CHECK(dirtable_fits(24000));
    CHECK(build(1, 100, 8000, 3));
    CHECK_EQ(dirtable_stats().tables, 1);
    CHECK(dirtable_stats().bytes > 64 * DT_CHUNK);
    for (uint32_t i = 0; i < 8000; i += 997) CHECK(found_set(1, 100, i, 3));
    CHECK(found_set(1, 100, 7999, 3));
    dirtable_remove(1, 100, 7000 * 3, 3, 24000);        // in the last bitmap chunks
    CHECK(!found_set(1, 100, 7000, 3));
    CHECK(found_set(1, 100, 7001, 3));
    teardown();
}

// A directory marked too big under the default budget builds once the budget is raised: the
// raise judges the marks again (not only the directory's next removal).
TEST(a_raised_budget_lifts_a_too_big_mark) {
    setup();
    CHECK(!dirtable_fits(24000));
    CHECK(!build(1, 100, 8000, 3));
    CHECK(dirtable_marked(1, 100));
    dirtable_set_budget(16 * 1024);                     // lower: the mark stays
    CHECK(dirtable_marked(1, 100));
    dirtable_set_budget(256 * 1024);
    CHECK(!dirtable_marked(1, 100));
    CHECK(build(1, 100, 8000, 3));
    teardown();
}

// Past 255 chunks no budget helps: such a directory is too big, and stays marked through its
// removals (three quarters of 512 KB would hold its bytes, but not its chunk pointers), so it
// isn't built again, refused, and marked again on every removal.
TEST(the_chunk_pointers_bound_a_table_whatever_the_budget) {
    setup();
    dirtable_set_budget(512 * 1024);
    CHECK(!dirtable_fits(90000));                       // 295 + 22 chunks
    CHECK(!build(1, 100, 30000, 3));
    CHECK(dirtable_marked(1, 100));
    CHECK_EQ(dirtable_stats().tables, 0);
    dirtable_remove(1, 100, 0, 3, 90000);
    CHECK(dirtable_marked(1, 100));
    dirtable_set_budget(DT_BUDGET);
    teardown();
}
#endif

TEST_MAIN(
#ifdef SOS_TEST_COMMANDS
    RUN(a_raised_budget_keeps_a_table_past_64_chunks);
    RUN(a_raised_budget_lifts_a_too_big_mark);
    RUN(the_chunk_pointers_bound_a_table_whatever_the_budget);
#endif
    RUN(the_key_is_the_name_hash_folded);
    RUN(a_build_answers_lookups_in_position_order);
    RUN(a_short_scan_keeps_no_table);
    RUN(a_build_never_starts_over_a_table_or_a_mark);
    RUN(a_build_ended_by_the_call_leaves_nothing);
    RUN(the_scans_end_before_what_it_fed_keeps_nothing);
    RUN(inserts_and_removes_across_chunk_boundaries_stay_sorted);
    RUN(a_remove_finds_the_record_next_to_the_last_hit);
    RUN(a_remove_that_does_not_match_drops_the_table);
    RUN(the_hint_is_the_first_run_that_fits);
    RUN(an_entry_in_use_outside_a_set_is_used_for_allocation);
    RUN(the_budget_holds_and_the_oldest_table_goes_first);
    RUN(a_build_evicts_others_as_it_grows_and_never_passes_the_budget);
    RUN(a_small_directorys_build_never_evicts_a_large_table);
    RUN(a_large_directory_that_waited_evicts_on_its_next_build);
    RUN(a_build_past_the_minimum_evicts_in_the_same_scan);
    RUN(a_build_too_big_for_the_budget_marks_the_directory_with_its_count);
    RUN(an_insert_at_a_full_budget_evicts_others_then_marks_too_big);
    RUN(fits_is_the_size_check_before_a_build_on_a_hit);
    RUN(a_block_needs_the_reserve_plus_the_margin_free_after_it);
    RUN(a_change_to_the_directory_being_built_ends_the_build);
    RUN(lookup_and_hint_edges);
    RUN(a_refused_chunk_marks_no_memory_until_the_heap_has_room);
    RUN(a_no_memory_mark_goes_after_ten_minutes_anyway);
    RUN(every_allocation_failing_in_turn_leaves_no_table_and_no_leak);
    RUN(the_tables_own_failures_do_not_raise_the_pressure_flag);
    RUN(pressure_from_another_core_drops_the_tables_at_the_next_poll_but_keeps_marks);
    RUN(in_their_own_pool_sram_pressure_leaves_the_tables);
    RUN(their_own_pools_pressure_drops_them);
    RUN(pressure_during_a_build_waits_for_a_poll_outside_it);
    RUN(a_reclaim_drops_the_tables_at_once_but_keeps_marks);
    RUN(an_idle_table_goes_after_ten_minutes);
    RUN(drop_all_while_a_table_is_in_use_is_deferred_and_reported);
    RUN(leave_drops_on_errors_and_on_denied_after_a_write);
    RUN(marks_offspec_forget_and_the_oldest_replaced);
    RUN(the_map_gives_the_nearest_known_cluster);
    RUN(one_cluster_makes_no_map_and_the_map_counts_in_the_budget);
    RUN(a_full_map_doubles_its_stride);
    RUN(clusters_out_of_sequence_leave_no_map);
    RUN(a_stretch_extends_the_map_only_at_its_end);
    RUN(a_stretch_ends_a_build_of_the_directory);
    RUN(a_refused_map_chunk_keeps_the_table_without_a_map);
    RUN(random_operations_agree_with_a_naive_model);
    RUN(random_events_on_several_directories_agree_with_a_model);
)
