// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/clocks.c: the lines of `clocks`, and its arithmetic.

#include <string.h>

#include "core/clocks.h"
#include "test.h"

#define CHECK_STR(actual, expected) CHECK(strcmp((actual), (expected)) == 0)

static const char *line(const char *name, uint32_t khz, uint32_t limit, const char *source,
                        unsigned divider) {
    static char out[CLOCKS_LINE_MAX];
    clocks_row_t r = {name, khz, limit, source, divider};
    return clocks_format(out, sizeof(out), &r);
}

TEST(lines) {
    char out[CLOCKS_LINE_MAX];
    CHECK_STR(clocks_heading(out, sizeof(out)), "clock          now       limit  from");
    CHECK_STR(line("sys", 150000, 150000, "crystal, system PLL", 0),
              "sys      150.0 MHz   150.0 MHz  crystal, system PLL");
    CHECK_STR(line("sd", 36333, 25000, "peri", 6),
              "sd        36.3 MHz    25.0 MHz  peri / 6  OVER ITS LIMIT");
    CHECK_STR(line("usb", 48000, 0, "crystal, USB PLL", 0),
              "usb       48.0 MHz           -  crystal, USB PLL");
    CHECK_STR(line("adc", 0, 0, "crystal", 0), "adc            off           -  crystal");
    CHECK_STR(line("x", 149950, 0, "y", 0), "x        150.0 MHz           -  y");     // rounded
    CHECK_STR(line("x", 149949, 0, "y", 0), "x        149.9 MHz           -  y");
}

TEST(the_widest_line_fits) {
    // Past what the frequency counter can show, the largest QMI divider, and the longest source.
    CHECK(strlen(line("psram", 9999999, 1, "sys", 256)) < CLOCKS_LINE_MAX - 1);
    CHECK(strlen(line("sys", 9999999, 1, "crystal, system PLL", 0)) < CLOCKS_LINE_MAX - 1);
}

TEST(division) {
    CHECK_EQ(clocks_divided(150000, 2), 75000u);
    CHECK_EQ(clocks_divided(218000, 6), 36333u);
    CHECK_EQ(clocks_divided(200000, 3), 66667u);        // rounded up
    CHECK_EQ(clocks_divided(5, 2), 3u);
    CHECK_EQ(clocks_divided(150000, 1), 150000u);
    CHECK_EQ(clocks_divided(150000, 0), 0u);
}

TEST(over_its_limit) {
    clocks_row_t r = {"sys", 150000, 150000, "", 0};
    CHECK(!clocks_over(&r));
    r.khz = 150150;                     // the counter's own error isn't over
    CHECK(!clocks_over(&r));
    r.khz = 150151;
    CHECK(clocks_over(&r));
    r.limit_khz = 0;                    // no limit of its own
    CHECK(!clocks_over(&r));
}

TEST_MAIN(
    RUN(lines);
    RUN(the_widest_line_fits);
    RUN(division);
    RUN(over_its_limit);
)
