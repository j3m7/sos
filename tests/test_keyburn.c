// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/keyburn.c: adding and revoking a boot key, against a model of OTP:
//
//   - a bit, once set, stays set; a write that would need one cleared is refused, as by the boot ROM;
//   - the corrected alias puts one wrong bit of a row right, and no more;
//   - power can go in the middle of any write: some of its bits have landed then, any of them.
//
// Beyond "it works": whatever goes wrong and wherever, no slot is ever trusted that doesn't
// hold the whole key asked for, no other slot changes, the running firmware's key stays
// trusted, and after a power cut the same command finishes the job in the same slot.

#include <stdlib.h>
#include <string.h>

#include "core/keyburn.h"
#include "core/statecheck.h"
#include "test.h"

#define ROWS 4096
static uint32_t otp[ROWS];
static int writes, cut_at = -1, fail_at = -1;
static uint32_t stuck_row, stuck_bits;  // these bits never set
static uint32_t wild_row, wild_bits;    // these set by themselves with the row's first write
static unsigned seed = 1;
static keyburn_job_t fence;

static uint32_t rnd(void) { seed = seed * 1103515245u + 12345u; return seed >> 8; }

static uint32_t f_raw(void *c, unsigned row) { (void)c; return otp[row]; }
static uint16_t f_ecc(void *c, unsigned row) {
    (void)c;
    uint32_t r = otp[row];
    if ((r & 0xc00000u) == 0xc00000u)
        r ^= 0xffffffu;
    r &= 0x3fffffu;
    if (statecheck_otp_ecc((uint16_t)r) == r)
        return (uint16_t)r;
    for (unsigned b = 0; b < 22; b++) {
        uint32_t t = r ^ 1u << b;
        if (statecheck_otp_ecc((uint16_t)t) == t)
            return (uint16_t)t;
    }
    return (uint16_t)r;
}
static bool program(unsigned row, uint32_t bits) {
    CHECK(keyburn_allowed(&fence, row, otp[row], bits));     // never outside the fence
    int n = writes++;
    if (cut_at >= 0 && n > cut_at)
        return true;                    // power is gone
    if (n == fail_at || (otp[row] & ~bits))
        return false;
    if (n == cut_at)
        bits &= rnd() | otp[row];
    if (row == wild_row)
        otp[row] |= wild_bits;
    otp[row] |= bits & (row == stuck_row ? ~stuck_bits : 0xffffffu);
    return true;
}
static bool f_write_ecc(void *c, unsigned row, uint16_t v) { (void)c; return program(row, statecheck_otp_ecc(v)); }
static bool f_write_raw(void *c, unsigned row, uint32_t bits) { (void)c; return program(row, bits); }
static const keyburn_ops_t ops = { NULL, f_raw, f_ecc, f_write_ecc, f_write_raw, NULL };

static uint8_t key[6][BOOTKEY_HASH_LEN];

static void no_faults(void) {
    cut_at = fail_at = -1;
    stuck_row = wild_row = ROWS;
    writes = 0;
}
static void put(unsigned slot, const uint8_t *h, bool valid, bool invalid) {
    for (unsigned k = 0; k < BOOTKEY_SLOT_ROWS; k++)
        otp[KEYBURN_KEY_ROW(slot, k)] = statecheck_otp_ecc((uint16_t)(h[2 * k] | h[2 * k + 1] << 8));
    for (unsigned i = 0; i < 3; i++)
        otp[KEYBURN_FLAGS_ROW + i] |= (valid ? KEYBURN_VALID(slot) : 0) | (invalid ? KEYBURN_INVALID(slot) : 0);
}
// Key 0 in slot 0 and key 1 in slot 1, both valid: a board as `secure` leaves it.
static void board(void) {
    memset(otp, 0, sizeof(otp));
    no_faults();
    for (unsigned i = 0; i < 6; i++)
        for (unsigned b = 0; b < BOOTKEY_HASH_LEN; b++)
            key[i][b] = (uint8_t)rnd();
    key[2][4] = key[2][5] = 0;          // a row of zeros: nothing to write there
    put(0, key[0], true, false);
    put(1, key[1], true, false);
}
static bool usable(unsigned slot, const uint8_t *h) {
    uint32_t f[3] = { otp[0x4b], otp[0x4c], otp[0x4d] };
    uint32_t v = bootkey_vote(f, 3, 2);
    if (!(v & KEYBURN_VALID(slot)) || (v & KEYBURN_INVALID(slot)))
        return false;
    for (unsigned k = 0; h && k < BOOTKEY_SLOT_ROWS; k++)
        if (f_ecc(NULL, KEYBURN_KEY_ROW(slot, k)) != (h[2 * k] | h[2 * k + 1] << 8))
            return false;
    return true;
}
static keyburn_result_t add(const uint8_t *h, unsigned expect_slot, unsigned *slot) {
    fence = (keyburn_job_t){ true, expect_slot };
    *slot = 99;
    return keyburn_add(&ops, h, slot);
}
static keyburn_result_t revoke(unsigned slot, const uint8_t *running) {
    fence = (keyburn_job_t){ false, slot };
    return keyburn_revoke(&ops, slot, running);
}

TEST(two_adds_and_full) {
    unsigned s;
    board();
    CHECK_EQ(add(key[2], 2, &s), KEYBURN_OK);
    CHECK_EQ(s, 2);
    CHECK(usable(2, key[2]));
    CHECK_EQ(add(key[2], 2, &s), KEYBURN_THERE);
    CHECK_EQ(add(key[3], 3, &s), KEYBURN_OK);
    CHECK(usable(0, key[0]) && usable(1, key[1]) && usable(2, key[2]) && usable(3, key[3]));
    int before = writes;
    CHECK_EQ(add(key[4], 3, &s), KEYBURN_FULL);
    CHECK_EQ(writes, before);
}

TEST(revoke_and_its_refusals) {
    unsigned s;
    board();
    CHECK_EQ(revoke(0, key[0]), KEYBURN_IN_USE);
    CHECK_EQ(revoke(2, key[0]), KEYBURN_BLANK);
    CHECK_EQ(revoke(4, key[0]), KEYBURN_NO_SLOT);
    CHECK_EQ(revoke(1, key[5]), KEYBURN_IN_USE);    // a running key that is nowhere: nothing goes
    CHECK_EQ(writes, 0);
    CHECK_EQ(revoke(1, key[0]), KEYBURN_OK);
    CHECK_EQ(writes, 3);
    CHECK(usable(0, key[0]) && !usable(1, NULL));
    CHECK_EQ(revoke(1, key[0]), KEYBURN_REVOKED);
    CHECK_EQ(revoke(0, key[0]), KEYBURN_IN_USE);
    CHECK_EQ(revoke(0, key[1]), KEYBURN_IN_USE);    // the other one was revoked: not a way out
    CHECK_EQ(add(key[1], 2, &s), KEYBURN_REVOKED);
    // The same key twice: one of the slots may go.
    board();
    put(3, key[0], true, false);
    CHECK_EQ(revoke(0, key[0]), KEYBURN_OK);
    CHECK(usable(3, key[0]));
}

TEST(unreadable_rows) {
    unsigned s;
    static const unsigned rows[] = { 0x4b, 0x4d, 0x80, 0xbf };
    for (unsigned i = 0; i < 4; i++) {
        board();
        otp[rows[i]] = 0xffffffffu;
        CHECK_EQ(add(key[2], 2, &s), KEYBURN_UNREADABLE);
        CHECK_EQ(revoke(1, key[0]), KEYBURN_UNREADABLE);
        CHECK_EQ(writes, 0);
    }
}

TEST(power_cut_in_every_write_of_an_add) {
    for (int n = 0; n < 19; n++) {
        for (unsigned go = 0; go < 200; go++) {
            unsigned s;
            board();
            uint32_t before[32];
            memcpy(before, &otp[0x80], sizeof(before));
            cut_at = n;
            add(key[2], 2, &s);
            // As the board would start: the new slot is either not trusted or whole.
            CHECK(!usable(2, NULL) || usable(2, key[2]));
            // Cut again on the way, then to the end.
            no_faults();
            cut_at = (int)(rnd() % 19);
            add(key[2], 2, &s);
            CHECK(!usable(2, NULL) || usable(2, key[2]));
            no_faults();
            keyburn_result_t r = add(key[2], 2, &s);
            CHECK(r == KEYBURN_OK || r == KEYBURN_THERE);
            CHECK_EQ(s, 2);
            CHECK(usable(2, key[2]));
            CHECK((otp[0x4b] & otp[0x4c] & otp[0x4d]) == (KEYBURN_VALID(0) | KEYBURN_VALID(1) | KEYBURN_VALID(2)));
            CHECK(!memcmp(before, &otp[0x80], sizeof(before)));
        }
    }
}

TEST(another_key_after_a_cut_takes_the_next_slot) {
    unsigned s;
    board();
    cut_at = 9;
    add(key[2], 2, &s);
    no_faults();
    CHECK_EQ(add(key[3], 3, &s), KEYBURN_OK);
    CHECK_EQ(s, 3);
    CHECK_EQ(add(key[2], 2, &s), KEYBURN_OK);   // and the first can still be finished
    CHECK_EQ(s, 2);
    CHECK(usable(2, key[2]) && usable(3, key[3]));
}

TEST(power_cut_in_every_write_of_a_revoke) {
    for (int n = 0; n < 3; n++) {
        for (unsigned go = 0; go < 50; go++) {
            board();
            cut_at = n;
            revoke(1, key[0]);
            CHECK(usable(0, key[0]));
            no_faults();
            keyburn_result_t r = revoke(1, key[0]);
            CHECK(r == KEYBURN_OK || r == KEYBURN_REVOKED);
            CHECK(!usable(1, NULL) && usable(0, key[0]));
            for (unsigned i = 0; i < 3; i++)
                CHECK(otp[0x4b + i] & KEYBURN_INVALID(1));
        }
    }
}

TEST(a_write_that_fails_once) {
    for (int n = 0; n < 19; n++) {
        unsigned s;
        board();
        fail_at = n;
        keyburn_result_t r = add(key[2], 2, &s);
        CHECK(r == KEYBURN_OK || r == KEYBURN_WRITE);
        CHECK_EQ(usable(2, NULL), r == KEYBURN_OK);
    }
}

TEST(bits_that_never_take) {
    unsigned s;
    board();
    unsigned row = KEYBURN_KEY_ROW(2, 5);
    uint32_t want = statecheck_otp_ecc((uint16_t)(key[2][10] | key[2][11] << 8));
    CHECK(__builtin_popcount(want) >= 2);
    stuck_row = row;
    stuck_bits = want & -want;          // one: correction would cope, with nothing to spare
    CHECK_EQ(add(key[2], 2, &s), KEYBURN_SPENT);
    CHECK(!usable(2, NULL));
    CHECK_EQ(add(key[2], 3, &s), KEYBURN_OK);
    CHECK_EQ(s, 3);
    board();
    want = statecheck_otp_ecc((uint16_t)(key[2][10] | key[2][11] << 8));
    CHECK(__builtin_popcount(want) >= 2);
    stuck_row = row;
    stuck_bits = want;                  // all of them: not trusted, and not spoiled
    CHECK_EQ(add(key[2], 2, &s), KEYBURN_WRITE);
    CHECK(!usable(2, NULL));
    CHECK_EQ(otp[0x4b] >> 8, 0);
    // A mark that takes in one copy only isn't one; in two it is.
    board();
    stuck_row = 0x4c;
    stuck_bits = KEYBURN_VALID(2);
    CHECK_EQ(add(key[2], 2, &s), KEYBURN_OK);
    CHECK(usable(2, key[2]));
}

// Two wrong check bits: beyond correction, though the data bits read right.
TEST(check_bits_that_never_take) {
    unsigned s, row = KEYBURN_KEY_ROW(2, 5);
    board();
    key[2][10] = 1;                     // 0x0001: three check bits
    key[2][11] = 0;
    uint32_t check = statecheck_otp_ecc(1) & 0x3f0000u;
    CHECK(__builtin_popcount(check) >= 2);
    stuck_row = row;
    stuck_bits = check & -check;
    stuck_bits |= (check & ~stuck_bits) & -(check & ~stuck_bits);
    CHECK_EQ(add(key[2], 2, &s), KEYBURN_SPENT);
    CHECK(!usable(2, NULL));
    // Nor is a slot like that a reason to let the running key's good one go.
    board();
    put(2, key[0], true, false);
    CHECK_EQ(revoke(0, key[0]), KEYBURN_OK);
    board();
    put(2, key[0], true, false);
    otp[row] ^= 0x030000u;
    CHECK_EQ(revoke(0, key[0]), KEYBURN_IN_USE);
    CHECK_EQ(writes, 0);
    otp[row] ^= 0x010000u;              // one wrong bit: the boot ROM takes it
    CHECK_EQ(revoke(0, key[0]), KEYBURN_OK);
}

// A chip may come with a bit set in a row: the row is then written inverted.
TEST(a_bit_set_from_the_factory) {
    for (unsigned bit = 0; bit < 24; bit++) {
        for (int n = -1; n < 19; n++) {
            unsigned s;
            board();
            otp[KEYBURN_KEY_ROW(2, 5)] = 1u << bit;
            otp[KEYBURN_KEY_ROW(2, 2)] = 1u << bit;     // where the hash has zeros
            CHECK_EQ(revoke(2, key[0]), f_ecc(NULL, KEYBURN_KEY_ROW(2, 5)) ? KEYBURN_OK : KEYBURN_BLANK);
            if (writes)
                continue;
            cut_at = n;
            add(key[2], 2, &s);
            CHECK(!usable(2, NULL) || usable(2, key[2]));
            no_faults();
            keyburn_result_t r = add(key[2], 2, &s);
            CHECK(r == KEYBURN_OK || r == KEYBURN_THERE);
            CHECK_EQ(s, 2);
            CHECK(usable(2, key[2]));
        }
    }
}

// Adding a key that is trusted already never touches its slot but for a missing mark.
TEST(a_trusted_slot_is_never_spoiled) {
    for (unsigned bit = 0; bit < 22; bit++) {
        unsigned s;
        board();
        otp[KEYBURN_KEY_ROW(0, 3)] ^= 1u << bit;    // corrected
        otp[0x4d] &= ~KEYBURN_VALID(0);
        CHECK_EQ(add(key[0], 0, &s), KEYBURN_OK);
        CHECK_EQ(writes, 1);
        CHECK(usable(0, key[0]) && (otp[0x4d] & KEYBURN_VALID(0)));
        CHECK_EQ(otp[0x4b] >> 8, 0);
    }
}

TEST(a_slot_that_goes_wrong_is_spent) {
    unsigned s;
    board();
    wild_row = KEYBURN_KEY_ROW(2, 7);
    wild_bits = ~statecheck_otp_ecc((uint16_t)(key[2][14] | key[2][15] << 8)) & 0x3fffffu;
    CHECK_EQ(add(key[2], 2, &s), KEYBURN_SPENT);
    CHECK(!usable(2, NULL));
    CHECK(otp[0x4b] & otp[0x4c] & otp[0x4d] & KEYBURN_INVALID(2));
    no_faults();
    CHECK_EQ(add(key[2], 3, &s), KEYBURN_OK);   // the next one takes it
    CHECK_EQ(s, 3);
    CHECK(usable(0, key[0]) && usable(1, key[1]) && usable(3, key[2]));
}

TEST(slots_with_a_stray_mark_are_left_alone) {
    unsigned s;
    board();
    otp[0x4c] |= KEYBURN_INVALID(2);    // one copy: not revoked, but one more bit and it would be
    CHECK_EQ(add(key[2], 3, &s), KEYBURN_OK);
    CHECK_EQ(s, 3);
    board();
    otp[0x4c] |= KEYBURN_VALID(2);
    CHECK_EQ(add(key[2], 3, &s), KEYBURN_OK);
    CHECK_EQ(s, 3);
}

TEST(the_fence) {
    keyburn_job_t a = { true, 2 }, r = { false, 2 }, bad = { true, 4 };
    for (unsigned row = 0; row < ROWS; row++) {
        bool flags = row >= 0x4b && row <= 0x4d, slot2 = row >= 0xa0 && row <= 0xaf;
        CHECK_EQ(keyburn_allowed(&a, row, 0, KEYBURN_VALID(2)), flags || slot2);
        CHECK_EQ(keyburn_allowed(&r, row, 0, KEYBURN_INVALID(2)), flags);
        CHECK(!keyburn_allowed(&bad, row, 0, 0));
    }
    for (unsigned bit = 0; bit < 24; bit++) {
        CHECK_EQ(keyburn_allowed(&a, 0x4b, 0x0f0f, 0x0f0f | 1u << bit),
                 (0x0f0f >> bit & 1u) || bit == 2 || bit == 10);
        CHECK_EQ(keyburn_allowed(&a, 0x4b, 0, 1u << bit), bit == 2 || bit == 10);
        CHECK_EQ(keyburn_allowed(&r, 0x4b, 0, 1u << bit), bit == 10);
    }
    CHECK(!keyburn_allowed(&a, 0x4b, 0xffffffffu, KEYBURN_VALID(2)));
}

TEST_MAIN(
    RUN(two_adds_and_full);
    RUN(revoke_and_its_refusals);
    RUN(unreadable_rows);
    RUN(power_cut_in_every_write_of_an_add);
    RUN(another_key_after_a_cut_takes_the_next_slot);
    RUN(power_cut_in_every_write_of_a_revoke);
    RUN(a_write_that_fails_once);
    RUN(bits_that_never_take);
    RUN(check_bits_that_never_take);
    RUN(a_bit_set_from_the_factory);
    RUN(a_trusted_slot_is_never_spoiled);
    RUN(a_slot_that_goes_wrong_is_spent);
    RUN(slots_with_a_stray_mark_are_left_alone);
    RUN(the_fence);
)
