// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/net/fetchline.c: fetch's status-line size, progress line and recent rate
// (#677), over the real progline.c formatters.

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "net/fetchline.h"
#include "shell/shell.h"
#include "test.h"

// progline.c's drawing side isn't used here; its formatters are.
uint64_t time_us_64(void) { return 0; }
bool shell_has_terminal(shell_t *sh) { (void)sh; return true; }
unsigned shell_width(shell_t *sh) { (void)sh; return 80; }
bool shell_errors_kept(shell_t *sh) { (void)sh; return false; }
bool shell_output_piped(const shell_t *sh) { (void)sh; return false; }
void shell_term_ctl(shell_t *sh, const char *seq) { (void)sh; (void)seq; }
void shell_ewrite(shell_t *sh, const char *buf, size_t len) { (void)sh; (void)buf; (void)len; }

// Text compared whole; on a mismatch the text is printed.
#define CHECK_STR(got, want) do {                                                         \
        const char *g_ = (got);                                                           \
        if (strcmp(g_, (want)))                                                           \
            printf("  got:      \"%s\"\n  expected: \"%s\"\n", g_, (want));              \
        CHECK(!strcmp(g_, (want)));                                                       \
    } while (0)

#define KB 1024ull
#define MB (1024ull * 1024)
#define S  1000000ull

static char out[128];

TEST(size_text) {
    CHECK_STR(fetchline_size_text(out, sizeof(out), true, 51892456), "51892456 bytes (49.5 MB)");
    CHECK_STR(fetchline_size_text(out, sizeof(out), true, 812), "812 bytes");
    CHECK_STR(fetchline_size_text(out, sizeof(out), true, 0), "0 bytes");
    CHECK_STR(fetchline_size_text(out, sizeof(out), false, 0), "size not announced");
}

TEST(line_with_a_length_has_percent_rate_elapsed_and_left) {
    // 24 of 48 MB after 2:01 at 200 KB/s: 24 MB left takes 123 s (rounded up).
    fetchline_text(out, sizeof(out), 24 * MB, true, 48 * MB, 121 * S, 200 * KB);
    CHECK_STR(out, "24.0 MB of 48.0 MB (50%), 200 KB/s, 2:01 elapsed, about 2:03 left");
    CHECK(strlen(out) < 80);
}

TEST(line_without_a_length_or_a_rate) {
    fetchline_text(out, sizeof(out), 512 * KB, false, 0, 4200000, 100 * KB);
    CHECK_STR(out, "512 KB, 100 KB/s, 4.2 s elapsed");
    fetchline_text(out, sizeof(out), 0, true, 10 * MB, 0, 0);  // nothing yet: no estimate
    CHECK_STR(out, "0 bytes of 10.0 MB (0%), 0 KB/s, 0.0 s elapsed");
    fetchline_text(out, sizeof(out), 11 * MB, true, 10 * MB, 3 * S, KB);    // more than said
    CHECK_STR(out, "11.0 MB of 10.0 MB (100%), 1 KB/s, 3.0 s elapsed");
}

TEST(longest_line_fits_80_columns) {
    fetchline_text(out, sizeof(out), 999 * MB, true, 1023 * MB, 99 * 3600 * S, 9999 * KB);
    CHECK(strlen(out) < 80);
}

TEST(recent_rate_follows_a_change_of_speed) {
    fetchline_rate_t r;
    fetchline_rate_start(&r, 0);
    CHECK_EQ(fetchline_rate_bps(&r, 0, 0), 0);
    // 100 KB/s for 10 s, then 300 KB/s: within 10 s the rate shown is the new one.
    uint64_t got = 0, t = 0;
    for (; t < 10 * S; t += S / 2) {
        got += 50 * KB;
        fetchline_rate_bps(&r, t + S / 2, got);
    }
    CHECK_EQ(fetchline_rate_bps(&r, t, got) / KB, 100);
    for (uint64_t end = t + 10 * S; t < end; t += S / 2) {
        got += 150 * KB;
        fetchline_rate_bps(&r, t + S / 2, got);
    }
    CHECK_EQ(fetchline_rate_bps(&r, t, got) / KB, 300);
}

int main(void) {
    RUN(size_text);
    RUN(line_with_a_length_has_percent_rate_elapsed_and_left);
    RUN(line_without_a_length_or_a_rate);
    RUN(longest_line_fits_80_columns);
    RUN(recent_rate_follows_a_change_of_speed);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}
