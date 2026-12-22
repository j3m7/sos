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
    clocks_row_t r = {.name = name, .khz = khz, .limit_khz = limit, .source = source,
                      .divider = divider};
    return clocks_format(out, sizeof(out), &r);
}

TEST(lines) {
    char out[CLOCKS_LINE_MAX];
    CHECK_STR(clocks_heading(out, sizeof(out)), "clock        asked         now       limit  from");
    CHECK_STR(line("sys", 150000, 150000, "crystal, system PLL", 0),
              "sys              -   150.0 MHz   150.0 MHz  crystal, system PLL");
    CHECK_STR(line("sd", 36333, 25000, "peri", 6),
              "sd               -    36.3 MHz    25.0 MHz  peri / 6  OVER ITS LIMIT");
    CHECK_STR(line("usb", 48000, 0, "crystal, USB PLL", 0),
              "usb              -    48.0 MHz           -  crystal, USB PLL");
    CHECK_STR(line("adc", 0, 0, "crystal", 0), "adc              -         off           -  crystal");
    CHECK_STR(line("x", 149950, 0, "y", 0), "x                -   150.0 MHz           -  y");     // rounded
    CHECK_STR(line("x", 149949, 0, "y", 0), "x                -   149.9 MHz           -  y");
}

TEST(asked_and_notes) {
    char out[CLOCKS_LINE_MAX];
    clocks_row_t r = {.name = "sd", .khz = 25000, .limit_khz = 25000, .source = "peri",
                      .divider = 6, .asked_khz = CLOCKS_ASKED_DEFAULT};
    CHECK_STR(clocks_format(out, sizeof(out), &r),
              "sd         default    25.0 MHz    25.0 MHz  peri / 6");
    r.asked_khz = 40000;
    r.note = "slowed after errors";
    CHECK_STR(clocks_format(out, sizeof(out), &r),
              "sd        40.0 MHz    25.0 MHz    25.0 MHz  peri / 6  slowed after errors");
    r.khz = 9999999;                    // the longest, with both remarks
    r.divider = 65535;
    CHECK(strlen(clocks_format(out, sizeof(out), &r)) < CLOCKS_LINE_MAX - 1);
}

TEST(parsing) {
    unsigned v = 0;
    CHECK(clocks_parse("37.5", 10, 750, &v) && v == 375);
    CHECK(clocks_parse("1", 10, 750, &v) && v == 10);
    CHECK(clocks_parse("75", 10, 750, &v) && v == 750);
    CHECK(clocks_parse("12.50", 10, 750, &v) && v == 125);
    v = 7;
    static const char *const bad[] = {"", "0", "0.9", "75.1", "12.55", "-5", "25MHz", "fast",
                                      "99999999999"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(!clocks_parse(bad[i], 10, 750, &v));
    CHECK_EQ(v, 7u);                    // left alone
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

TEST(spi_divider) {
    CHECK_EQ(clocks_spi_divider(150000, 25000), 6u);
    CHECK_EQ(clocks_spi_divider(150000, 30000), 6u);    // asked for, not reachable: 25
    CHECK_EQ(clocks_spi_divider(150000, 40000), 4u);    // 37.5
    CHECK_EQ(clocks_spi_divider(150000, 75000), 2u);
    CHECK_EQ(clocks_spi_divider(150000, 150000), 2u);   // never 1
    CHECK_EQ(clocks_spi_divider(218000, 25000), 10u);
    CHECK_EQ(clocks_spi_divider(218000, 0), 0u);
    CHECK_EQ(clocks_spi_divider(0, 25000), 0u);
    // A clock read back, cut to whole kHz, gives its own divider again.
    static const uint32_t source[] = {150000, 200000, 218000};
    for (unsigned i = 0; i < 3; i++)
        for (unsigned d = 2; d <= source[i] / 1000; d += 2)
            CHECK_EQ(clocks_spi_divider(source[i], source[i] / d), d);
}

TEST(over_its_limit) {
    clocks_row_t r = {.name = "sys", .khz = 150000, .limit_khz = 150000, .source = ""};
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
    RUN(asked_and_notes);
    RUN(parsing);
    RUN(the_widest_line_fits);
    RUN(division);
    RUN(spi_divider);
    RUN(over_its_limit);
)
