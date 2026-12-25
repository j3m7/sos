// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/mailbox.c: a folder's records, rows and windows of summaries as the mail reader's
// list shows them (docs/design/mail-reader.md §3), through the file layer over its card in memory
// (src/fs/fs_mem.c; over ext4 as its twin). The state and the index are written here by
// state.h's and index.h's own writers; changes are made by change.c, as the reader makes them.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/heap.h"
#include "core/heaptag.h"
#include "edit/list.h"
#include "edit/screen.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "mail/change.h"
#include "mail/imap.h"
#include "mail/index.h"
#include "mail/limit.h"
#include "mail/mailbox.h"
#include "mail/maildir.h"
#include "mail/state.h"
#include "time/tzshow.h"

#include "fs_own.h"
#include "test.h"

#define MAILDIR "/var/mail/work"
#define STATE   "/var/mail/_state/work/INBOX.state"
#define IDX     "/var/mail/_state/work/INBOX.idx"
#define IDXNEW  "/var/mail/_state/work/INBOX.idx.new"
#define UV      77u

// heap_free() as the board would say it (heaptag.c's reserve check reads it; weak there).
static size_t free_now = SIZE_MAX;
size_t heap_free(void) {
    return free_now;
}

static const char *zone = "";
static const char *zone_rule(void) {
    return zone;
}

static mailbox_t *mb;
static const mail_change_t change = {.who = &FS_USER, .maildir = MAILDIR, .state_file = STATE};

static void fresh(void) {
    mailbox_close(mb);
    mb = NULL;
    fs_mem_reset();
    fs_mem_set_capacity(16u << 20);
    fs_init(&fs_mem_backend);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/tmp"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/mail"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/mail/work"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/mail/work/cur"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/mail/_state"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/mail/_state/work"), FS_OK);
    // The user's area: the folder is nobody's own (FS_USER's), /var and /var/tmp are root's.
    own_paths(FS_UID_NOBODY, "/var/mail", "/var/mail/work", "/var/mail/work/cur",
              "/var/mail/_state", "/var/mail/_state/work", NULL);
    zone = "";
    tzshow_source(zone_rule);
}

// --- the folder's files --------------------------------------------------------------------------

static mail_rec_t recs[MAIL_STATE_MAX];
static unsigned nrecs;
static bool state_trash;

static void rec(uint32_t uid, unsigned state, unsigned flags) {
    recs[nrecs++] = (mail_rec_t){.uid = uid, .size = 100, .flags = (uint16_t)flags,
                                 .state = (uint8_t)state};
}

static void write_state(uint32_t uv) {
    static mail_fstate_t st = {.cap = MAIL_STATE_MAX, .r = recs};
    static uint8_t buf[MAIL_STATE_FILE_MAX];
    st.n = nrecs;
    st.uidvalidity = uv;
    st.trash = state_trash;
    size_t n = mail_fstate_write(&st, buf, sizeof(buf));
    CHECK(n > 0);
    CHECK_EQ(fs_mem_put(STATE, buf, n), FS_OK);
}

static mail_index_rec_t irecs[MAIL_STATE_MAX];
static unsigned nidx;

static void idx_add(uint32_t uid) {
    mail_index_rec_t *x = &irecs[nidx++];
    memset(x, 0, sizeof(*x));
    x->uid = uid;
    x->s.has_date = true;
    x->s.date = 86400 * (int64_t)uid;
    snprintf(x->s.from, sizeof(x->s.from), "F%u", (unsigned)uid);
    snprintf(x->s.subject, sizeof(x->s.subject), "S%ux", (unsigned)uid);
}

static void write_index_to(const char *path, uint32_t uv) {
    static uint8_t buf[MAIL_INDEX_HEADER + MAIL_INDEX_RECORD * MAIL_STATE_MAX];
    mail_index_header_write(buf, uv, nidx);
    for (unsigned i = 0; i < nidx; i++)
        mail_index_rec_write(&irecs[i], buf + MAIL_INDEX_HEADER + (size_t)i * MAIL_INDEX_RECORD);
    CHECK_EQ(fs_mem_put(path, buf, MAIL_INDEX_HEADER + (size_t)nidx * MAIL_INDEX_RECORD), FS_OK);
}

static void write_index(void) {
    write_index_to(IDX, UV);
}

static void reset_lists(void) {
    nrecs = nidx = 0;
    state_trash = false;
}

// The summaries the mailbox under test keeps: the most (a board with PSRAM) unless a test says.
static size_t keep = MAILBOX_KEEP_MAX;

static mailbox_result_t open_box(void) {
    mailbox_close(mb);
    mb = NULL;
    return mailbox_open(&mb, &FS_USER, MAILDIR, STATE, keep);
}

// Row `row` at `cols` columns, in a block of exactly the screen's bytes (the sanitizer sees an
// overrun).
static char text_buf[2048];
static const char *text(size_t row, unsigned cols) {
    size_t cap = SCREEN_ROW_BYTES_FOR((int)cols);
    char *tight = malloc(cap);
    CHECK(tight != NULL);
    mailbox_row_text(mb, row, tight, cap, cols);
    snprintf(text_buf, sizeof(text_buf), "%s", tight);
    free(tight);
    return text_buf;
}

static bool has(size_t row, const char *what) {
    return strstr(text(row, 100), what) != NULL;
}

// The columns a UTF-8 text takes: 2 for the CJK block the tests use, else 1.
static size_t columns(const char *s) {
    size_t cols = 0;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c & 0xc0) == 0x80)
            continue;
        cols += c >= 0xe3 && c <= 0xe9 ? 2 : 1;
    }
    return cols;
}

// --- the row map ---------------------------------------------------------------------------------

TEST(rows_are_the_stored_the_deleted_and_the_moved) {
    fresh();
    reset_lists();
    rec(1, MAIL_REC_STORED, IMAP_FLAG_SEEN);
    rec(2, MAIL_REC_STORED | MAIL_REC_HEADER_ONLY, 0);
    rec(3, MAIL_REC_DELETE, 0);
    rec(4, MAIL_REC_MOVE, 0);
    recs[nrecs - 1].move_to = 1;
    rec(5, 0, IMAP_FLAG_FLAGGED);                       // undeleted: its file is due
    rec(6, MAIL_REC_HEADER_ONLY | MAIL_REC_OVERSIZED, 0);   // a header given up on: not a message
    rec(7, MAIL_REC_OVERSIZED, 0);                      // its header is still to be fetched
    rec(8, MAIL_REC_STORED, IMAP_FLAG_SEEN | IMAP_FLAG_ANSWERED);
    write_state(UV);
    CHECK_EQ(open_box(), MAILBOX_OK);
    CHECK_EQ(mailbox_status(mb), MAILBOX_OK);
    CHECK_EQ(mailbox_uidvalidity(mb), UV);
    CHECK_EQ(mailbox_rows(mb), 6);
    const uint32_t want[] = {8, 5, 4, 3, 2, 1};
    for (size_t i = 0; i < 6; i++) {
        CHECK_EQ(mailbox_uid(mb, i), want[i]);
        size_t row = 99;
        CHECK(mailbox_find(mb, want[i], &row) && row == i);
    }
    CHECK_EQ(mailbox_uid(mb, 6), 0);
    size_t row = 0;
    CHECK(!mailbox_find(mb, 6, &row) && !mailbox_find(mb, 7, &row));
    CHECK(!mailbox_find(mb, 9, &row) && !mailbox_find(mb, 0, &row));
    // 8 stored, 5 due, 4 moved, 3 deleted, 2 header only, 1 stored.
    CHECK(mailbox_on_card(mb, 0) && !mailbox_on_card(mb, 1) && !mailbox_on_card(mb, 2));
    CHECK(!mailbox_on_card(mb, 3) && mailbox_on_card(mb, 4) && mailbox_on_card(mb, 5));
    CHECK(!mailbox_deleted(mb, 0) && !mailbox_deleted(mb, 2) && mailbox_deleted(mb, 3));
    CHECK(!mailbox_moved(mb, 1) && mailbox_moved(mb, 2) && !mailbox_moved(mb, 3));
    CHECK((mailbox_attr(mb, 2) & LIST_DIM) && strncmp(text(2, 100), "N  M", 4) == 0);
    CHECK_EQ(mailbox_first_unread(mb), 1);
    CHECK(!mailbox_header_only(mb, 0) && !mailbox_header_only(mb, 3) && mailbox_header_only(mb, 4));
    CHECK_EQ(mailbox_flags(mb, 0), IMAP_FLAG_SEEN | IMAP_FLAG_ANSWERED);
    CHECK_EQ(mailbox_flags(mb, 1), IMAP_FLAG_FLAGGED);
    CHECK_EQ(mailbox_flags(mb, 9), 0);
    CHECK(!mailbox_deleted(mb, 9) && !mailbox_header_only(mb, 9) && !mailbox_on_card(mb, 9));
    mailbox_close(mb);
    mb = NULL;
}

TEST(flags_have_the_pending_changes_applied) {
    fresh();
    reset_lists();
    rec(1, MAIL_REC_STORED, IMAP_FLAG_SEEN);
    rec(2, MAIL_REC_STORED, 0);
    rec(3, MAIL_REC_STORED, IMAP_FLAG_SEEN | IMAP_FLAG_FLAGGED);
    recs[0].pending = 0x0001;                           // \Seen cleared (bit 0: the flag, bit 8: on)
    recs[1].pending = 0x0101;                           // \Seen set
    recs[2].pending = 0x0004;                           // \Flagged cleared
    write_state(UV);
    CHECK_EQ(open_box(), MAILBOX_OK);
    CHECK_EQ(mailbox_flags(mb, 2), 0u);                 // uid 1: seen, then cleared
    CHECK_EQ(mailbox_flags(mb, 1), IMAP_FLAG_SEEN);     // uid 2
    CHECK_EQ(mailbox_flags(mb, 0), IMAP_FLAG_SEEN);     // uid 3
    CHECK(mailbox_attr(mb, 2) == LIST_BOLD && mailbox_attr(mb, 1) == 0);
}

TEST(the_first_unread_row_and_the_attributes) {
    fresh();
    reset_lists();
    CHECK_EQ(mailbox_open(&mb, &FS_USER, MAILDIR, STATE, keep), MAILBOX_NOT_SYNCED);
    CHECK_EQ(mailbox_first_unread(mb), 0);              // none
    mailbox_close(mb);
    mb = NULL;
    rec(1, MAIL_REC_STORED, 0);
    rec(2, MAIL_REC_STORED, IMAP_FLAG_SEEN);
    rec(3, MAIL_REC_STORED, 0);                         // unread, but deleted: skipped
    recs[2].state = MAIL_REC_DELETE;
    rec(4, MAIL_REC_STORED, IMAP_FLAG_SEEN);
    rec(5, MAIL_REC_STORED, IMAP_FLAG_SEEN);
    write_state(UV);
    CHECK_EQ(open_box(), MAILBOX_OK);
    CHECK_EQ(mailbox_first_unread(mb), 4);              // rows 5 4 3 2 1: uid 1
    CHECK(mailbox_attr(mb, 4) == LIST_BOLD);
    CHECK(mailbox_attr(mb, 2) == (LIST_BOLD | LIST_DIM));
    CHECK(mailbox_attr(mb, 0) == 0);
    recs[0].flags = IMAP_FLAG_SEEN;
    write_state(UV);
    CHECK_EQ(mailbox_reload(mb), MAILBOX_OK);
    CHECK_EQ(mailbox_first_unread(mb), 0);              // all seen (or deleted): row 0
}

TEST(a_state_that_is_missing_or_wrong_is_an_empty_list_with_its_reason) {
    fresh();
    reset_lists();
    CHECK_EQ(open_box(), MAILBOX_NOT_SYNCED);
    CHECK(mb != NULL && mailbox_rows(mb) == 0 && mailbox_status(mb) == MAILBOX_NOT_SYNCED);
    CHECK(mailbox_window(mb, 0, 10));                   // nothing to do
    rec(1, MAIL_REC_STORED, 0);
    rec(2, MAIL_REC_STORED, 0);
    write_state(UV);
    CHECK_EQ(mailbox_reload(mb), MAILBOX_OK);           // a sync made it
    CHECK_EQ(mailbox_rows(mb), 2);
    // Broken in each way the format has.
    static uint8_t good[MAIL_STATE_FILE_MAX], bad[MAIL_STATE_FILE_MAX];
    size_t n = 0;
    CHECK_EQ(fs_mem_get(STATE, good, sizeof(good), &n), FS_OK);
    CHECK_EQ(n, MAIL_STATE_HEADER + 2 * MAIL_STATE_RECORD);
    for (int variant = 0; variant < 6; variant++) {
        memcpy(bad, good, n);
        size_t len = n;
        switch (variant) {
        case 0: bad[0] = 'X'; break;                                // not a state file
        case 1: len = n - 3; break;                                 // a record cut
        case 2: len = 10; break;                                    // shorter than the header
        case 3: bad[24] = 3; break;                                 // count says 3
        case 4: memcpy(bad + 32 + 16, bad + 32, 4); break;          // UIDs not increasing
        case 5: bad[32 + 12] = 0xff; break;                         // a state no record has
        }
        CHECK_EQ(fs_mem_put(STATE, bad, len), FS_OK);
        CHECK_EQ(mailbox_reload(mb), MAILBOX_INVALID);
        CHECK(mailbox_rows(mb) == 0 && mailbox_uidvalidity(mb) == 0);
        CHECK_EQ(open_box(), MAILBOX_INVALID);
        CHECK(mb != NULL && mailbox_rows(mb) == 0);
    }
    // Another version of SOS's (state.h): told apart, whatever its size, so that the reader
    // doesn't say "sync it again".
    static const char *const other[] = {"SOSMST1\n", "SOSMST3\n"};
    for (int k = 0; k < 4; k++) {
        memcpy(bad, good, n);
        memcpy(bad, other[k / 2], 8);
        CHECK_EQ(fs_mem_put(STATE, bad, k % 2 ? n - 3 : n), FS_OK);
        CHECK_EQ(mailbox_reload(mb), MAILBOX_OTHER);
        CHECK(mailbox_rows(mb) == 0 && mailbox_uidvalidity(mb) == 0);
        CHECK_EQ(open_box(), MAILBOX_OTHER);
        CHECK(mb != NULL && mailbox_rows(mb) == 0);
    }
    CHECK_EQ(fs_mem_put(STATE, "SOSMST3", 7), FS_OK);   // shorter than the magic: a broken file
    CHECK_EQ(mailbox_reload(mb), MAILBOX_INVALID);
    // Over the largest file.
    static uint8_t huge[MAIL_STATE_FILE_MAX + 16];
    memset(huge, 0, sizeof(huge));
    CHECK_EQ(fs_mem_put(STATE, huge, sizeof(huge)), FS_OK);
    CHECK_EQ(mailbox_reload(mb), MAILBOX_INVALID);
    // A card that fails to read: not "invalid".
    CHECK_EQ(fs_mem_put(STATE, good, n), FS_OK);
    fs_mem_fail(FS_MEM_READ, 2, FS_IO);
    CHECK_EQ(mailbox_reload(mb), MAILBOX_UNREADABLE);
    CHECK_EQ(mailbox_rows(mb), 0);
    CHECK_EQ(mailbox_reload(mb), MAILBOX_OK);
    CHECK_EQ(mailbox_rows(mb), 2);
}

TEST(uid_to_row_after_rows_came_and_went) {
    fresh();
    reset_lists();
    for (uint32_t u = 10; u <= 100; u += 10)
        rec(u, MAIL_REC_STORED, 0);
    write_state(UV);
    CHECK_EQ(open_box(), MAILBOX_OK);
    size_t row = 0;
    CHECK(mailbox_find(mb, 100, &row) && row == 0);
    CHECK(mailbox_find(mb, 50, &row) && row == 5);
    CHECK(mailbox_find(mb, 10, &row) && row == 9);
    CHECK(!mailbox_find(mb, 55, &row));
    // 60 is given up on, 20 is deleted (stays), 110 and 120 arrive.
    recs[5].state = MAIL_REC_OVERSIZED;
    recs[1].state = MAIL_REC_DELETE;
    rec(110, MAIL_REC_STORED, 0);
    rec(120, MAIL_REC_STORED, 0);
    write_state(UV);
    CHECK_EQ(mailbox_reload(mb), MAILBOX_OK);
    CHECK_EQ(mailbox_rows(mb), 11);
    CHECK(mailbox_find(mb, 120, &row) && row == 0);
    CHECK(mailbox_find(mb, 100, &row) && row == 2);
    CHECK(mailbox_find(mb, 70, &row) && row == 5);
    CHECK(!mailbox_find(mb, 60, &row));
    CHECK(mailbox_find(mb, 50, &row) && row == 6);
    CHECK(mailbox_find(mb, 20, &row) && row == 9 && mailbox_deleted(mb, row));
    CHECK(mailbox_find(mb, 10, &row) && row == 10);
    for (size_t i = 0; i < mailbox_rows(mb); i++) {
        CHECK(mailbox_find(mb, mailbox_uid(mb, i), &row) && row == i);
        if (i)
            CHECK(mailbox_uid(mb, i - 1) > mailbox_uid(mb, i));
    }
}

// --- windows of summaries ------------------------------------------------------------------------

// 300 messages; the index has the ones whose UID isn't 2 mod 3, and some that aren't messages.
static void gapped_folder(void) {
    reset_lists();
    for (uint32_t u = 1; u <= 300; u++)
        rec(u, u % 50 == 0 ? MAIL_REC_DELETE : MAIL_REC_STORED, IMAP_FLAG_SEEN);
    write_state(UV);
    for (uint32_t u = 1; u <= 300; u++)
        if (u % 3 != 2)
            idx_add(u);
    for (uint32_t u = 400; u < 410; u++)
        idx_add(u);                                     // past the newest message
    write_index();
}

static void expect_window(size_t first, size_t n) {
    CHECK(mailbox_window(mb, first, n));
    for (size_t i = first; i < first + n && i < mailbox_rows(mb); i++) {
        uint32_t uid = mailbox_uid(mb, i);
        char want[16];
        snprintf(want, sizeof(want), "S%ux", (unsigned)uid);
        if (uid % 3 != 2) {
            CHECK(has(i, want));
            CHECK(!has(i, "no summary"));
        } else {
            CHECK(!has(i, want) && has(i, mailbox_deleted(mb, i) ? "(no summary)"
                                                                 : "(no summary: $ builds it)"));
        }
    }
}

TEST(windows_over_gaps_and_at_both_ends) {
    fresh();
    gapped_folder();
    CHECK_EQ(open_box(), MAILBOX_OK);
    CHECK_EQ(mailbox_rows(mb), 300);
    expect_window(0, 64);                               // the newest rows
    expect_window(236, 64);                             // the oldest
    expect_window(0, 1);
    expect_window(299, 1);
    expect_window(100, 25);
    expect_window(7, 33);
    for (size_t first = 0; first < 300; first += 37)
        expect_window(first, 64);
    expect_window(290, 64);                             // past the end: what there is
    // A screen at its tallest (SCREEN_ROWS_MAX rows, one of them the status row): every row of
    // the frame has its summary, not only the first 64.
    expect_window(0, SCREEN_ROWS_MAX - 1);
    expect_window(60, SCREEN_ROWS_MAX - 1);
    expect_window(101, SCREEN_ROWS_MAX - 1);            // down to the oldest
    expect_window(0, MAILBOX_KEEP_MAX);
    CHECK(mailbox_window(mb, 0, 1000));                 // more than it keeps: what fits
    CHECK(mailbox_row_cached(mb, 0) && mailbox_row_cached(mb, MAILBOX_KEEP_MAX - 1));
    CHECK(!mailbox_row_cached(mb, MAILBOX_KEEP_MAX));
    CHECK(mailbox_window(mb, 300, 10) && mailbox_window(mb, 5000, 64) && mailbox_window(mb, 0, 0));
}

TEST(a_row_is_cached_once_a_window_covered_it) {
    fresh();
    reset_lists();
    for (uint32_t u = 1; u <= 200; u++) {
        rec(u, MAIL_REC_STORED, 0);
        idx_add(u);
    }
    write_state(UV);
    write_index();
    CHECK_EQ(open_box(), MAILBOX_OK);
    CHECK(!mailbox_row_cached(mb, 0) && !mailbox_row_cached(mb, 199));
    CHECK(mailbox_window(mb, 0, 20));
    // The rows asked for, and the slack after them (none before the first row).
    const size_t kept = 20 + MAILBOX_WINDOW_SLACK;
    CHECK(mailbox_row_cached(mb, 0) && mailbox_row_cached(mb, 19));
    CHECK(mailbox_row_cached(mb, kept - 1));
    CHECK(!mailbox_row_cached(mb, kept) && !mailbox_row_cached(mb, 199));
    // A row no window covered doesn't say a sync would help: its record is there, unread.
    CHECK(has(kept - 1, "S") && !has(kept - 1, "summary"));
    CHECK(has(kept, "(summary not read)") && !has(kept, "no summary"));
    // A search step's rows (LIST_SCAN_ROWS) are kept as they are, with none around them.
    CHECK(mailbox_window(mb, 100, LIST_SCAN_ROWS));
    CHECK(mailbox_row_cached(mb, 100) && mailbox_row_cached(mb, 100 + LIST_SCAN_ROWS - 1));
    CHECK(!mailbox_row_cached(mb, 99) && !mailbox_row_cached(mb, 100 + LIST_SCAN_ROWS));
    CHECK(!mailbox_row_cached(mb, 200) && !mailbox_row_cached(mb, SIZE_MAX));   // not rows
    mailbox_drop_summaries(mb);
    CHECK(!mailbox_row_cached(mb, 0));
}

TEST(a_row_with_no_record_shows_a_dash_and_the_words) {
    fresh();
    gapped_folder();
    CHECK_EQ(open_box(), MAILBOX_OK);
    CHECK(mailbox_window(mb, 0, 20));
    size_t row = 0;
    CHECK(mailbox_find(mb, 299, &row));                 // 299 % 3 == 2: none
    const char *t = text(row, 100);
    CHECK(strstr(t, " - ") != NULL && strstr(t, "(no summary: $ builds it)") != NULL);
    CHECK(strncmp(t, "    ", 4) == 0);                  // seen, not marked
    CHECK(mailbox_find(mb, 300, &row) && has(row, "F300") && has(row, "S300x"));
    // Marked deleted rows carry D.
    CHECK(mailbox_find(mb, 300, &row) && strncmp(text(row, 100), "   D", 4) == 0);
    // Narrow: no date, the words still there.
    CHECK(mailbox_find(mb, 299, &row));
    CHECK(strstr(text(row, 50), "(no summary: $ builds") != NULL);
}

TEST(a_missing_index_gives_rows_with_no_summary) {
    fresh();
    reset_lists();
    for (uint32_t u = 1; u <= 20; u++)
        rec(u, MAIL_REC_STORED, 0);
    write_state(UV);
    CHECK_EQ(open_box(), MAILBOX_OK);
    CHECK(mailbox_window(mb, 0, 20));
    for (size_t i = 0; i < 20; i++)
        CHECK(has(i, "(no summary: $ builds it)"));
    // The index arrives with a sync: dropped summaries are read again.
    for (uint32_t u = 1; u <= 20; u++)
        idx_add(u);
    write_index();
    CHECK(mailbox_window(mb, 0, 20));
    CHECK(has(0, "(no summary"));                       // cached as having none
    mailbox_drop_summaries(mb);
    CHECK(mailbox_window(mb, 0, 20));
    for (size_t i = 0; i < 20; i++)
        CHECK(has(i, "S") && !has(i, "no summary"));
}

TEST(an_index_that_is_not_this_folders_is_no_index) {
    fresh();
    reset_lists();
    for (uint32_t u = 1; u <= 30; u++) {
        rec(u, MAIL_REC_STORED, 0);
        idx_add(u);
    }
    write_state(UV);
    static uint8_t good[MAIL_INDEX_HEADER + MAIL_INDEX_RECORD * 30], bad[sizeof(good)];
    write_index();
    size_t n = 0;
    CHECK_EQ(fs_mem_get(IDX, good, sizeof(good), &n), FS_OK);
    CHECK_EQ(n, sizeof(good));
    CHECK_EQ(open_box(), MAILBOX_OK);
    for (int variant = 0; variant < 7; variant++) {
        memcpy(bad, good, n);
        size_t len = n;
        switch (variant) {
        case 0: bad[0] = 'X'; break;                                    // another magic
        case 1: write_index_to(IDX, UV + 1); break;                     // another UIDVALIDITY
        case 2: len = n - 1; break;                                     // a size that doesn't match
        case 3: len = 10; break;                                        // shorter than a header
        case 4: len = MAIL_INDEX_HEADER; break;                         // says 30, holds none
        case 5:                                                         // UIDs not increasing
            memcpy(bad + MAIL_INDEX_HEADER + 10 * MAIL_INDEX_RECORD,
                   bad + MAIL_INDEX_HEADER + 20 * MAIL_INDEX_RECORD, 4);
            break;
        case 6: bad[MAIL_INDEX_HEADER + 15 * MAIL_INDEX_RECORD + 4 + 8 + 1] = 1; break;  // flags
        }
        if (variant != 1)
            CHECK_EQ(fs_mem_put(IDX, bad, len), FS_OK);
        mailbox_drop_summaries(mb);
        CHECK(mailbox_window(mb, 0, 30));
        unsigned with = 0;
        for (size_t i = 0; i < 30; i++)
            with += !has(i, "no summary");
        if (variant == 6)
            CHECK_EQ(with, 29);                         // one record that doesn't parse: its row only
        else
            CHECK_EQ(with, 0);
    }
    // The original again.
    CHECK_EQ(fs_mem_put(IDX, good, n), FS_OK);
    mailbox_drop_summaries(mb);
    CHECK(mailbox_window(mb, 0, 30));
    for (size_t i = 0; i < 30; i++)
        CHECK(!has(i, "no summary"));
}

// A .idx.new as a sync writes it: the header with a count of 0, then the records in the order of
// irecs[]; `cut` bytes of the last one are left off.
static void write_new_index(uint32_t uv, size_t cut) {
    static uint8_t buf[MAIL_INDEX_HEADER + MAIL_INDEX_RECORD * MAIL_STATE_MAX];
    mail_index_header_write(buf, uv, 0);
    for (unsigned i = 0; i < nidx; i++)
        mail_index_rec_write(&irecs[i], buf + MAIL_INDEX_HEADER + (size_t)i * MAIL_INDEX_RECORD);
    CHECK_EQ(fs_mem_put(IDXNEW, buf, MAIL_INDEX_HEADER + (size_t)nidx * MAIL_INDEX_RECORD - cut),
             FS_OK);
}

TEST(a_stopped_syncs_new_index_is_read_after_the_index) {
    fresh();
    reset_lists();
    for (uint32_t u = 1; u <= 10; u++)
        rec(u, MAIL_REC_STORED, 0);
    write_state(UV);
    for (uint32_t u = 1; u <= 6; u++)
        idx_add(u);
    write_index();
    // The sync that stopped: 10, 9, 8, 7 (newest first), 6 again with another subject (a UID in
    // both files), and 5, its record cut short.
    nidx = 0;
    for (uint32_t u = 10; u >= 5; u--)
        idx_add(u);
    snprintf(irecs[4].s.subject, sizeof(irecs[4].s.subject), "newer six");
    write_new_index(UV, MAIL_INDEX_RECORD / 2);
    CHECK_EQ(open_box(), MAILBOX_OK);
    CHECK(mailbox_window(mb, 0, 10));
    CHECK(has(0, "S10x") && has(1, "S9x") && has(2, "S8x") && has(3, "S7x"));   // only in .idx.new
    CHECK(has(4, "S6x") && !has(4, "newer six"));       // in both: the .idx first
    CHECK(has(5, "S5x"));                               // the .idx's; the cut copy isn't read
    CHECK(has(9, "S1x"));
    fs_stat_t fi;
    CHECK(fs_stat(&FS_SYSTEM, IDXNEW, &fi) == FS_OK);   // left as it was
    // The first sync of a folder stopped: no .idx. Its .idx.new's records are all there is.
    CHECK_EQ(fs_remove(&FS_SYSTEM, IDX), FS_OK);
    mailbox_drop_summaries(mb);
    CHECK(mailbox_window(mb, 0, 10));
    CHECK(has(0, "S10x") && has(3, "S7x") && has(4, "newer six"));
    CHECK(has(5, "(no summary"));                       // only a cut record
    CHECK(has(9, "(no summary"));
    // The records in another order, a UID twice: the later record's.
    nidx = 0;
    idx_add(7);
    idx_add(8);
    idx_add(7);
    snprintf(irecs[2].s.subject, sizeof(irecs[2].s.subject), "later seven");
    write_new_index(UV, 0);
    mailbox_drop_summaries(mb);
    CHECK(mailbox_window(mb, 0, 10));
    CHECK(has(3, "later seven") && has(2, "S8x") && has(0, "(no summary"));
    // Another folder's .idx.new, a file with no header, an empty one, a record that doesn't parse:
    // no summaries from them, or only from the records that do.
    write_new_index(UV + 1, 0);
    mailbox_drop_summaries(mb);
    CHECK(mailbox_window(mb, 0, 10));
    CHECK(has(2, "(no summary") && has(3, "(no summary"));
    CHECK_EQ(fs_mem_put(IDXNEW, "garbage", 7), FS_OK);
    mailbox_drop_summaries(mb);
    CHECK(mailbox_window(mb, 0, 10));
    CHECK(has(2, "(no summary"));
    CHECK_EQ(fs_mem_put(IDXNEW, "", 0), FS_OK);
    mailbox_drop_summaries(mb);
    CHECK(mailbox_window(mb, 0, 10));
    CHECK(has(2, "(no summary"));
    nidx = 0;
    idx_add(8);
    idx_add(9);
    idx_add(10);
    write_new_index(UV, 0);
    static uint8_t file[MAIL_INDEX_HEADER + 3 * MAIL_INDEX_RECORD];
    size_t n = 0;
    CHECK_EQ(fs_mem_get(IDXNEW, file, sizeof(file), &n), FS_OK);
    file[MAIL_INDEX_HEADER + MAIL_INDEX_RECORD + 12] = 0xff;           // the middle one's flags
    CHECK_EQ(fs_mem_put(IDXNEW, file, n), FS_OK);
    mailbox_drop_summaries(mb);
    CHECK(mailbox_window(mb, 0, 10));
    CHECK(has(0, "S10x") && has(2, "S8x") && has(1, "(no summary"));
}

TEST(the_new_index_is_read_once_until_summaries_are_dropped) {
    fresh();
    reset_lists();
    for (uint32_t u = 1; u <= 100; u++)
        rec(u, MAIL_REC_STORED, 0);
    write_state(UV);
    for (uint32_t u = 100; u >= 1; u--)
        idx_add(u);
    write_new_index(UV, 0);
    CHECK_EQ(open_box(), MAILBOX_OK);
    CHECK(mailbox_window(mb, 0, 20));
    CHECK(has(0, "S100x") && has(19, "S81x"));
    unsigned before = fs_mem_calls(FS_MEM_READ);
    CHECK(mailbox_window(mb, 80, 20));                  // the map is there: the records only
    CHECK(has(80, "S20x") && has(99, "S1x"));
    CHECK(fs_mem_calls(FS_MEM_READ) - before <= 20 + MAILBOX_WINDOW_SLACK);     // one a row kept
}

TEST(two_thousand_records_cost_a_few_reads_a_window) {
    fresh();
    reset_lists();
    for (uint32_t u = 1; u <= MAIL_STATE_MAX; u++) {
        rec(u, MAIL_REC_STORED, IMAP_FLAG_SEEN);
        idx_add(u);
    }
    write_state(UV);
    write_index();
    CHECK_EQ(open_box(), MAILBOX_OK);
    CHECK_EQ(mailbox_rows(mb), MAIL_STATE_MAX);
    const size_t firsts[] = {0, 1000, 1936, 1999, 517, 1200};
    const size_t counts[] = {64, 40, 64, 1, 64, SCREEN_ROWS_MAX - 1};
    for (unsigned k = 0; k < 6; k++) {
        unsigned before = fs_mem_calls(FS_MEM_READ);
        CHECK(mailbox_window(mb, firsts[k], counts[k]));
        unsigned reads = fs_mem_calls(FS_MEM_READ) - before;
        // The header, the search (11 reads), a 4 KB piece for every 23 rows kept (the rows asked
        // for and the slack, and one more where they straddle a piece): 3 or 4 for a search
        // step's 64 as before, 12 or 13 for a screen at its tallest and the rows around it. None
        // for the one row the window before already held.
        size_t kept = counts[k] == LIST_SCAN_ROWS ? counts[k] : counts[k] + MAILBOX_WINDOW_SLACK;
        if (kept > MAILBOX_KEEP_MAX)
            kept = MAILBOX_KEEP_MAX;
        unsigned pieces = (unsigned)(kept / 23 + 2);
        CHECK(k == 3 ? reads == 0 : reads >= 2 && reads <= 1 + 11 + pieces);
        for (size_t i = firsts[k]; i < firsts[k] + counts[k]; i++) {
            char want[16];
            snprintf(want, sizeof(want), "S%ux", (unsigned)mailbox_uid(mb, i));
            CHECK(has(i, want));
        }
        // The same window again, and one row down: from the cache, no read.
        before = fs_mem_calls(FS_MEM_READ);
        CHECK(mailbox_window(mb, firsts[k], counts[k]));
        // (Where there is slack for a row: a search step has none.)
        if (firsts[k] + 1 + counts[k] <= MAIL_STATE_MAX && kept >= counts[k] + 2)
            CHECK(mailbox_window(mb, firsts[k] + 1, counts[k]));
        CHECK_EQ(fs_mem_calls(FS_MEM_READ), before);
    }
    CHECK_EQ(fs_mem_calls(FS_MEM_OPEN), fs_mem_calls(FS_MEM_CLOSE));
    // The state was read in 4 KB pieces: 8 reads and a header, not a record at a time.
    CHECK(fs_mem_calls(FS_MEM_READ) < 100);
}

// A mailbox that keeps the fewest summaries, as the reader's on a board without PSRAM: 64 rows
// in all, as before the tall screens (#1404). Its caller holds its screen to those rows; a
// window that asks for more is cut to them, and the rows past them say they were not read.
TEST(a_mailbox_that_keeps_the_fewest_has_64_rows_and_says_so_past_them) {
    fresh();
    reset_lists();
    for (uint32_t u = 1; u <= 200; u++) {
        rec(u, MAIL_REC_STORED, 0);
        idx_add(u);
    }
    write_state(UV);
    write_index();
    keep = MAILBOX_KEEP_MIN;
    CHECK_EQ(open_box(), MAILBOX_OK);
    CHECK(mailbox_window(mb, 0, 20));                   // 20 rows and the 44 there is room for
    CHECK(mailbox_row_cached(mb, 63) && !mailbox_row_cached(mb, 64));
    CHECK(mailbox_window(mb, 100, 23));                 // a 24-row screen: 41 rows around its 23
    CHECK(mailbox_row_cached(mb, 79) && mailbox_row_cached(mb, 142));
    CHECK(!mailbox_row_cached(mb, 78) && !mailbox_row_cached(mb, 143));
    unsigned before = fs_mem_calls(FS_MEM_READ);
    CHECK(mailbox_window(mb, 0, MAILBOX_KEEP_MIN));     // the list of a 65-row screen: all of it
    CHECK(fs_mem_calls(FS_MEM_READ) - before <= 1 + 8 + 4);     // as a window always cost
    for (size_t i = 0; i < MAILBOX_KEEP_MIN; i++)
        CHECK(has(i, "S") && !has(i, "summary"));
    CHECK(mailbox_window(mb, 0, SCREEN_ROWS_MAX - 1));  // a taller one: cut to what it keeps
    CHECK(has(63, "S137x") && !has(63, "summary"));
    CHECK(has(64, "(summary not read)") && has(198, "(summary not read)"));
    keep = MAILBOX_KEEP_MAX;
}

// A stopped sync's .idx.new alone, and a screen at its tallest: a record read for each row.
TEST(a_tall_window_reads_a_stopped_syncs_index_too) {
    fresh();
    reset_lists();
    for (uint32_t u = 1; u <= 300; u++)
        rec(u, MAIL_REC_STORED, 0);
    write_state(UV);
    for (uint32_t u = 300; u >= 1; u--)
        idx_add(u);
    write_new_index(UV, 0);
    CHECK_EQ(open_box(), MAILBOX_OK);
    const size_t first = 50, n = SCREEN_ROWS_MAX - 1;
    unsigned before = fs_mem_calls(FS_MEM_READ);
    CHECK(mailbox_window(mb, first, n));
    // The file's header and its 300 records for the map (14 pieces), then a record a row kept.
    CHECK(fs_mem_calls(FS_MEM_READ) - before <= 1 + 14 + MAILBOX_KEEP_MAX);
    for (size_t i = first; i < first + n; i++) {
        char want[16];
        snprintf(want, sizeof(want), "S%ux", (unsigned)mailbox_uid(mb, i));
        CHECK(has(i, want) && !has(i, "summary"));
    }
}

TEST(the_cache_follows_uids_not_rows) {
    fresh();
    reset_lists();
    for (uint32_t u = 1; u <= 100; u++) {
        rec(u, MAIL_REC_STORED, 0);
        if (u != 100)
            idx_add(u);
    }
    write_state(UV);
    write_index();
    CHECK_EQ(open_box(), MAILBOX_OK);
    CHECK(mailbox_window(mb, 0, 30));
    CHECK(has(1, "S99x") && has(0, "(no summary"));
    // Two arrive above: every row's index moves by two.
    rec(101, MAIL_REC_STORED, 0);
    rec(102, MAIL_REC_STORED, 0);
    write_state(UV);
    CHECK_EQ(mailbox_reload(mb), MAILBOX_OK);
    unsigned before = fs_mem_calls(FS_MEM_READ);
    CHECK(mailbox_window(mb, 2, 20));                   // the rows it had, now two further down
    CHECK_EQ(fs_mem_calls(FS_MEM_READ), before);
    CHECK(has(3, "S99x") && has(2, "(no summary") && has(4, "S98x"));
    CHECK(mailbox_window(mb, 0, 20));                   // the new rows need a read
    CHECK(has(0, "(no summary") && has(1, "(no summary") && has(3, "S99x"));
    // A folder that was reset: the old summaries are not these messages'.
    for (unsigned i = 0; i < nrecs; i++)
        recs[i].flags = IMAP_FLAG_SEEN;
    write_state(UV + 1);
    CHECK_EQ(mailbox_reload(mb), MAILBOX_OK);
    CHECK_EQ(mailbox_uidvalidity(mb), UV + 1);
    CHECK(mailbox_window(mb, 0, 20));
    CHECK(has(5, "(no summary"));                       // the index is of the old UIDVALIDITY
}

TEST(a_card_that_fails_in_a_window_says_so) {
    fresh();
    gapped_folder();
    nidx = 0;
    idx_add(400);
    write_new_index(UV, 0);                             // so every window opens both files
    CHECK_EQ(open_box(), MAILBOX_OK);
    unsigned opens = fs_mem_calls(FS_MEM_OPEN), closes = fs_mem_calls(FS_MEM_CLOSE);
    // The 1st read of a window is the .idx's header: a card error is not "not our index".
    fs_mem_fail(FS_MEM_READ, 1, FS_IO);
    CHECK(!mailbox_window(mb, 0, 64));
    // No cache: no summaries, no crash, and not the words for a message the index lacks.
    CHECK(has(0, "(summary not read)") && !has(0, "no summary"));
    CHECK(mailbox_window(mb, 0, 64));                   // and the next try reads again
    CHECK(has(0, "S300x"));
    mailbox_drop_summaries(mb);
    unsigned reads = fs_mem_calls(FS_MEM_READ);
    CHECK(mailbox_window(mb, 0, 64));
    reads = fs_mem_calls(FS_MEM_READ) - reads;
    CHECK(reads > 6);
    for (unsigned nth = 2; nth <= reads; nth += 3) {    // the search, a piece, the .idx.new
        mailbox_drop_summaries(mb);
        fs_mem_fail(FS_MEM_READ, nth, FS_IO);
        CHECK(!mailbox_window(mb, 0, 64));
        fs_mem_fail(FS_MEM_READ, 0, FS_OK);
        CHECK(mailbox_window(mb, 0, 64) && has(0, "S300x"));
    }
    mailbox_drop_summaries(mb);
    fs_mem_fail(FS_MEM_OPEN, 1, FS_IO);                 // a card that can't open the .idx
    CHECK(!mailbox_window(mb, 0, 64));
    CHECK_EQ(fs_mem_calls(FS_MEM_OPEN) - opens, fs_mem_calls(FS_MEM_CLOSE) - closes + 1);
    // Every file that was opened was closed: the failed open is the one without a close.
    fs_mem_fail(FS_MEM_OPEN, 2, FS_IO);                 // or the .idx.new
    CHECK(!mailbox_window(mb, 0, 64));
    CHECK_EQ(fs_mem_calls(FS_MEM_OPEN) - opens, fs_mem_calls(FS_MEM_CLOSE) - closes + 2);
}

TEST(a_state_the_card_cant_open_or_read_is_unreadable_and_closed) {
    fresh();
    reset_lists();
    rec(1, MAIL_REC_STORED, 0);
    write_state(UV);
    CHECK_EQ(open_box(), MAILBOX_OK);
    unsigned opens = fs_mem_calls(FS_MEM_OPEN), closes = fs_mem_calls(FS_MEM_CLOSE);
    fs_mem_fail(FS_MEM_OPEN, 1, FS_IO);
    CHECK_EQ(mailbox_reload(mb), MAILBOX_UNREADABLE);
    CHECK_EQ(mailbox_rows(mb), 0);
    fs_mem_fail(FS_MEM_READ, 1, FS_IO);                 // the header
    CHECK_EQ(mailbox_reload(mb), MAILBOX_UNREADABLE);
    CHECK_EQ(mailbox_reload(mb), MAILBOX_OK);
    CHECK_EQ(mailbox_rows(mb), 1);
    CHECK_EQ(fs_mem_calls(FS_MEM_OPEN) - opens, fs_mem_calls(FS_MEM_CLOSE) - closes + 1);
}

TEST(a_state_with_no_records_is_a_valid_empty_list) {
    fresh();
    reset_lists();
    write_state(UV);
    CHECK_EQ(open_box(), MAILBOX_OK);
    CHECK(mailbox_rows(mb) == 0 && mailbox_uidvalidity(mb) == UV);
    CHECK(mailbox_window(mb, 0, 10) && mailbox_first_unread(mb) == 0);
    size_t row = 0;
    CHECK(!mailbox_find(mb, 1, &row) && mailbox_uid(mb, 0) == 0);
    char p[160];
    CHECK(!mailbox_msg_path(mb, 1, p, sizeof(p)));
    // The Trash flag goes with the state it came from.
    state_trash = true;
    write_state(UV);
    CHECK_EQ(mailbox_reload(mb), MAILBOX_OK);
    CHECK(mailbox_is_trash(mb));
    CHECK_EQ(fs_mem_put(STATE, "not a state, but 32 bytes long....", 34), FS_OK);
    CHECK_EQ(mailbox_reload(mb), MAILBOX_INVALID);
    CHECK(!mailbox_is_trash(mb));
}

TEST(an_index_with_more_records_than_a_folder_keeps_is_no_index) {
    fresh();
    reset_lists();
    for (uint32_t u = 1; u <= 20; u++)
        rec(u, MAIL_REC_STORED, 0);
    write_state(UV);
    static uint8_t buf[MAIL_INDEX_HEADER + MAIL_INDEX_RECORD * (MAIL_STATE_MAX + 1)];
    memset(buf, 0, sizeof(buf));
    mail_index_header_write(buf, UV, MAIL_STATE_MAX + 1);
    for (uint32_t u = 1; u <= MAIL_STATE_MAX + 1; u++) {
        nidx = 0;
        idx_add(u <= 20 ? u : u + 1000);
        mail_index_rec_write(&irecs[0], buf + MAIL_INDEX_HEADER + (size_t)(u - 1) * MAIL_INDEX_RECORD);
    }
    CHECK_EQ(fs_mem_put(IDX, buf, sizeof(buf)), FS_OK);        // the size matches its count
    CHECK_EQ(open_box(), MAILBOX_OK);
    CHECK(mailbox_window(mb, 0, 20));
    for (size_t i = 0; i < 20; i++)
        CHECK(has(i, "(no summary"));
    // The same with a count the file's size does match, and one record fewer: used.
    mail_index_header_write(buf, UV, MAIL_STATE_MAX);
    CHECK_EQ(fs_mem_put(IDX, buf, MAIL_INDEX_HEADER + (size_t)MAIL_STATE_MAX * MAIL_INDEX_RECORD),
             FS_OK);
    mailbox_drop_summaries(mb);
    CHECK(mailbox_window(mb, 0, 20));
    CHECK(has(0, "S20x") && has(19, "S1x"));
}

TEST(a_new_index_with_a_count_is_not_read) {
    fresh();
    reset_lists();
    for (uint32_t u = 1; u <= 5; u++) {
        rec(u, MAIL_REC_STORED, 0);
        idx_add(u);
    }
    write_state(UV);
    write_new_index(UV, 0);
    CHECK_EQ(open_box(), MAILBOX_OK);
    CHECK(mailbox_window(mb, 0, 5) && has(0, "S5x"));       // a count of 0: read
    static uint8_t file[MAIL_INDEX_HEADER + 5 * MAIL_INDEX_RECORD];
    size_t n = 0;
    CHECK_EQ(fs_mem_get(IDXNEW, file, sizeof(file), &n), FS_OK);
    mail_index_header_write(file, UV, 5);                   // the sync discards such a file
    CHECK_EQ(fs_mem_put(IDXNEW, file, n), FS_OK);
    mailbox_drop_summaries(mb);
    CHECK(mailbox_window(mb, 0, 5));
    for (size_t i = 0; i < 5; i++)
        CHECK(has(i, "(no summary"));
}

// --- changes made through change.c ---------------------------------------------------------------

static void put_message_file(uint32_t uid, unsigned flags) {
    char p[160];
    CHECK(mail_maildir_path(MAILDIR, uid, UV, flags, p, sizeof(p)));
    CHECK_EQ(fs_mem_put(p, "x", 1), FS_OK);
}

TEST(a_reload_shows_what_mail_change_did) {
    fresh();
    reset_lists();
    for (uint32_t u = 1; u <= 6; u++) {
        rec(u, MAIL_REC_STORED, 0);
        put_message_file(u, 0);
        idx_add(u);
    }
    write_state(UV);
    write_index();
    CHECK_EQ(open_box(), MAILBOX_OK);
    CHECK(mailbox_window(mb, 0, 6));
    CHECK_EQ(mailbox_first_unread(mb), 0);
    CHECK(mail_change_flag(&change, 6, IMAP_FLAG_SEEN, true) == NULL);
    CHECK(mail_change_flag(&change, 4, IMAP_FLAG_FLAGGED, true) == NULL);
    CHECK_EQ(mailbox_flags(mb, 0), 0u);                 // not reloaded: as it was
    CHECK_EQ(mailbox_reload(mb), MAILBOX_OK);
    CHECK_EQ(mailbox_flags(mb, 0), IMAP_FLAG_SEEN);
    CHECK_EQ(mailbox_flags(mb, 2), IMAP_FLAG_FLAGGED);
    CHECK_EQ(mailbox_first_unread(mb), 1);
    CHECK(strncmp(text(0, 100), "    ", 4) == 0 && strncmp(text(2, 100), "NF  ", 4) == 0);
    // A delete: the row stays, dim, its file gone, its summary kept.
    CHECK(mail_change_delete(&change, 5) == NULL);
    CHECK_EQ(mailbox_reload(mb), MAILBOX_OK);
    CHECK_EQ(mailbox_rows(mb), 6);
    CHECK(mailbox_deleted(mb, 1) && !mailbox_on_card(mb, 1) && (mailbox_attr(mb, 1) & LIST_DIM));
    CHECK(strncmp(text(1, 100), "N  D", 4) == 0 && has(1, "S5x"));
    char p[160];
    CHECK(mailbox_msg_path(mb, 5, p, sizeof(p)));
    fs_stat_t fi;
    CHECK(fs_stat(&FS_SYSTEM, p, &fi) == FS_NOENT);     // the path of a file that isn't there
    // A move: the row stays, dim, until a sync has sent it.
    CHECK(mail_change_move(&change, 3, 0) == NULL);
    CHECK_EQ(mailbox_reload(mb), MAILBOX_OK);
    CHECK_EQ(mailbox_rows(mb), 6);
    size_t row = 0;
    CHECK(mailbox_find(mb, 3, &row) && row == 3 && mailbox_moved(mb, 3) && !mailbox_on_card(mb, 3));
    // An undelete: the row is normal again, not on the card, its summary still there.
    CHECK(mail_change_undelete(&change, 5) == NULL);
    CHECK_EQ(mailbox_reload(mb), MAILBOX_OK);
    CHECK_EQ(mailbox_rows(mb), 6);
    CHECK(mailbox_find(mb, 5, &row) && row == 1);
    CHECK(!mailbox_deleted(mb, 1) && !mailbox_on_card(mb, 1) && mailbox_attr(mb, 1) == LIST_BOLD);
    CHECK(strncmp(text(1, 100), "N   ", 4) == 0 && has(1, "S5x"));
    CHECK(mailbox_window(mb, 0, 5));
}

// --- paths ---------------------------------------------------------------------------------------

TEST(a_message_path_is_its_files) {
    fresh();
    reset_lists();
    rec(4, MAIL_REC_STORED, IMAP_FLAG_SEEN | IMAP_FLAG_FLAGGED);
    rec(9, MAIL_REC_DELETE, 0);
    rec(12, MAIL_REC_STORED, 0);
    write_state(UV);
    CHECK_EQ(open_box(), MAILBOX_OK);
    char p[160], want[160];
    CHECK(mailbox_msg_path(mb, 4, p, sizeof(p)));       // no file: the name its record gives
    CHECK(mail_maildir_path(MAILDIR, 4, UV, IMAP_FLAG_SEEN | IMAP_FLAG_FLAGGED, want, sizeof(want)));
    CHECK(!strcmp(p, want));
    put_message_file(4, IMAP_FLAG_SEEN);                // a rename left undone: where the file is
    CHECK(mailbox_msg_path(mb, 4, p, sizeof(p)));
    CHECK(mail_maildir_path(MAILDIR, 4, UV, IMAP_FLAG_SEEN, want, sizeof(want)));
    CHECK(!strcmp(p, want));
    put_message_file(4, IMAP_FLAG_SEEN | IMAP_FLAG_FLAGGED);    // both: its record's
    CHECK(mailbox_msg_path(mb, 4, p, sizeof(p)));
    CHECK(mail_maildir_path(MAILDIR, 4, UV, IMAP_FLAG_SEEN | IMAP_FLAG_FLAGGED, want, sizeof(want)));
    CHECK(!strcmp(p, want));
    CHECK(!strcmp(mailbox_maildir(mb), MAILDIR) && !strcmp(mailbox_state_file(mb), STATE));
    CHECK(mailbox_msg_path(mb, 9, p, sizeof(p)));       // a marked one's too
    CHECK(mailbox_msg_path(mb, 12, p, sizeof(p)));
    CHECK(strstr(p, "/cur/12.77.sos:2,") != NULL);
    CHECK(!mailbox_msg_path(mb, 5, p, sizeof(p)) && !mailbox_msg_path(mb, 0, p, sizeof(p)));
    CHECK(!mailbox_msg_path(mb, 12, p, 20));            // doesn't fit
    CHECK(mail_maildir_path(MAILDIR, 12, UV, 0, p, sizeof(p)) && strstr(p, ":2,") != NULL);
}

// --- the layout ----------------------------------------------------------------------------------

TEST(the_layout_at_20_to_200_columns) {
    for (unsigned cols = 20; cols <= 200; cols++) {
        mailbox_layout_t l = mailbox_row_layout(cols);
        unsigned used = MAILBOX_FLAGS_W + 1 + (l.date ? l.date + 1 : 0) + l.sender + 1;
        CHECK_EQ(used + l.subject, cols);
        CHECK_EQ(l.date, cols >= MAILBOX_DATE_FROM ? MAILBOX_DATE_W : 0);
        CHECK(l.sender >= MAILBOX_SENDER_MIN && l.sender <= MAILBOX_SENDER_MAX);
        if (cols >= 35)
            CHECK(l.subject >= MAILBOX_SUBJECT_MIN);
        if (cols >= 49)
            CHECK_EQ(l.sender, MAILBOX_SENDER_MAX);
        if (cols <= 35)
            CHECK_EQ(l.sender, MAILBOX_SENDER_MIN);
        CHECK(l.subject >= 8);
        if (cols > 20) {                                // the subject never shrinks with width,
            mailbox_layout_t p = mailbox_row_layout(cols - 1);   // but when the date comes in
            CHECK(l.subject >= p.subject || cols == MAILBOX_DATE_FROM);
            CHECK(l.sender >= p.sender);
        }
    }
    // The figures the header states.
    mailbox_layout_t l = mailbox_row_layout(200);
    CHECK(l.date == 12 && l.sender == 20 && l.subject == 161);
    l = mailbox_row_layout(64);
    CHECK(l.date == 12 && l.sender == 20 && l.subject == 25);
    l = mailbox_row_layout(63);
    CHECK(l.date == 0 && l.sender == 20 && l.subject == 37);
    l = mailbox_row_layout(49);
    CHECK(l.date == 0 && l.sender == 20 && l.subject == 23);
    l = mailbox_row_layout(48);
    CHECK(l.date == 0 && l.sender == 19 && l.subject == 23);
    l = mailbox_row_layout(35);
    CHECK(l.date == 0 && l.sender == 6 && l.subject == 23);
    l = mailbox_row_layout(34);
    CHECK(l.date == 0 && l.sender == 6 && l.subject == 22);
    l = mailbox_row_layout(20);
    CHECK(l.date == 0 && l.sender == 6 && l.subject == 8);
    l = mailbox_row_layout(12);
    CHECK(l.subject == 0);
    l = mailbox_row_layout(0);
    CHECK(l.subject == 0);
}

static void put_wide_folder(void) {
    reset_lists();
    // 1: ASCII; 2: a wide sender and subject; 3: a long ASCII one; 4: no date at all.
    for (uint32_t u = 1; u <= 4; u++)
        rec(u, MAIL_REC_STORED, u == 2 ? IMAP_FLAG_SEEN : 0);
    recs[2].pending = 0x0404;
    idx_add(1);
    idx_add(2);
    snprintf(irecs[1].s.from, sizeof(irecs[1].s.from), "%s",
             "\xe5\xbc\xa0\xe4\xb8\x89\xe6\x9d\x8e\xe5\x9b\x9b\xe7\x8e\x8b\xe4\xba\x94\xe8\xb5\xb5"
             "\xe5\x85\xad\xe5\xad\x99\xe4\xbb\x96\xe5\xa5\xb9\xe5\xae\x83\xe4\xbb\xac");
    snprintf(irecs[1].s.subject, sizeof(irecs[1].s.subject), "%s",
             "\xe3\x80\x8c\xe4\xbc\x9a\xe8\xad\xb0\xe3\x81\xae\xe3\x81\x8a\xe7\x9f\xa5\xe3\x82\x89"
             "\xe3\x81\x9b\xe3\x80\x8d \xe6\x98\x8e\xe6\x97\xa5\xe3\x81\xae\xe5\x8d\x88\xe5\xbe\x8c"
             " review: the quarterly plan");
    idx_add(3);
    snprintf(irecs[2].s.from, sizeof(irecs[2].s.from), "%s", "A Sender With A Very Long Name Indeed");
    snprintf(irecs[2].s.subject, sizeof(irecs[2].s.subject), "%s",
             "A long subject that goes on well past any width the tests use, and then some more");
    idx_add(4);
    irecs[3].s.has_date = false;
    irecs[3].s.date = 0;
    write_state(UV);
    write_index();
}

TEST(rows_fill_their_width_for_wide_and_plain_text) {
    fresh();
    zone = "";
    put_wide_folder();
    CHECK_EQ(open_box(), MAILBOX_OK);
    CHECK(mailbox_window(mb, 0, 4));
    for (unsigned cols = 20; cols <= 200; cols++)
        for (size_t row = 0; row < 4; row++) {
            const char *t = text(row, cols);
            CHECK_EQ(columns(t), cols);
            CHECK(strchr(t, '\n') == NULL && strchr(t, '\t') == NULL);
            mailbox_layout_t l = mailbox_row_layout(cols);
            // The flags, then (from 64 columns) a date in a column of its own.
            CHECK(t[4] == ' ');
            if (l.date)
                CHECK(t[5 + 12] == ' ');
        }
    // Rows 3..0 are uids 1..4 reversed: uid 4 first.
    CHECK(strncmp(text(0, 100) + 5, "-           ", 12) == 0);             // no date: "-"
    const char *t = text(2, 100);                                       // uid 2
    CHECK(t[0] == ' ' && t[1] == ' ' && t[2] == ' ');                   // seen, nothing else
    CHECK(strncmp(t + 5, "Jan  3 00:00", 12) == 0);                     // 2 days after the epoch
    CHECK(strstr(t, "\xe5\xbc\xa0") != NULL);                           // the wide sender, cut
    // The sender's 20 columns are 10 wide characters: the 11th is cut.
    CHECK(strstr(t, "\xe4\xbb\x96") != NULL && strstr(t, "\xe5\xa5\xb9") == NULL);
    // Narrow: no date.
    t = text(2, 40);
    CHECK(strstr(t, "Jan") == NULL);
}

TEST(the_date_is_in_the_saved_zone) {
    fresh();
    reset_lists();
    rec(1, MAIL_REC_STORED, 0);
    idx_add(1);
    irecs[0].s.date = 1798761600 + 3600 * 5 + 60 * 7;       // 2027-01-01 05:07 UTC
    write_state(UV);
    write_index();
    zone = "";
    CHECK_EQ(open_box(), MAILBOX_OK);
    CHECK(mailbox_window(mb, 0, 1));
    CHECK(strstr(text(0, 80), "Dec 31 21:07") == NULL);
    CHECK(strstr(text(0, 80), "Jan  1 05:07") != NULL);
    zone = "PST8PDT,M3.2.0,M11.1.0";                          // the zone changes: read at a reload
    CHECK_EQ(mailbox_reload(mb), MAILBOX_OK);
    CHECK(strstr(text(0, 80), "Dec 31 21:07") != NULL);
    zone = "CET-1CEST,M3.5.0,M10.5.0/3";
    CHECK_EQ(mailbox_reload(mb), MAILBOX_OK);
    CHECK(strstr(text(0, 80), "Jan  1 06:07") != NULL);
    zone = "";
}

// --- tags ----------------------------------------------------------------------------------------

TEST(tags_are_kept_in_order_up_to_the_most_and_trimmed_to_the_rows) {
    fresh();
    reset_lists();
    for (uint32_t u = 1; u <= 5; u++)
        rec(u, MAIL_REC_STORED, 0);
    write_state(UV);
    CHECK_EQ(open_box(), MAILBOX_OK);
    size_t before = heap_tag_used(HEAP_MAIL);
    const uint32_t *uids;
    CHECK(!mailbox_tagged(mb, 1) && mailbox_tags(mb, NULL) == 0);
    CHECK(mailbox_tag(mb, 3, false));                       // off already
    for (uint32_t i = 0; i < MAIL_STATE_MAX; i++)           // 1..2000, in a scattered order
        CHECK(mailbox_tag(mb, i * 7 % MAIL_STATE_MAX + 1, true));
    CHECK_EQ(mailbox_tags(mb, &uids), MAIL_STATE_MAX);
    for (uint32_t i = 0; i < MAIL_STATE_MAX; i++)
        CHECK_EQ(uids[i], i + 1);
    CHECK(!mailbox_tag(mb, MAIL_STATE_MAX + 1, true));      // no more
    CHECK(mailbox_tag(mb, 7, true));                        // on already
    CHECK(mailbox_tag(mb, 4, false) && !mailbox_tagged(mb, 4) && mailbox_tagged(mb, 5));
    CHECK(mailbox_tag(mb, MAIL_STATE_MAX, false) && mailbox_tag(mb, 1, false));
    CHECK_EQ(mailbox_tags(mb, NULL), MAIL_STATE_MAX - 3);
    CHECK_EQ(mailbox_reload(mb), MAILBOX_OK);
    CHECK_EQ(mailbox_tags(mb, NULL), MAIL_STATE_MAX - 3);   // a reload keeps them
    mailbox_tags_trim(mb);
    CHECK_EQ(mailbox_tags(mb, &uids), 3u);
    CHECK(uids[0] == 2 && uids[1] == 3 && uids[2] == 5);
    mailbox_tags_clear(mb);
    CHECK_EQ(heap_tag_used(HEAP_MAIL), before);
    CHECK(mailbox_tag(mb, 2, true));
    write_state(UV + 1);                                    // a reset: other messages
    CHECK_EQ(mailbox_reload(mb), MAILBOX_OK);
    CHECK(mailbox_tags(mb, NULL) == 0 && !mailbox_tagged(mb, 2));
}

// --- the limit -----------------------------------------------------------------------------------

static mail_limit_match_t match(const char *text, unsigned flags, bool deleted, bool tagged,
                                const char *from, const char *subject) {
    mail_summary_t sum = {0};
    bool reads;
    CHECK(mail_limit_check(text, &reads) == NULL);
    if (from) {
        snprintf(sum.from, sizeof(sum.from), "%s", from);
        snprintf(sum.subject, sizeof(sum.subject), "%s", subject);
    }
    mail_limit_msg_t m = {.flags = flags, .deleted = deleted, .tagged = tagged,
                          .s = from ? &sum : NULL};
    return mail_limit_match(text, &m);
}

TEST(each_word_of_a_limit_has_to_hold) {
    static const struct {
        const char *text;
        bool yes;
    } on_ana[] = {                              // from "Ana Paz", subject "Lunch on Friday"
        {"", true}, {"  ", true}, {"ana", true}, {"ANA", false}, {"Ana", true}, {"lunch", true},
        {"ana lunch", true}, {"ana dinner", false}, {" ana   friday ", true}, {"ana\tpaz", true},
        {"~f ana", true}, {"~f lunch", false}, {"~s lunch", true}, {"~s ana", false},
        {"~f paz ~s fri", true}, {"paz ~F", true}, {"paz ~F ~A", false}, {"~N", false},
        {"a paz", true}, {"Lunch on", true}, {"friday!", false}, {"~s ~N", false},
    };
    for (unsigned i = 0; i < sizeof(on_ana) / sizeof(on_ana[0]); i++) {
        mail_limit_match_t is = match(on_ana[i].text, IMAP_FLAG_SEEN | IMAP_FLAG_FLAGGED, false,
                                      false, "Ana Paz", "Lunch on Friday");
        if (is != (on_ana[i].yes ? MAIL_LIMIT_YES : MAIL_LIMIT_NO))
            printf("limit \"%s\"\n", on_ana[i].text);
        CHECK_EQ(is, on_ana[i].yes ? MAIL_LIMIT_YES : MAIL_LIMIT_NO);
    }
    CHECK_EQ(match("~N", 0, false, false, NULL, NULL), MAIL_LIMIT_YES);
    CHECK_EQ(match("~A", IMAP_FLAG_ANSWERED, false, false, NULL, NULL), MAIL_LIMIT_YES);
    CHECK_EQ(match("~D", 0, false, true, NULL, NULL), MAIL_LIMIT_NO);
    CHECK_EQ(match("~D", 0, true, false, NULL, NULL), MAIL_LIMIT_YES);
    CHECK_EQ(match("~T", 0, false, true, NULL, NULL), MAIL_LIMIT_YES);
    CHECK_EQ(match("~T", 0, true, false, NULL, NULL), MAIL_LIMIT_NO);
    // Without a summary text can't hold, and only that keeps it out.
    CHECK_EQ(match("ana ~N", 0, false, false, NULL, NULL), MAIL_LIMIT_NO_SUMMARY);
    CHECK_EQ(match("ana ~N", IMAP_FLAG_SEEN, false, false, NULL, NULL), MAIL_LIMIT_NO);
    CHECK_EQ(match("~s ~N", 0, false, false, "x", "a ~N b"), MAIL_LIMIT_YES);   // text after ~s
    CHECK_EQ(match("x", 0, false, false, "", ""), MAIL_LIMIT_NO);

    static const char *const bad[] = {"~", "~x", "~n", "~f", "~s ", "ana ~", "~NF", "~fana", "~~"};
    bool reads;
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(mail_limit_check(bad[i], &reads) != NULL);
    CHECK(!mail_limit_check("~N ~T", &reads) && !reads);
    CHECK(!mail_limit_check("~N ~f a", &reads) && reads);
    char most[MAIL_LIMIT_MAX + 2];
    memset(most, 'a', sizeof(most) - 1);
    most[MAIL_LIMIT_MAX + 1] = '\0';
    CHECK(mail_limit_check(most, &reads) != NULL);
    most[MAIL_LIMIT_MAX] = '\0';
    CHECK(mail_limit_check(most, &reads) == NULL);
}

// The whole look, its steps counted.
static mailbox_limit_t limit_to(const char *words, unsigned *steps) {
    mailbox_limit_t is;
    unsigned n = 1;
    CHECK(mailbox_limit_start(mb, words) == NULL);
    while ((is = mailbox_limit_step(mb, 0)) == MAILBOX_LIMIT_MORE)
        n++;
    if (steps)
        *steps = n;
    return is;
}

TEST(a_limits_rows_are_those_that_match_and_stay_over_a_reload) {
    fresh();
    reset_lists();
    for (uint32_t u = 1; u <= 200; u++) {
        rec(u, u == 50 ? MAIL_REC_DELETE : u == 51 ? MAIL_REC_MOVE : MAIL_REC_STORED,
            u % 2 ? IMAP_FLAG_SEEN : 0);
        if (u != 50 && u != 52)
            idx_add(u);
    }
    write_state(UV);
    write_index();
    CHECK_EQ(open_box(), MAILBOX_OK);
    size_t before = heap_tag_used(HEAP_MAIL), row, at, none;
    unsigned steps;
    CHECK(mailbox_limit_start(mb, "~x") != NULL && !mailbox_limit(mb)[0]);
    CHECK_EQ(limit_to("5x", &steps), MAILBOX_LIMIT_DONE);       // "S5x", "S15x", ...
    CHECK_EQ(steps, 4u);                                        // 64 messages a step
    mailbox_limit_progress(mb, &at, &none);
    CHECK(at == 200 && none == 1);                              // 52: 50 is deleted, not counted
    CHECK_EQ(mailbox_rows(mb), 20u);
    CHECK(mailbox_all(mb) == 200 && mailbox_newest(mb) == 200 && mailbox_newer(mb, 190) == 10);
    for (size_t i = 0; i < 20; i++)
        CHECK_EQ(mailbox_uid(mb, i), 195u - 10u * (unsigned)i);
    CHECK(mailbox_window(mb, 0, 20) && has(0, "S195x") && has(19, "S5x"));
    CHECK(!mailbox_find(mb, 100, &row) && mailbox_find(mb, 95, &row) && row == 10);
    CHECK_EQ(mailbox_near(mb, 100), 10u);                       // the next older one shown
    CHECK_EQ(mailbox_near(mb, 1), 19u);
    unsigned fl = 0;
    CHECK(mailbox_here(mb, 100, &fl) && !(fl & IMAP_FLAG_SEEN) && !mailbox_here(mb, 50, &fl));
    // What is tagged and hidden stays tagged; what matches stays a row, whatever its flags become.
    CHECK(mailbox_tag(mb, 100, true) && mailbox_tag(mb, 95, true) && mailbox_tag(mb, 999, true));
    mailbox_tags_trim(mb);
    CHECK_EQ(mailbox_tags(mb, NULL), 2u);
    CHECK_EQ(limit_to("~T ~N", &steps), MAILBOX_LIMIT_DONE);
    CHECK(steps == 1 && mailbox_rows(mb) == 1 && mailbox_uid(mb, 0) == 100);
    recs[99].flags = IMAP_FLAG_SEEN;
    rec(201, MAIL_REC_STORED, 0);
    write_state(UV);
    mailbox_tag(mb, 100, false);
    mailbox_tag(mb, 201, true);
    CHECK_EQ(mailbox_reload(mb), MAILBOX_OK);
    CHECK(mailbox_rows(mb) == 1 && mailbox_uid(mb, 0) == 100 && mailbox_newer(mb, 200) == 1);
    CHECK_EQ(limit_to(mailbox_limit(mb), NULL), MAILBOX_LIMIT_DONE);        // looked for again
    CHECK(mailbox_rows(mb) == 1 && mailbox_uid(mb, 0) == 201);
    // One kept though it doesn't match: at either end, in the middle, one that does, none of ours.
    static const uint32_t kept[] = {201, 1, 100, 95, 0, 500};
    for (unsigned i = 0; i < 6; i++) {
        bool ours = i < 3;
        mailbox_limit_t is;
        CHECK(mailbox_limit_start(mb, "5x") == NULL);
        while ((is = mailbox_limit_step(mb, kept[i])) == MAILBOX_LIMIT_MORE) {}
        CHECK_EQ(is, MAILBOX_LIMIT_DONE);
        CHECK_EQ(mailbox_rows(mb), ours ? 21u : 20u);
        CHECK(mailbox_find(mb, kept[i], &row) == (i < 4));
        for (size_t k = 1; k < mailbox_rows(mb); k++)
            CHECK(mailbox_uid(mb, k) < mailbox_uid(mb, k - 1));
    }
    CHECK_EQ(limit_to("nobody", NULL), MAILBOX_LIMIT_DONE);
    CHECK(mailbox_rows(mb) == 0 && mailbox_near(mb, 5) == 0 && mailbox_uid(mb, 0) == 0);
    mailbox_tags_clear(mb);
    mailbox_limit_clear(mb);
    CHECK(mailbox_rows(mb) == 201 && !mailbox_limit(mb)[0]);
    CHECK_EQ(heap_tag_used(HEAP_MAIL), before);
}

TEST(a_full_folder_that_all_matches_has_no_room_for_one_more_and_needs_none) {
    fresh();
    reset_lists();
    for (uint32_t u = 1; u <= MAIL_STATE_MAX; u++)
        rec(u, MAIL_REC_STORED, 0);
    write_state(UV);
    CHECK_EQ(open_box(), MAILBOX_OK);
    static const uint32_t kept[] = {1, 1000, MAIL_STATE_MAX};
    for (unsigned i = 0; i < 3; i++) {
        CHECK(mailbox_limit_start(mb, "~N") == NULL);
        CHECK_EQ(mailbox_limit_step(mb, kept[i]), MAILBOX_LIMIT_DONE);
        CHECK_EQ(mailbox_rows(mb), MAIL_STATE_MAX);
    }
}

TEST(a_limit_goes_with_a_reset_a_reload_under_way_or_an_index_that_fails) {
    fresh();
    reset_lists();
    for (uint32_t u = 1; u <= 100; u++) {
        rec(u, MAIL_REC_STORED, 0);
        idx_add(u);
    }
    write_state(UV);
    write_index();
    CHECK_EQ(open_box(), MAILBOX_OK);
    size_t before = heap_tag_used(HEAP_MAIL);
    CHECK_EQ(mailbox_limit_step(mb, 0), MAILBOX_LIMIT_FAILED);     // none is looked for
    CHECK(mailbox_limit_start(mb, "s1") == NULL);
    CHECK_EQ(mailbox_limit_step(mb, 0), MAILBOX_LIMIT_MORE);
    CHECK_EQ(mailbox_rows(mb), 100u);                           // as they were until it is done
    CHECK_EQ(mailbox_reload(mb), MAILBOX_OK);
    CHECK(mailbox_rows(mb) == 100 && mailbox_limit_step(mb, 0) == MAILBOX_LIMIT_FAILED);
    CHECK_EQ(heap_tag_used(HEAP_MAIL), before);
    CHECK_EQ(limit_to("s1x", NULL), MAILBOX_LIMIT_DONE);
    CHECK_EQ(mailbox_rows(mb), 1u);
    // A state that can't be read is no reset: the limit is there again with it.
    CHECK_EQ(fs_remove(&FS_SYSTEM, STATE), FS_OK);
    CHECK_EQ(mailbox_reload(mb), MAILBOX_NOT_SYNCED);
    CHECK_EQ(mailbox_rows(mb), 0u);
    write_state(UV);
    CHECK_EQ(mailbox_reload(mb), MAILBOX_OK);
    CHECK(mailbox_rows(mb) == 1 && mailbox_limit(mb)[0]);
    write_state(UV + 1);
    CHECK_EQ(mailbox_reload(mb), MAILBOX_OK);
    CHECK(mailbox_rows(mb) == 100 && !mailbox_limit(mb)[0]);
    write_state(UV);
    CHECK_EQ(mailbox_reload(mb), MAILBOX_OK);
    CHECK_EQ(limit_to("s1x", NULL), MAILBOX_LIMIT_DONE);
    fs_mem_fail(FS_MEM_READ, 1, FS_IO);
    CHECK_EQ(limit_to("s1x", NULL), MAILBOX_LIMIT_FAILED);
    CHECK(mailbox_rows(mb) == 100 && !mailbox_limit(mb)[0]);
    CHECK_EQ(heap_tag_used(HEAP_MAIL), before);
    CHECK_EQ(limit_to("s1x", NULL), MAILBOX_LIMIT_DONE);
    CHECK_EQ(mailbox_retarget(mb, MAILDIR, STATE), MAILBOX_OK);
    CHECK(mailbox_rows(mb) == 100 && !mailbox_limit(mb)[0]);
    free_now = HEAP_RESERVE;
    const char *why = mailbox_limit_start(mb, "s1x");
    CHECK(why && !strcmp(why, MAILBOX_LIMIT_NO_ROOM));
    free_now = SIZE_MAX;
    CHECK(mailbox_rows(mb) == 100 && !mailbox_limit(mb)[0]);
}

// --- memory --------------------------------------------------------------------------------------

TEST(opening_needs_the_reserve_and_gives_everything_back) {
    fresh();
    reset_lists();
    rec(1, MAIL_REC_STORED, 0);
    write_state(UV);
    // Keeping the fewest summaries (64: a board without PSRAM) it takes what it took before the
    // tall screens (#1404); keeping the most, 200 rows' more at 181 bytes each. What is asked
    // for outside the two is taken as the nearer.
    size_t least = mailbox_open_need(MAILBOX_KEEP_MIN), need = mailbox_open_need(MAILBOX_KEEP_MAX);
    CHECK(least >= HEAP_RESERVE + 4096 && least <= HEAP_RESERVE + 72 * 1024);
    CHECK_EQ(need - least, (MAILBOX_KEEP_MAX - MAILBOX_KEEP_MIN) * 181u);
    CHECK_EQ(mailbox_open_need(0), least);
    CHECK_EQ(mailbox_open_need(MAILBOX_KEEP_MIN + 1), least + 181);
    CHECK_EQ(mailbox_open_need(100000), need);
    size_t before = heap_tag_used(HEAP_MAIL);
    keep = MAILBOX_KEEP_MIN;
    CHECK_EQ(open_box(), MAILBOX_OK);
    CHECK(heap_tag_used(HEAP_MAIL) >= before + 64 * 1024);   // the four bulk blocks and the rest
    CHECK(heap_tag_used(HEAP_MAIL) <= before + 72 * 1024);
    mailbox_close(mb);
    mb = NULL;
    CHECK_EQ(heap_tag_used(HEAP_MAIL), before);
    keep = MAILBOX_KEEP_MAX;
    CHECK_EQ(open_box(), MAILBOX_OK);
    CHECK(heap_tag_used(HEAP_MAIL) >= before + 100 * 1024);
    CHECK(heap_tag_used(HEAP_MAIL) <= before + 106 * 1024);
    for (int i = 0; i < 5; i++)
        CHECK_EQ(mailbox_reload(mb), MAILBOX_OK);
    size_t held = heap_tag_used(HEAP_MAIL);
    for (int i = 0; i < 5; i++)
        CHECK_EQ(mailbox_reload(mb), MAILBOX_OK);
    CHECK_EQ(heap_tag_used(HEAP_MAIL), held);                // a reload never allocates
    mailbox_close(mb);
    mb = NULL;
    CHECK_EQ(heap_tag_used(HEAP_MAIL), before);
    free_now = HEAP_RESERVE;                                 // not a byte over the reserve
    mailbox_t *none = (mailbox_t *)&need;
    CHECK_EQ(mailbox_open(&none, &FS_USER, MAILDIR, STATE, keep), MAILBOX_NO_MEMORY);
    CHECK(none == NULL);
    free_now = SIZE_MAX;
    CHECK_EQ(heap_tag_used(HEAP_MAIL), before);              // and nothing left behind
    char longname[400];
    memset(longname, 'a', sizeof(longname) - 1);
    longname[sizeof(longname) - 1] = '\0';
    CHECK_EQ(mailbox_open(&none, &FS_USER, longname, STATE, keep), MAILBOX_BAD_PATH);
    CHECK(none == NULL);
    mailbox_close(NULL);
}

// A folder never synced was opened at a guessed path; once a sync has made it somewhere else the
// mailbox is pointed there, with the cache and the rows of the old one gone.
TEST(a_mailbox_can_be_pointed_at_the_folder_a_sync_made) {
    fresh();
    reset_lists();
    CHECK_EQ(mailbox_open(&mb, &FS_USER, "/var/mail/work/.Old", "/var/mail/_state/work/.Old.state",
                          keep),
             MAILBOX_NOT_SYNCED);
    CHECK_EQ(mailbox_rows(mb), 0);
    rec(1, MAIL_REC_STORED, 0);
    rec(2, MAIL_REC_STORED, 0);
    idx_add(1);
    idx_add(2);
    write_state(UV);
    write_index();
    CHECK_EQ(mailbox_reload(mb), MAILBOX_NOT_SYNCED);   // the guess is still nothing
    CHECK_EQ(mailbox_retarget(mb, MAILDIR, STATE), MAILBOX_OK);
    CHECK_EQ(mailbox_rows(mb), 2);
    CHECK_EQ(mailbox_uidvalidity(mb), UV);
    CHECK(!strcmp(mailbox_maildir(mb), MAILDIR) && !strcmp(mailbox_state_file(mb), STATE));
    CHECK(mailbox_window(mb, 0, 2) && has(0, "S2x"));   // its index, too
    char too_long[1024];
    memset(too_long, 'x', sizeof(too_long) - 1);
    too_long[sizeof(too_long) - 1] = '\0';
    CHECK_EQ(mailbox_retarget(mb, too_long, STATE), MAILBOX_BAD_PATH);
    CHECK(!strcmp(mailbox_state_file(mb), STATE) && mailbox_rows(mb) == 2);   // nothing changed
}

int main(void) {
    RUN(rows_are_the_stored_the_deleted_and_the_moved);
    RUN(flags_have_the_pending_changes_applied);
    RUN(the_first_unread_row_and_the_attributes);
    RUN(a_state_that_is_missing_or_wrong_is_an_empty_list_with_its_reason);
    RUN(uid_to_row_after_rows_came_and_went);
    RUN(windows_over_gaps_and_at_both_ends);
    RUN(a_row_is_cached_once_a_window_covered_it);
    RUN(a_row_with_no_record_shows_a_dash_and_the_words);
    RUN(a_missing_index_gives_rows_with_no_summary);
    RUN(an_index_that_is_not_this_folders_is_no_index);
    RUN(a_stopped_syncs_new_index_is_read_after_the_index);
    RUN(the_new_index_is_read_once_until_summaries_are_dropped);
    RUN(two_thousand_records_cost_a_few_reads_a_window);
    RUN(a_mailbox_that_keeps_the_fewest_has_64_rows_and_says_so_past_them);
    RUN(a_tall_window_reads_a_stopped_syncs_index_too);
    RUN(the_cache_follows_uids_not_rows);
    RUN(a_card_that_fails_in_a_window_says_so);
    RUN(a_state_the_card_cant_open_or_read_is_unreadable_and_closed);
    RUN(a_state_with_no_records_is_a_valid_empty_list);
    RUN(an_index_with_more_records_than_a_folder_keeps_is_no_index);
    RUN(a_new_index_with_a_count_is_not_read);
    RUN(a_reload_shows_what_mail_change_did);
    RUN(a_message_path_is_its_files);
    RUN(the_layout_at_20_to_200_columns);
    RUN(rows_fill_their_width_for_wide_and_plain_text);
    RUN(the_date_is_in_the_saved_zone);
    RUN(tags_are_kept_in_order_up_to_the_most_and_trimmed_to_the_rows);
    RUN(each_word_of_a_limit_has_to_hold);
    RUN(a_limits_rows_are_those_that_match_and_stay_over_a_reload);
    RUN(a_full_folder_that_all_matches_has_no_room_for_one_more_and_needs_none);
    RUN(a_limit_goes_with_a_reset_a_reload_under_way_or_an_index_that_fails);
    RUN(opening_needs_the_reserve_and_gives_everything_back);
    RUN(a_mailbox_can_be_pointed_at_the_folder_a_sync_made);
    mailbox_close(mb);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
