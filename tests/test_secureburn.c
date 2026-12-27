// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/secureburn.c, with the real rootburn.c and keyburn.c, against one model of OTP:
// a bit once set stays set, a write that would clear one is refused, a page's own lock word closes it and
// itself to the firmware, power can go in the middle of any write.
//
// Beyond "it works": wherever a run is cut, the board starts again (secure boot is never on without
// the running key whole in a valid slot), it always has keys to go on with, the same command
// finishes the job, and no write is ever outside the fence of its step.

#include <string.h>

#include "core/consoleonly.h"
#include "core/secureburn.h"
#include "core/statecheck.h"
#include "test.h"

#define ROWS 4096
static uint32_t otp[ROWS];
static int writes, cut_at = -1, fail_from = -1;
static uint32_t stuck_row, stuck_bits;
static bool image_good, button;
static unsigned image_asked, image_bad_from;
static unsigned seed = 1;
static secure_step_t fence_step;
static unsigned fence_slot;
static char said[2000];

static uint32_t rnd(void) { seed = seed * 1103515245u + 12345u; return seed >> 8; }

static uint32_t f_raw(void *c, unsigned row) { (void)c; return otp[row]; }
static uint16_t f_ecc(void *c, unsigned row) {
    (void)c;
    uint32_t r = otp[row];
    if ((r & 0xc00000u) == 0xc00000u)
        r ^= 0xffffffu;
    r &= 0x3fffffu;
    for (unsigned b = 0; b < 23; b++) {
        uint32_t t = b ? r ^ 1u << (b - 1) : r;
        if (statecheck_otp_ecc((uint16_t)t) == t)
            return (uint16_t)t;
    }
    return (uint16_t)r;
}
static bool program(unsigned row, uint32_t bits) {
    CHECK(secure_allowed(fence_step, fence_slot, row, otp[row], bits));
    int n = writes++;
    if (cut_at >= 0 && n > cut_at)
        return true;                    // power is gone
    unsigned page = row >= 0xf80 ? (row - 0xf80) / 2 : row / 64;
    if ((fail_from >= 0 && n >= fail_from) || (otp[row] & ~bits) ||
        !roototp_secure_can_write(otp[SECURE_LOCK1_ROW(page)]))
        return false;
    if (n == cut_at)
        bits &= rnd() | otp[row];
    otp[row] |= bits & (row == stuck_row ? ~stuck_bits : 0xffffffu);
    return true;
}
static bool f_wecc(void *c, unsigned row, uint16_t v) { (void)c; return program(row, statecheck_otp_ecc(v)); }
static bool f_wraw(void *c, unsigned row, uint32_t v) { (void)c; return program(row, v); }
static bool f_careful(void *c, unsigned row, unsigned n, uint16_t *out) {
    for (unsigned i = 0; i < n; i++)
        out[i] = f_ecc(c, row + i);
    return true;
}
static uint32_t f_lock1(void *c, unsigned page) { (void)c; return otp[SECURE_LOCK1_ROW(page)]; }
static bool f_wlock1(void *c, unsigned page, uint32_t v) { (void)c; return program(SECURE_LOCK1_ROW(page), v); }
static bool f_random(void *c, uint8_t *out, size_t len) {
    (void)c;
    while (len--)
        *out++ = (uint8_t)rnd();
    return true;
}
static bool f_present(void *c) { (void)c; return button; }
static const rootburn_ops_t root = {
    NULL, { NULL, f_raw, f_ecc, f_careful, f_lock1 }, f_wecc, f_wraw, f_wlock1, NULL, f_random, f_present,
};

static bool root_ok(void *c) {
    (void)c;
    unsigned i;
    uint8_t s[ROOTOTP_SECRET_LEN];
    return roototp_find(&root.reader, &i) == ROOTOTP_FOUND && roototp_read(&root.reader, i, s) &&
           roototp_locks_ok(&root.reader, i, NULL);
}
// Also an unlocked secret: the run locks it.
static bool root_can(void *c) {
    (void)c;
    unsigned i;
    roototp_find_t f = roototp_find(&root.reader, &i);
    return f == ROOTOTP_NONE_YET || f == ROOTOTP_FOUND;
}
static secure_job_t job;
static bool image_ok(void *c, const uint8_t *key) {
    (void)c;
    CHECK(!memcmp(key, job.key, BOOTKEY_HASH_LEN));
    return image_good && image_asked++ < image_bad_from;
}
static void step(void *c, secure_step_t s, unsigned slot) { (void)c; fence_step = s; fence_slot = slot; }
static void say(const char *s) { strncat(said, s, sizeof(said) - strlen(said) - 1); }
static const secure_ops_t ops = {
    { NULL, f_raw, f_ecc, f_wecc, f_wraw, NULL }, &root, root_ok, root_can, image_ok, step, say,
};

static void no_faults(void) {
    cut_at = fail_from = -1;
    stuck_row = ROWS;
    writes = 0;
    image_good = button = true;
    image_asked = 0;
    image_bad_from = 1000;
    said[0] = '\0';
}
static void blank(bool spare, bool update) {
    memset(otp, 0, sizeof(otp));
    otp[SECURE_LOCK1_ROW(0)] = 0x151515;            // from the factory
    otp[SECURE_LOCK1_ROW(63)] = 0x141414;
    no_faults();
    memset(&job, 0, sizeof(job));
    job.has_update = update;
    job.has_spare = spare;
    for (unsigned i = 0; i < BOOTKEY_HASH_LEN; i++) {
        job.key[i] = (uint8_t)rnd();
        job.spare[i] = (uint8_t)rnd();
    }
}
static unsigned copies(unsigned row, unsigned n, uint32_t bit) {
    unsigned have = 0;
    for (unsigned i = 0; i < n; i++)
        have += (otp[row + i] & bit) != 0;
    return have;
}
static bool boot_on(void) { return copies(0x40, 8, 1) >= 3; }
static bool marker_there(void) {
    uint32_t r[3] = { otp[0xc0], otp[0xc1], otp[0xc2] };
    return consoleonly_decide(r) != CONSOLEONLY_NO;
}
// What must hold whenever power can go.
static void sound(void) {
    if (boot_on())
        CHECK(keyburn_trusts(&ops.otp, job.key));
    if (marker_there())
        CHECK(root_ok(NULL));
    CHECK_EQ(keyburn_strangers(&ops.otp, job.key, job.spare), KEYBURN_OK);
}
static void whole(void) {
    sound();
    CHECK_EQ(copies(0x40, 8, 1), 8);
    CHECK_EQ(copies(0x40, 8, 4), 8);
    CHECK_EQ(copies(0x48, 3, 1u << 16), job.has_update ? 0 : 3);
    CHECK(otp[0xc0] == 0x5ea1ed && otp[0xc1] == 0x5ea1ed && otp[0xc2] == 0x5ea1ed);
    CHECK(root_ok(NULL));
    CHECK_EQ(keyburn_trusts(&ops.otp, job.spare), job.has_spare);
    static const unsigned pages[] = { 1, 2, 3, 62 };
    for (unsigned i = 0; i < 4; i++)
        CHECK_EQ(otp[SECURE_LOCK1_ROW(pages[i])], 0x101010);
    CHECK_EQ(otp[0x40], 5);                         // no other flag
    CHECK_EQ(otp[0x48], job.has_update ? 0 : 1u << 16);
    CHECK(!secure_missing(&ops, &job));
}
static const char *run(void) {
    secure_step_t at;
    // As the board decides at each start.
    job.on_already = boot_on();
    return secure_run(&ops, &job, &at);
}

TEST(from_blank) {
    for (unsigned k = 0; k < 4; k++) {
        blank(k & 1, k & 2);
        CHECK(secure_missing(&ops, &job));
        CHECK_EQ(writes, 0);
        CHECK(run() == NULL);
        whole();
        CHECK(strstr(said, "secure boot on... done\n"));
        CHECK(!!strstr(said, "spare") == job.has_spare);
        // Again: nothing to do, nothing written.
        no_faults();
        CHECK(run() == NULL);
        CHECK_EQ(writes, 0);
    }
}

TEST(a_cut_in_every_write) {
    blank(true, false);
    CHECK(run() == NULL);
    int total = writes;
    CHECK(total > 90 && total < 130);
    for (int n = 0; n < total; n++)
        for (unsigned go = 0; go < 12; go++) {
            blank(true, false);
            cut_at = n;
            run();
            sound();
            no_faults();
            cut_at = (int)(rnd() % (unsigned)total);
            run();
            sound();
            no_faults();
            const char *why = run();
            // The one thing a cut can spoil for good: the root secret's marker, half written.
            unsigned i;
            roototp_find_t f = roototp_find(&root.reader, &i);
            if (f == ROOTOTP_BAD_MARKER || f == ROOTOTP_EXHAUSTED) {
                CHECK(why != NULL);
                CHECK(!boot_on() && !marker_there());
                continue;
            }
            CHECK(why == NULL);
            whole();
        }
}

TEST(writes_that_stop_working) {
    blank(true, false);
    run();
    int total = writes;
    for (int n = 0; n < total; n++) {
        blank(true, false);
        fail_from = n;
        const char *why = run();
        sound();
        // Past the copies that count it can call itself done.
        CHECK(why != NULL || boot_on());
        if (why)
            CHECK(strstr(said, "STOPPED"));
    }
}

TEST(refusals) {
    blank(true, false);
    image_good = false;
    CHECK(run() != NULL);
    CHECK_EQ(writes, 0);

    blank(true, false);                 // the image changes under it: secure boot stays off
    image_bad_from = 1;
    CHECK(run() != NULL);
    CHECK(!boot_on());
    CHECK(writes > 50);

    blank(false, false);                // nobody at the button
    button = false;
    CHECK(run() != NULL);
    CHECK_EQ(writes, 0);

    static const unsigned rows[] = { 0x40, 0x47, 0x48, 0x4b, 0x80, 0xbf, 0xf83, 0xffd };
    for (unsigned i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        blank(true, false);
        otp[rows[i]] = 0xffffffffu;
        CHECK(run() != NULL);
        CHECK_EQ(writes, 0);
    }
    blank(true, false);                 // two of the marker's rows hold something else
    otp[0xc0] = otp[0xc1] = 0x000002;
    CHECK(run() != NULL);
    CHECK_EQ(writes, 0);
}

// Check bits that never take: the data reads right, and a guarded read would fault.
TEST(a_root_secret_with_bad_check_bits) {
    for (unsigned k = 0; k < 19; k++) {
        unsigned hit = 0;
        for (unsigned go = 0; go < 40; go++) {
            blank(true, false);
            stuck_row = ROOTOTP_ROW(0, k);
            stuck_bits = 0x3f0000;
            const char *why = run();
            uint32_t v = otp[stuck_row];
            bool bad = v != statecheck_otp_ecc((uint16_t)v);
            hit += bad;
            CHECK_EQ(why != NULL, bad);
            CHECK_EQ(boot_on(), !bad);
            CHECK_EQ(marker_there(), !bad);
            if (bad && k < 18) {        // the page is spent, and the next run takes the next one
                CHECK(run() == NULL);
                whole();
            }
        }
        CHECK(hit > 10);
    }
}

// The running key's slot, written by hand and with one bit wrong: said before anything is written.
TEST(a_key_slot_with_a_bad_bit) {
    blank(true, false);
    for (unsigned k = 0; k < 16; k++)
        otp[KEYBURN_KEY_ROW(0, k)] = statecheck_otp_ecc((uint16_t)(job.key[2 * k] | job.key[2 * k + 1] << 8));
    for (unsigned i = 0; i < 3; i++)
        otp[0x4b + i] |= KEYBURN_VALID(0);
    otp[KEYBURN_KEY_ROW(0, 7)] ^= 0x40;
    CHECK(run() != NULL);
    CHECK_EQ(writes, 0);
    otp[KEYBURN_KEY_ROW(0, 7)] ^= 0x40;
    CHECK(run() == NULL);
    whole();
}

TEST(one_spent_slot_is_enough_for_a_run) {
    blank(false, false);
    stuck_row = KEYBURN_KEY_ROW(0, 3);
    stuck_bits = 0x3f0000;
    job.key[6] = 1;                     // a row with check bits to lose
    job.key[7] = 0;
    CHECK(run() != NULL);
    CHECK(otp[0x4b] & KEYBURN_INVALID(0));
    for (unsigned k = 0; k < 16; k++)
        CHECK_EQ(otp[KEYBURN_KEY_ROW(1, k)], 0);
    CHECK(run() == NULL);
    whole();
}

TEST(a_strangers_key) {
    for (unsigned copies_marked = 1; copies_marked <= 3; copies_marked++) {
        blank(true, false);
        for (unsigned k = 0; k < 16; k++)
            otp[KEYBURN_KEY_ROW(3, k)] = statecheck_otp_ecc(0x5a5a);
        for (unsigned i = 0; i < copies_marked; i++)
            otp[0x4b + i] |= KEYBURN_VALID(3);
        CHECK(run() != NULL);
        CHECK_EQ(writes, 0);
        for (unsigned i = 0; i < 3; i++)
            otp[0x4b + i] |= KEYBURN_INVALID(3);    // revoked: no matter
        CHECK(run() == NULL);
        CHECK(boot_on() && keyburn_trusts(&ops.otp, job.key));
    }
}

// dev-1's case: secured by hand, without some of the steps.
TEST(a_board_with_secure_boot_on) {
    blank(true, false);
    CHECK(run() == NULL);
    uint32_t full[ROWS];
    memcpy(full, otp, sizeof(full));
    static const uint16_t gone[][4] = { { 0x48, 0x49, 0x4a, 0 }, { 0xc0, 0xc1, 0xc2, 0 }, { 0xf83, 0xf85, 0xffd, 0 } };
    for (unsigned g = 0; g < 3; g++) {
        memcpy(otp, full, sizeof(otp));
        for (unsigned i = 0; gone[g][i]; i++)
            otp[gone[g][i]] = 0;
        no_faults();
        CHECK(run() == NULL);
        CHECK_EQ(writes, 3);
        CHECK(!memcmp(otp, full, sizeof(otp)));
    }
    // No key is added there, and the running one must be good.
    memcpy(otp, full, sizeof(otp));
    otp[0xc0] = 0;
    otp[KEYBURN_KEY_ROW(0, 3)] ^= 0x30000;
    no_faults();
    CHECK(run() != NULL);
    CHECK_EQ(writes, 0);
    // Nor a root secret.
    memcpy(otp, full, sizeof(otp));
    for (unsigned r = 0; r < 64; r++)
        otp[ROOTOTP_ROW(0, r)] = 0;
    otp[0x48] = 0;
    CHECK(run() != NULL);
    CHECK_EQ(writes, 0);
    // A third key, trusted since, is no stranger there.
    memcpy(otp, full, sizeof(otp));
    for (unsigned k = 0; k < 16; k++)
        otp[KEYBURN_KEY_ROW(2, k)] = statecheck_otp_ecc(0x1234);
    for (unsigned i = 0; i < 3; i++)
        otp[0x4b + i] |= KEYBURN_VALID(2);
    otp[0x47] &= ~1u;                   // and a copy of the flag missing
    otp[0x48] = 0;
    CHECK(run() == NULL);
    CHECK_EQ(writes, 2);
}

TEST(a_lock_that_does_not_take) {
    blank(false, false);
    stuck_row = SECURE_LOCK1_ROW(2);
    stuck_bits = 0x100000;
    CHECK(run() != NULL);
    CHECK(!boot_on());
    CHECK_EQ(otp[SECURE_LOCK1_ROW(62)], 0);
}

TEST(the_fence) {
    for (unsigned s = 0; s < SECURE_STEPS; s++) {
        unsigned open = 0;
        for (unsigned row = 0; row < ROWS; row++) {
            CHECK(!secure_allowed((secure_step_t)s, 1, row, 0xffffffffu, 0xffffffffu));
            bool any = false;
            for (unsigned b = 0; b < 24; b++)
                any |= secure_allowed((secure_step_t)s, 1, row, 0, 1u << b);
            open += any;
        }
        static const unsigned want[SECURE_STEPS] = { 192 + 3, 16 + 3, 16 + 3, 3, 3, 8, 4, 8 };
        CHECK_EQ(open, want[s]);
    }
    CHECK(!secure_allowed(SECURE_DEBUG, 0, 0x40, 0, 1));
    CHECK(!secure_allowed(SECURE_BOOT, 0, 0x40, 0, 4));
    CHECK(secure_allowed(SECURE_BOOT, 0, 0x40, 4, 5));
    CHECK(!secure_allowed(SECURE_LOCKS, 0, 0xf83, 0, 0x111010));    // never the firmware's own lock
    CHECK(!secure_allowed(SECURE_KEY, BOOTKEY_SLOTS, 0x80, 0, 1));
}

TEST_MAIN(
    RUN(from_blank);
    RUN(a_cut_in_every_write);
    RUN(writes_that_stop_working);
    RUN(refusals);
    RUN(a_root_secret_with_bad_check_bits);
    RUN(a_key_slot_with_a_bad_bit);
    RUN(one_spent_slot_is_enough_for_a_run);
    RUN(a_strangers_key);
    RUN(a_board_with_secure_boot_on);
    RUN(a_lock_that_does_not_take);
    RUN(the_fence);
)
