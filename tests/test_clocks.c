// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/clocks.c: the lines of `clocks`, and its arithmetic.

#include <string.h>

#include "core/clocks.h"
#include "core/config.h"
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

TEST(sys_setting) {
    CHECK(clocks_sys_ok(0) && clocks_sys_mhz(0) == 150);
    CHECK_EQ(clocks_sys_store(150, CLOCKS_GOOD), 0);    // the default has no proof to keep
    static const unsigned mhz[] = {200, 218};
    for (unsigned i = 0; i < 2; i++)
        for (unsigned p = CLOCKS_NEW; p <= CLOCKS_GOOD; p++) {
            uint8_t v = clocks_sys_store(mhz[i], (clocks_proof_t)p);
            CHECK(clocks_sys_ok(v) && v != 0);
            CHECK_EQ(clocks_sys_mhz(v), mhz[i]);
            CHECK_EQ(clocks_sys_proof(v), p);
        }
    CHECK_EQ(clocks_sys_store(233, CLOCKS_NEW), CLOCKS_SYS_NONE);
    // What config.c lets through is what this module writes, and nothing else runs a clock.
    for (unsigned v = 0; v < 256; v++) {
        bool ok = v == 0 || ((v & 15u) >= 1 && (v & 15u) <= CONFIG_SYS_CLOCK_LAST && (v >> 4) <= 2);
        CHECK_EQ(clocks_sys_ok((uint8_t)v), ok);
        if (!ok)
            CHECK_EQ(clocks_sys_mhz((uint8_t)v), 150u);
    }
}

TEST(sys_pll) {
    static const unsigned mhz[] = {150, 200, 218};
    for (unsigned i = 0; i < 3; i++) {
        uint32_t vco = 0;
        unsigned d1 = 0, d2 = 0;
        CHECK(clocks_sys_pll(mhz[i], &vco, &d1, &d2));
        CHECK_EQ(vco / (d1 * d2), mhz[i] * 1000000u);
        CHECK(vco >= 750000000u && vco <= 1600000000u && vco % 12000000u == 0);
        CHECK(d1 >= d2 && d1 <= 7 && d2 >= 1);
        // The Plus 2 W reads its flash at half of any of them (SOS_FAST_FLASH, docs/design/clocks.md §10).
        CHECK(mhz[i] * 1000u / 2 <= CLOCKS_LIMIT_FLASH_KHZ);
    }
    uint32_t vco;
    unsigned d1, d2;
    CHECK(!clocks_sys_pll(233, &vco, &d1, &d2));
}

static bool decides(uint8_t stored, unsigned marker, bool crashed, unsigned mhz, uint8_t store,
                    bool trial, bool failed) {
    clocks_boot_t b = clocks_boot_decide(stored, marker, crashed);
    return b.mhz == mhz && b.store == store && b.trial == trial && b.failed_now == failed;
}

TEST(boot_decisions) {
    const uint8_t fresh = clocks_sys_store(218, CLOCKS_NEW), tried = clocks_sys_store(218, CLOCKS_TRIED),
                  good = clocks_sys_store(218, CLOCKS_GOOD);
    // The default never switches, whatever the last run left.
    CHECK(decides(0, 0, false, 150, 0, false, false));
    CHECK(decides(0, 218, true, 150, 0, false, false));
    // Just set: a trial, recorded as tried first. What ended the run before it doesn't matter.
    CHECK(decides(fresh, 0, false, 218, tried, true, false));
    CHECK(decides(fresh, 218, true, 218, tried, true, false));
    // A trial that never passed: 150 MHz from then on, whatever ended it.
    CHECK(decides(tried, 218, true, 150, tried, false, false));
    CHECK(decides(tried, 0, false, 150, tried, false, false));      // a power cut, a brownout
    // Good: it runs; given up only for a crash soon after a boot at this very clock.
    CHECK(decides(good, 0, false, 218, good, false, false));
    CHECK(decides(good, 0, true, 218, good, false, false));         // a crash after a stable run
    CHECK(decides(good, 218, false, 218, good, false, false));      // the debugger, the USB loader
    CHECK(decides(good, 200, true, 218, good, false, false));       // another clock's crash
    CHECK(decides(good, 218, true, 150, tried, false, true));
    // A byte this firmware doesn't write.
    CHECK(decides(0x37, 0, false, 150, 0x37, false, false));
}

// A whole life: set, a trial that crashes, given up over any number of boots, set again, passed.
TEST(a_failed_trial_is_not_repeated) {
    uint8_t s = clocks_sys_store(218, CLOCKS_NEW);
    clocks_boot_t b = clocks_boot_decide(s, 0, false);
    CHECK(b.trial && b.mhz == 218);
    for (int boot = 0; boot < 5; boot++) {
        b = clocks_boot_decide(b.store, boot ? 0 : 218, boot == 0);
        CHECK(b.mhz == 150 && !b.trial);
    }
    b = clocks_boot_decide(clocks_sys_store(218, CLOCKS_NEW), 0, false);
    CHECK(b.trial && b.mhz == 218);
    b = clocks_boot_decide(clocks_sys_store(218, CLOCKS_GOOD), 0, false);
    CHECK(!b.trial && b.mhz == 218);
}

TEST(wifi_divider) {
    CHECK_EQ(clocks_wifi_divider(150, 40), 2u);         // 37.5
    CHECK_EQ(clocks_wifi_divider(200, 40), 3u);         // 33.3
    CHECK_EQ(clocks_wifi_divider(218, 40), 3u);         // 36.3
    CHECK_EQ(clocks_wifi_divider(200, 50), 2u);         // 50, exactly
    CHECK_EQ(clocks_wifi_divider(218, 50), 3u);
    CHECK_EQ(clocks_wifi_divider(150, 5), 15u);
    for (unsigned max = 5; max <= 50; max++)
        for (unsigned sys = 150; sys <= 218; sys++)
            CHECK(sys <= 2 * max * clocks_wifi_divider(sys, max));
}

TEST_MAIN(
    RUN(lines);
    RUN(asked_and_notes);
    RUN(parsing);
    RUN(the_widest_line_fits);
    RUN(division);
    RUN(spi_divider);
    RUN(over_its_limit);
    RUN(sys_setting);
    RUN(sys_pll);
    RUN(boot_decisions);
    RUN(a_failed_trial_is_not_repeated);
    RUN(wifi_divider);
)
