// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/failcount.c: the count of wrong console passwords kept in flash, on
// a fake flash sector that behaves like the real one (programming can only clear bits; an
// erase sets them all).

#include <string.h>

#include "core/failcount.h"
#include "test.h"

static uint8_t flash[FAILCOUNT_SECTOR];
static unsigned programs, erases;
static int fail_program_at = -1;        // the nth program from now fails (0 = the next)
static bool fail_erase;
static bool cut_power;                  // a program is "cut": only half of its bits land
static bool silent_program;             // a program reports success and changes nothing
static bool silent_erase;               // an erase reports success and changes nothing

static bool no_sector;                  // the store has no sector: reads NULL, writes fail
static const uint8_t *f_read(void *ctx) { (void)ctx; return no_sector ? NULL : flash; }
static bool f_program(void *ctx, unsigned page, const uint8_t *data) {
    (void)ctx;
    CHECK(page < FAILCOUNT_SECTOR / FAILCOUNT_PAGE);
    if (no_sector)
        return false;
    if (fail_program_at == 0) {
        fail_program_at = -1;
        return false;
    }
    if (fail_program_at > 0)
        fail_program_at--;
    programs++;
    if (silent_program)
        return true;
    for (unsigned i = 0; i < FAILCOUNT_PAGE; i++) {
        if (cut_power && i >= FAILCOUNT_PAGE / 2)
            break;
        flash[page * FAILCOUNT_PAGE + i] &= data[i];    // bits only go from 1 to 0
    }
    return true;
}
static bool f_erase(void *ctx) {
    (void)ctx;
    if (fail_erase || no_sector)
        return false;
    erases++;
    if (!silent_erase)
        memset(flash, 0xff, sizeof(flash));
    return true;
}
static const failcount_store_t store = { NULL, f_read, f_program, f_erase };

static void fresh(void) {
    memset(flash, 0xff, sizeof(flash));
    programs = erases = 0;
    fail_program_at = -1;
    fail_erase = cut_power = silent_program = silent_erase = false;
    failcount_init(&store);
}
static void reboot(void) { failcount_init(&store); }

TEST(blank_sector_is_zero) {
    fresh();
    CHECK_EQ(failcount_get(), 0);
    CHECK_EQ(programs, 0);              // reading writes nothing
    CHECK_EQ(erases, 0);
    CHECK(failcount_clear());           // nothing to clear, nothing written
    CHECK_EQ(programs, 0);
}

TEST(counts_and_survives_a_reboot) {
    fresh();
    for (unsigned i = 1; i <= 5; i++) {
        CHECK(failcount_attempt());
        CHECK_EQ(failcount_get(), i);
        reboot();
        CHECK_EQ(failcount_get(), i);
    }
}

// The point of it: the attempt is in flash BEFORE the check runs. A reset during the check
// (never reaching "wrong" or "right") leaves it counted.
TEST(an_attempt_cut_short_by_a_reset_is_counted) {
    fresh();
    CHECK(failcount_attempt());
    reboot();                           // the check never finished
    CHECK_EQ(failcount_get(), 1);
    CHECK(failcount_attempt());
    reboot();
    CHECK_EQ(failcount_get(), 2);
}

TEST(a_right_password_clears_it) {
    fresh();
    for (int i = 0; i < 3; i++)
        CHECK(failcount_attempt());
    CHECK(failcount_attempt());         // the one that turns out right
    CHECK(failcount_clear());
    CHECK_EQ(failcount_get(), 0);
    reboot();
    CHECK_EQ(failcount_get(), 0);
    CHECK(failcount_attempt());         // and it counts from zero again
    CHECK_EQ(failcount_get(), 1);
    reboot();
    CHECK_EQ(failcount_get(), 1);
}

// Counting and clearing need no erase: the first attempt on a blank sector erases once (the
// sector may have held anything) and writes the marker; after that only bits are cleared.
TEST(no_erase_in_normal_use) {
    fresh();
    CHECK(failcount_attempt());
    CHECK_EQ(erases, 1);
    for (int i = 0; i < 200; i++) {
        CHECK(failcount_attempt());
        if (i % 3 == 0)
            CHECK(failcount_clear());
    }
    CHECK_EQ(erases, 1);
}

// Whatever the sector held before isn't a count.
TEST(garbage_is_zero_and_is_replaced) {
    fresh();
    for (size_t i = 0; i < sizeof(flash); i++)
        flash[i] = (uint8_t)(i * 7);
    reboot();
    CHECK_EQ(failcount_get(), 0);
    CHECK(failcount_attempt());
    CHECK_EQ(erases, 1);
    CHECK_EQ(failcount_get(), 1);
    reboot();
    CHECK_EQ(failcount_get(), 1);
    memset(flash, 0, sizeof(flash));    // all zero: no marker either
    reboot();
    CHECK_EQ(failcount_get(), 0);
}

// Many wrong answers between right ones: clearing spans pages of the track.
TEST(clearing_across_pages) {
    fresh();
    unsigned n = FAILCOUNT_PAGE * 8 * 2 + 37;           // more than two pages of bits
    for (unsigned i = 0; i < n; i++)
        CHECK(failcount_attempt());
    CHECK_EQ(failcount_get(), n);
    reboot();
    CHECK_EQ(failcount_get(), n);
    CHECK(failcount_clear());
    CHECK_EQ(failcount_get(), 0);
    reboot();
    CHECK_EQ(failcount_get(), 0);
    CHECK(failcount_attempt());
    reboot();
    CHECK_EQ(failcount_get(), 1);
}

// The attempts track fills up: the sector is erased and what is outstanding is carried over.
TEST(full_track_starts_over_keeping_the_count) {
    fresh();
    for (unsigned i = 0; i < FAILCOUNT_CAPACITY - 3; i++)
        CHECK(failcount_attempt());
    CHECK(failcount_clear());
    for (int i = 0; i < 3; i++)
        CHECK(failcount_attempt());     // the track is now full, 3 outstanding
    CHECK_EQ(failcount_get(), 3);
    CHECK_EQ(erases, 1);
    CHECK(failcount_attempt());         // no room: erase, carry 3, count this one
    CHECK_EQ(erases, 2);
    CHECK_EQ(failcount_get(), 4);
    reboot();
    CHECK_EQ(failcount_get(), 4);
    CHECK(failcount_clear());
    reboot();
    CHECK_EQ(failcount_get(), 0);
}

// Full of nothing but wrong answers: the carried count is capped, still far above what the
// longest delay needs.
TEST(full_track_of_failures_is_capped) {
    fresh();
    for (unsigned i = 0; i < FAILCOUNT_CAPACITY; i++)
        CHECK(failcount_attempt());
    CHECK_EQ(failcount_get(), FAILCOUNT_CAPACITY);
    CHECK(failcount_attempt());
    CHECK_EQ(failcount_get(), FAILCOUNT_CARRY_MAX + 1);
    reboot();
    CHECK_EQ(failcount_get(), FAILCOUNT_CARRY_MAX + 1);
}

// Flash that can't be written: the count still goes up in RAM, so the delays grow until the
// next reboot, and the caller is told.
TEST(write_failures_count_in_ram) {
    fresh();
    CHECK(failcount_attempt());
    fail_program_at = 0;
    CHECK(!failcount_attempt());
    CHECK_EQ(failcount_get(), 2);
    fail_program_at = 0;
    CHECK(!failcount_attempt());
    CHECK_EQ(failcount_get(), 3);
    reboot();
    CHECK_EQ(failcount_get(), 1);       // only the written one survived
    fresh();
    fail_erase = true;
    CHECK(!failcount_attempt());        // a blank sector that can't be started
    CHECK_EQ(failcount_get(), 1);
    fail_erase = false;
    CHECK(failcount_attempt());
    CHECK_EQ(failcount_get(), 2);       // one in RAM, one in flash
    CHECK(failcount_clear());
    CHECK_EQ(failcount_get(), 0);
}

// A clear that fails partway is not reported as done, and what a reboot will see is what the
// count says.
TEST(a_failed_clear_is_not_a_clear) {
    fresh();
    unsigned n = FAILCOUNT_PAGE * 8 + 5;                // the clear needs two programs
    for (unsigned i = 0; i < n; i++)
        CHECK(failcount_attempt());
    fail_program_at = 1;                                // the second one fails
    CHECK(!failcount_clear());
    unsigned left = failcount_get();
    CHECK(left > 0 && left < n);
    reboot();
    CHECK_EQ(failcount_get(), left);
    CHECK(failcount_clear());
    CHECK_EQ(failcount_get(), 0);
}

// Power lost while the attempt's bit is being written: it lands or it doesn't, and either way
// the next boot reads a sane count and carries on.
TEST(a_cut_write_leaves_a_sane_count) {
    fresh();
    CHECK(failcount_attempt());
    CHECK(failcount_attempt());
    cut_power = true;
    failcount_attempt();
    cut_power = false;
    reboot();
    unsigned c = failcount_get();
    CHECK(c == 2 || c == 3);
    CHECK(failcount_attempt());
    CHECK_EQ(failcount_get(), c + 1);
    CHECK(failcount_clear());
    reboot();
    CHECK_EQ(failcount_get(), 0);
}

// The flash call itself reports nothing on the board, so a write that didn't take must be
// found by reading back: it is reported, and the count still goes up in RAM.
// A board whose firmware image reaches the count's sector has no sector to use (failflash.c):
// the store reads NULL and refuses writes. The count is zero at boot, goes up in RAM, each
// attempt reports that it wasn't stored, and nothing is ever read through the NULL.
TEST(no_sector_counts_in_ram_only) {
    memset(flash, 0xff, sizeof(flash));
    no_sector = true;
    programs = erases = 0;
    failcount_init(&store);
    CHECK_EQ(failcount_get(), 0);
    CHECK(!failcount_attempt());
    CHECK(!failcount_attempt());
    CHECK_EQ(failcount_get(), 2);
    CHECK(failcount_clear());           // nothing stored, so nothing to clear in flash
    CHECK_EQ(failcount_get(), 0);
    CHECK(!failcount_attempt());
    CHECK_EQ(failcount_get(), 1);
    CHECK_EQ(programs, 0);
    CHECK_EQ(erases, 0);
    failcount_init(&store);             // a reboot: nothing was kept
    CHECK_EQ(failcount_get(), 0);
    no_sector = false;
}

TEST(a_write_that_did_not_take_is_noticed) {
    fresh();
    CHECK(failcount_attempt());
    silent_program = true;
    CHECK(!failcount_attempt());
    CHECK_EQ(failcount_get(), 2);
    CHECK(!failcount_attempt());
    CHECK_EQ(failcount_get(), 3);
    silent_program = false;
    CHECK(failcount_attempt());
    CHECK_EQ(failcount_get(), 4);
    reboot();
    CHECK_EQ(failcount_get(), 4);       // the last one took what the failed ones left
    // A clear that didn't take isn't a clear.
    silent_program = true;
    CHECK(!failcount_clear());
    silent_program = false;
    reboot();
    CHECK_EQ(failcount_get(), 4);
    CHECK(failcount_clear());
    reboot();
    CHECK_EQ(failcount_get(), 0);
    // An erase that didn't take, over garbage: nothing is trusted, the count stays in RAM.
    fresh();
    memset(flash, 0x5a, sizeof(flash));
    reboot();
    silent_erase = true;
    CHECK(!failcount_attempt());
    CHECK_EQ(failcount_get(), 1);
    CHECK(!failcount_attempt());
    CHECK_EQ(failcount_get(), 2);
    silent_erase = false;
    CHECK(failcount_attempt());
    CHECK_EQ(failcount_get(), 3);
}

// The attempts track is full and starting over fails after the erase: the outstanding count
// was only in the erased track. It must not drop: it is carried in RAM.
TEST(a_failed_restart_keeps_the_count) {
    fresh();
    for (unsigned i = 0; i < FAILCOUNT_CAPACITY - 5; i++)
        CHECK(failcount_attempt());
    CHECK(failcount_clear());
    for (int i = 0; i < 5; i++)
        CHECK(failcount_attempt());     // full, 5 outstanding
    CHECK_EQ(failcount_get(), 5);
    fail_program_at = 0;                // the marker's write, right after the erase
    CHECK(!failcount_attempt());
    CHECK_EQ(failcount_get(), 6);       // not 1
    CHECK(failcount_attempt());         // flash works again: counted there from now on
    CHECK_EQ(failcount_get(), 7);
    fresh();
    for (unsigned i = 0; i < FAILCOUNT_CAPACITY - 5; i++)
        CHECK(failcount_attempt());
    CHECK(failcount_clear());
    for (int i = 0; i < 5; i++)
        CHECK(failcount_attempt());
    fail_program_at = 1;                // the marker lands, the carry's write fails
    CHECK(!failcount_attempt());
    CHECK_EQ(failcount_get(), 6);
    fail_erase = true;                  // or the erase itself fails: the full track stays
    fresh();
    fail_erase = false;
    for (unsigned i = 0; i < FAILCOUNT_CAPACITY; i++)
        CHECK(failcount_attempt());
    fail_erase = true;
    CHECK(!failcount_attempt());
    CHECK_EQ(failcount_get(), FAILCOUNT_CAPACITY + 1);
    reboot();
    CHECK_EQ(failcount_get(), FAILCOUNT_CAPACITY);
}

// Only this sector's own bits are touched, and never set: every program is one page, and the
// marker stays.
TEST(marker_stays) {
    fresh();
    for (int i = 0; i < 20; i++)
        CHECK(failcount_attempt());
    CHECK(failcount_clear());
    CHECK(!memcmp(flash, "SOSFAIL1", 8));
    for (unsigned i = 8; i < FAILCOUNT_PAGE; i++)
        CHECK_EQ(flash[i], 0xff);       // the rest of the marker's page is untouched
}


// --- `sudo`'s count, beside the console's (docs/design/sudo.md §6) ------------------------------

TEST(the_two_counts_are_apart) {
    fresh();
    CHECK(failcount_attempt());
    CHECK(failcount_sudo_attempt());
    CHECK(failcount_sudo_attempt());
    CHECK(failcount_sudo_attempt());
    CHECK_EQ(erases, 1);
    for (int again = 0; again < 2; again++) {
        CHECK_EQ(failcount_get(), 1);
        CHECK_EQ(failcount_sudo_get(), 3);
        reboot();
    }
    CHECK(failcount_clear());
    CHECK_EQ(failcount_sudo_get(), 3);
    CHECK(failcount_attempt());
    CHECK(failcount_sudo_clear());
    reboot();
    CHECK_EQ(failcount_get(), 1);
    CHECK_EQ(failcount_sudo_get(), 0);
    CHECK_EQ(erases, 1);
}

// Either count's full track starts the sector over, with both written back.
TEST(a_full_track_keeps_both_counts) {
    fresh();
    CHECK(failcount_attempt());
    CHECK(failcount_attempt());
    for (unsigned i = 0; i < FAILCOUNT_SUDO_CAPACITY - 3; i++)
        CHECK(failcount_sudo_attempt());
    CHECK(failcount_sudo_clear());
    for (unsigned i = 0; i < 3; i++)
        CHECK(failcount_sudo_attempt());
    CHECK_EQ(erases, 1);
    CHECK(failcount_sudo_attempt());                // no bit left
    CHECK_EQ(erases, 2);
    CHECK_EQ(failcount_sudo_get(), 4);
    CHECK_EQ(failcount_get(), 2);
    reboot();
    CHECK_EQ(failcount_sudo_get(), 4);
    CHECK_EQ(failcount_get(), 2);

    fresh();
    for (unsigned i = 0; i < FAILCOUNT_CAPACITY; i++)
        CHECK(failcount_attempt());
    CHECK(failcount_clear());
    for (unsigned i = 0; i < 10; i++)
        CHECK(failcount_sudo_attempt());
    CHECK_EQ(erases, 1);
    CHECK(failcount_attempt());
    CHECK_EQ(erases, 2);
    reboot();
    CHECK_EQ(failcount_get(), 1);
    CHECK_EQ(failcount_sudo_get(), 10);             // the console's checks don't turn `sudo` on again
}

// A sector the last release wrote: its console count stands, and `sudo`'s page is untouched.
TEST(an_older_firmwares_sector_goes_on) {
    fresh();
    CHECK(failcount_attempt());
    for (unsigned i = FAILCOUNT_SECTOR - FAILCOUNT_PAGE; i < FAILCOUNT_SECTOR; i++)
        CHECK_EQ(flash[i], 0xff);
    CHECK(failcount_sudo_attempt());
    CHECK_EQ(erases, 1);
    CHECK_EQ(failcount_get(), 1);
}

// What flash doesn't take is said, and neither count goes down for it.
TEST(a_write_that_fails_lowers_neither_count) {
    fresh();
    for (unsigned i = 0; i < 4; i++)
        CHECK(failcount_sudo_attempt());
    CHECK(failcount_attempt());
    silent_program = true;
    CHECK(!failcount_sudo_attempt());
    CHECK_EQ(failcount_sudo_get(), 5);
    CHECK_EQ(failcount_get(), 1);
    CHECK(!failcount_attempt());
    CHECK_EQ(failcount_sudo_get(), 5);
    CHECK_EQ(failcount_get(), 2);
    silent_program = false;
    // The erase of a full track takes, and nothing after it does.
    fresh();
    for (unsigned i = 0; i < FAILCOUNT_CAPACITY; i++)
        CHECK(failcount_attempt());
    CHECK(failcount_clear());
    for (unsigned i = 0; i < 10; i++)
        CHECK(failcount_sudo_attempt());
    fail_program_at = 0;
    CHECK(!failcount_attempt());
    CHECK_EQ(failcount_sudo_get(), 10);
    CHECK_EQ(failcount_get(), 1);
    CHECK(failcount_attempt());                     // and both go back into flash with the next
    reboot();
    CHECK_EQ(failcount_sudo_get(), 10);
}

// What only RAM held goes back into flash when the sector starts over: for the count that is
// attempted as for the other. Neither is lower after it, nor after a restart.
TEST(a_new_sector_gets_what_only_ram_held) {
    fresh();
    for (unsigned i = 0; i < FAILCOUNT_CAPACITY - 3; i++)
        CHECK(failcount_attempt());
    CHECK(failcount_clear());
    for (unsigned i = 0; i < 3; i++)
        CHECK(failcount_attempt());                 // full, 3 outstanding
    fail_erase = true;
    for (unsigned i = 0; i < 5; i++)
        CHECK(!failcount_attempt());
    CHECK_EQ(failcount_get(), 8);
    fail_erase = false;
    CHECK(failcount_attempt());
    CHECK_EQ(failcount_get(), 9);
    reboot();
    CHECK_EQ(failcount_get(), 9);
    // `sudo` has 9; the console's full track erases the sector, and the marker isn't written.
    fresh();
    for (unsigned i = 0; i < FAILCOUNT_CAPACITY; i++)
        CHECK(failcount_attempt());
    CHECK(failcount_clear());
    for (unsigned i = 0; i < 9; i++)
        CHECK(failcount_sudo_attempt());
    fail_program_at = 0;
    CHECK(!failcount_attempt());
    CHECK(failcount_sudo_attempt());                // the check may run: this must stay
    CHECK_EQ(failcount_sudo_get(), 10);
    reboot();
    CHECK_EQ(failcount_sudo_get(), 10);
    CHECK_EQ(failcount_get(), 1);
}

// The same with every write of that attempt failing in turn, for either count: once an attempt says
// it is in flash, all of its count is, whatever failed before.
TEST(an_attempt_that_took_has_the_whole_count_in_flash) {
    for (int at = 0; at < 5; at++)
        for (int sudo = 0; sudo < 2; sudo++) {
            fresh();
            for (unsigned i = 0; i < FAILCOUNT_CAPACITY - 4; i++)
                failcount_attempt();
            CHECK(failcount_clear());
            for (unsigned i = 0; i < 4; i++)
                CHECK(failcount_attempt());         // full, 4 outstanding
            for (unsigned i = 0; i < 9; i++)
                CHECK(failcount_sudo_attempt());
            fail_program_at = at;
            failcount_attempt();                    // the sector starts over, and is cut somewhere
            fail_program_at = -1;
            CHECK_EQ(failcount_get(), 5);
            CHECK_EQ(failcount_sudo_get(), 9);
            CHECK(sudo ? failcount_sudo_attempt() : failcount_attempt());
            CHECK_EQ(failcount_get(), sudo ? 5 : 6);
            CHECK_EQ(failcount_sudo_get(), sudo ? 10 : 9);
            reboot();
            CHECK_EQ(failcount_get(), sudo ? 5 : 6);
            CHECK_EQ(failcount_sudo_get(), sudo ? 10 : 9);
        }
}

// What only RAM held of the other count doesn't fit its track any more: the sector starts over.
TEST(an_attempt_saves_the_other_count_from_a_full_track) {
    fresh();
    for (unsigned i = 0; i < FAILCOUNT_SUDO_CAPACITY - 4; i++)
        CHECK(failcount_sudo_attempt());
    CHECK(failcount_sudo_clear());
    silent_program = fail_erase = true;        // the marker stays
    for (unsigned i = 0; i < 9; i++)
        CHECK(!failcount_sudo_attempt());
    silent_program = fail_erase = false;
    CHECK(failcount_attempt());
    reboot();
    CHECK_EQ(failcount_sudo_get(), 9);
    CHECK_EQ(failcount_get(), 1);
}

TEST(inspect_sees_sudos_tracks) {
    failcount_info_t i;
    fresh();
    for (unsigned n = 0; n < 3; n++)
        CHECK(failcount_sudo_attempt());
    CHECK(failcount_sudo_clear());
    CHECK(failcount_sudo_attempt());
    failcount_inspect(flash, &i);
    CHECK_EQ(i.sudo_attempts, 4);
    CHECK_EQ(i.sudo_cleared, 3);
    CHECK_EQ(i.attempts, 0);
    CHECK(!i.sudo_bad && !i.stray && !i.cleared_over);
    flash[FAILCOUNT_SECTOR - FAILCOUNT_PAGE + 20] = 0;
    failcount_inspect(flash, &i);
    CHECK(i.sudo_bad && !i.stray && !i.cleared_over);
}

// --- failcount_inspect: what the `failcount` health check reads --------------------------------

TEST(inspect_erased_marked_other_none) {
    failcount_info_t i;
    fresh();
    failcount_inspect(flash, &i);
    CHECK_EQ(i.state, FAILCOUNT_SECTOR_ERASED);
    failcount_inspect(NULL, &i);
    CHECK_EQ(i.state, FAILCOUNT_SECTOR_NONE);
    flash[100] = 0x12;
    failcount_inspect(flash, &i);
    CHECK_EQ(i.state, FAILCOUNT_SECTOR_OTHER);
}

TEST(inspect_counts_like_the_login) {
    failcount_info_t i;
    fresh();
    for (unsigned n = 0; n < 11; n++)
        CHECK(failcount_attempt());
    CHECK(failcount_clear());
    CHECK(failcount_attempt());
    CHECK(failcount_attempt());
    failcount_inspect(flash, &i);
    CHECK_EQ(i.state, FAILCOUNT_SECTOR_MARKED);
    CHECK_EQ(i.attempts, 13);
    CHECK_EQ(i.cleared, 11);
    CHECK_EQ(i.attempts - i.cleared, failcount_get());
    CHECK(!i.stray);
    CHECK(!i.cleared_over);
}

TEST(inspect_finds_stray_bits_and_cleared_over) {
    failcount_info_t i;
    fresh();
    CHECK(failcount_attempt());
    CHECK(failcount_attempt());                 // attempts 2
    flash[FAILCOUNT_PAGE + 10] &= 0xfe;         // a cleared bit far past the count
    failcount_inspect(flash, &i);
    CHECK(i.stray);
    CHECK_EQ(i.attempts, 2);
    fresh();
    CHECK(failcount_attempt());
    flash[FAILCOUNT_PAGE + FAILCOUNT_TRACK_BYTES] = 0xf0;   // cleared track 4 > attempts 1
    failcount_inspect(flash, &i);
    CHECK(!i.stray);
    CHECK(i.cleared_over);
}

TEST_MAIN(
    RUN(blank_sector_is_zero);
    RUN(counts_and_survives_a_reboot);
    RUN(an_attempt_cut_short_by_a_reset_is_counted);
    RUN(a_right_password_clears_it);
    RUN(no_erase_in_normal_use);
    RUN(garbage_is_zero_and_is_replaced);
    RUN(clearing_across_pages);
    RUN(full_track_starts_over_keeping_the_count);
    RUN(full_track_of_failures_is_capped);
    RUN(write_failures_count_in_ram);
    RUN(a_failed_clear_is_not_a_clear);
    RUN(a_cut_write_leaves_a_sane_count);
    RUN(no_sector_counts_in_ram_only);
    RUN(a_write_that_did_not_take_is_noticed);
    RUN(a_failed_restart_keeps_the_count);
    RUN(marker_stays);
    RUN(the_two_counts_are_apart);
    RUN(a_full_track_keeps_both_counts);
    RUN(an_older_firmwares_sector_goes_on);
    RUN(a_write_that_fails_lowers_neither_count);
    RUN(a_new_sector_gets_what_only_ram_held);
    RUN(an_attempt_that_took_has_the_whole_count_in_flash);
    RUN(an_attempt_saves_the_other_count_from_a_full_track);
    RUN(inspect_sees_sudos_tracks);
    RUN(inspect_erased_marked_other_none);
    RUN(inspect_counts_like_the_login);
    RUN(inspect_finds_stray_bits_and_cleared_over);
)
