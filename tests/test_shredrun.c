// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/shredrun.c with the real shredotp.c, shredrec.c, shredlock.c and rootburn.c, over
// one model of flash, OTP and card in which the power can go in the middle of any write. A restart does
// what the board's does: it asks whether the record counts, and if so goes on.
//
// Wherever it is cut: in the end none of the secrets is anywhere, a console-only board has a new root
// secret, or with `lock` nothing starts; and a record that nobody but the board could write is needed
// for any of it.

#include <setjmp.h>
#include <string.h>

#include "core/secureburn.h"
#include "core/shredlock.h"
#include "core/codeflash.h"
#include "core/shredrun.h"
#include "core/statecheck.h"
#include "test.h"

#define ROWS 4096
#define AREA 64
#define CARD 64
static uint32_t otp[ROWS];
static uint8_t area[SHRED_AREAS][AREA], record[SHREDREC_LEN], card[CARD], ram[16];
static bool card_in, console_only;
static uint8_t old_secret[32];
static int writes, cut_at = -1;
static unsigned stuck_area = SHRED_AREAS;
static unsigned stuck_row = ROWS;       // a cell of it never takes
static uint32_t stuck_bit;
static unsigned seed = 1;
static bool no_random;                  // the self-checks allow no new keys
static unsigned refuse_row = ROWS;      // its next writes are refused, `refusals` of them
static unsigned refusals = 1;
static bool (*fence)(unsigned row, uint32_t old, uint32_t bits);

static uint32_t rnd(void) { seed = seed * 1103515245u + 12345u; return seed >> 8; }

// Whether this write happens: 1 whole, 0 not at all, -1 in part.
static int power(void) {
    int n = writes++;
    return cut_at < 0 || n < cut_at ? 1 : n == cut_at ? -1 : 0;
}

static uint32_t f_raw(void *c, unsigned row) { (void)c; return otp[row]; }
static uint16_t f_ecc(void *c, unsigned row) { (void)c; return (uint16_t)otp[row]; }
static bool program(unsigned row, uint32_t bits) {
    CHECK(fence && fence(row, otp[row], bits));
    int p = power();
    unsigned page = row >= 0xf80 ? (row - 0xf80) / 2 : row / 64;
    if (!p)
        return true;
    if (row == refuse_row) {
        if (!--refusals) {
            refuse_row = ROWS;
            refusals = 1;
        }
        return false;
    }
    if ((otp[row] & ~bits) || !roototp_secure_can_write(otp[SECURE_LOCK1_ROW(page)]))
        return false;
    otp[row] |= (p > 0 ? bits : bits & rnd()) & (row == stuck_row ? ~stuck_bit : 0xffffffu);
    return true;
}
static bool f_wecc(void *c, unsigned row, uint16_t v) { (void)c; return program(row, statecheck_otp_ecc(v)); }
static bool f_wraw(void *c, unsigned row, uint32_t v) { (void)c; return program(row, v); }
static bool f_careful(void *c, unsigned row, unsigned n, uint16_t *out) {
    (void)c;
    for (unsigned i = 0; i < n; i++) {
        if (otp[row + i] != statecheck_otp_ecc((uint16_t)otp[row + i]))
            return false;
        out[i] = (uint16_t)otp[row + i];
    }
    return true;
}
static uint32_t f_lock1(void *c, unsigned page) { (void)c; return otp[SECURE_LOCK1_ROW(page)]; }
static bool f_wlock1(void *c, unsigned page, uint32_t v) { (void)c; return program(SECURE_LOCK1_ROW(page), v); }
static bool f_random(void *c, uint8_t *out, size_t len) {
    (void)c;
    if (no_random)
        return false;
    while (len--)
        *out++ = (uint8_t)rnd();
    return true;
}
static bool f_present(void *c) { (void)c; return true; }
static const rootburn_ops_t root = {
    NULL, { NULL, f_raw, f_ecc, f_careful, f_lock1 }, f_wecc, f_wraw, f_wlock1, NULL, f_random, f_present,
};
static const keyburn_ops_t bits = { NULL, f_raw, f_ecc, f_wecc, f_wraw, NULL };

static bool f_record(void *c, const uint8_t *rec) {
    (void)c;
    int p = power();
    if (p)
        memcpy(record, rec, p > 0 ? SHREDREC_LEN : rnd() % SHREDREC_LEN);
    return p != 0 || cut_at >= 0;
}
static bool f_erase(void *c, shred_area_t a) {
    (void)c;
    int p = power();
    if (a == stuck_area)
        return false;
    if (p)
        memset(area[a], 0xff, p > 0 ? AREA : rnd() % AREA);
    return true;
}
static void f_headers(void *c) {
    (void)c;
    if (card_in && power() > 0)
        memset(card, 0, 8);
}
static shred_card_t f_card(void *c, bool full) {
    (void)c;
    (void)full;
    if (!card_in)
        return SHRED_CARD_NONE;
    int p = power();
    if (p)
        memset(card, 0, p > 0 ? CARD : rnd() % CARD);
    return SHRED_CARD_DONE;
}
static void f_memory(void *c) { (void)c; memset(ram, 0, sizeof(ram)); }
static void f_fence(void *c, bool (*a)(unsigned, uint32_t, uint32_t)) { (void)c; fence = a; }
static bool f_console_only(void *c) { (void)c; return console_only; }
static void f_say(const char *s) { (void)s; }
static const shredrun_ops_t ops = {
    NULL, f_record, f_erase, f_headers, f_card, f_memory, &root, &bits, f_fence, f_console_only, f_say,
};

static bool secret(uint8_t s[32]) {         // in OTP and in use, as roototp_choose() has it
    unsigned i;
    return roototp_find(&root.reader, &i) == ROOTOTP_FOUND && roototp_read(&root.reader, i, s) &&
           (!console_only || roototp_locks_ok(&root.reader, i, NULL));
}
// The record's key: any fixed function of the root secret does here.
static bool counts(void) {
    uint8_t s[32];
    bool there = secret(s);
    shredrec_board_t b = { there, console_only, there ? s : NULL };
    return shredrec_counts(record, &b, &root.reader);
}

static void board(bool secured, bool with_card) {
    rootburn_report_t rep;
    memset(otp, 0, sizeof(otp));
    otp[SECURE_LOCK1_ROW(0)] = 0x151515;
    cut_at = -1;
    stuck_area = SHRED_AREAS;
    stuck_row = ROWS;
    console_only = secured;
    card_in = with_card;
    memset(record, 0xff, sizeof(record));
    if (secured) {
        fence = shredrun_burn_allowed;
        rootburn_run(&root, false, &rep);
        CHECK_EQ(rep.result, ROOTBURN_OK);
        CHECK(secret(old_secret));
        for (unsigned i = 0; i < 8; i++)
            otp[0x40 + i] = 5;
        for (unsigned i = 0; i < 3; i++)
            otp[0x4b + i] = 3;
    }
    memset(area, 0x55, sizeof(area));
    memset(card, 0x55, sizeof(card));
    memset(ram, 0x55, sizeof(ram));
    writes = 0;
}
static void begin(unsigned flags) {
    uint8_t rec[SHREDREC_LEN], key[32] = { 9 };
    if (console_only)
        memcpy(key, old_secret, 32);
    CHECK(shredrec_make(rec, flags, key));
    (void)shredrun_begin(&ops, rec);
}
// A start: false if the record doesn't count.
static bool start(shred_report_t *rep) {
    unsigned flags;
    if (!counts())
        return false;
    (void)shredrec_whole(record, &flags);
    shredrun_finish(&ops, flags, rep);
    if ((cut_at < 0 || writes <= cut_at) && !rep->again && !rep->lock_failed)
        memset(record, 0xff, sizeof(record));
    return true;
}

static void destroyed(void) {
    for (unsigned a = 0; a < SHRED_AREAS; a++)
        for (unsigned i = 0; i < AREA; i++)
            CHECK(area[a][i] != 0x55);
    for (unsigned i = 0; i < CARD && card_in; i++)
        CHECK(card[i] != 0x55);
    for (unsigned i = 0; i < sizeof(ram); i++)
        CHECK_EQ(ram[i], 0);
    for (unsigned p = 0; p < ROOTOTP_PAGES; p++) {
        uint8_t s[32];
        CHECK(!roototp_read(&root.reader, p, s) || memcmp(s, old_secret, 32));
    }
}
static void untouched(void) {
    for (unsigned a = 0; a < SHRED_AREAS; a++)
        for (unsigned i = 0; i < AREA; i++)
            CHECK_EQ(area[a][i], 0x55);
    for (unsigned i = 0; i < CARD; i++)
        CHECK_EQ(card[i], 0x55);
}

TEST(from_start_to_end) {
    for (unsigned k = 0; k < 16; k++) {
        shred_report_t rep;
        uint8_t s[32];
        bool secured = k & 1, lock = k & 2;
        board(secured, k & 4);
        begin((lock ? SHRED_LOCK : 0) | (k & 8 ? SHRED_FULL : 0));
        CHECK_EQ(area[SHRED_ROOT][0], 0xff);        // gone before the restart
        CHECK_EQ(area[SHRED_IDENTITY][0], 0xff);
        CHECK(!card_in || card[0] == 0);
        CHECK(start(&rep));
        destroyed();
        CHECK_EQ(rep.areas_failed, 0);
        CHECK_EQ(rep.card, card_in ? SHRED_CARD_DONE : SHRED_CARD_NONE);
        CHECK(!rep.lock_failed && !rep.locked_out);
        CHECK_EQ(rep.new_secret, secured && !lock);
        CHECK_EQ(secret(s), secured && !lock);
        CHECK_EQ(shredlock_dead(&bits), lock);
        if (!lock) {
            CHECK_EQ(otp[0x40], secured ? 5 : 0);   // the boot keys and flags stay
            CHECK_EQ(otp[0x4b], secured ? 3 : 0);
        }
        CHECK(!start(&rep));
    }
}

TEST(a_cut_in_every_write) {
    for (unsigned k = 0; k < 4; k++) {
        shred_report_t rep;
        bool secured = k & 1, lock = k & 2;
        unsigned out = 0;
        board(secured, true);
        begin(lock ? SHRED_LOCK : 0);
        CHECK(start(&rep));
        int total = writes;
        for (int n = 0; n < total; n++)
            for (unsigned go = 0; go < 25; go++) {
                uint8_t s[32];
                board(secured, true);
                cut_at = n;
                begin(lock ? SHRED_LOCK : 0);
                if (writes <= cut_at)
                    start(&rep);
                if (shredlock_dead(&bits)) {        // no start follows: all of it must be gone by now
                    destroyed();
                    continue;
                }
                memset(ram, 0x55, sizeof(ram));
                writes = 0;
                cut_at = -1;
                if (n == 0 && !counts()) {          // the record itself was cut: nothing had gone
                    // (the model goes on writing after a cut, but nothing lands)
                    untouched();
                    continue;
                }
                bool again = false;
                if (go % 2 && counts()) {           // and a second cut
                    cut_at = (int)(rnd() % (unsigned)total);
                    start(&rep);
                    again = true;
                    cut_at = -1;
                }
                if (counts()) {
                    CHECK(start(&rep));
                    destroyed();
                } else {                            // all of it was done before the cut
                    memset(ram, 0, sizeof(ram));
                    destroyed();
                }
                if (lock) {
                    CHECK(shredlock_dead(&bits));
                } else if (secured && !secret(s)) {
                    CHECK(again && rep.locked_out); // every page used up, which takes two cuts
                    out++;
                }
            }
        CHECK(lock || !secured || out < 200);
    }
}

// Wherever `lock` is cut, a board that no longer starts has no way in left.
TEST(a_dead_board_is_closed) {
    for (unsigned secured = 0; secured < 2; secured++)
        for (int n = 0; n < 20; n++)
            for (unsigned go = 0; go < 200; go++) {
                board(secured, false);
                fence = shredlock_allowed;
                cut_at = n;
                (void)shredlock_run(&bits);
                if (!shredlock_dead(&bits))
                    continue;
                unsigned usb = 0, debug = 0;
                for (unsigned i = 0; i < 3; i++)
                    usb += (otp[0x48 + i] & 7u << 17) == 7u << 17;
                for (unsigned i = 0; i < 8; i++)
                    debug += (otp[0x40 + i] & 4) != 0;
                CHECK(usb >= 2);
                CHECK(debug >= 3);
            }
}

TEST(the_lock_says_what_failed) {
    board(false, false);
    fence = shredlock_allowed;
    otp[SECURE_LOCK1_ROW(1)] = 0x010101;            // page 1 closed to the firmware for good
    const char *why = shredlock_run(&bits);
    CHECK(why && strstr(why, "boot loader"));
    CHECK(!shredlock_dead(&bits));
    CHECK_EQ(otp[0x40], 0);                         // and it stopped there
}

TEST(forged_records) {
    shred_report_t rep;
    uint8_t key[32] = { 1, 2, 3 };
    board(true, true);
    CHECK(shredrec_make(record, SHRED_LOCK, key));  // another key
    CHECK(!start(&rep));
    CHECK(shredrec_make(record, 0, old_secret));    // a right one, changed to `lock`
    CHECK(counts());
    for (unsigned i = 0; i < 96; i++)
        for (unsigned b = 0; b < 8; b++) {
            record[i] ^= (uint8_t)(1u << b);
            CHECK(!counts());
            record[i] ^= (uint8_t)(1u << b);
        }
    CHECK(counts());
    untouched();

    board(false, true);                             // open: a whole one does, a broken one doesn't
    CHECK(!start(&rep));
    CHECK(shredrec_make(record, 0, key));
    CHECK(counts());
    record[40] ^= 1;
    CHECK(!counts());

    board(true, true);                              // console-only, its secret damaged: not a shred's doing
    CHECK(shredrec_make(record, 0, key));
    otp[ROOTOTP_ROW(0, 3)] ^= 3;
    CHECK(!counts());
    memset(otp, 0, sizeof(otp));                    // or never written
    CHECK(!counts());
    CHECK(!shredrec_make(record, 4, key));          // no such request
}

// dev-1: its secret can't be overwritten. The rest goes, and it gets no new one.
TEST(a_secret_locked_for_good) {
    shred_report_t rep;
    uint8_t s[32];
    board(true, true);
    otp[SECURE_LOCK1_ROW(4)] |= 0x010101;
    begin(0);
    CHECK(start(&rep));
    CHECK(rep.otp.secret_left && !rep.new_secret && !rep.locked_out);
    CHECK(secret(s) && !memcmp(s, old_secret, 32));
    CHECK_EQ(area[SHRED_IDENTITY][5], 0xff);
    CHECK_EQ(card[20], 0);
}

TEST(three_times) {
    shred_report_t rep;
    board(true, true);
    for (unsigned n = 0; n < 3; n++) {
        CHECK(secret(old_secret));
        begin(0);
        CHECK(start(&rep));
        CHECK_EQ(rep.new_secret, n < 2);
        CHECK_EQ(rep.locked_out, n == 2);           // the shell refuses this one before it starts
    }
}

TEST(a_sector_that_wont_erase) {
    shred_report_t rep;
    board(true, true);
    stuck_area = SHRED_SYSTEM;
    begin(0);
    CHECK(start(&rep));
    CHECK_EQ(rep.areas_failed, 1u << SHRED_SYSTEM);
    CHECK_EQ(area[SHRED_NETWORK][0], 0xff);
    CHECK_EQ(card[20], 0);
    CHECK(rep.new_secret);
}

// One cell that never takes, in the old secret's page or the new one's, any row and bit: the board gets
// its new secret all the same, also when it is cut short on the way.
TEST(a_cell_that_wont_burn) {
    unsigned used_up = 0;
    for (unsigned page = 0; page < 2; page++)
        for (unsigned k = 0; k < 48; k++) {
            if (!roototp_used_row(k))
                continue;
            for (unsigned b = 0; b < 24; b++)
                for (unsigned cut = 0; cut < 3; cut++) {
                    shred_report_t rep;
                    uint8_t s[32];
                    board(true, true);
                    stuck_row = ROOTOTP_ROW(page, k);
                    stuck_bit = 1u << b;
                    if (page == 0 && (otp[stuck_row] & stuck_bit))
                        continue;           // it took already
                    begin(0);
                    if (cut) {
                        cut_at = writes + (int)(rnd() % 70);
                        start(&rep);
                        cut_at = -1;
                    }
                    if (counts())
                        CHECK(start(&rep));
                    memset(ram, 0, sizeof(ram));
                    destroyed();
                    unsigned i;
                    if (cut && roototp_find(&root.reader, &i) == ROOTOTP_EXHAUSTED) {
                        used_up++;          // the cut took one page and the cell another
                        continue;
                    }
                    CHECK(secret(s));
                    CHECK(memcmp(s, old_secret, 32));
                }
        }
    CHECK(used_up < 20);
}

TEST(the_locks_fence) {
    for (unsigned row = 0; row < ROWS; row++)
        for (unsigned b = 0; b < 24; b++) {
            bool may = (row >= 0x48 && row <= 0x4a && b >= 17 && b <= 19) ||
                       (row >= 0x40 && row <= 0x47 && (b == 0 || b == 2)) ||
                       (row >= 0x4b && row <= 0x4d && b >= 8 && b <= 11);
            CHECK_EQ(shredlock_allowed(row, 0, 1u << b), may);
        }
}

// The new secret can't be made in this start: the record stays, and the next one makes it.
TEST(no_new_secret_the_first_time) {
    for (unsigned kind = 0; kind < 2; kind++) {
        shred_report_t rep;
        uint8_t s[32];
        board(true, true);
        begin(0);
        if (kind == 0)
            no_random = true;
        else
            refuse_row = ROOTOTP_ROW(1, 0);
        CHECK(start(&rep));
        CHECK(rep.locked_out && rep.again && !rep.new_secret && !secret(s));
        CHECK(counts());
        no_random = false;
        CHECK(start(&rep));
        CHECK(rep.new_secret && !rep.locked_out && !rep.again && secret(s));
        CHECK(memcmp(s, old_secret, 32));
        CHECK_EQ(record[0], 0xff);
        destroyed();
    }
}

// One cut in the new secret and a second one in any write after it: no page is closed in a way that
// keeps the next secret out.
TEST(two_cuts_around_the_new_secret) {
    shred_report_t rep;
    uint8_t s[32];
    board(true, true);
    begin(0);
    CHECK(start(&rep));
    int total = writes;
    for (int first = total - 60; first < total; first++)
        for (int second = 1; second < 60; second++) {
            board(true, true);
            cut_at = first;
            begin(0);
            if (writes <= cut_at)
                start(&rep);
            writes = 0;
            cut_at = second;
            start(&rep);
            writes = 0;
            cut_at = -1;
            start(&rep);
            CHECK(!rep.again);
            CHECK(secret(s) || rep.locked_out);
            unsigned i;
            CHECK(secret(s) || roototp_find(&root.reader, &i) != ROOTOTP_NONE_YET);
        }
}

TEST(waiting_says_for_what) {
    char text[SHREDRUN_WAITING_MAX];
    shred_report_t rep;
    for (unsigned kind = 0; kind < 2; kind++) {
        board(true, true);
        begin(0);
        if (kind == 0)
            no_random = true;
        else
            refuse_row = ROOTOTP_ROW(1, 0);
        CHECK(start(&rep) && rep.again);
        no_random = false;
        shredrun_waiting(text, &rep, NULL);
        CHECK(strstr(text, "waits for a new root secret"));
        CHECK(strstr(text, kind ? "A write to the chip didn't take." : "no good random numbers for it."));
        shredrun_waiting(text, &rep, "crypto-ssh");
        CHECK(strstr(text, "has failed: crypto-ssh."));
    }
}

// What the console says at the end is what the board can do then.
TEST(the_ending_is_true) {
    shred_report_t rep;
    uint8_t s[32];
    for (unsigned secured = 0; secured < 2; secured++) {
        board(secured, true);
        begin(0);
        CHECK(start(&rep));
        CHECK(!rep.no_keys && strstr(shredrun_ending(&rep), "run `setup`"));
    }
    board(true, true);                      // the old secret's marker, refused twice
    begin(0);
    refuse_row = ROOTOTP_ROW(0, ROOTOTP_MARKER_ROW);
    refusals = 2;
    CHECK(start(&rep));
    CHECK(rep.otp.secret_left && rep.no_keys && !rep.again && !secret(s));
    CHECK(!strstr(shredrun_ending(&rep), "Done") && strstr(shredrun_ending(&rep), "NOT ALL DONE"));
    destroyed();
    // The same on an open board that has a secret in OTP.
    board(true, true);
    begin(0);                               // its record has the secret's key all the same
    console_only = false;
    refuse_row = ROOTOTP_ROW(0, ROOTOTP_MARKER_ROW);
    refusals = 2;
    CHECK(start(&rep));
    CHECK(rep.no_keys && strstr(shredrun_ending(&rep), "NOT ALL DONE"));
    // One whose page was locked for good keeps its secret and works on.
    board(true, true);
    otp[SECURE_LOCK1_ROW(4)] |= 0x3d3d3d;
    begin(0);
    CHECK(start(&rep));
    CHECK(rep.otp.secret_left && !rep.no_keys && secret(s));
    CHECK(strstr(shredrun_ending(&rep), "run `setup`"));
}

// Page 4 spent (a `secure` cut short), the secret in page 5.
static void board_with_spent_page(void) {
    rootburn_report_t rep;
    board(true, true);
    memset(otp, 0, sizeof(otp));
    otp[SECURE_LOCK1_ROW(0)] = 0x151515;
    fence = shredrun_burn_allowed;
    rootburn_run(&root, true, &rep);
    CHECK_EQ(rep.result, ROOTBURN_REHEARSED);
    rootburn_run(&root, false, &rep);
    CHECK_EQ(rep.result, ROOTBURN_OK);
    CHECK_EQ(rep.page, 5);
    CHECK(secret(old_secret));
    writes = 0;
}

// Cut in every write, with a spent page before the secret's: the next start goes on, or all is done.
TEST(a_cut_with_a_spent_page) {
    shred_report_t rep;
    uint8_t s[32];
    board_with_spent_page();
    begin(0);
    CHECK(start(&rep));
    CHECK(secret(s));
    destroyed();
    int total = writes;
    for (int at = 1; at < total; at++)
        for (unsigned go = 0; go < 10; go++) {
            unsigned flags;
            board_with_spent_page();
            cut_at = at;
            begin(0);
            if (writes <= cut_at)
                start(&rep);
            writes = 0;
            cut_at = -1;
            if (!shredrec_whole(record, &flags))
                continue;               // cut before it was written, or all done
            CHECK(counts() || secret(s));
            if (!counts())
                continue;
            CHECK(start(&rep));
            // A page that a cut spoiled is used up, and there is one more here: the last.
            CHECK(secret(s) || rep.locked_out);
            destroyed();
        }
}

// --- the copies of programs' code ---------------------------------------------------------------------------------

#define SECTORS 4096u                   // 16 MB
static uint8_t holds[SECTORS];          // 1: something, 0: blank
static unsigned n_erased, n_alive, until_cut;       // until_cut: erases until the cut
static uint32_t wont;
static jmp_buf cut_here;
static bool s_blank(uint32_t at) { CHECK(at % 4096 == 0); return !holds[at / 4096]; }
static bool s_erase(uint32_t at) {
    CHECK(at >= CODEFLASH_OFFSET && at < CODEFLASH_END && at % 4096 == 0);
    if (!until_cut--)
        longjmp(cut_here, 1);           // in the middle of it: what the sector holds then is anything but blank
    n_erased++;
    if (at != wont)
        holds[at / 4096] = 0;
    return at != wont;
}
static void s_alive(void) { n_alive++; }
static const shredrun_sectors_t sectors = { s_blank, s_erase, s_alive };
static bool code_goes(void) { return shredrun_sectors(&sectors, CODEFLASH_OFFSET, CODEFLASH_END, 4096); }
static unsigned left_inside(void) {
    unsigned n = 0;
    for (uint32_t i = CODEFLASH_OFFSET / 4096; i < CODEFLASH_END / 4096; i++)
        n += holds[i];
    return n;
}
static void flash_full(unsigned every) {
    for (uint32_t i = 0; i < SECTORS; i++)
        holds[i] = i < CODEFLASH_OFFSET / 4096 || i >= CODEFLASH_END / 4096 || i % every == 0;
    n_erased = n_alive = 0;
    until_cut = UINT32_MAX;
    wont = UINT32_MAX;
}
static void outside_untouched(void) {
    for (uint32_t i = 0; i < SECTORS; i++)
        if (i < CODEFLASH_OFFSET / 4096 || i >= CODEFLASH_END / 4096)
            CHECK(holds[i]);
}

TEST(all_copies_go_and_nothing_else) {
    const unsigned all = (CODEFLASH_END - CODEFLASH_OFFSET) / 4096;
    CHECK(all == 1536 && CODEFLASH_OFFSET == 0x9f0000 && CODEFLASH_END == 0xff0000);
    for (unsigned every = 1; every < 4; every++) {
        flash_full(every);
        unsigned had = left_inside();
        CHECK(code_goes() && !left_inside() && n_erased == had && n_alive == all);
        CHECK(code_goes() && n_erased == had);          // blank ones aren't erased again
        outside_untouched();
    }
}

TEST(a_sector_of_the_copies_that_wont_erase) {
    const uint32_t at[] = { CODEFLASH_OFFSET, CODEFLASH_OFFSET + 700 * 4096, CODEFLASH_END - 4096 };
    for (unsigned i = 0; i < 3; i++) {
        flash_full(1);
        wont = at[i];
        CHECK(!code_goes() && left_inside() == 1 && holds[wont / 4096]);
        CHECK(!code_goes());                            // it is said each time
        wont = UINT32_MAX;
        CHECK(code_goes() && !left_inside());
        outside_untouched();
    }
}

TEST(a_cut_among_the_copies) {
    for (volatile unsigned k = 0; k < 1536; k += k < 5 || k > 1530 ? 1 : 61) {
        flash_full(1);
        until_cut = k;
        if (!setjmp(cut_here)) {
            (void)code_goes();
            CHECK(!"it was cut");
        }
        CHECK(left_inside() == 1536 - k);
        until_cut = UINT32_MAX;
        CHECK(code_goes() && !left_inside() && n_erased == 1536);
        outside_untouched();
    }
}

TEST_MAIN(
    RUN(all_copies_go_and_nothing_else);
    RUN(a_sector_of_the_copies_that_wont_erase);
    RUN(a_cut_among_the_copies);
    RUN(no_new_secret_the_first_time);
    RUN(two_cuts_around_the_new_secret);
    RUN(waiting_says_for_what);
    RUN(the_ending_is_true);
    RUN(a_cut_with_a_spent_page);
    RUN(from_start_to_end);
    RUN(a_cut_in_every_write);
    RUN(a_dead_board_is_closed);
    RUN(the_lock_says_what_failed);
    RUN(forged_records);
    RUN(a_secret_locked_for_good);
    RUN(three_times);
    RUN(a_sector_that_wont_erase);
    RUN(a_cell_that_wont_burn);
    RUN(the_locks_fence);
)
