// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/files/sdfault.c: `sd fault`'s write count and when a fault fires.

#include <stdint.h>

#include "files/sdfault.h"
#include "test.h"

// Writes `n` times; returns how many of them were told to pass.
static unsigned passes(unsigned n) {
    unsigned p = 0;
    for (unsigned i = 0; i < n; i++)
        p += sdfault_write() == SDFAULT_PASS;
    return p;
}

TEST(off_by_default_and_not_counting) {
    sdfault_off();
    CHECK_EQ(passes(1000), 1000);
    CHECK(!sdfault_state()->counting);
    CHECK_EQ(sdfault_state()->writes, 0);
    CHECK_EQ(sdfault_state()->armed, SDFAULT_OFF);
}

TEST(fail_fires_once_at_n) {
    CHECK(sdfault_arm(SDFAULT_FAIL, 5));
    CHECK_EQ(sdfault_state()->armed, SDFAULT_FAIL);
    CHECK_EQ(sdfault_state()->at, 5);
    CHECK_EQ(passes(4), 4);
    CHECK_EQ(sdfault_state()->writes, 4);
    CHECK_EQ(sdfault_write(), SDFAULT_DO_FAIL);
    CHECK_EQ(sdfault_state()->armed, SDFAULT_OFF);
    CHECK_EQ(sdfault_state()->fired, SDFAULT_FAIL);
    // Later writes go through, and are still counted.
    CHECK_EQ(passes(100), 100);
    CHECK_EQ(sdfault_state()->writes, 105);
    CHECK(sdfault_state()->counting);
}

TEST(first_write_is_one) {
    CHECK(sdfault_arm(SDFAULT_REBOOT, 1));
    CHECK_EQ(sdfault_write(), SDFAULT_DO_REBOOT);
    CHECK_EQ(sdfault_state()->writes, 1);
    CHECK_EQ(sdfault_state()->fired, SDFAULT_REBOOT);
}

TEST(rearm_replaces_and_restarts_count) {
    CHECK(sdfault_arm(SDFAULT_FAIL, 3));
    CHECK_EQ(passes(2), 2);
    CHECK(sdfault_arm(SDFAULT_REBOOT, 3));
    CHECK_EQ(sdfault_state()->writes, 0);
    CHECK_EQ(sdfault_state()->fired, SDFAULT_OFF);
    CHECK_EQ(passes(2), 2);
    CHECK_EQ(sdfault_write(), SDFAULT_DO_REBOOT);
}

TEST(off_disarms_and_stops_counting) {
    CHECK(sdfault_arm(SDFAULT_FAIL, 2));
    CHECK_EQ(passes(1), 1);
    sdfault_off();
    CHECK_EQ(passes(10), 10);
    CHECK(!sdfault_state()->counting);
    CHECK_EQ(sdfault_state()->writes, 0);
}

TEST(bad_arguments_change_nothing) {
    CHECK(sdfault_arm(SDFAULT_FAIL, 7));
    CHECK_EQ(passes(3), 3);
    CHECK(!sdfault_arm(SDFAULT_FAIL, 0));
    CHECK(!sdfault_arm(SDFAULT_REBOOT, SDFAULT_MAX_N + 1));
    CHECK(!sdfault_arm(SDFAULT_OFF, 4));
    CHECK_EQ(sdfault_state()->armed, SDFAULT_FAIL);
    CHECK_EQ(sdfault_state()->at, 7);
    CHECK_EQ(sdfault_state()->writes, 3);
    CHECK(sdfault_arm(SDFAULT_REBOOT, SDFAULT_MAX_N));
    sdfault_off();
}

TEST(large_n_fires) {
    CHECK(sdfault_arm(SDFAULT_FAIL, 70000));
    CHECK_EQ(passes(69999), 69999);
    CHECK_EQ(sdfault_write(), SDFAULT_DO_FAIL);
    sdfault_off();
}

TEST(read_fault_fires_once_at_n) {
    sdfault_off();
    CHECK(!sdfault_read());             // none armed
    CHECK(!sdfault_arm_read(0));
    CHECK(!sdfault_arm_read(SDFAULT_MAX_N + 1));
    CHECK(sdfault_arm_read(3));
    uint32_t at, reads;
    sdfault_read_state(&at, &reads);
    CHECK_EQ(at, 3);
    CHECK_EQ(reads, 0);
    CHECK(!sdfault_read());
    CHECK(!sdfault_read());
    CHECK(sdfault_read());
    CHECK(!sdfault_read());             // once
    sdfault_read_state(&at, &reads);
    CHECK_EQ(at, 0);
    // Apart from the writes, and disarmed by sdfault_off() with them.
    CHECK(sdfault_arm_read(1));
    CHECK(sdfault_arm(SDFAULT_FAIL, 1));
    CHECK_EQ(sdfault_write(), SDFAULT_DO_FAIL);
    sdfault_read_state(&at, &reads);
    CHECK_EQ(at, 1);
    sdfault_off();
    CHECK(!sdfault_read());
}

TEST(a_cut_fires_once_at_n) {
    sdfault_off();
    uint32_t at, blocks;
    bool reset;
    CHECK(!sdfault_cut());              // none armed
    CHECK(!sdfault_arm_cut(0, false));
    CHECK(!sdfault_arm_cut(SDFAULT_MAX_N + 1, false));
    CHECK(sdfault_arm_cut(2, true));
    CHECK(!sdfault_cut());
    sdfault_cut_state(&at, &blocks, &reset);
    CHECK_EQ(at, 2);
    CHECK_EQ(blocks, 1);
    CHECK(reset);
    CHECK(sdfault_cut());
    CHECK(!sdfault_cut());              // once
    CHECK(sdfault_arm_cut(1, false));
    CHECK(sdfault_arm(SDFAULT_FAIL, 1));        // apart from the writes
    CHECK_EQ(sdfault_write(), SDFAULT_DO_FAIL);
    sdfault_cut_state(&at, &blocks, &reset);
    CHECK_EQ(at, 1);
    CHECK(!reset);
    sdfault_off();
    CHECK(!sdfault_cut());
}

TEST(a_failed_stop_fires_once_at_n) {
    sdfault_off();
    uint32_t at, stops;
    CHECK(!sdfault_stop());             // none armed
    CHECK(!sdfault_arm_stop(0));
    CHECK(!sdfault_arm_stop(SDFAULT_MAX_N + 1));
    CHECK(sdfault_arm_stop(2));
    CHECK(!sdfault_stop());
    sdfault_stop_state(&at, &stops);
    CHECK_EQ(at, 2);
    CHECK_EQ(stops, 1);
    CHECK(!sdfault_cut());              // apart from the blocks
    CHECK(sdfault_stop());
    CHECK(!sdfault_stop());             // once
    CHECK(sdfault_arm_stop(1));
    sdfault_off();
    CHECK(!sdfault_stop());
}

TEST(every_nth_block_read_is_spoiled_until_off) {
    sdfault_off();
    uint32_t every, blocks, spoiled;
    CHECK(!sdfault_spoil());            // not armed
    CHECK(!sdfault_arm_spoil(0));
    CHECK(!sdfault_arm_spoil(SDFAULT_MAX_N + 1));
    CHECK(sdfault_arm_spoil(3));
    for (unsigned i = 1; i <= 30; i++)
        CHECK_EQ(sdfault_spoil(), i % 3 == 0);
    sdfault_spoil_state(&every, &blocks, &spoiled);
    CHECK_EQ(every, 3);
    CHECK_EQ(blocks, 30);
    CHECK_EQ(spoiled, 10);
    CHECK(!sdfault_read());             // apart from the others
    sdfault_off();
    CHECK(!sdfault_spoil());
    sdfault_spoil_state(&every, &blocks, &spoiled);
    CHECK_EQ(every, 0);
}

TEST_MAIN(
    RUN(every_nth_block_read_is_spoiled_until_off);
    RUN(a_failed_stop_fires_once_at_n);
    RUN(a_cut_fires_once_at_n);
    RUN(read_fault_fires_once_at_n);
    RUN(off_by_default_and_not_counting);
    RUN(fail_fires_once_at_n);
    RUN(first_write_is_one);
    RUN(rearm_replaces_and_restarts_count);
    RUN(off_disarms_and_stops_counting);
    RUN(bad_arguments_change_nothing);
    RUN(large_n_fires);
)
