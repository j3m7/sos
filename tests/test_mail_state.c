// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/state.c: a folder's sync state file (email-sync.md §5).

#include <stdio.h>
#include <string.h>

#include "mail/imap.h"
#include "mail/state.h"

#include "test.h"

static mail_rec_t recs[MAIL_STATE_MAX], back_recs[MAIL_STATE_MAX];
static mail_fstate_t st = {.cap = MAIL_STATE_MAX, .r = recs};
static mail_fstate_t back = {.cap = MAIL_STATE_MAX, .r = back_recs};
static uint8_t file[MAIL_STATE_FILE_MAX];

static void fresh(void) {
    st.n = 0;
    st.uidvalidity = 626565732;
    st.uidnext = 0;
    st.modseq = 0;
}

static mail_rec_t rec(uint32_t uid) {
    return (mail_rec_t){.uid = uid, .size = uid * 10, .state = MAIL_REC_STORED};
}

TEST(round_trip) {
    fresh();
    st.uidnext = 5000;
    st.modseq = 0x123456789abcULL;
    for (uint32_t u = 4000; u > 3000; u -= 7) {                 // added newest first
        mail_rec_t r = rec(u);
        CHECK(mail_fstate_add(&st, &r));
    }
    mail_rec_t r = rec(3500);
    r.state = MAIL_REC_MOVE;
    r.move_to = 3;
    r.pending = 0x0101;                                   // \Seen changed, to set
    CHECK(mail_fstate_find(&st, 3500) == NULL);           // 4000 - 7k never hits 3500
    CHECK(mail_fstate_add(&st, &r));
    // #484's three oversized forms: header due, header kept, given up.
    static const uint8_t over[] = {
        MAIL_REC_OVERSIZED, MAIL_REC_OVERSIZED | MAIL_REC_STORED | MAIL_REC_HEADER_ONLY,
        MAIL_REC_OVERSIZED | MAIL_REC_HEADER_ONLY,
    };
    for (unsigned i = 0; i < 3; i++) {
        mail_rec_t o = rec(4500 + i);
        o.state = over[i];
        CHECK(mail_fstate_add(&st, &o));
    }
    size_t n = mail_fstate_write(&st, file, sizeof(file));
    CHECK_EQ(n, MAIL_STATE_HEADER + st.n * MAIL_STATE_RECORD);
    CHECK(mail_fstate_parse(file, n, &back) == NULL);
    CHECK_EQ(back.n, st.n);
    CHECK_EQ(back.uidvalidity, 626565732);
    CHECK_EQ(back.uidnext, 5000);
    CHECK(back.modseq == 0x123456789abcULL);
    CHECK(!back.trash);
    CHECK(!memcmp(back.r, st.r, st.n * sizeof(st.r[0])));
    for (uint32_t i = 1; i < back.n; i++)
        CHECK(back.r[i].uid > back.r[i - 1].uid);
    st.trash = true;                                      // the Trash header flag
    n = mail_fstate_write(&st, file, sizeof(file));
    CHECK(mail_fstate_parse(file, n, &back) == NULL && back.trash);
    st.trash = false;
    file[28] = 2;                                         // an unknown header flag
    CHECK(mail_fstate_parse(file, n, &back) != NULL);
}

TEST(find_add_remove) {
    fresh();
    for (uint32_t u = 10; u <= 50; u += 10) {
        mail_rec_t r = rec(u);
        CHECK(mail_fstate_add(&st, &r));
    }
    CHECK(mail_fstate_find(&st, 30) != NULL);
    CHECK(mail_fstate_find(&st, 35) == NULL);
    mail_rec_t dup = rec(30), zero = rec(0);
    CHECK(!mail_fstate_add(&st, &dup));
    CHECK(!mail_fstate_add(&st, &zero));
    mail_fstate_remove(&st, 30);
    mail_fstate_remove(&st, 31);                                // not there: nothing
    CHECK_EQ(st.n, 4);
    CHECK(mail_fstate_find(&st, 30) == NULL);
    CHECK_EQ(st.r[2].uid, 40);
    mail_rec_t bad = rec(60);
    bad.state = MAIL_REC_HEADER_ONLY;                           // header-only but not stored
    CHECK(!mail_fstate_add(&st, &bad));
    bad.state = 1u << 6;                                        // an unknown bit
    CHECK(!mail_fstate_add(&st, &bad));
    bad.state = MAIL_REC_STORED | MAIL_REC_DELETE;              // 2d: a deleted one has no file
    CHECK(!mail_fstate_add(&st, &bad));
    bad.state = MAIL_REC_DELETE | MAIL_REC_MOVE;
    CHECK(!mail_fstate_add(&st, &bad));
    bad.state = MAIL_REC_DELETE;
    CHECK(mail_fstate_add(&st, &bad));
    mail_fstate_remove(&st, 60);
    bad.state = MAIL_REC_STORED;
    bad.pending = 0x0100;                                       // a value without its flag
    CHECK(!mail_fstate_add(&st, &bad));
    bad.pending = 0x0020;                                       // past the five flags
    CHECK(!mail_fstate_add(&st, &bad));
    bad.pending = 0x1f1f;
    CHECK(mail_fstate_add(&st, &bad));
    mail_fstate_remove(&st, 60);
    mail_rec_t small[2];
    mail_fstate_t tiny = {.cap = 2, .r = small, .uidvalidity = 1};
    mail_rec_t a = rec(1), b = rec(2), c = rec(3);
    CHECK(mail_fstate_add(&tiny, &a) && mail_fstate_add(&tiny, &b));
    CHECK(!mail_fstate_add(&tiny, &c));                         // full
}

// A state of another version of SOS is told apart from a broken file: the form before #1230 is
// an older SOS's mail, any other "SOSMST" another version's. Both are refused and never started
// again (state.h). What begins no "SOSMST", or is shorter than the magic, is a broken file.
TEST(the_other_forms_are_known) {
    static uint8_t buf[MAIL_STATE_FILE_MAX];
    mail_rec_t two[2];
    mail_fstate_t s = {.cap = 2, .r = two, .uidvalidity = 7};
    size_t n = mail_fstate_write(&s, buf, sizeof(buf));
    CHECK_EQ(n, MAIL_STATE_HEADER);
    CHECK(mail_fstate_refused(buf, n) == NULL);
    CHECK(mail_fstate_parse(buf, n, &s) == NULL);
    buf[6] = '1';
    const char *old = mail_fstate_refused(buf, n);
    CHECK(old && !strcmp(old, MAIL_OLD_STATE) && mail_fstate_refused(buf, 8) == old);
    CHECK(mail_fstate_parse(buf, n, &s) != NULL);           // and never read as this form
    CHECK(!mail_fstate_refused(buf, 7) && !mail_fstate_refused(buf, 0));
    static const char *const others[] = {"SOSMST3\n", "SOSMST0\n", "SOSMSTx\n", "SOSMST2\r",
                                         "SOSMST10"};
    for (size_t i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
        memcpy(buf, others[i], 8);
        const char *other = mail_fstate_refused(buf, n);
        CHECK(other && !strcmp(other, MAIL_OTHER_STATE) && other != old);
        CHECK(mail_fstate_parse(buf, n, &s) != NULL);
    }
    CHECK(!mail_fstate_refused((const uint8_t *)"not a state", 11));
    CHECK(!mail_fstate_refused((const uint8_t *)"SOSMSX2\n", 8));
    CHECK(!mail_fstate_refused((const uint8_t *)"SOSMST3", 7));    // shorter than the magic
}

// The flags a message's file is named by: the server's, with the change not yet sent applied.
TEST(name_flags) {
    mail_rec_t r = rec(1);
    r.flags = IMAP_FLAG_SEEN | IMAP_FLAG_ANSWERED | IMAP_FLAG_RECENT;
    CHECK_EQ(mail_rec_name_flags(&r), IMAP_FLAG_SEEN | IMAP_FLAG_ANSWERED);     // \Recent: none
    r.pending = (uint16_t)(IMAP_FLAG_SEEN | IMAP_FLAG_FLAGGED | IMAP_FLAG_FLAGGED << 8);
    CHECK_EQ(mail_rec_name_flags(&r), IMAP_FLAG_ANSWERED | IMAP_FLAG_FLAGGED);  // seen cleared
    r.flags = 0;
    r.pending = 0x1f1f;
    CHECK_EQ(mail_rec_name_flags(&r), 0x1f);
}

TEST(what_doesnt_parse) {
    fresh();
    for (uint32_t u = 1; u <= 3; u++) {
        mail_rec_t r = rec(u);
        mail_fstate_add(&st, &r);
    }
    size_t n = mail_fstate_write(&st, file, sizeof(file));
    uint8_t copy[256];
    CHECK(mail_fstate_parse(file, n - 1, &back) != NULL);        // short
    CHECK_EQ(back.n, 0);
    memcpy(copy, file, n);
    copy[0] = 'X';
    CHECK(mail_fstate_parse(copy, n, &back) != NULL);            // magic
    memcpy(copy, file, n);
    memset(copy + 8, 0, 4);
    CHECK(mail_fstate_parse(copy, n, &back) != NULL);            // no UIDVALIDITY
    memcpy(copy, file, n);
    copy[MAIL_STATE_HEADER + MAIL_STATE_RECORD] = 1;             // record 2's UID = record 1's
    CHECK(mail_fstate_parse(copy, n, &back) != NULL);
    memcpy(copy, file, n);
    copy[MAIL_STATE_HEADER + 12] = 0x80;                         // an unknown state bit
    CHECK(mail_fstate_parse(copy, n, &back) != NULL);
    memcpy(copy, file, n);
    copy[MAIL_STATE_HEADER + 13] = 2;                            // move_to without MOVE
    CHECK(mail_fstate_parse(copy, n, &back) != NULL);
    memcpy(copy, file, n);
    copy[MAIL_STATE_HEADER + 14] = 1;                            // the spare bytes
    CHECK(mail_fstate_parse(copy, n, &back) != NULL);
    memcpy(copy, file, n);
    copy[MAIL_STATE_HEADER + 15] = 1;
    CHECK(mail_fstate_parse(copy, n, &back) != NULL);
    memcpy(copy, file, n);
    copy[24] = 4;                                                // count says 4
    CHECK(mail_fstate_parse(copy, n, &back) != NULL);
    memcpy(copy, file, n);
    copy[12] = 3;                                                // UIDNEXT 3: UID 3 is past it
    CHECK(mail_fstate_parse(copy, n, &back) != NULL);
    mail_rec_t two[2];
    mail_fstate_t small = {.cap = 2, .r = two};
    CHECK(mail_fstate_parse(file, n, &small) != NULL);           // more than the room
    CHECK(mail_fstate_parse(file, n, &back) == NULL);
    st.uidvalidity = 0;
    CHECK_EQ(mail_fstate_write(&st, file, sizeof(file)), 0);
}

TEST(keep_from) {
    CHECK_EQ(mail_keep_from(0, 500), 0);
    CHECK_EQ(mail_keep_from(10, 500), 1);
    CHECK_EQ(mail_keep_from(500, 500), 1);
    CHECK_EQ(mail_keep_from(501, 500), 2);
    CHECK_EQ(mail_keep_from(24000, 500), 23501);
}

TEST(move_targets) {
    const char *names[MAIL_TARGETS_MAX];
    char ok[] = "Archive\n[Gmail]/All Mail\nOdd \"q\" \\b\n";
    CHECK_EQ(mail_targets_parse(ok, strlen(ok), names), 3);
    CHECK(!strcmp(names[1], "[Gmail]/All Mail"));
    CHECK(!strcmp(names[2], "Odd \"q\" \\b"));
    char empty[] = "";
    CHECK_EQ(mail_targets_parse(empty, 0, names), 0);
    char crlf[] = "Archive\r\n";
    CHECK_EQ(mail_targets_parse(crlf, strlen(crlf), names), -1);         // a CR
    char blank[] = "A\n\nB\n";
    CHECK_EQ(mail_targets_parse(blank, strlen(blank), names), -1);       // an empty line
    char noend[] = "Archive";
    CHECK_EQ(mail_targets_parse(noend, strlen(noend), names), -1);       // no final '\n'
    char nul[] = "Arc\0hive\n";
    CHECK_EQ(mail_targets_parse(nul, 9, names), -1);                    // a NUL
    static char many[MAIL_TARGETS_FILE_MAX + 2];
    size_t k = 0;
    for (int i = 0; i < 256 && k + 4 < sizeof(many); i++)               // 256 short lines
        k += (size_t)snprintf(many + k, sizeof(many) - k, "f%d\n", i);
    CHECK_EQ(mail_targets_parse(many, k, names), -1);
    static char longline[400];
    memset(longline, 'x', 256);
    longline[256] = '\n';
    CHECK_EQ(mail_targets_parse(longline, 257, names), -1);              // over 255 bytes
    memset(longline, 'x', 255);
    longline[255] = '\n';
    CHECK_EQ(mail_targets_parse(longline, 256, names), 1);
}

int main(void) {
    RUN(round_trip);
    RUN(find_add_remove);
    RUN(the_other_forms_are_known);
    RUN(name_flags);
    RUN(what_doesnt_parse);
    RUN(keep_from);
    RUN(move_targets);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
