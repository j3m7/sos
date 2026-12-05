// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/files/dirtable.h (#1008, docs/design/dir-table.md §9.1): the directory
// tables' data structure alone, with a fake heap that counts blocks, reports what the test says
// is free and refuses chosen allocations, and a fake clock. Ends with a random comparison against
// a naive model (a plain array scanned linearly).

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

static const dirtable_env_t env = {f_alloc, f_release, f_largest, f_reserve, f_now, f_busy};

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

static bool build(uint16_t fsid, uint32_t sclust, uint32_t n, uint32_t len) {
    if (!dirtable_build_begin(fsid, sclust, n * len)) return false;
    for (uint32_t i = 0; i < n; i++) dirtable_build_set(key_of(i), i * len, len);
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
    for (int i = 0; i < 5; i++) dirtable_build_set(keys[i], (uint32_t)i * 5, 5);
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
    dirtable_build_set(1, 0, 3);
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
    dirtable_build_set(1, 0, 3);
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
    dirtable_build_set(1, 0, 3);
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
    dirtable_build_set(1, 0, 3);
    dirtable_build_used(4);               // a stray secondary entry (hook 2)
    dirtable_build_set(2, 8, 3);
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
        dirtable_build_set(key_of(i), i * 5, 5);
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

TEST(a_build_too_big_for_the_budget_marks_the_directory_with_its_count) {
    setup();
    CHECK(build(1, 100, 100, 5));
    CHECK(dirtable_build_begin(1, 200, 24000));
    uint32_t fed = 0;
    while (dirtable_building() && fed < 10000) {
        dirtable_build_set(key_of(fed), fed * 4, 4);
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

TEST(a_chunk_needs_the_reserve_plus_the_margin_free) {
    setup();
    fake.largest = fake.reserve + DT_MARGIN + DT_CHUNK - 1;
    CHECK(!dirtable_build_begin(1, 100, 100));
    CHECK(dirtable_marked(1, 100));
    CHECK_EQ(fake.blocks, 0);
    dirtable_drop_all();
    fake.largest = fake.reserve + DT_MARGIN + DT_CHUNK;
    CHECK(dirtable_build_begin(1, 100, 100));
    dirtable_build_abort();
    teardown();
}

TEST(a_refused_chunk_marks_no_memory_until_the_heap_has_room) {
    setup();
    CHECK(dirtable_build_begin(1, 100, 2000));
    for (uint32_t i = 0; i < 102; i++) dirtable_build_set(key_of(i), i * 3, 3);
    fake.largest = fake.reserve;          // the next chunk is refused
    dirtable_build_set(1, 306, 3);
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
        for (uint32_t i = 0; began && i < 1500; i++) dirtable_build_set(key_of(i), i * 4, 4);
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
        if (m_at[p] >= 0) dirtable_build_set(model[m_at[p]].key, p, model[m_at[p]].len);
    bool kept = dirtable_build_end(end, 200);
    dirtable_leave(DT_LEAVE_OK);
    return kept;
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

TEST_MAIN(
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
    RUN(a_build_too_big_for_the_budget_marks_the_directory_with_its_count);
    RUN(an_insert_at_a_full_budget_evicts_others_then_marks_too_big);
    RUN(fits_is_the_size_check_before_a_build_on_a_hit);
    RUN(a_chunk_needs_the_reserve_plus_the_margin_free);
    RUN(a_refused_chunk_marks_no_memory_until_the_heap_has_room);
    RUN(a_no_memory_mark_goes_after_ten_minutes_anyway);
    RUN(every_allocation_failing_in_turn_leaves_no_table_and_no_leak);
    RUN(the_tables_own_failures_do_not_raise_the_pressure_flag);
    RUN(pressure_from_another_core_drops_the_tables_at_the_next_poll_but_keeps_marks);
    RUN(pressure_during_a_build_waits_for_a_poll_outside_it);
    RUN(an_idle_table_goes_after_ten_minutes);
    RUN(drop_all_while_a_table_is_in_use_is_deferred_and_reported);
    RUN(leave_drops_on_errors_and_on_denied_after_a_write);
    RUN(marks_offspec_forget_and_the_oldest_replaced);
    RUN(random_operations_agree_with_a_naive_model);
)
