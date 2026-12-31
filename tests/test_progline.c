// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/shell/progline.c (#679): the progress line's terminal rules, its fit to the
// width (UTF-8, wide characters), its pace, and the size, time and rate formats.

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "shell/progline.h"
#include "test.h"

// --- a shell -----------------------------------------------------------------------------------

static uint64_t now;
static int cols = 80;           // < 0: no terminal (ssh -T, detached)
static bool piped;
static char out[1024];
static size_t out_len;
static unsigned ctls;

uint64_t time_us_64(void) {
    return now;
}

bool shell_has_terminal(shell_t *sh) {
    (void)sh;
    return cols >= 0;
}

unsigned shell_width(shell_t *sh) {
    (void)sh;
    return cols > 0 ? (unsigned)cols : 80;
}

static bool kept;

bool shell_errors_kept(shell_t *sh) { (void)sh; return kept; }
bool shell_output_piped(const shell_t *sh) {
    (void)sh;
    return piped;
}

void shell_term_ctl(shell_t *sh, const char *seq) {
    (void)sh;
    CHECK(!strcmp(seq, "\r\x1b[K"));
    ctls++;
    out_len = 0;                // the line is cleared: what follows is the new one
    out[0] = '\0';
}

void shell_ewrite(shell_t *sh, const char *buf, size_t len) {
    (void)sh;
    CHECK(out_len + len < sizeof(out));
    memcpy(out + out_len, buf, len);
    out[out_len += len] = '\0';
}

static shell_t *const sh = NULL;

static void reset(void) {
    now = 1000000;
    cols = 80;
    piped = kept = false;
    out_len = 0;
    out[0] = '\0';
    ctls = 0;
}

// --- the terminal rules and the pace -----------------------------------------------------------

TEST(drawn_only_on_a_terminal_and_when_wanted) {
    progline_t p;
    reset();
    progline_start(&p, sh, false);          // v, or to the output
    now += 10000000;
    CHECK(!progline_due(&p, sh));
    reset();
    cols = -1;                              // ssh -T
    progline_start(&p, sh, true);
    now += 10000000;
    CHECK(!progline_due(&p, sh));
    reset();
    piped = true;                           // | grep, > file
    progline_start(&p, sh, true);
    now += 10000000;
    CHECK(!progline_due(&p, sh));
    reset();
    kept = true;                            // 2> file
    progline_start(&p, sh, true);
    now += 10000000;
    CHECK(!progline_due(&p, sh));
    progline_draw(&p, sh, "x", NULL);       // drawn only when on
    CHECK_EQ(ctls, 0);
    progline_clear(&p, sh);
    CHECK_EQ(ctls, 0);
}

TEST(twice_a_second_at_most_and_none_while_detached) {
    progline_t p;
    reset();
    progline_start(&p, sh, true);
    CHECK(!progline_due(&p, sh));           // not at once: a quick command draws nothing
    now += PROGLINE_EVERY_US - 1;
    CHECK(!progline_due(&p, sh));
    now += 1;
    CHECK(progline_due(&p, sh));
    progline_draw(&p, sh, "1 files", NULL);
    CHECK(!strcmp(out, "1 files"));
    CHECK(!progline_due(&p, sh));
    now += PROGLINE_EVERY_US;
    cols = -1;                              // detached: no line
    CHECK(!progline_due(&p, sh));
    cols = 80;                              // attached again: it comes back
    CHECK(progline_due(&p, sh));
}

TEST(cleared_only_when_drawn) {
    progline_t p;
    reset();
    progline_start(&p, sh, true);
    progline_clear(&p, sh);
    CHECK_EQ(ctls, 0);                      // nothing on the screen: nothing sent
    progline_draw(&p, sh, "x", NULL);
    CHECK_EQ(ctls, 1);
    progline_clear(&p, sh);
    CHECK_EQ(ctls, 2);
    progline_clear(&p, sh);
    CHECK_EQ(ctls, 2);
}

// --- the fit -----------------------------------------------------------------------------------

TEST(fits_the_width_cutting_the_tail_from_its_start) {
    progline_t p;
    reset();
    cols = 30;
    progline_start(&p, sh, true);
    progline_draw(&p, sh, "12 files: ", "short");
    CHECK(!strcmp(out, "12 files: short"));
    progline_draw(&p, sh, "12 files: ", "gas/testsuite/gas/i386/x86-64");
    CHECK(!strcmp(out, "12 files: .../gas/i386/x86-64"));  // 29 columns
    CHECK_EQ(strlen(out), 29);
    progline_draw(&p, sh, "a head of more than thirty columns", "tail");
    CHECK(!strcmp(out, "a head of more than thirty co"));  // the head cut, no tail
    progline_draw(&p, sh, "twenty-seven columns of hea", "tail");
    CHECK(!strcmp(out, "twenty-seven columns of hea"));    // no room for "..." and more
    cols = 0;                               // a terminal of unknown width: 80
    progline_draw(&p, sh, "", "0123456789012345678901234567890123456789012345678901234567890"
                              "1234567890123456789");
    CHECK_EQ(strlen(out), 79);
}

TEST(counts_columns_not_bytes) {
    progline_t p;
    reset();
    cols = 12;
    progline_start(&p, sh, true);
    // Each 漢 is 3 bytes and 2 columns: "x: " + 4 of them = 11 columns, 15 bytes.
    progline_draw(&p, sh, "x: ", "漢漢漢漢");
    CHECK(!strcmp(out, "x: 漢漢漢漢"));
    // One more doesn't fit: "x: ..." (6) and the last two (4) = 10 columns, whole characters.
    progline_draw(&p, sh, "x: ", "漢字漢字漢");
    CHECK(!strcmp(out, "x: ...字漢"));
    // Combining marks take no column; a lone byte that isn't UTF-8 shows as one '.'.
    progline_draw(&p, sh, "x: ", "e\xcc\x81" "e\xcc\x81" "\xff" "abcde");
    CHECK(!strcmp(out, "x: e\xcc\x81" "e\xcc\x81" "\xff" "abcde"));    // 11 columns
    progline_draw(&p, sh, "漢漢漢漢漢漢漢", NULL);      // a head of 14 columns: 5 fit
    CHECK(!strcmp(out, "漢漢漢漢漢"));
}

// --- formats -----------------------------------------------------------------------------------

TEST(sizes) {
    char b[PROGLINE_FMT];
    CHECK(!strcmp(progline_size(b, 0), "0 bytes"));
    CHECK(!strcmp(progline_size(b, 812), "812 bytes"));
    CHECK(!strcmp(progline_size(b, 1023), "1023 bytes"));
    CHECK(!strcmp(progline_size(b, 1024), "1.0 KB"));
    CHECK(!strcmp(progline_size(b, 13005), "12.7 KB"));
    CHECK(!strcmp(progline_size(b, 512 * 1024), "512 KB"));
    CHECK(!strcmp(progline_size(b, 102349), "100 KB"));      // 99.95 KB: not "100.0"
    CHECK(!strcmp(progline_size(b, 1024 * 1024), "1.0 MB"));
    CHECK(!strcmp(progline_size(b, 51892456), "49.5 MB"));   // binutils-2.42.tar.gz
    CHECK(!strcmp(progline_size(b, 320000000), "305 MB"));
    CHECK(!strcmp(progline_size(b, 1288490189), "1.2 GB"));
    CHECK(!strcmp(progline_size(b, UINT64_MAX), "16777216 TB"));
}

TEST(times) {
    char b[PROGLINE_FMT];
    CHECK(!strcmp(progline_time(b, 0), "0.0 s"));
    CHECK(!strcmp(progline_time(b, 412345), "0.4 s"));
    CHECK(!strcmp(progline_time(b, 42100000), "42.1 s"));
    CHECK(!strcmp(progline_time(b, 59999999), "59.9 s"));
    CHECK(!strcmp(progline_time(b, 60000000), "1:00"));
    CHECK(!strcmp(progline_time(b, 2472000000ull), "41:12"));
    CHECK(!strcmp(progline_time(b, 3599999999ull), "59:59"));
    CHECK(!strcmp(progline_time(b, 3723000000ull), "1:02:03"));
    CHECK(!strcmp(progline_time(b, 360000000000ull), "100:00:00"));
}

TEST(rates) {
    CHECK_EQ(progline_rate_kbs(1024, 1000000), 1);
    CHECK_EQ(progline_rate_kbs(320000000, 2472000000ull), 126);   // 305 MB in 41:12
    CHECK_EQ(progline_rate_kbs(5000, 0), 0);                      // no time
}

// Tenths below 10 a second, so a slow extraction doesn't read "1 files/s".
TEST(per_second) {
    char b[PROGLINE_FMT];
    CHECK(!strcmp(progline_per_s(b, 4767, 2555000000ull), "1.8"));   // binutils: 4,767 in 42:35
    CHECK(!strcmp(progline_per_s(b, 1, 3000000), "0.3"));
    CHECK(!strcmp(progline_per_s(b, 99, 10000000), "9.9"));
    CHECK(!strcmp(progline_per_s(b, 10, 1000000), "10"));
    CHECK(!strcmp(progline_per_s(b, 1830, 1000000), "1830"));
    CHECK(!strcmp(progline_per_s(b, 5, 0), "0.0"));                  // no time
    CHECK(!strcmp(progline_per_s(b, 0, 1000000), "0.0"));
}

TEST_MAIN(
    RUN(drawn_only_on_a_terminal_and_when_wanted);
    RUN(twice_a_second_at_most_and_none_while_detached);
    RUN(cleared_only_when_drawn);
    RUN(fits_the_width_cutting_the_tail_from_its_start);
    RUN(counts_columns_not_bytes);
    RUN(sizes);
    RUN(times);
    RUN(rates);
    RUN(per_second);
)
