// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/shredotp.c: destroying the root secret in OTP, against the model of OTP
// of test_rootburn.c, with the real burn to make the secrets.

#include <string.h>

#include "core/rootburn.h"
#include "core/shredotp.h"
#include "core/statecheck.h"
#include "test.h"

#define ROWS 4096
static uint32_t otp[ROWS];
static uint32_t lock1[64];
static int writes, ticks;
static int fail_write_at = -1;          // the nth program from now reports failure, writes nothing
static int silent_write_at = -1;        // the nth program from now reports success, writes nothing
static int cut_at = -1;                 // power lost: n more programs land, none after
static bool rng_fails, rng_same;
static int present_calls, present_until = -1;   // present() says no from this call on
static unsigned rng_seed;

static uint32_t ecc_bits(uint16_t v) { return statecheck_otp_ecc(v) & 0x3f0000u; }
static bool sec_locked(unsigned page) { return !roototp_secure_can_write(lock1[page]); }

// 0: the program lands; 1: it reports failure; 2: it reports success and nothing changes.
static int mode(void) {
    int m = 0;
    writes++;
    if (cut_at == 0)
        return 2;                       // power is gone: nothing lands any more
    if (cut_at > 0)
        cut_at--;
    if (fail_write_at == 0)
        m = 1;
    if (silent_write_at == 0)
        m = 2;
    if (fail_write_at >= 0)
        fail_write_at--;
    if (silent_write_at >= 0)
        silent_write_at--;
    return m;
}

static uint32_t f_raw(void *c, unsigned row) { (void)c; return otp[row]; }
static uint16_t f_ecc(void *c, unsigned row) { (void)c; return (uint16_t)otp[row]; }
static bool f_careful(void *c, unsigned row, unsigned n, uint16_t *out) {
    (void)c;
    for (unsigned i = 0; i < n; i++) {
        uint32_t v = otp[row + i];
        // A row whose correction bits don't fit its data doesn't read (on the chip: a fault).
        if (v != 0 && (v & 0x3f0000u) != ecc_bits((uint16_t)v))
            return false;
        out[i] = (uint16_t)v;
    }
    return true;
}
static uint32_t f_lock1(void *c, unsigned page) { (void)c; return lock1[page]; }

static bool f_write_ecc(void *c, unsigned row, uint16_t value) {
    (void)c;
    int m = mode();
    if (m == 1)
        return false;
    if (m == 2)
        return true;
    uint32_t want = ecc_bits(value) | value;
    if (sec_locked(row / 64) || (otp[row] & ~want))
        return false;                   // locked, or it would have to clear a bit
    otp[row] |= want;
    return true;
}
static bool f_write_raw(void *c, unsigned row, uint32_t bits) {
    (void)c;
    int m = mode();
    if (m == 1)
        return false;
    if (m == 2)
        return true;
    if (sec_locked(row / 64) || (otp[row] & ~bits))
        return false;
    otp[row] |= bits & 0xffffffu;
    return true;
}
static bool f_write_lock1(void *c, unsigned page, uint32_t bits) {
    (void)c;
    int m = mode();
    if (m == 1)
        return false;
    if (m == 2)
        return true;
    if (sec_locked(page) || (lock1[page] & ~bits))
        return false;
    lock1[page] |= bits & 0xffffffu;
    return true;
}
static bool f_random(void *c, uint8_t *out, size_t len) {
    (void)c;
    if (rng_fails)
        return false;
    for (size_t i = 0; i < len; i++) {
        rng_seed = rng_seed * 1103515245u + 12345u;
        out[i] = rng_same ? 0x5a : (uint8_t)(rng_seed >> 16);
    }
    return true;
}
static bool f_present(void *c) {
    (void)c;
    return present_until < 0 || present_calls++ < present_until;
}
static void f_tick(void *c) { (void)c; ticks++; }

static const rootburn_ops_t ops = {
    NULL, { NULL, f_raw, f_ecc, f_careful, f_lock1 },
    f_write_ecc, f_write_raw, f_write_lock1, f_tick, f_random, f_present,
};
static const roototp_reader_t *rd = &ops.reader;
#define P(i) (ROOTOTP_FIRST_PAGE + (i))
#define USED (19 + 16)                  // the rows of a page that `shred` sets

static void no_faults(void) {
    fail_write_at = silent_write_at = cut_at = -1;
    rng_fails = rng_same = false;
    present_calls = 0;
    present_until = -1;
}
static void fresh(void) {
    memset(otp, 0, sizeof(otp));
    memset(lock1, 0, sizeof(lock1));
    writes = ticks = 0;
    no_faults();
    rng_seed = 777;
}
static void burn(unsigned page) {
    rootburn_report_t rep;
    rootburn_run(&ops, false, &rep);
    CHECK_EQ(rep.result, ROOTBURN_OK);
    CHECK_EQ(rep.page, page);
}
static void gone(unsigned index) {
    CHECK_EQ(roototp_page(rd, index), ROOTOTP_SHREDDED);
    for (unsigned row = 0; row < 64; row++)
        CHECK_EQ(otp[ROOTOTP_ROW(index, row)], roototp_used_row(row) ? 0xffffffu : 0u);
    CHECK_EQ(lock1[P(index)], 0x3d3d3du);
}

TEST(a_blank_board) {
    shredotp_report_t rep;
    fresh();
    shredotp_run(&ops, &rep);
    CHECK_EQ(writes, 0);
    CHECK_EQ(rep.shredded | rep.kept | rep.failed, 0);
    CHECK(!rep.secret_left);
}

// Twice, with a new secret in between and after: the third is the last.
TEST(every_page_in_turn) {
    shredotp_report_t rep;
    unsigned index;
    fresh();
    for (unsigned i = 0; i < ROOTOTP_PAGES; i++) {
        burn(P(i));
        CHECK(roototp_locks_ok(rd, i, NULL));
        writes = 0;
        shredotp_run(&ops, &rep);
        CHECK_EQ(writes, USED + 1);
        CHECK_EQ(rep.shredded, (2u << i) - 1);
        CHECK_EQ(rep.kept | rep.failed, 0);
        CHECK(!rep.secret_left);
        gone(i);
        CHECK_EQ(roototp_find(rd, &index), i + 1 < ROOTOTP_PAGES ? ROOTOTP_NONE_YET : ROOTOTP_EXHAUSTED);
        writes = 0;
        shredotp_run(&ops, &rep);           // again: nothing to do
        CHECK_EQ(writes, 0);
        CHECK_EQ(rep.shredded, (2u << i) - 1);
    }
}

// The power goes at every write, then once more at every write of the next run.
TEST(cut_short_anywhere) {
    shredotp_report_t rep;
    unsigned index;
    uint8_t s[ROOTOTP_SECRET_LEN];
    for (int a = 0; a <= USED + 1; a++)
        for (int b = 0; b <= USED + 1; b++) {
            fresh();
            burn(4);
            cut_at = a;
            shredotp_run(&ops, &rep);
            roototp_find_t f = roototp_find(rd, &index);
            // Whole, or not taken for a secret at all: never one that a start would try to read.
            CHECK_EQ(f == ROOTOTP_FOUND, a == 0);
            if (f == ROOTOTP_FOUND)
                CHECK(roototp_read(rd, index, s));
            CHECK_EQ(rep.failed != 0, a < USED);
            CHECK_EQ(rep.secret_left, a == 0);
            no_faults();
            cut_at = b;
            shredotp_run(&ops, &rep);
            no_faults();
            shredotp_run(&ops, &rep);
            CHECK_EQ(rep.shredded, 1);
            CHECK_EQ(rep.failed, 0);
            gone(0);
            burn(5);                        // and the next page takes a new secret
        }
}

// Any stage of the marker's own write, bit by bit: whole and readable, or no secret.
TEST(a_marker_written_in_part) {
    unsigned index;
    uint8_t s[ROOTOTP_SECRET_LEN];
    fresh();
    burn(4);
    uint32_t was = otp[ROOTOTP_ROW(0, ROOTOTP_MARKER_ROW)], left = ~was & 0xffffffu;
    for (uint32_t set = left;; set = (set - 1) & left) {
        otp[ROOTOTP_ROW(0, ROOTOTP_MARKER_ROW)] = was | set;
        roototp_find_t f = roototp_find(rd, &index);
        CHECK(f == ROOTOTP_FOUND ? roototp_read(rd, index, s) : f == ROOTOTP_BAD_MARKER || f == ROOTOTP_NONE_YET);
        if (!set)
            break;
    }
}

TEST(one_row_that_fails_doesnt_save_the_others) {
    shredotp_report_t rep;
    for (int at = 0; at < USED; at++) {
        fresh();
        burn(4);
        fail_write_at = at;
        shredotp_run(&ops, &rep);
        CHECK_EQ(rep.failed, 1);
        unsigned left = 0;
        for (unsigned row = 0; row < 64; row++)
            left += roototp_used_row(row) && otp[ROOTOTP_ROW(0, row)] != 0xffffffu;
        // The marker is tried twice: it is one of the rows of the round too.
        CHECK_EQ(left, at == 0 ? 0 : 1);
    }
}

// dev-1: its lock leaves Secure code read-only. Said, and nothing tried.
TEST(a_page_locked_for_good) {
    shredotp_report_t rep;
    unsigned index;
    fresh();
    burn(4);
    lock1[4] |= 0x010101;
    writes = 0;
    shredotp_run(&ops, &rep);
    CHECK_EQ(writes, 0);
    CHECK_EQ(rep.kept, 1);
    CHECK(rep.secret_left);
    CHECK_EQ(roototp_find(rd, &index), ROOTOTP_FOUND);
}

TEST(a_spent_page_goes_too) {
    shredotp_report_t rep;
    rootburn_report_t b;
    fresh();
    rootburn_run(&ops, true, &b);           // stops before the check
    burn(5);
    shredotp_run(&ops, &rep);
    CHECK_EQ(rep.shredded, 3);
    CHECK(!rep.secret_left);
    gone(0);
    gone(1);
}

TEST(the_fence) {
    const unsigned l = 0xf81;
    for (unsigned row = 0; row < ROWS; row++) {
        unsigned page = row / 64;
        bool secret = page >= 4 && page <= 6 && roototp_used_row(row % 64);
        bool lock_row = row == l + 8 || row == l + 10 || row == l + 12;
        CHECK_EQ(shredotp_allowed(row, 0xffffff, l), secret || lock_row);
        CHECK_EQ(shredotp_allowed(row, 0x3d3d3d, l), lock_row);
        CHECK_EQ(shredotp_allowed(row, 0x3c3c3c, l), lock_row);
        CHECK(!shredotp_allowed(row, 0x3c3c1c, l));
        CHECK(!shredotp_allowed(row, 0, l));
    }
}

TEST_MAIN(
    RUN(a_blank_board);
    RUN(every_page_in_turn);
    RUN(cut_short_anywhere);
    RUN(a_marker_written_in_part);
    RUN(one_row_that_fails_doesnt_save_the_others);
    RUN(a_page_locked_for_good);
    RUN(a_spent_page_goes_too);
    RUN(the_fence);
)
