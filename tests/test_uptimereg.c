// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/uptimereg.h: the uptime kept across resets, 32 bits of seconds vouched for by
// REG_COUNT's marker (#898: it was 24 bits, so a run of 194 days or more came back cut).

#include <stdint.h>

#include "core/uptimereg.h"
#include "test.h"

#define COUNT(n) (UPTIMEREG_MAGIC_COUNT | (n))

// A run's uptime as written, read back by the next boot.
static uint32_t round_trip(uint64_t up_s) {
    return uptimereg_read(COUNT(3), uptimereg_value(up_s * 1000000 + 999999));
}

TEST(an_uptime_past_two_to_the_24_seconds_round_trips) {
    CHECK_EQ(round_trip(5), 5);
    CHECK_EQ(round_trip((1u << 24) - 1), (1u << 24) - 1);
    CHECK_EQ(round_trip(1u << 24), 1u << 24);              // 194.18 days: was read back as 0
    CHECK_EQ(round_trip(200ull * 86400), 200u * 86400);     // #898's 200-day run
    CHECK_EQ(round_trip(UINT32_MAX - 1ull), UINT32_MAX - 1);    // near 2^32
}

// After 136 years the register holds its last value, which never reads as "unknown".
TEST(the_uptime_never_reads_as_unknown) {
    CHECK_EQ(round_trip(UINT32_MAX), UINT32_MAX - 1);
    CHECK_EQ(round_trip(1ull << 40), UINT32_MAX - 1);
}

TEST(no_count_marker_is_unknown) {
    CHECK_EQ(uptimereg_read(0, 0), UPTIMEREG_UNKNOWN);             // power-on: both clear
    CHECK_EQ(uptimereg_read(0, 12345), UPTIMEREG_UNKNOWN);
    CHECK_EQ(uptimereg_read(0x47000000u | 77, 0x47000000u | 77), UPTIMEREG_UNKNOWN);
    CHECK_EQ(uptimereg_read(0x474d0001u, 50), UPTIMEREG_UNKNOWN);  // another marker
}

// A boot writes the uptime as 0 before the count's marker: a reset in between reads as 0.
TEST(the_marker_with_zero_is_zero) {
    CHECK_EQ(uptimereg_read(COUNT(0), 0), 0);
    CHECK_EQ(uptimereg_read(COUNT(0xffff), 0), 0);
}

TEST_MAIN(
    RUN(an_uptime_past_two_to_the_24_seconds_round_trips);
    RUN(the_uptime_never_reads_as_unknown);
    RUN(no_count_marker_is_unknown);
    RUN(the_marker_with_zero_is_zero);
)
