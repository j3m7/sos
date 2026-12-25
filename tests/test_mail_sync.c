// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/sync.c end to end: a session against a small IMAP server (tests/mail_fake_server.c: it
// answers each command line as it arrives, from a message list the test changes between syncs),
// and a card the sync reaches through the file layer, as in the firmware, and the test looks at
// and changes through it too. Built two ways: over the layer's card in memory (src/fs/fs_mem.c)
// and over ext4 (its twin), where the power cuts after each write of the card
// (the_index_through_power_cuts_*) also run: the card in memory has no writes to cut between.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "files/sdcard.h"
#include "files/stage.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#ifdef SOS_EXT4_TWIN_TEST
#include "fs/fs_ext4.h"
#include "fs_mem_ext4.h"
#endif
#include "mail_fake_server.h"
#include "mail/index.h"
#include "mail/maildir.h"
#include "mail/sync.h"

#include "fs_own.h"
#include "test.h"

// --- the server (tests/mail_fake_server.c) ----------------------------------------------------

static fake_imap_t srv;

// --- the client ----------------------------------------------------------------------------------

static mail_session_t sess;
static uint32_t now = 1000;
static mail_sync_t *y;
static unsigned cap = 500;
static uint32_t size_cap, bytes_cap;
static unsigned backfill;                               // opts.backfill (0: no count limit)
static uint32_t backfill_ms;                            // opts.backfill_ms (0: the default)
static uint32_t step_ms;                                // sync_once: the clock moves this a step
static int stop_at_step = -1;                           // mail_sync_stop() after that step
// When the sync has renamed that many files (0: never): Ctrl-C, the link gone, or the clock
// moved past the time limit `time_limit_ms` (0: no limit).
static unsigned stop_at_renamed, close_at_renamed, late_at_renamed;
static uint32_t time_limit_ms;
static int last_steps;                                  // steps the last sync took
static int save_now_at_step = -1;   // Ctrl-C as mail_cmd does it: mail_sync_save_now() then end
static int gen_at_step = -1;        // the card's generation moves after that step
static bool saved_now;              // what mail_sync_save_now() said
static const fs_cred_t *who = &FS_USER; // sync_once's opts.who: an SSH shell's unless a test says
static uint64_t fake_us;
static uint64_t tick_clock(void) {
    return fake_us += 1000;                             // a millisecond a reading
}
static bool with_clock;

// The card's generation (sdcard_generation() on the board): gen_now is the mounted card's,
// gen_begun what the sync was told it began on. swap_at: after the step that downloads that
// many messages and swap_steps more, the card is taken out and a copy of it goes in.
static uint32_t gen_now, gen_begun;
static uint32_t fake_gen(void) {
    return gen_now;
}
static bool with_gen;
// The files holds (tests/stub_sdcard_gen.c) count on sdcard_generation(): with holds_see_swap
// they see the swap too, as on the board; without, only the sync's own release on noticing it.
extern int stub_holders, stub_bad_releases;
static bool holds_see_swap;
uint32_t sdcard_generation(void) {
    return holds_see_swap ? gen_now : 1;
}
static int most_holders;                                // the most holds at once in a sync
static unsigned swap_at, swap_steps;
static bool swapped;                                    // swap_card() has run

// The card's changing calls the layer made (an open to write counts, refused or not).
static unsigned card_changes(void) {
    static const fs_mem_op_t ops[] = {
        FS_MEM_WRITE, FS_MEM_TRUNCATE, FS_MEM_SYNC, FS_MEM_MKDIR, FS_MEM_REMOVE, FS_MEM_RENAME,
        FS_MEM_SET_TIMES, FS_MEM_SET_MODE, FS_MEM_SET_OWNER, FS_MEM_FORMAT,
    };
    unsigned n = fs_mem_write_opens();
    for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++)
        n += fs_mem_calls(ops[i]);
    return n;
}
static unsigned marked;

// card_unchanged(): no call that changes the card since card_mark().
static void card_mark(void) {
    marked = card_changes();
}
static bool card_unchanged(void) {
    return card_changes() == marked;
}

// The same card in again: the layer sees another card.
static void swap_card(void) {
    fs_mem_card_change(true);
    swapped = true;
    card_mark();
    gen_now++;
}
static void swap_back(void) {
    swapped = false;
}

static const char *maildir = "/var/mail/work";
static const char *state_file = "/var/mail/_state/work/INBOX.state";
#define MAILDIR maildir
#define STATE   state_file

static void add(uint32_t uid, unsigned flags, const char *subject) {
    fake_imap_add(&srv, uid, flags, subject);
}

static void drop(uint32_t uid) {
    fake_imap_drop(&srv, uid);
}

static unsigned most_per_step;                          // downloads finished in one step, at most

static unsigned cut_at_saved;          // 0: no cut (see sync_once)

// `sd unmount` tried after every step (probe_unmount): refused while the files layer is held
// (files_busy(), as the command does), else done at once, and the same card put back (`sd mount`).
// unmount_landed counts those that went through, unmount_unsaved those among them that found the
// folder's state without the messages it should have (probe_expect of them, probe_top the highest).
static bool probe_unmount;
static unsigned probe_expect, probe_top, unmount_refused, unmount_landed, unmount_unsaved;
static bool state_has_all(unsigned n, uint32_t top);

static void try_unmount(void) {
    if (stub_holders > 0) {
        unmount_refused++;
        return;
    }
    unmount_landed++;
    if (!state_has_all(probe_expect, probe_top))
        unmount_unsaved++;
    fs_mem_card_change(true);               // out and in again: every open handle is stale
}

static void sync_begin(void) {
    fake_imap_connect(&srv);
    mail_io_t io = fake_imap_io(&srv);
    CHECK(mail_session_start(&sess, &io, "me", "pw", 2, now));
    for (int i = 0; i < 1000 && mail_session_step(&sess, now) != MAIL_S_READY; i++)
        ;
    CHECK_EQ(sess.st, MAIL_S_READY);
    free(y);
    y = malloc(mail_sync_size(cap));
    mail_sync_opts_t o = {
        .who = who,
        .folder = "INBOX", .folder_len = 5, .maildir = maildir, .state_file = state_file,
        .cap = cap, .size_cap = size_cap, .bytes_cap = bytes_cap,
        .clock_us = with_clock ? tick_clock : NULL,
        .card_gen = with_gen ? fake_gen : NULL, .gen = gen_begun, .backfill = backfill,
        .backfill_ms = backfill_ms,
        .deadline = time_limit_ms != 0, .deadline_ms = now + time_limit_ms,
    };
    CHECK(mail_sync_start(y, &sess, &o));
}

static mail_sync_result_t sync_once(bool stop_after_first) {
    sync_begin();
    mail_sync_result_t r = MAIL_SYNC_RUNNING;
    bool cut_unsaved = false;
    unsigned after = 0;
    most_per_step = 0;
    most_holders = 0;
    for (int i = 0; i < 100000 && r == MAIL_SYNC_RUNNING; i++) {
        unsigned before = mail_sync_stats(y)->downloaded;
        r = mail_sync_step(y, now);
        now += step_ms;
        if (stub_holders > most_holders)
            most_holders = stub_holders;
        if (mail_sync_stats(y)->downloaded - before > most_per_step)
            most_per_step = mail_sync_stats(y)->downloaded - before;
        if (probe_unmount && r == MAIL_SYNC_RUNNING)
            try_unmount();
        if (stop_after_first && mail_sync_stats(y)->downloaded == 1)
            mail_sync_stop(y);
        if (i == stop_at_step)
            mail_sync_stop(y);
        unsigned renamed = mail_sync_stats(y)->renamed;
        if (renamed && renamed == stop_at_renamed)
            mail_sync_stop(y);
        if (renamed && renamed == close_at_renamed) {
            srv.in_pos = srv.in_len;
            srv.closed = true;
        }
        if (renamed && renamed == late_at_renamed) {
            now += time_limit_ms;
            late_at_renamed = 0;
        }
        last_steps = i + 1;
        if (i == gen_at_step)
            gen_now++;
        if (i == save_now_at_step && r == MAIL_SYNC_RUNNING) {
            saved_now = mail_sync_save_now(y);
            cut_unsaved = !saved_now;           // nothing saved: only the end gives the hold back
            r = MAIL_SYNC_DONE;
            break;
        }
        // F029 (#516): the link drops right after the step that saved message `cut_at_saved`
        // (finish_part(), alone in its step), before the session is stepped again.
        if (cut_at_saved && mail_sync_stats(y)->downloaded == cut_at_saved &&
            mail_sync_stats(y)->downloaded != before) {
            srv.in_pos = srv.in_len;                    // what was in flight is lost too
            srv.closed = true;
        }
        if (swap_at && !swapped && mail_sync_stats(y)->downloaded >= swap_at &&
            after++ == swap_steps)
            swap_card();
    }
    if (r == MAIL_SYNC_FAILED)
        printf("  sync failed: %s\n", mail_sync_error(y));
    // The sync's own hold is given back by the exit itself (its last save, fail(), a save_now()
    // that saved), not left for the caller's mail_sync_end() below to find.
    if (r != MAIL_SYNC_RUNNING && !cut_unsaved)
        CHECK_EQ(stub_holders, 0);
    mail_sync_end(y);
    CHECK_EQ(stub_holders, 0);                          // every hold given back, once (#849)
    CHECK_EQ(stub_bad_releases, 0);
    return r;
}

// The card looked at and changed through the file layer, as the system.
static bool card_read(const char *p, void *buf, size_t room, size_t *got) {
    fs_file_t f;
    *got = 0;
    if (fs_open(&f, &FS_SYSTEM, p, FS_O_READ) != FS_OK)
        return false;
    fs_err_t e = fs_read(&f, buf, room, got);
    fs_close(&f);
    return e == FS_OK;
}

// `n` bytes of `data` as the file at p (made or emptied first), or at its end with `append`.
static bool card_write(const char *p, const void *data, size_t n, bool append) {
    fs_file_t f;
    size_t put = 0;
    unsigned how = FS_O_WRITE | (append ? FS_O_APPEND : FS_O_CREATE | FS_O_TRUNC);
    if (fs_open(&f, &FS_SYSTEM, p, how) != FS_OK)
        return false;
    fs_err_t e = n ? fs_write(&f, data, n, &put) : FS_OK;
    bool ok = fs_close(&f) == FS_OK && e == FS_OK && put == n;
    own_paths(who->uid, p, NULL);               // what the test lays down is the sync's user's own
    return ok;
}

static bool exists(const char *p) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, p, &st) == FS_OK;
}

static bool card_rm(const char *p) {
    return fs_remove(&FS_SYSTEM, p) == FS_OK;
}

static bool card_mv(const char *from, const char *to) {
    return fs_rename(&FS_SYSTEM, from, to, 0) == FS_OK;
}

static bool on_card(uint32_t uid, unsigned flags) {
    char name[MAIL_FILE_NAME_MAX + 1], p[128];
    mail_maildir_name(uid, srv.uidvalidity, flags & 0x1f, name, sizeof(name));
    snprintf(p, sizeof(p), "%s/cur/%s", maildir, name);
    return exists(p);
}

static unsigned files_in(const char *dir) {
    fs_dir_t d;
    static fs_stat_t st;
    unsigned n = 0;
    if (fs_opendir(&d, &FS_SYSTEM, dir) != FS_OK)
        return 0;
    while (fs_readdir(&d, &st) == FS_OK && st.name[0])
        n++;
    fs_closedir(&d);
    return n;
}

static unsigned files_in_sub(const char *sub) {
    char p[128];
    snprintf(p, sizeof(p), "%s%s", maildir, sub);
    return files_in(p);
}

static mail_rec_t recs[MAIL_STATE_MAX];
static mail_fstate_t loaded = {.cap = MAIL_STATE_MAX, .r = recs};

static bool load(void) {
    static uint8_t buf[MAIL_STATE_FILE_MAX];
    size_t got = 0;
    if (!card_read(STATE, buf, sizeof(buf), &got))
        return false;
    return mail_fstate_parse(buf, got, &loaded) == NULL;
}

static bool state_has_all(unsigned n, uint32_t top) {
    return n > 0 && load() && loaded.n == n && loaded.r[n - 1].uid == top;
}

static void fresh_card(void) {
    fs_mem_reset();
    fs_mem_set_capacity(16u << 20);
    fs_init(&fs_mem_backend);
    // As sd format makes it: protected, not the sync's to make.
    CHECK(fs_mkdir(&FS_SYSTEM, "/var") == FS_OK);
    CHECK(fs_mkdir(&FS_SYSTEM, "/var/mail") == FS_OK);      // the user's area: nobody's (FS_USER's)
    own_paths(FS_UID_NOBODY, "/var/mail", NULL);
    srv.n = 0;
    srv.uidvalidity = 1000;
    srv.lie = 0;
    cap = 500;
    size_cap = bytes_cap = 0;
    backfill = 0;
    backfill_ms = step_ms = 0;
    stop_at_step = save_now_at_step = gen_at_step = -1;
    stop_at_renamed = close_at_renamed = late_at_renamed = 0;
    time_limit_ms = 0;
    who = &FS_USER;
    probe_unmount = false;
    unmount_refused = unmount_landed = unmount_unsaved = 0;
}

TEST(a_first_sync_and_the_next) {
    fresh_card();
    add(10, IMAP_FLAG_SEEN, "one");
    add(11, 0, "two");
    add(12, IMAP_FLAG_FLAGGED, "three");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->downloaded, 3);
    CHECK(on_card(10, IMAP_FLAG_SEEN) && on_card(11, 0) && on_card(12, IMAP_FLAG_FLAGGED));
    CHECK_EQ(files_in_sub("/tmp"), 0);
    CHECK_EQ(files_in_sub("/new"), 0);
    CHECK(load());
    CHECK_EQ(loaded.n, 3);
    CHECK_EQ(loaded.uidvalidity, 1000);
    CHECK_EQ(loaded.uidnext, 13);
    // The file holds the message as sent.
    char name[64], p[128];
    mail_maildir_name(11, 1000, 0, name, sizeof(name));
    snprintf(p, sizeof(p), "%s/cur/%s", maildir, name);
    char got[256] = "";
    size_t n = 0;
    CHECK(card_read(p, got, sizeof(got) - 1, &n));
    CHECK(!strcmp(got, srv.msgs[1].text));

    // Next: 11 gone on the server, 13 new, 10 now flagged (its file is renamed to its flags).
    drop(11);
    add(13, 0, "four");
    srv.msgs[0].flags |= IMAP_FLAG_FLAGGED;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->downloaded, 1);
    CHECK_EQ(mail_sync_stats(y)->removed, 1);
    CHECK(!on_card(11, 0) && on_card(13, 0));
    CHECK(on_card(10, IMAP_FLAG_SEEN | IMAP_FLAG_FLAGGED) && !on_card(10, IMAP_FLAG_SEEN));
    CHECK_EQ(mail_sync_stats(y)->renamed, 1);
    CHECK_EQ(files_in_sub("/cur"), 3);
    CHECK(load());
    CHECK_EQ(loaded.n, 3);
    CHECK_EQ(loaded.r[0].flags, IMAP_FLAG_SEEN | IMAP_FLAG_FLAGGED);

    // Nothing new: nothing downloaded.
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->downloaded, 0);
}

TEST(the_cap_keeps_the_newest) {
    fresh_card();
    for (uint32_t u = 1; u <= 6; u++)
        add(u, 0, "m");
    cap = 4;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->listed, 4);
    CHECK(!on_card(1, 0) && !on_card(2, 0) && on_card(3, 0) && on_card(6, 0));
    add(7, 0, "m");
    add(8, 0, "m");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(!on_card(3, 0) && !on_card(4, 0) && on_card(5, 0) && on_card(8, 0));
    CHECK_EQ(files_in_sub("/cur"), 4);
    srv.n = 0;                                          // the folder emptied
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(files_in_sub("/cur"), 0);
}

TEST(a_new_uidvalidity_starts_again) {
    fresh_card();
    add(1, 0, "a");
    add(2, 0, "b");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    srv.uidvalidity = 2000;
    srv.msgs[0].uid = 5;
    srv.msgs[1].uid = 6;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(mail_sync_stats(y)->reset);
    CHECK_EQ(files_in_sub("/cur"), 2);
    CHECK(on_card(5, 0) && on_card(6, 0));
    CHECK(load());
    CHECK_EQ(loaded.uidvalidity, 2000);
}

TEST(over_the_size_cap_only_the_header) {
    fresh_card();
    add(1, 0, "small");
    add(2, 0, "big");
    size_cap = 60;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->header_only, 2);
    CHECK(load());
    CHECK(loaded.r[0].state & MAIL_REC_HEADER_ONLY);
}

TEST(stops_and_goes_on) {
    fresh_card();
    for (uint32_t u = 1; u <= 5; u++)
        add(u, 0, "m");
    bytes_cap = 100;                                    // about one message a sync
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(mail_sync_stats(y)->stopped);
    unsigned first = mail_sync_stats(y)->downloaded;
    CHECK(first >= 1 && first < 5);
    CHECK(load());
    CHECK_EQ(loaded.n, first);
    CHECK(on_card(5, 0));                               // newest first
    bytes_cap = 0;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->downloaded, 5 - first);
    CHECK_EQ(files_in_sub("/cur"), 5);

    fresh_card();                                       // Ctrl-C
    for (uint32_t u = 1; u <= 5; u++)
        add(u, 0, "m");
    CHECK_EQ(sync_once(true), MAIL_SYNC_DONE);
    CHECK(mail_sync_stats(y)->stopped);
    CHECK_EQ(files_in_sub("/tmp"), 0);
    CHECK(load());
    CHECK_EQ(loaded.n, files_in_sub("/cur"));
}

// --- several messages per UID FETCH (#439, email-sync.md §5a) ---

static unsigned uid_fetches(void) {
    unsigned n = 0;
    for (const char *p = srv.log; (p = strstr(p, " UID FETCH ")) != NULL; p++)
        n++;
    return n;
}

// Every stored record's file holds exactly its message (the fake server's bodies differ).
static bool files_are_their_messages(void) {
    if (!load())
        return false;
    for (uint32_t i = 0; i < loaded.n; i++) {
        unsigned k = 0;
        while (k < srv.n && srv.msgs[k].uid != loaded.r[i].uid)
            k++;
        if (k == srv.n)
            continue;                                   // gone from the server since
        char want[4096], got[4096], name[MAIL_FILE_NAME_MAX + 1], p[160];
        size_t n = 0;
        const char *body = fake_imap_body(&srv, k, want, &n);
        mail_maildir_name(loaded.r[i].uid, loaded.uidvalidity,
                          mail_rec_name_flags(&loaded.r[i]), name, sizeof(name));
        snprintf(p, sizeof(p), "%s/cur/%s", maildir, name);
        size_t len = 0;
        if (!card_read(p, got, sizeof(got), &len))
            return false;
        if (len != n || memcmp(got, body, n) != 0) {
            printf("  %s: not its message\n", name);
            return false;
        }
    }
    return true;
}

TEST(batches_of_messages) {
    fresh_card();
    for (uint32_t u = 1; u <= 20; u++)
        add(u, 0, "m");
    srv.log_len = 0;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->downloaded, 20);
    // 8 + 2 (the state saved at 10), 8 + 2: never more than MAIL_SYNC_SAVE_EVERY between saves.
    CHECK_EQ(uid_fetches(), 4);
    CHECK(strstr(srv.log, " UID FETCH 20,19,18,17,16,15,14,13 (UID BODY.PEEK[])"));
    CHECK(files_are_their_messages());
    CHECK_EQ(files_in_sub("/tmp"), 0);
    // One rename a step: several answers in one read are taken one by one (the session held).
    CHECK_EQ(most_per_step, 1);
}

TEST(a_batch_is_of_one_kind) {
    fresh_card();
    size_cap = 100;
    add(1, 0, "small one");
    char big[160] = "Subject: big\r\n\r\n";            // a short header, a long body
    memset(big + strlen(big), 'x', sizeof(big) - 1 - strlen(big));
    big[sizeof(big) - 1] = '\0';
    add(2, 0, big);
    add(3, 0, big);
    add(4, 0, "small two");
    srv.log_len = 0;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->downloaded, 4);
    CHECK_EQ(mail_sync_stats(y)->header_only, 2);
    CHECK(strstr(srv.log, " UID FETCH 4 (UID BODY.PEEK[])"));
    CHECK(strstr(srv.log, " UID FETCH 3,2 (UID BODY.PEEK[HEADER])"));
    CHECK(strstr(srv.log, " UID FETCH 1 (UID BODY.PEEK[])"));
    size_cap = 0;
}

static unsigned lie_for[64];                            // by UID: the lie its answer tells
static unsigned lie_seq;
static unsigned lie_uids[16];
static unsigned per_message_lie(void *arg, const char *cmd) {
    (void)arg;
    if (strcmp(cmd, "UID FETCH msg") != 0)
        return 0;
    return lie_seq < 16 ? lie_for[lie_uids[lie_seq++]] : 0;
}

// The lies in a batch's answers, each message's own: the engine keeps what it can match by the
// UID each answer carried, drops the rest, and the next sync asks again for what's missing.
TEST(lies_within_a_batch) {
    fresh_card();
    for (uint32_t u = 1; u <= 6; u++)
        add(u, 0, "m");
    memset(lie_for, 0, sizeof(lie_for));
    lie_for[2] = FAKE_SKIP_MSG;                         // left out
    lie_for[3] = FAKE_NO_UID;                           // no UID: whose is it?
    lie_for[4] = FAKE_UID_AFTER;                        // fine: the UID comes after the body
    lie_for[5] = FAKE_LIE_TWICE;                        // a second answer for 5: dropped
    for (unsigned i = 0; i < 6; i++)
        lie_uids[i] = i + 1;                            // answers in sequence order: UIDs 1..6
    lie_seq = 0;
    srv.choose = per_message_lie;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->downloaded, 4);
    CHECK(on_card(1, 0) && !on_card(2, 0) && !on_card(3, 0) && on_card(4, 0) && on_card(5, 0) &&
          on_card(6, 0));
    CHECK(files_are_their_messages());
    CHECK_EQ(files_in_sub("/tmp"), 0);
    srv.choose = NULL;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);         // the missing ones, next time
    CHECK_EQ(mail_sync_stats(y)->downloaded, 2);
    CHECK(files_are_their_messages());

    // Answers last first, and one labelled with a UID of the batch that isn't its own: the
    // engine routes by the label (the server is trusted for content, §5a), so 4's file holds
    // 3's body, and the real 4 that follows is a second answer for 4: dropped. Never a record
    // without its file, never two files for one UID.
    fresh_card();
    for (uint32_t u = 1; u <= 4; u++)
        add(u, 0, "m");
    srv.lie = FAKE_REORDER;
    memset(lie_for, 0, sizeof(lie_for));
    lie_for[3] = FAKE_WRONG_UID;                        // reversed: 3's next is 2... labelled 2
    unsigned order[] = {4, 3, 2, 1};
    memcpy(lie_uids, order, sizeof(order));
    lie_seq = 0;
    srv.choose = per_message_lie;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    srv.lie = 0;
    srv.choose = NULL;
    CHECK(load());
    CHECK_EQ(loaded.n, files_in_sub("/cur"));
    CHECK_EQ(files_in_sub("/tmp"), 0);
    CHECK(on_card(4, 0) && on_card(2, 0) && on_card(1, 0) && !on_card(3, 0));
}

// A body over its limit mid-batch (#484, which replaced #450's cut for this case): the message is
// skipped by its UID and the rest of the batch kept, the session goes on (the next folders can be
// synced), and the next sync fetches that message's header only.
TEST(a_body_over_its_limit_mid_batch) {
    fresh_card();
    for (uint32_t u = 1; u <= 5; u++)
        add(u, 0, "m");
    memset(lie_for, 0, sizeof(lie_for));
    lie_for[2] = FAKE_LIE_BIG;                          // 40 KB for a ~70-byte message
    srv.big = 40000;
    for (unsigned i = 0; i < 5; i++)
        lie_uids[i] = i + 1;
    lie_seq = 0;
    srv.choose = per_message_lie;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    srv.choose = NULL;
    srv.big = 0;
    CHECK(!mail_sync_stats(y)->stopped && !mail_sync_stats(y)->cut);
    CHECK_EQ(sess.st, MAIL_S_READY);                    // the session goes on
    CHECK_EQ(mail_sync_stats(y)->downloaded, 4);        // all but 2
    CHECK_EQ(mail_sync_stats(y)->oversized_uid, 2);
    CHECK(on_card(1, 0) && !on_card(2, 0) && on_card(3, 0) && on_card(5, 0));
    CHECK(load());
    CHECK_EQ(loaded.n, files_in_sub("/cur") + 1);       // 2's record has no file yet
    CHECK_EQ(files_in_sub("/tmp"), 0);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);         // 2's header, next time
    CHECK_EQ(mail_sync_stats(y)->downloaded, 1);
    CHECK_EQ(mail_sync_stats(y)->oversized_kept, 1);
    CHECK_EQ(files_in_sub("/cur"), 5);
}

// The per-sync cap cut mid-batch (a server sending more than it announced, in total): the step
// that cuts returns DONE with the state saved, and only then is the session over, so the caller
// (mail_cmd.c, which stops calling the sync once its session ends) gets the report (#450).
TEST(a_cap_cut_saves_then_ends_the_session) {
    fresh_card();
    add(1, 0, "m");
    add(2, 0, "m");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);         // 1 and 2 on the card
    add(3, 0, "m");
    add(4, 0, "m");
    // The cap (5 KB) is below 4's limit (its size and 16 KB of slack), so 4 goes alone (one
    // message always does), and its 300 KB body runs into the per-sync cap mid-answer.
    fake_imap_connect(&srv);
    mail_io_t io = fake_imap_io(&srv);
    CHECK(mail_session_start(&sess, &io, "me", "pw", 2, now));
    for (int i = 0; i < 1000 && mail_session_step(&sess, now) != MAIL_S_READY; i++)
        ;
    free(y);
    y = malloc(mail_sync_size(cap));
    mail_sync_opts_t o = {
        .who = &FS_USER,
        .folder = "INBOX", .folder_len = 5, .maildir = maildir, .state_file = state_file,
        .cap = cap, .bytes_cap = 5000,
    };
    CHECK(mail_sync_start(y, &sess, &o));
    srv.lie = FAKE_LIE_BIG;
    srv.big = 300000;
    mail_sync_result_t r = MAIL_SYNC_RUNNING;
    for (int i = 0; i < 100000 && r == MAIL_SYNC_RUNNING; i++) {
        r = mail_sync_step(y, now);
        if (r == MAIL_SYNC_RUNNING)
            CHECK(sess.st == MAIL_S_READY || sess.st == MAIL_S_BUSY);   // not over before DONE
    }
    srv.lie = 0;
    srv.big = 0;
    CHECK_EQ(r, MAIL_SYNC_DONE);
    CHECK(mail_sync_stats(y)->cut && mail_sync_stats(y)->stopped);
    CHECK(!strcmp(mail_sync_stats(y)->stop_why,
                  "the per-sync limit of downloads was reached; the next sync goes on"));
    CHECK(mail_sync_stats(y)->bytes <= 5000);
    CHECK_EQ(sess.st, MAIL_S_DONE);                     // over only once the sync was DONE
    CHECK(load());                                      // saved: still 1 and 2
    CHECK_EQ(loaded.n, 2);
    CHECK_EQ(files_in_sub("/cur"), 2);
    CHECK_EQ(files_in_sub("/tmp"), 0);
    mail_sync_end(y);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);         // the rest, next time
    CHECK_EQ(mail_sync_stats(y)->downloaded, 2);
}

static bool records_have_files(void);

// The sync's time limit (MAIL_SYNC_TIME_LIMIT_MS) against a server that trickles a batch out:
// 40 bytes a read (the session reads about 400 bytes a step), 5 seconds a step: some 80 B/s,
// ten times the session's floor of 1 KB in 2 minutes, so only the limit can stop it. `limit_ms`
// from the sync's start; the steps until it ends, and the most holds at once, are given back.
static mail_sync_result_t sync_trickled(uint32_t limit_ms, unsigned *steps, int *held) {
    fake_imap_connect(&srv);
    mail_io_t io = fake_imap_io(&srv);
    CHECK(mail_session_start(&sess, &io, "me", "pw", 2, now));
    for (int i = 0; i < 1000 && mail_session_step(&sess, now) != MAIL_S_READY; i++)
        ;
    CHECK_EQ(sess.st, MAIL_S_READY);
    free(y);
    y = malloc(mail_sync_size(cap));
    mail_sync_opts_t o = {
        .who = &FS_USER,
        .folder = "INBOX", .folder_len = 5, .maildir = maildir, .state_file = state_file,
        .cap = cap, .deadline = true, .deadline_ms = now + limit_ms,
    };
    CHECK(mail_sync_start(y, &sess, &o));
    srv.piece = 40;
    mail_sync_result_t r = MAIL_SYNC_RUNNING;
    *steps = 0;
    *held = 0;
    for (; *steps < 100000 && r == MAIL_SYNC_RUNNING; (*steps)++) {
        r = mail_sync_step(y, now);
        if (stub_holders > *held)
            *held = stub_holders;
        now += 5000;
    }
    srv.piece = 0;
    return r;
}

TEST(the_time_limit_cuts_a_trickled_batch) {
    fresh_card();
    for (uint32_t u = 1; u <= 6; u++)
        fake_imap_add_sized(&srv, u, 0, 3000);         // one batch of 6: 18 KB, about 4 minutes
    uint32_t t0 = now;
    unsigned steps;
    int held;
    mail_sync_result_t r = sync_trickled(150000, &steps, &held);   // the first ~10 steps set up
    const mail_sync_stats_t *st = mail_sync_stats(y);
    CHECK_EQ(r, MAIL_SYNC_DONE);
    CHECK(held > 0);                                    // tmp/batch.part held the files layer
    CHECK_EQ(stub_holders, 0);                          // ...and gave it back at the cut
    CHECK(st->late && st->stopped && st->cut);
    CHECK(!strcmp(st->stop_why, MAIL_SYNC_DEADLINE_WHY));
    CHECK(now - t0 >= 150000 && now - t0 <= 160000);    // at the limit (a step or two), not
                                                        // at the batch's end (some 4 minutes)
    CHECK_EQ(sess.st, MAIL_S_DONE);                     // the batch's answer isn't read on
    unsigned got = st->downloaded;
    CHECK(got >= 1 && got < 6);                         // some finished, the rest not
    CHECK(load());                                      // the finished ones saved, with files
    CHECK_EQ(loaded.n, got);
    CHECK_EQ(files_in_sub("/cur"), got);
    CHECK(records_have_files());
    CHECK_EQ(files_in_sub("/tmp"), 0);                  // the one under way dropped with its file
    mail_sync_end(y);
    CHECK_EQ(stub_holders, 0);
    CHECK_EQ(stub_bad_releases, 0);

    // A tmp/batch.part left anyway (a reset mid-download) goes at the next sync's start.
    CHECK(card_write("/var/mail/work/tmp/batch.part", "", 0, false));
    CHECK_EQ(files_in_sub("/tmp"), 1);
    // The next sync goes on: only the messages not yet there, in time this time.
    srv.log_len = 0;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->downloaded, 6 - got);
    CHECK(!mail_sync_stats(y)->late && !mail_sync_stats(y)->stopped);
    CHECK(load());
    CHECK_EQ(loaded.n, 6);
    CHECK_EQ(files_in_sub("/cur"), 6);
    CHECK_EQ(files_in_sub("/tmp"), 0);
    CHECK(files_are_their_messages());
}

TEST(the_time_limit_sends_no_batch_once_up) {
    fresh_card();
    add(1, 0, "m");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    for (uint32_t u = 2; u <= 4; u++)
        add(u, 0, "m");
    srv.log_len = 0;
    unsigned steps;
    int held;
    CHECK_EQ(sync_trickled(0, &steps, &held), MAIL_SYNC_DONE);     // up from the start
    const mail_sync_stats_t *st = mail_sync_stats(y);
    CHECK(st->late && st->stopped && !st->cut);         // stopped between batches: no cut
    CHECK(!strcmp(st->stop_why, MAIL_SYNC_DEADLINE_WHY));
    CHECK_EQ(st->downloaded, 0);
    CHECK_EQ(uid_fetches(), 0);                         // no batch sent, so no tmp/batch.part
    CHECK_EQ(files_in_sub("/tmp"), 0);
    CHECK_EQ(stub_holders, 0);              // (held meanwhile: only the walk of cur/ at the start)
    CHECK_EQ(sess.st, MAIL_S_READY);                    // the session is fine for what follows
    mail_sync_end(y);
    CHECK(load());
    CHECK_EQ(loaded.n, 1);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);         // the rest, next time
    CHECK_EQ(mail_sync_stats(y)->downloaded, 3);
}

TEST(the_time_limit_leaves_a_sync_with_nothing_to_fetch_alone) {
    fresh_card();
    add(1, 0, "m");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    unsigned steps;
    int held;
    CHECK_EQ(sync_trickled(0, &steps, &held), MAIL_SYNC_DONE);     // nothing new: not late
    CHECK(!mail_sync_stats(y)->late && !mail_sync_stats(y)->stopped);
    mail_sync_end(y);
}

TEST(past_compares_across_the_wrap) {
    CHECK(mail_sync_past(1000, 1000));
    CHECK(mail_sync_past(1001, 1000));
    CHECK(!mail_sync_past(999, 1000));
    CHECK(mail_sync_past(5, 0xFFFFFFF0u));             // the deadline before the wrap, now after
    CHECK(!mail_sync_past(0xFFFFFFF0u, 5));            // the deadline after the wrap, now before
}

TEST(a_lost_or_broken_state) {
    fresh_card();
    add(1, 0, "a");
    add(2, 0, "b");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(card_write(STATE, "junk", 4, false));         // someone writes rubbish into it
    char leftover[128];
    snprintf(leftover, sizeof(leftover), "%s/tmp/leftover", maildir);
    CHECK(card_write(leftover, "", 0, false));
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);         // starts again; the files were there
    CHECK(load());
    CHECK_EQ(loaded.n, 2);
    CHECK_EQ(files_in_sub("/cur"), 2);
    CHECK_EQ(files_in_sub("/tmp"), 0);              // the leftover is gone
    char stage[STAGE_DIR_MAX];                          // the syncer's staging directory
    stage_user_dir(who, stage, sizeof(stage));
    CHECK_EQ(files_in(stage), 0);                       // nothing left staged
    CHECK(exists(STATE));
}

TEST(a_message_gone_meanwhile) {
    fresh_card();
    add(1, 0, "a");
    srv.lie = FAKE_FETCH_NO;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->downloaded, 0);
    CHECK_EQ(files_in_sub("/tmp"), 0);
    CHECK_EQ(files_in_sub("/cur"), 0);
}

static bool card_file_is(uint32_t uid, const char *want) {
    char name[64], p[128], got[512] = "";
    mail_maildir_name(uid, srv.uidvalidity, 0, name, sizeof(name));
    snprintf(p, sizeof(p), "%s/cur/%s", maildir, name);
    size_t n = 0;
    if (!card_read(p, got, sizeof(got) - 1, &n))
        return false;
    return !strcmp(got, want);
}

// #484, the audit's repro: 20 messages, UID 15 announced small and sent as 20000 bytes. Before,
// the batch it was in was cut at every sync and the newer messages never came. Now the first sync
// keeps every other message, the folder isn't cut (the next folders go on), and UID 15 is
// remembered; the second fetches its header only; the third has nothing to do.
TEST(an_oversized_message_is_skipped_alone) {
    fresh_card();
    for (uint32_t u = 1; u <= 20; u++)
        add(u, 0, "m");
    srv.msgs[14].lie = FAKE_LIE_BIG;
    srv.big = 20000;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    const mail_sync_stats_t *st = mail_sync_stats(y);
    CHECK(!st->stopped && !st->cut);
    CHECK_EQ(st->downloaded, 19);
    CHECK_EQ(st->oversized, 1);
    CHECK_EQ(st->oversized_uid, 15);
    CHECK(!st->oversized_header);
    CHECK_EQ(files_in_sub("/cur"), 19);
    CHECK(load() && mail_fstate_find(&loaded, 15) &&
          mail_fstate_find(&loaded, 15)->state == MAIL_REC_OVERSIZED);
    CHECK(mail_fstate_find(&loaded, 16) && mail_fstate_find(&loaded, 20));

    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);         // its header, alone
    st = mail_sync_stats(y);
    CHECK_EQ(st->downloaded, 1);
    CHECK_EQ(st->oversized_kept, 1);
    CHECK_EQ(st->oversized, 0);
    CHECK_EQ(files_in_sub("/cur"), 20);
    CHECK(load() && mail_fstate_find(&loaded, 15) &&
          mail_fstate_find(&loaded, 15)->state ==
              (MAIL_REC_STORED | MAIL_REC_HEADER_ONLY | MAIL_REC_OVERSIZED));

    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);         // nothing more
    CHECK_EQ(mail_sync_stats(y)->downloaded, 0);
    srv.big = 0;
}

// The other way a body is over its own limit (#484 review): smaller than the batch's largest
// limit, so it is written as it comes, and only its own limit, checked when its UID is known, says
// it lied. A 30 KB message (limit ~46 KB) in the batch with a small liar sending 20 KB.
TEST(a_liar_under_the_batchs_largest_limit) {
    fresh_card();
    fake_imap_add_sized(&srv, 1, 0, 30000);
    add(2, 0, "small");
    add(3, 0, "small");
    srv.msgs[1].lie = FAKE_LIE_BIG;
    srv.big = 20000;                                    // over 2's limit (~16 KB), under 1's
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    srv.big = 0;
    const mail_sync_stats_t *st = mail_sync_stats(y);
    CHECK(!st->stopped && !st->cut);
    CHECK_EQ(st->downloaded, 2);
    CHECK_EQ(st->oversized, 1);
    CHECK_EQ(st->oversized_uid, 2);
    CHECK_EQ(st->oversized_seen, 20000);
    CHECK(on_card(1, 0) && !on_card(2, 0) && on_card(3, 0));
    CHECK_EQ(files_in_sub("/tmp"), 0);
    CHECK(load() && mail_fstate_find(&loaded, 2) &&
          mail_fstate_find(&loaded, 2)->state == MAIL_REC_OVERSIZED);
}

// Its header is too large as well (a lie for the header too): given up, never asked for again.
TEST(an_oversized_header_is_given_up) {
    fresh_card();
    add(1, 0, "a");
    add(2, 0, "b");
    srv.msgs[0].lie = FAKE_LIE_BIG;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->downloaded, 1);
    srv.lie = FAKE_LIE_BIG;                             // now the header lies too: 40 KB,
    size_cap = 20000;                                   // past a header's limit (the size cap)
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->oversized, 1);
    CHECK(mail_sync_stats(y)->oversized_header);
    CHECK(load() && mail_fstate_find(&loaded, 1) &&
          mail_fstate_find(&loaded, 1)->state == (MAIL_REC_OVERSIZED | MAIL_REC_HEADER_ONLY));
    srv.lie = 0;
    size_cap = 0;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);         // not asked for again
    CHECK_EQ(mail_sync_stats(y)->downloaded, 0);
    CHECK_EQ(mail_sync_stats(y)->oversized, 0);
}

TEST(a_lying_server) {
    fresh_card();                                       // much more than RFC822.SIZE said
    add(1, 0, "a");
    srv.lie = FAKE_LIE_BIG;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);         // skipped alone, not a stop (#484)
    CHECK(!mail_sync_stats(y)->stopped && !mail_sync_stats(y)->cut);
    CHECK_EQ(mail_sync_stats(y)->oversized, 1);
    CHECK_EQ(mail_sync_stats(y)->oversized_uid, 1);
    CHECK_EQ(mail_sync_stats(y)->oversized_seen, 40000);   // read to its end, counted
    CHECK_EQ(files_in_sub("/cur"), 0);
    CHECK_EQ(files_in_sub("/tmp"), 0);
    CHECK(load() && mail_fstate_find(&loaded, 1) &&
          mail_fstate_find(&loaded, 1)->state == MAIL_REC_OVERSIZED);

    fresh_card();                                       // the section again: ignored
    add(1, 0, "a");
    srv.lie = FAKE_LIE_TWICE;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(card_file_is(1, srv.msgs[0].text));

    fresh_card();                                       // another message's data: ignored
    add(1, 0, "a");
    srv.lie = FAKE_LIE_OTHER_SEQ;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(card_file_is(1, srv.msgs[0].text));

    fresh_card();                                       // another section only: not stored
    add(1, 0, "a");
    srv.lie = FAKE_LIE_SECTION;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(files_in_sub("/cur"), 0);

    fresh_card();                                       // no EXISTS: refused, nothing deleted
    add(1, 0, "a");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    srv.lie = FAKE_NO_EXISTS;
    CHECK_EQ(sync_once(false), MAIL_SYNC_FAILED);
    CHECK(strstr(mail_sync_error(y), "EXISTS") != NULL);
    CHECK_EQ(files_in_sub("/cur"), 1);
}

TEST(the_sync_cap_holds_inside_a_message) {
    fresh_card();
    add(1, 0, "a");
    bytes_cap = 30;                                     // less than the one message
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(mail_sync_stats(y)->stopped);
    CHECK(mail_sync_stats(y)->bytes <= 30);
    CHECK_EQ(files_in_sub("/cur"), 0);
}

// P7 is per `mail sync`: two folders share one cap (mail_cmd.c passes what's left).
TEST(two_folders_share_the_cap) {
    fresh_card();
    for (uint32_t u = 1; u <= 3; u++)
        add(u, 0, "m");
    bytes_cap = 200;                                    // the whole sync's, for this test
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);         // the first folder
    uint64_t used = mail_sync_stats(y)->bytes;
    CHECK(used > 0 && used <= 200);
    maildir = "/var/mail/work/.Sent";                   // the second, with what's left
    state_file = "/var/mail/_state/work/.Sent.state";
    uint32_t left = 200 - (uint32_t)used;
    bytes_cap = left;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(mail_sync_stats(y)->bytes <= left);
    CHECK(used + mail_sync_stats(y)->bytes <= 200);
    CHECK(mail_sync_stats(y)->stopped);
    maildir = "/var/mail/work";
    state_file = "/var/mail/_state/work/INBOX.state";
    CHECK_EQ(mail_sync_bytes_left(0), MAIL_SYNC_BYTES_CAP);
    CHECK_EQ(mail_sync_bytes_left(MAIL_SYNC_BYTES_CAP - 5), 5);
    CHECK_EQ(mail_sync_bytes_left(MAIL_SYNC_BYTES_CAP), 0);
    CHECK_EQ(mail_sync_bytes_left((uint64_t)MAIL_SYNC_BYTES_CAP * 3), 0);
}

TEST(timings_with_a_clock) {
    fresh_card();
    add(1, 0, "a");
    add(2, 0, "b");
    with_clock = true;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    const mail_sync_stats_t *st = mail_sync_stats(y);
    CHECK(st->dl_us >= 2000 && st->write_us >= 2000);   // two downloads, each with a write
    CHECK(st->saves >= 1 && st->save_us >= 1000);
    CHECK(st->write_us < st->dl_us);
    with_clock = false;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(mail_sync_stats(y)->dl_us == 0 && mail_sync_stats(y)->saves == 0);
}

// --- the reconcile pass and its order (#430's fuzzer, finds 2-4) ---------------------------------

static unsigned only_uid_cmds(void *arg, const char *cmd) {
    return !strncmp(cmd, "UID ", 4) ? *(unsigned *)arg : 0;    // "UID FETCH", "UID MOVE", ...
}

static unsigned only_list_fetch(void *arg, const char *cmd) {
    return !strcmp(cmd, "FETCH") ? *(unsigned *)arg : 0;
}

// Every STORED record's file exists in cur/.
static bool records_have_files(void) {
    if (!load())
        return true;                                    // no state: nothing to have
    for (uint32_t i = 0; i < loaded.n; i++) {
        char name[MAIL_FILE_NAME_MAX + 1], p[160];
        if (!(loaded.r[i].state & MAIL_REC_STORED))
            continue;
        mail_maildir_name(loaded.r[i].uid, loaded.uidvalidity,
                          mail_rec_name_flags(&loaded.r[i]), name, sizeof(name));
        snprintf(p, sizeof(p), "%s/cur/%s", maildir, name);
        if (!exists(p))
            return false;
    }
    return true;
}

// F029 (#516): a message's card work is done in a step of its own (finish_part(), §5a), and the
// link drops right after it, before the session reads again: for each message of a batch. The
// state then names only files that exist, and the next sync completes the folder.
TEST(a_cut_right_after_a_saved_message) {
    for (unsigned k = 1; k <= 4; k++) {
        fresh_card();
        for (uint32_t u = 1; u <= 5; u++)
            add(u, 0, "m");
        cut_at_saved = k;
        CHECK_EQ(sync_once(false), MAIL_SYNC_FAILED);
        cut_at_saved = 0;
        CHECK(records_have_files());
        CHECK_EQ(files_in_sub("/cur"), k);
        CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
        CHECK_EQ(files_in_sub("/cur"), 5u);
        CHECK(records_have_files());
        for (uint32_t u = 1; u <= 5; u++)
            CHECK(on_card(u, 0));
    }
}

TEST(a_lost_state_and_a_new_uidvalidity) {             // find 2
    fresh_card();
    add(1, 0, "a");
    add(2, 0, "b");
    cap = 1;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(on_card(2, 0));
    card_rm(STATE);
    srv.uidvalidity = 1001;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(on_card(2, 0));                               // the new one (UIDVALIDITY 1001)
    CHECK_EQ(files_in_sub("/cur"), 1);                  // the 1000 one is gone
    CHECK_EQ(mail_sync_stats(y)->cleaned, 1);
}

TEST(a_lost_state_and_changed_flags) {
    fresh_card();
    add(1, 0, "a");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    card_rm(STATE);
    srv.msgs[0].flags = IMAP_FLAG_SEEN;                 // downloaded again under another name
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(on_card(1, IMAP_FLAG_SEEN) && !on_card(1, 0));
    CHECK_EQ(files_in_sub("/cur"), 1);
}

TEST(pruned_records_go_before_their_files) {           // find 3
    fresh_card();
    for (uint32_t u = 1; u <= 3; u++)
        add(u, 0, "m");
    cap = 3;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    add(4, 0, "m");                                     // 1 falls below the cap
    unsigned drop_it = FAKE_DROP;
    srv.choose = only_uid_cmds;                         // and the connection drops mid-download
    srv.choose_arg = &drop_it;
    CHECK_EQ(sync_once(false), MAIL_SYNC_FAILED);
    srv.choose = NULL;
    CHECK(records_have_files());                        // no record without its file
    CHECK(load() && mail_fstate_find(&loaded, 1) == NULL);  // 1's record went first
    CHECK(on_card(1, 0));                               // its file is still there...
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(!on_card(1, 0) && on_card(4, 0));             // ...until a sync completes
    CHECK_EQ(files_in_sub("/cur"), 3);
    CHECK(records_have_files());
}

TEST(an_expunge_while_listing_removes_nothing) {       // find 4
    fresh_card();
    for (uint32_t u = 1; u <= 3; u++)
        add(u, 0, "m");
    cap = 8;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    unsigned expunge = FAKE_EXPUNGE;
    srv.choose = only_list_fetch;
    srv.choose_arg = &expunge;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    srv.choose = NULL;
    CHECK(mail_sync_stats(y)->unreliable);
    CHECK_EQ(mail_sync_stats(y)->removed, 0);
    CHECK_EQ(mail_sync_stats(y)->cleaned, 0);
    CHECK_EQ(files_in_sub("/cur"), 3);
    CHECK(records_have_files());
}

// #527 (F041): the account's cap lowered (mail remove, mail add): a state with more records than
// the new cap is loaded a record at a time, the records with local changes kept first and then
// the newest, and the trim counted. It used to be refused as a whole and every queued change lost.
TEST(a_state_over_a_lowered_cap_is_trimmed) {
    fresh_card();
    for (uint32_t u = 1; u <= 20; u++)
        add(u, 0, "m");
    cap = 20;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(load() && loaded.n == 20);
    for (uint32_t u = 1; u <= 2; u++)                   // the two oldest: \Seen, to set
        mail_fstate_find(&loaded, u)->pending = (uint16_t)(IMAP_FLAG_SEEN | (IMAP_FLAG_SEEN << 8));
    static uint8_t buf[MAIL_STATE_FILE_MAX];
    size_t n = mail_fstate_write(&loaded, buf, sizeof(buf));
    CHECK(n > 0 && card_write(STATE, buf, n, false));
    cap = 10;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->trimmed, 10);
    CHECK_EQ(mail_sync_stats(y)->dropped_pending, 0);
    CHECK(!mail_sync_stats(y)->state_broken);
    CHECK(srv.msgs[0].flags & IMAP_FLAG_SEEN);          // the changes were kept and sent
    CHECK(srv.msgs[1].flags & IMAP_FLAG_SEEN);
    CHECK(load() && loaded.n == 10);
    CHECK(records_have_files());
}

// More local changes than the lowered cap holds: the newest of them kept, the oldest dropped and
// counted.
TEST(pending_changes_over_a_lowered_cap) {
    fresh_card();
    for (uint32_t u = 1; u <= 20; u++)
        add(u, 0, "m");
    cap = 20;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(load() && loaded.n == 20);
    for (uint32_t u = 1; u <= 12; u++)                  // 12 changes, a cap of 10
        mail_fstate_find(&loaded, u)->pending = (uint16_t)(IMAP_FLAG_SEEN | (IMAP_FLAG_SEEN << 8));
    static uint8_t buf[MAIL_STATE_FILE_MAX];
    size_t n = mail_fstate_write(&loaded, buf, sizeof(buf));
    CHECK(n > 0 && card_write(STATE, buf, n, false));
    cap = 10;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->trimmed, 10);
    CHECK_EQ(mail_sync_stats(y)->dropped_pending, 2);
    CHECK(!(srv.msgs[0].flags & IMAP_FLAG_SEEN) && !(srv.msgs[1].flags & IMAP_FLAG_SEEN));
    CHECK(srv.msgs[2].flags & IMAP_FLAG_SEEN);          // the newest 10 changes sent
    CHECK(srv.msgs[11].flags & IMAP_FLAG_SEEN);
}

// A state over the cap whose size doesn't match its count, or with a record out of order, is
// not a usable state: the folder starts again (reported), nothing half-kept.
TEST(a_broken_state_over_the_cap) {
    fresh_card();
    for (uint32_t u = 1; u <= 20; u++)
        add(u, 0, "m");
    cap = 20;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    static uint8_t buf[MAIL_STATE_FILE_MAX];
    size_t got = 0;
    CHECK(card_read(STATE, buf, sizeof(buf), &got));
    CHECK(got == MAIL_STATE_HEADER + 20 * MAIL_STATE_RECORD);
    memcpy(buf + MAIL_STATE_HEADER + 5 * MAIL_STATE_RECORD,    // record 5's UID becomes 1:
           buf + MAIL_STATE_HEADER, 4);                         // out of order
    CHECK(card_write(STATE, buf, got, false));
    cap = 10;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(mail_sync_stats(y)->state_broken);
    CHECK_EQ(mail_sync_stats(y)->trimmed, 0);
    CHECK(load() && loaded.n == 10);                    // started again: the newest 10
    CHECK(records_have_files());

    CHECK(card_write(STATE, "xx", 2, true));            // a size that doesn't match its count
    cap = 5;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(mail_sync_stats(y)->state_broken);
}

// A state file that isn't valid starts the folder again, and says so.
TEST(a_broken_state_is_reported) {
    fresh_card();
    add(1, 0, "a");
    cap = 8;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(card_write(STATE, "not a state", 11, false));
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(mail_sync_stats(y)->state_broken);
}

// #531: the state file rewritten from `loaded` (a test editing records as a later phase would).
static void save_loaded(void) {
    static uint8_t buf[MAIL_STATE_FILE_MAX];
    size_t n = mail_fstate_write(&loaded, buf, sizeof(buf));
    CHECK(n > 0);
    CHECK(card_write(STATE, buf, n, false));
}

// Record uid's file in cur/ removed (an rm over SSH, a repair).
static void remove_file_of(uint32_t uid) {
    CHECK(load());
    const mail_rec_t *r = mail_fstate_find(&loaded, uid);
    CHECK(r != NULL);
    char name[64], p[160];
    mail_maildir_name(uid, loaded.uidvalidity, r ? mail_rec_name_flags(r) : 0, name, sizeof(name));
    snprintf(p, sizeof(p), "%s/cur/%s", maildir, name);
    CHECK(card_rm(p));
}

// #531 (F040): a message whose file has gone from cur/ while its record stayed is downloaded
// again by the next sync (it used to count as "already here" for good), its flags as they were.
TEST(a_vanished_file_is_downloaded_again) {
    fresh_card();
    add(1, 0, "a");
    add(2, IMAP_FLAG_SEEN | IMAP_FLAG_FLAGGED, "b");
    add(3, 0, "c");
    cap = 8;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    remove_file_of(2);
    CHECK_EQ(files_in_sub("/cur"), 2);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->refetched, 1);
    CHECK_EQ(mail_sync_stats(y)->downloaded, 1);
    CHECK_EQ(files_in_sub("/cur"), 3);
    CHECK(on_card(2, IMAP_FLAG_SEEN | IMAP_FLAG_FLAGGED));
    CHECK(load() && mail_fstate_find(&loaded, 2) &&
          mail_fstate_find(&loaded, 2)->state == MAIL_REC_STORED &&
          mail_fstate_find(&loaded, 2)->flags == (IMAP_FLAG_SEEN | IMAP_FLAG_FLAGGED));
    CHECK(records_have_files());
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);         // nothing more to do
    CHECK_EQ(mail_sync_stats(y)->refetched, 0);
    CHECK_EQ(mail_sync_stats(y)->downloaded, 0);
}

// A record with a pending flag change whose file has gone: the change still goes to the server
// (the push runs first) and the file comes back.
TEST(a_vanished_file_with_a_pending_change) {
    fresh_card();
    add(1, 0, "a");
    add(2, 0, "b");
    cap = 8;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    remove_file_of(2);
    mail_rec_t *r = mail_fstate_find(&loaded, 2);
    r->pending = (uint16_t)(IMAP_FLAG_SEEN | (IMAP_FLAG_SEEN << 8));   // \Seen, to set
    save_loaded();
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(srv.msgs[1].flags & IMAP_FLAG_SEEN);          // the change reached the server
    CHECK_EQ(mail_sync_stats(y)->refetched, 1);
    CHECK_EQ(files_in_sub("/cur"), 2);
    CHECK(records_have_files());
}

// A record deleted here (DELETE, its file gone by design, the move to Trash pending) isn't a
// missing file: not downloaded again.
TEST(a_pending_delete_is_not_downloaded) {
    fresh_card();
    add(1, 0, "a");
    add(2, 0, "b");
    cap = 8;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    remove_file_of(2);
    mail_rec_t *r = mail_fstate_find(&loaded, 2);
    r->state = MAIL_REC_DELETE;
    save_loaded();
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);         // no Trash here: the delete waits
    CHECK_EQ(mail_sync_stats(y)->downloaded, 0);
    CHECK_EQ(mail_sync_stats(y)->refetched, 0);
    CHECK_EQ(files_in_sub("/cur"), 1);
    CHECK(load() && mail_fstate_find(&loaded, 2) &&
          (mail_fstate_find(&loaded, 2)->state & MAIL_REC_DELETE));
}

// #528 (F049): an OK listing with a row missing can't say what's gone: nothing is removed, and
// the report says why.
TEST(a_short_listing_removes_nothing) {
    fresh_card();
    for (uint32_t u = 1; u <= 3; u++)
        add(u, 0, "m");
    cap = 8;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    unsigned shorted = FAKE_LIST_SHORT;
    srv.choose = only_list_fetch;
    srv.choose_arg = &shorted;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    srv.choose = NULL;
    CHECK(mail_sync_stats(y)->unreliable && mail_sync_stats(y)->short_listing);
    CHECK_EQ(mail_sync_stats(y)->removed, 0);
    CHECK_EQ(mail_sync_stats(y)->cleaned, 0);
    CHECK_EQ(files_in_sub("/cur"), 3);
    CHECK(load() && loaded.n == 3);
}

// #528 (F028): an unreliable listing (an expunge in it) still brings the flags of the messages it
// named: read elsewhere since the last sync, shown read here.
TEST(an_unreliable_listing_still_refreshes_flags) {
    fresh_card();
    for (uint32_t u = 1; u <= 3; u++)
        add(u, 0, "m");
    cap = 8;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    srv.msgs[2].flags |= IMAP_FLAG_SEEN;                // UID 3 read on another device
    unsigned expunge = FAKE_EXPUNGE;
    srv.choose = only_list_fetch;
    srv.choose_arg = &expunge;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    srv.choose = NULL;
    CHECK(mail_sync_stats(y)->unreliable && !mail_sync_stats(y)->short_listing);
    CHECK(load() && mail_fstate_find(&loaded, 3) &&
          (mail_fstate_find(&loaded, 3)->flags & IMAP_FLAG_SEEN));
}

// A file under other flags than its record's (a Maildir client's or an SFTP rename, a rename of
// ours left undone) is its message's only copy: kept, and renamed to its record's name, since the
// state is the truth. A second copy next to the record's own file is deleted.
TEST(a_renamed_file_is_kept_under_its_records_name_and_a_duplicate_deleted) {
    fresh_card();
    add(1, 0, "a");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    char own[160], other[160];
    snprintf(own, sizeof(own), "%s/cur/1.1000.sos:2,", maildir);
    snprintf(other, sizeof(other), "%s/cur/1.1000.sos:2,S", maildir);
    CHECK(card_mv(own, other));               // read elsewhere: renamed with S
    srv.log_len = 0;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->renamed, 1);
    CHECK_EQ(mail_sync_stats(y)->cleaned, 0);
    CHECK_EQ(mail_sync_stats(y)->downloaded, 0);        // kept, not fetched again
    CHECK(exists(own) && !exists(other));
    CHECK(load() && loaded.r[0].flags == 0 && loaded.r[0].pending == 0);
    CHECK(!strstr(srv.log, "STORE"));                   // the rename is no flag change here
    CHECK(records_have_files());
    // A copy under other flags next to the record's own file: deleted.
    CHECK(card_write(other, "", 0, false));
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->cleaned, 1);
    CHECK_EQ(mail_sync_stats(y)->renamed, 0);
    CHECK(exists(own) && !exists(other));
}

// Flags changed on the server: each stored message's file is renamed to them, one a step, and the
// state follows. A rename that fails leaves the file where it was, still found, and the next
// sync's reconcile pass renames it.
TEST(changed_flags_rename_the_files) {
    fresh_card();
    for (uint32_t u = 1; u <= 6; u++)
        add(u, u == 6 ? IMAP_FLAG_SEEN : 0, "m");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);         // nothing new: its steps to compare with
    int steps = last_steps;
    for (unsigned i = 0; i < 4; i++)                    // 1 to 4 read elsewhere
        srv.msgs[i].flags = IMAP_FLAG_SEEN;
    srv.msgs[5].flags = IMAP_FLAG_FLAGGED;              // 6: no longer seen, flagged
    unsigned renames = fs_mem_calls(FS_MEM_RENAME);
    fs_mem_fail(FS_MEM_RENAME, 2, FS_IO);               // the second one's
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->renamed, 5);           // four at the listing, one by the reconcile
    // A step each. Over ext4 the pass may meet the file it renamed again under its new name
    // (a listing in hash order): one more step, and nothing done in it.
    CHECK(last_steps >= steps + 5 && last_steps <= steps + 6);
    // Five at the listing (one refused), that one again in the reconcile pass, and the state's:
    // the renames ask for no save of their own.
    CHECK_EQ(fs_mem_calls(FS_MEM_RENAME) - renames, 5 + 1 + 1);
    for (uint32_t u = 1; u <= 4; u++)
        CHECK(on_card(u, IMAP_FLAG_SEEN) && !on_card(u, 0));
    CHECK(on_card(5, 0) && on_card(6, IMAP_FLAG_FLAGGED) && !on_card(6, IMAP_FLAG_SEEN));
    CHECK_EQ(files_in_sub("/cur"), 6);
    CHECK(records_have_files() && files_are_their_messages());
    renames = fs_mem_calls(FS_MEM_RENAME);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);         // nothing changed: nothing renamed
    CHECK_EQ(mail_sync_stats(y)->renamed, 0);
    CHECK_EQ(fs_mem_calls(FS_MEM_RENAME) - renames, 1); // the state's
}

static unsigned refuse_store(void *arg, const char *cmd) {
    (void)arg;
    return !strcmp(cmd, "UID STORE") ? FAKE_REFUSE : 0;
}

// A local change not yet sent is in the name too: flags changed on the server meanwhile rename
// the file to both.
TEST(a_file_is_named_by_the_servers_flags_and_the_change_not_yet_sent) {
    fresh_card();
    add(1, 0, "a");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(load());
    loaded.r[0].pending = (uint16_t)(IMAP_FLAG_SEEN | (IMAP_FLAG_SEEN << 8));  // \Seen, to set
    save_loaded();                                      // saved, cut before its rename
    srv.msgs[0].flags = IMAP_FLAG_FLAGGED;              // flagged elsewhere
    srv.choose = refuse_store;                          // and the change stays waiting
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    srv.choose = NULL;
    CHECK(load() && loaded.r[0].pending == 0x0101 && loaded.r[0].flags == IMAP_FLAG_FLAGGED);
    CHECK(on_card(1, IMAP_FLAG_SEEN | IMAP_FLAG_FLAGGED));
    CHECK_EQ(files_in_sub("/cur"), 1);
}

// #433: the data goes to the card in 4 KB blocks; messages across and exactly on a block edge
// come out byte for byte.
TEST(large_messages_through_the_write_buffer) {
    fresh_card();
    fake_imap_add_sized(&srv, 1, 0, 10000);
    fake_imap_add_sized(&srv, 2, 0, MAIL_SYNC_WRITE_BUF * 2);
    fake_imap_add_sized(&srv, 3, 0, 1);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->downloaded, 3);
    static char want[16384], got[16384];
    for (unsigned i = 0; i < 3; i++) {
        size_t n = 0;
        const char *body = fake_imap_body(&srv, i, want, &n);
        char name[64], p[160];
        mail_maildir_name(srv.msgs[i].uid, srv.uidvalidity, 0, name, sizeof(name));
        snprintf(p, sizeof(p), "%s/cur/%s", maildir, name);
        size_t r = 0;
        fs_stat_t st;
        CHECK(fs_stat(&FS_SYSTEM, p, &st) == FS_OK);
        CHECK_EQ(st.size, n);
        CHECK(card_read(p, got, sizeof(got), &r));
        CHECK_EQ(r, n);
        CHECK(!memcmp(got, body, n));
    }
}

// After a lost state, a message whose file is in cur/ under its exact name isn't downloaded
// again; nor does a refused download (NO: gone?) then cost the file that's there.
TEST(a_lost_state_keeps_what_is_there) {
    fresh_card();
    add(1, 0, "a");
    add(2, IMAP_FLAG_SEEN, "b");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    card_rm(STATE);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->downloaded, 0);
    CHECK_EQ(mail_sync_stats(y)->adopted, 2);
    CHECK_EQ(files_in_sub("/cur"), 2);
    CHECK(records_have_files());
    card_rm(STATE);
    srv.lie = FAKE_FETCH_NO;                            // the server would refuse every download
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    srv.lie = 0;
    CHECK_EQ(mail_sync_stats(y)->adopted, 2);
    CHECK(on_card(1, 0) && on_card(2, IMAP_FLAG_SEEN));
}

// Build Improvements' fuzzer: a file renamed to other flags (D) and the state lost; the server
// still lists the message without them. After the sync, cur/ names exactly the records' files.
TEST(a_renamed_file_and_a_lost_state) {
    fresh_card();
    add(1, 0, "a");
    cap = 3;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    char from[160], to[160];
    snprintf(from, sizeof(from), "%s/cur/1.1000.sos:2,", maildir);
    snprintf(to, sizeof(to), "%s/cur/1.1000.sos:2,D", maildir);
    CHECK(card_mv(from, to));
    card_rm(STATE);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    printf("  downloaded %u adopted %u cleaned %u\n", (unsigned)mail_sync_stats(y)->downloaded,
           (unsigned)mail_sync_stats(y)->adopted, (unsigned)mail_sync_stats(y)->cleaned);
    CHECK(records_have_files());
    CHECK_EQ(files_in_sub("/cur"), 1);
}

// The card changed under the sync (taken out, then it or another one mounted): the sync fails at
// its next step and writes nothing to the card now in: no state, no tmp/ cleanup, no unlink of
// a download it had open on the old one.
TEST(a_changed_card_is_never_written) {
    for (unsigned steps = 0; steps < 6; steps++) {
        holds_see_swap = steps >= 3;                    // both ways the holds can end (#849)
        fresh_card();
        for (uint32_t u = 1; u <= 5; u++)
            add(u, 0, "m");
        with_gen = true;
        gen_now = gen_begun = 7;
        swap_at = 1;
        swap_steps = steps % 3;                         // between messages and inside one
        CHECK_EQ(sync_once(false), MAIL_SYNC_FAILED);
        CHECK(swapped);
        CHECK(strstr(mail_sync_error(y), "the card changed during the sync") != NULL);
        CHECK(card_unchanged());
        mail_sync_end(y);                               // again: still nothing
        CHECK(!mail_sync_save_now(y));
        CHECK(card_unchanged());
        CHECK_EQ(stub_holders, 0);
        CHECK_EQ(stub_bad_releases, 0);
        holds_see_swap = false;
        swap_back();
        swap_at = 0;
    }

    fresh_card();                                       // changed before the folder began
    add(1, 0, "m");
    gen_now = 8;
    gen_begun = 7;
    card_mark();
    CHECK_EQ(sync_once(false), MAIL_SYNC_FAILED);
    CHECK(card_unchanged());
    gen_begun = 8;                                      // the next sync, on this card
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(on_card(1, 0));
    with_gen = false;
}

// The card's reason in the words of fs_strerror() (#1371): what to do about a read-only card, and
// memory the file system hasn't got.
static const struct {
    fs_err_t err;
    const char *words;
} reasons[] = {
    {FS_ROFS, "the card is read-only after an error: sd unmount, then sd mount"},
    {FS_NOMEM, "not enough memory for the file system"},
    {FS_BUSY, "in use by another command"},
    {FS_STALE, "The file/directory object is invalid"},
};

TEST(a_refused_write_says_the_cards_reason) {
    for (size_t i = 0; i < sizeof(reasons) / sizeof(reasons[0]); i++) {
        fresh_card();
        add(1, 0, "a");
        fs_mem_fail(FS_MEM_WRITE, 1, reasons[i].err);       // the message's file
        CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
        const char *why = mail_sync_stats(y)->stop_why;
        CHECK(why && !strcmp(why, reasons[i].words));
        fresh_card();
        add(1, 0, "a");
        fs_mem_fail(FS_MEM_RENAME, 2, reasons[i].err);      // the message's is the 1st: the state's
        CHECK_EQ(sync_once(false), MAIL_SYNC_FAILED);
        char want[160];
        snprintf(want, sizeof(want), "the folder's state can't be saved: %s", reasons[i].words);
        CHECK(!strcmp(mail_sync_error(y), want));
    }
}

// A state file that's there but can't be read fails the folder; it doesn't start again (an
// empty state saved over it would lose local changes not yet pushed).
TEST(an_unreadable_state_fails_the_folder) {
    fresh_card();
    add(1, 0, "a");
    add(2, 0, "b");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    add(3, 0, "c");
    fs_file_t hold;                                     // open for writing: the layer refuses
    CHECK(fs_open(&hold, &FS_SYSTEM, STATE, FS_O_WRITE) == FS_OK);
    CHECK_EQ(sync_once(false), MAIL_SYNC_FAILED);
    CHECK(strstr(mail_sync_error(y), "the folder's state can't be read") != NULL);
    fs_close(&hold);
    CHECK(load());
    CHECK_EQ(loaded.n, 2);                              // as it was
    CHECK(!on_card(3, 0));
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(load());
    CHECK_EQ(loaded.n, 3);
}

// Everything under `dir`, as one number: each entry's path, kind, size and bytes, whatever the
// order the directory gives them in. `*n` counts the entries.
static uint64_t tree_sum(const char *dir, unsigned *n) {
    static uint8_t data[FAKE_IMAP_TEXT_MAX + MAIL_STATE_FILE_MAX];
    fs_dir_t d;
    fs_stat_t st;
    uint64_t sum = 0;
    if (fs_opendir(&d, &FS_SYSTEM, dir) != FS_OK)
        return 0;
    while (fs_readdir(&d, &st) == FS_OK && st.name[0]) {
        char p[320];
        snprintf(p, sizeof(p), "%s/%s", dir, st.name);
        uint64_t h = 1469598103934665603ull;
        for (const char *c = p; *c; c++)
            h = (h ^ (uint8_t)*c) * 1099511628211ull;
        h = (h ^ st.kind) * 1099511628211ull;
        (*n)++;
        if (st.kind == FS_KIND_DIR) {
            h += tree_sum(p, n);
        } else {
            size_t got = 0;
            CHECK(card_read(p, data, sizeof(data), &got));
            for (size_t i = 0; i < got; i++)
                h = (h ^ data[i]) * 1099511628211ull;
            h = (h ^ got) * 1099511628211ull;
        }
        sum += h;
    }
    fs_closedir(&d);
    return sum;
}

// A leftover of a cut download in tmp/ and no new/: what a sync's first steps would remove and
// make (step_clean, step_dirs), so a folder that is refused must show both as they were.
static void untidy_folder(void) {
    char p[160];
    snprintf(p, sizeof(p), "%s/tmp/batch.part", maildir);
    CHECK(card_write(p, "half", 4, false));
    snprintf(p, sizeof(p), "%s/new", maildir);
    CHECK(card_rm(p));
}

// A state of another version of SOS is not a broken state: the folder fails and is not started
// again. The form before #1230 is an older SOS's, any other "SOSMST" another version's. The
// whole tree stays as it is (the state's bytes, the files, a leftover in tmp/, a missing new/),
// and the server isn't asked about the folder at all, whatever the state had waiting and
// whatever the server has dropped since. The same when the state is larger than the account
// keeps (the trimmed load).
TEST(an_older_state_fails_the_folder_and_is_left_alone) {
    fresh_card();
    for (uint32_t u = 1; u <= 6; u++)
        add(u, 0, "m");
    cap = 8;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(load() && loaded.n == 6);
    loaded.r[0].pending = IMAP_FLAG_SEEN | IMAP_FLAG_SEEN << 8;     // a flag change waiting
    loaded.r[1].state = MAIL_REC_DELETE;                            // and a delete
    save_loaded();
    static uint8_t was[MAIL_STATE_FILE_MAX];
    size_t n_was = 0;
    CHECK(card_read(STATE, was, sizeof(was), &n_was));
    untidy_folder();
    drop(3);                                // gone on the server: its file would be removed
    add(7, 0, "new");
    static const char *const form[] = {"SOSMST1\n", "SOSMST3\n"};
    static const char *const words[] = {"stored by an older SOS", "another version of SOS"};
    for (int pass = 0; pass < 4; pass++) {
        memcpy(was, form[pass / 2], 8);
        CHECK(card_write(STATE, was, n_was, false));
        unsigned n_before = 0, n_after = 0;
        uint64_t before = tree_sum("/var/mail", &n_before);
        cap = pass % 2 ? 4 : 8;             // 4: fewer than the state holds
        srv.log_len = 0;
        srv.log[0] = '\0';
        CHECK_EQ(sync_once(false), MAIL_SYNC_FAILED);
        CHECK(strstr(mail_sync_error(y), words[pass / 2]) != NULL);
        CHECK(tree_sum("/var/mail", &n_after) == before);
        CHECK(n_before == n_after && n_before >= 6 + 4);
        CHECK_EQ(files_in_sub("/cur"), 6u);
        CHECK_EQ(files_in_sub("/tmp"), 1u);
        CHECK(on_card(3, 0) && !on_card(7, 0));
        CHECK(!strstr(srv.log, "EXAMINE") && !strstr(srv.log, "SELECT") &&
              !strstr(srv.log, "STORE") && !strstr(srv.log, "EXPUNGE") &&
              !strstr(srv.log, "APPEND") && !strstr(srv.log, "MOVE") && !strstr(srv.log, "COPY"));
    }
    cap = 8;
}

// The files of cur/, renamed from this form's names to those of before #1230 (";2," for ":2,").
static unsigned names_as_before(void) {
    fs_dir_t d;
    static fs_stat_t st;
    static char names[16][MAIL_FILE_NAME_MAX + 1];
    char dir[160], from[1024], to[1024];            // room for any name (the Fortify build asks)
    unsigned n = 0;
    snprintf(dir, sizeof(dir), "%s/cur", maildir);
    if (fs_opendir(&d, &FS_SYSTEM, dir) != FS_OK)
        return 0;
    while (n < 16 && fs_readdir(&d, &st) == FS_OK && st.name[0])
        if (strstr(st.name, ".sos:2,") && strlen(st.name) < sizeof(names[0]))
            strcpy(names[n++], st.name);
    fs_closedir(&d);
    for (unsigned i = 0; i < n; i++) {
        snprintf(from, sizeof(from), "%s/%s", dir, names[i]);
        snprintf(to, sizeof(to), "%s/%s", dir, names[i]);
        *strstr(to, ".sos:2,") = '\0';
        snprintf(to + strlen(to), sizeof(to) - strlen(to), ".sos;2,%s",
                 strstr(names[i], ":2,") + 3);
        CHECK(card_mv(from, to));
    }
    return n;
}

// An older SOS's files whose state is gone (its directory removed, say): still its mail. The
// folder is refused before anything is made, removed or asked of the server: no state is
// written, no message fetched again beside files that nothing would ever remove. The look goes
// past other people's files, one a step.
TEST(old_names_without_a_state_are_refused_and_left_alone) {
    fresh_card();
    for (uint32_t u = 1; u <= 4; u++)
        add(u, u == 2 ? IMAP_FLAG_SEEN : 0, "m");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    int plain = last_steps;
    CHECK_EQ(names_as_before(), 4u);
    char p[160];
    for (int pass = 0; pass < 3; pass++) {
        if (pass == 0) {
            CHECK(card_rm(STATE));
            untidy_folder();
        }
        if (pass == 1)
            CHECK(card_write(STATE, "", 0, false));     // a state that is no state: the same
        if (pass == 2) {
            CHECK(card_rm(STATE));
            snprintf(p, sizeof(p), "%s/cur/notes.txt", maildir);
            CHECK(card_write(p, "mine", 4, false));     // someone's own files among them
            snprintf(p, sizeof(p), "%s/cur/1700000000.M1P1.host;2,S", maildir);
            CHECK(card_write(p, "other", 5, false));
        }
        unsigned n_before = 0, n_after = 0;
        uint64_t before = tree_sum("/var/mail", &n_before);
        srv.log_len = 0;
        srv.log[0] = '\0';
        CHECK_EQ(sync_once(false), MAIL_SYNC_FAILED);
        CHECK(!strcmp(mail_sync_error(y), MAIL_OLD_STATE));
        CHECK(last_steps < plain);
        CHECK(tree_sum("/var/mail", &n_after) == before && n_after == n_before);
        CHECK_EQ(files_in_sub("/tmp"), 1u);
        CHECK(!strstr(srv.log, "EXAMINE") && !strstr(srv.log, "SELECT") &&
              !strstr(srv.log, "FETCH"));
    }
    CHECK(!exists(STATE));
}

// This form's files with no state are a first sync cut before its first save (or a state lost):
// the sync goes on and adopts them. So does a folder with only someone's own files in cur/, a
// name of another program's with ';' among them: neither is an older SOS's mail.
TEST(new_names_or_foreign_ones_without_a_state_are_synced) {
    fresh_card();
    for (uint32_t u = 1; u <= 4; u++)
        add(u, 0, "m");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(card_rm(STATE));
    srv.log_len = 0;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->downloaded, 0);        // adopted by name
    CHECK(load() && loaded.n == 4 && records_have_files());
    CHECK_EQ(files_in_sub("/cur"), 4u);

    fresh_card();
    add(1, 0, "m");
    char p[160];
    CHECK(fs_mkdir(&FS_SYSTEM, "/var/mail/work") == FS_OK);
    snprintf(p, sizeof(p), "%s/cur", maildir);
    CHECK(fs_mkdir(&FS_SYSTEM, p) == FS_OK);
    own_paths(who->uid, "/var/mail/work", p, NULL);
    snprintf(p, sizeof(p), "%s/cur/notes.txt", maildir);
    CHECK(card_write(p, "mine", 4, false));
    snprintf(p, sizeof(p), "%s/cur/1700000000.M1P1.host;2,S", maildir);
    CHECK(card_write(p, "other", 5, false));
    snprintf(p, sizeof(p), "%s/cur/1.1000.sos;2,X", maildir);   // no flags SOS ever wrote
    CHECK(card_write(p, "odd", 3, false));
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->downloaded, 1);
    CHECK_EQ(files_in_sub("/cur"), 4u);                 // the three left alone, and the message
    CHECK(on_card(1, 0) && exists(p));
}

// Every STORED record's file is under exactly the name its record gives, and cur/ holds no
// other file.
static bool records_name_their_files(void) {
    unsigned stored = 0;
    if (!load())
        return false;
    for (uint32_t i = 0; i < loaded.n; i++) {
        if (!(loaded.r[i].state & MAIL_REC_STORED))
            continue;
        stored++;
        if (!on_card(loaded.r[i].uid, mail_rec_name_flags(&loaded.r[i])))
            return false;
    }
    return files_in_sub("/cur") == stored;
}

// The listing's renames don't run ahead of the saved state: Ctrl-C, the time limit, or the
// link gone between two of them, or during the downloads after them, leaves every record
// naming its file. Only a power cut can part them (the sweeps). The next sync finishes.
TEST(a_sync_cut_at_the_listings_renames_leaves_every_record_naming_its_file) {
    for (int how = 0; how < 5; how++) {
        // All but one of the folder's messages are read elsewhere. In the last case that is
        // enough renames for the periodic save, which then comes before the link goes: the
        // failure has nothing left to save, and doesn't save again.
        const unsigned old = how == 4 ? MAIL_SYNC_SAVE_EVERY + 1 : 5, read = old - 1;
        const bool in_download = how >= 3;
        fresh_card();
        for (uint32_t u = 1; u <= old; u++)
            add(u, 0, "m");
        CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
        for (unsigned i = 0; i < read; i++)
            srv.msgs[i].flags = IMAP_FLAG_SEEN;
        add(old + 1, 0, "new");
        unsigned drop_it = FAKE_DROP;
        time_limit_ms = how == 2 ? 600000 : 0;
        switch (how) {
        case 0: stop_at_renamed = 2; break;             // Ctrl-C after the second rename
        case 1: close_at_renamed = 2; break;            // the link gone there
        case 2: late_at_renamed = 2; break;             // the time limit there
        default:                                        // the link gone during the download
            srv.choose = only_uid_cmds;
            srv.choose_arg = &drop_it;
            break;
        }
        unsigned renames = fs_mem_calls(FS_MEM_RENAME);
        mail_sync_result_t r = sync_once(false);
        srv.choose = NULL;
        stop_at_renamed = close_at_renamed = late_at_renamed = 0;
        time_limit_ms = 0;
        const unsigned renamed = in_download ? read : 2;
        // The files renamed, and the state's save: once.
        CHECK_EQ(fs_mem_calls(FS_MEM_RENAME) - renames, renamed + 1u);
        const mail_sync_stats_t *st = mail_sync_stats(y);
        CHECK_EQ(r, how == 1 || in_download ? MAIL_SYNC_FAILED : MAIL_SYNC_DONE);
        CHECK_EQ(st->renamed, renamed);
        if (how == 0 || how == 2) {
            CHECK(st->stopped);
            CHECK(!strcmp(st->stop_why, how == 0 ? "stopped" : MAIL_SYNC_DEADLINE_WHY));
        }
        CHECK(records_name_their_files());
        unsigned seen = 0;
        for (uint32_t i = 0; i < loaded.n; i++)
            seen += (loaded.r[i].flags & IMAP_FLAG_SEEN) != 0;
        CHECK_EQ(seen, renamed);
        CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);     // and the next one finishes
        CHECK_EQ(mail_sync_stats(y)->renamed, read - renamed);
        CHECK(records_name_their_files() && loaded.n == old + 1);
        for (uint32_t u = 1; u <= read; u++)
            CHECK(on_card(u, IMAP_FLAG_SEEN));
    }
}

// The sync's open download and the directory it walks hold the files layer (#849); a cancel
// mid-download (the job's end: mail_sync_save_now(), then mail_sync_end()) gives them back.
TEST(the_open_files_hold_the_files_layer) {
    fresh_card();
    for (uint32_t u = 1; u <= 3; u++)
        add(u, 0, "m");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(most_holders >= 1);

    fresh_card();
    for (uint32_t u = 1; u <= 3; u++)
        add(u, 0, "m");
    fake_imap_connect(&srv);
    mail_io_t io = fake_imap_io(&srv);
    CHECK(mail_session_start(&sess, &io, "me", "pw", 2, now));
    for (int i = 0; i < 1000 && mail_session_step(&sess, now) != MAIL_S_READY; i++)
        ;
    free(y);
    y = malloc(mail_sync_size(cap));
    mail_sync_opts_t o = {.who = &FS_USER, .folder = "INBOX", .folder_len = 5, .maildir = maildir,
                          .state_file = state_file, .cap = cap};
    CHECK(mail_sync_start(y, &sess, &o));
    bool held = false;
    for (int i = 0; i < 100000 && !held; i++) {
        if (mail_sync_step(y, now) != MAIL_SYNC_RUNNING)
            break;
        held = stub_holders > 0 && mail_sync_stats(y)->downloaded >= 1;
    }
    CHECK(held);                                        // stopped with a download open
    mail_sync_save_now(y);
    mail_sync_end(y);
    CHECK_EQ(stub_holders, 0);
    CHECK_EQ(stub_bad_releases, 0);
    CHECK_EQ(files_in_sub("/tmp"), 0);
}

// The whole sync holds the files layer, not only its open files: from its first step to the
// state's save no main-loop pass lets `sd unmount` through (after the last message, with no
// batch.part open, one landed and the state was lost: "the folder's state can't be saved: no
// card"). It is tried after every step; the only ones that go through come after the save.
TEST(sd_unmount_is_refused_until_the_state_is_saved) {
    for (unsigned n = 1; n <= 7; n += 3) {              // one batch, and a second behind it
        fresh_card();
        for (uint32_t u = 1; u <= n; u++)
            add(u, 0, "m");
        probe_unmount = true;
        probe_expect = probe_top = n;
        CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
        CHECK(unmount_refused > n);                     // at every step there was
        CHECK_EQ(unmount_unsaved, 0);                   // none went through before the save
        CHECK(state_has_all(n, n));
        CHECK_EQ(mail_sync_stats(y)->downloaded, n);
        for (uint32_t u = 1; u <= n; u++)
            CHECK(on_card(u, 0));
        CHECK_EQ(files_in_sub("/tmp"), 0);
    }
    // The next sync, from an old state of 4 records: 2 gone, 5 and 6 new (5 records after; the
    // old state, and the one saved after the prune, hold fewer).
    fresh_card();
    for (uint32_t u = 1; u <= 4; u++)
        add(u, 0, "m");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(state_has_all(4, 4));
    drop(2);
    add(5, 0, "m");
    add(6, 0, "m");
    probe_unmount = true;
    probe_expect = 5;
    probe_top = 6;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(unmount_refused > 5);
    CHECK_EQ(unmount_unsaved, 0);
    CHECK(state_has_all(5, 6));
    CHECK(!on_card(2, 0) && on_card(5, 0) && on_card(6, 0));
}

// Whatever ends the sync gives its hold back, with no help from the caller's own cleanup: a
// cancel before the first step, one at every step after (Ctrl-C: mail_cmd.c's sync_end() saves
// what came, then ends it; with the card gone it only ends it), and the card changing under it.
TEST(every_way_a_sync_ends_gives_its_hold_back) {
    fresh_card();
    for (uint32_t u = 1; u <= 5; u++)
        add(u, 0, "m");
    sync_begin();                                       // before any step: nothing held yet
    CHECK(!mail_sync_save_now(y));
    CHECK_EQ(stub_holders, 0);
    mail_sync_end(y);
    CHECK_EQ(stub_holders, 0);
    CHECK_EQ(stub_bad_releases, 0);

    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    int steps = last_steps;
    CHECK(steps > 10);
    unsigned held = 0, saved_ones = 0;
    for (int how = 0; how < 2; how++) {                 // 0: save_now() then end; 1: end only
        for (int k = 1; k <= steps; k++) {
            fresh_card();
            for (uint32_t u = 1; u <= 5; u++)
                add(u, 0, "m");
            sync_begin();
            mail_sync_result_t r = MAIL_SYNC_RUNNING;
            for (int i = 0; i < k && r == MAIL_SYNC_RUNNING; i++)
                r = mail_sync_step(y, now);
            if (r != MAIL_SYNC_RUNNING) {               // it ended by itself first
                CHECK_EQ(stub_holders, 0);
                mail_sync_end(y);
                CHECK_EQ(stub_holders, 0);
                continue;
            }
            if (stub_holders > 0)
                held++;
            if (how == 0 && mail_sync_save_now(y)) {
                saved_ones++;
                CHECK_EQ(stub_holders, 0);              // its save was the last write
            }
            mail_sync_end(y);
            CHECK_EQ(stub_holders, 0);
            CHECK_EQ(stub_bad_releases, 0);
            CHECK_EQ(files_in_sub("/tmp"), 0);
        }
    }
    CHECK(held > 20);                                   // it did hold, from the first step on
    CHECK(saved_ones > 10);

    // The card changed, and the cancel is the first to find out (no step in between): nothing
    // is saved (a_changed_card_is_never_written looks at the card), and the hold is given back
    // there, not left to the end.
    with_gen = true;
    for (int k = 1; k <= steps; k += 3) {
        fresh_card();
        for (uint32_t u = 1; u <= 5; u++)
            add(u, 0, "m");
        gen_now = gen_begun = 7;
        sync_begin();
        mail_sync_result_t r = MAIL_SYNC_RUNNING;
        for (int i = 0; i < k && r == MAIL_SYNC_RUNNING; i++)
            r = mail_sync_step(y, now);
        if (r == MAIL_SYNC_RUNNING) {
            gen_now++;
            CHECK(!mail_sync_save_now(y));
            CHECK_EQ(stub_holders, 0);
        }
        mail_sync_end(y);
        CHECK_EQ(stub_holders, 0);
        CHECK_EQ(stub_bad_releases, 0);
    }
    with_gen = false;
}

// A save that fails for another reason leaves the folder as it was and nothing a next sync would
// mishandle: no record of a message that isn't there, and the files that came (their records
// unsaved) are met again, not kept twice or left behind.
TEST(a_failed_save_leaves_the_folder_consistent) {
    for (int old = 0; old <= 1; old++) {
        fresh_card();
        if (old) {
            add(1, 0, "a");
            add(2, IMAP_FLAG_SEEN, "b");
            CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
        }
        unsigned base = old ? 2 : 0;
        add(10, 0, "c");
        add(11, IMAP_FLAG_FLAGGED, "d");
        add(12, 0, "e");
        // The renames of the three into cur/, then the state's: that one fails.
        fs_mem_fail(FS_MEM_RENAME, 4, FS_IO);
        CHECK_EQ(sync_once(false), MAIL_SYNC_FAILED);
        CHECK(strstr(mail_sync_error(y), "the folder's state can't be saved") != NULL);
        if (old) {
            CHECK(load());
            CHECK_EQ(loaded.n, base);                   // as it was: no record of a new one
        } else {
            CHECK(!load());                             // none yet
        }
        CHECK_EQ(files_in_sub("/tmp"), 0);
        // The files that came are in cur/, named for their messages, and nothing else is.
        CHECK(on_card(10, 0) && on_card(11, IMAP_FLAG_FLAGGED) && on_card(12, 0));
        CHECK_EQ(files_in_sub("/cur"), base + 3);
        // The next sync meets them again: all there once, recorded, and no file twice.
        srv.msgs[old ? 3 : 1].flags |= IMAP_FLAG_SEEN;      // 11's flags moved on meanwhile
        CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
        CHECK(load());
        CHECK_EQ(loaded.n, base + 3);
        CHECK_EQ(files_in_sub("/cur"), base + 3);
        CHECK_EQ(files_in_sub("/tmp"), 0);
        CHECK(on_card(10, 0) && on_card(12, 0));
        CHECK(!on_card(11, IMAP_FLAG_FLAGGED) || !on_card(11, IMAP_FLAG_FLAGGED | IMAP_FLAG_SEEN));
        CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);     // and settled: nothing more to do
        CHECK_EQ(mail_sync_stats(y)->downloaded, 0);
        CHECK_EQ(files_in_sub("/cur"), base + 3);
    }
}

TEST(other_files_are_left_alone) {
    fresh_card();
    add(1, 0, "a");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    char p[160];
    snprintf(p, sizeof(p), "%s/cur/notes.txt", maildir);
    CHECK(card_write(p, "", 0, false));
    srv.n = 0;                                          // the folder emptied: 1's file goes
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(exists(p));                                   // not a name of ours
    CHECK(!on_card(1, 0));
}

// --- the summary index (#961) -------------------------------------------------------------------

#define IDX     "/var/mail/_state/work/INBOX.idx"
#define IDX_NEW "/var/mail/_state/work/INBOX.idx.new"

// The summary `mail list` makes of record r's file: its first 16 KB through the scan.
// A record's file read: under the name its flags give or, when a sync was cut between a rename
// and the state's save, under other flags (as mail_rec_file() finds it). The record's own name
// is read at once; the others are looked for only when it isn't there. False if there is none.
static bool rec_read(const mail_rec_t *r, char *buf, size_t room, size_t *got) {
    char name[MAIL_FILE_NAME_MAX + 1], p[160];
    unsigned own = mail_rec_name_flags(r);
    for (unsigned k = 0; k <= 32; k++) {
        if (k && k - 1 == own)
            continue;
        mail_maildir_name(r->uid, loaded.uidvalidity, k ? k - 1 : own, name, sizeof(name));
        snprintf(p, sizeof(p), "%s/cur/%s", maildir, name);
        if ((k == 0 || exists(p)) && card_read(p, buf, room, got))
            return true;
    }
    return false;
}

static bool summary_of_file(const mail_rec_t *r, mail_summary_t *out) {
    static char buf[MAIL_HDR_WINDOW];
    size_t got = 0;
    if (!rec_read(r, buf, sizeof(buf), &got))
        return false;
    mail_hdr_scan_t s;
    mail_hdr_scan_init(&s);
    mail_hdr_scan_feed(&s, buf, got);
    mail_hdr_scan_finish(&s);
    mail_summary_make(&s, out);
    return true;
}

// Power-cut checks: a record is compared with its file only while the file is still the server's
// message. A cut after a download's rename but before its data reached the card leaves the file
// damaged (no journal keeps the data, #357): the index then has the message's true summary, which
// the file no longer gives.
static bool skip_damaged;

static bool file_is_message(const mail_rec_t *m) {
    static char buf[FAKE_IMAP_TEXT_MAX + 1];
    size_t got = 0;
    if (!rec_read(m, buf, sizeof(buf) - 1, &got))
        return false;
    for (unsigned i = 0; i < srv.n; i++)
        if (srv.msgs[i].uid == m->uid)
            return got == strlen(srv.msgs[i].text) && !memcmp(buf, srv.msgs[i].text, got);
    return false;
}

// The .idx has `want` records (all the STORED ones: -1; any number: -2, a .idx.new allowed),
// each of a STORED record, in UID order, each what the message's file gives; no .idx.new is left.
static bool index_check(int want) {
    static uint8_t buf[MAIL_INDEX_HEADER + MAIL_INDEX_RECORD * MAIL_STATE_MAX];
    if (!load())
        return want == -2;                  // no state (a cut before the first): nothing listed
    if (want != -2 && exists(IDX_NEW))
        return false;
    uint32_t stored = 0;
    for (uint32_t i = 0; i < loaded.n; i++)
        stored += (loaded.r[i].state & MAIL_REC_STORED) != 0;
    size_t got = 0;
    if (!card_read(IDX, buf, sizeof(buf), &got))
        return want == -2 || (want <= 0 && stored == 0);
    uint32_t uv = 0, n = 0, last = 0;
    if (got < MAIL_INDEX_HEADER || mail_index_header_parse(buf, &uv, &n) ||
        uv != loaded.uidvalidity || !mail_index_size_ok(got, n) ||
        (want != -2 && n != (want < 0 ? stored : (uint32_t)want)))
        return false;
    for (uint32_t k = 0; k < n; k++) {
        mail_index_rec_t r;
        mail_summary_t s;
        if (mail_index_rec_parse(buf + MAIL_INDEX_HEADER + k * MAIL_INDEX_RECORD, &r) ||
            r.uid <= last)
            return false;
        last = r.uid;
        const mail_rec_t *m = mail_fstate_find(&loaded, r.uid);
        if (skip_damaged && m && (m->state & MAIL_REC_STORED) && !file_is_message(m))
            continue;
        if (!m || !(m->state & MAIL_REC_STORED) || !summary_of_file(m, &s) ||
            s.has_date != r.s.has_date || s.date != r.s.date || strcmp(s.from, r.s.from) ||
            strcmp(s.subject, r.s.subject))
            return false;
    }
    return true;
}

static bool index_is_complete(int want) {
    return index_check(want);
}

static void put_file(const char *p, const void *data, size_t n) {
    CHECK(card_write(p, data, n, false));
}

static void add_n(uint32_t from, uint32_t n) {
    char subj[32];
    for (uint32_t u = from; u < from + n; u++) {
        snprintf(subj, sizeof(subj), "s%u", (unsigned)u);
        add(u, 0, subj);
    }
}

// Downloads make their records; the index follows the folder, rewritten only when it changes.
TEST(the_index_follows_the_folder) {
    fresh_card();
    add(10, IMAP_FLAG_SEEN, "one");
    add(11, 0, "=?UTF-8?Q?Jos=C3=A9?=");
    add(12, 0, "three");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->index_made, 3);
    CHECK_EQ(mail_sync_stats(y)->index_backfilled, 0);
    CHECK_EQ(mail_sync_stats(y)->index_records, 3);
    CHECK(index_is_complete(3));
    drop(11);
    add(13, 0, "four");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->index_made, 1);
    CHECK(index_is_complete(3));                        // 11's record dropped, 13's in
    fs_stat_t before, after;
    CHECK(fs_stat(&FS_SYSTEM, IDX, &before) == FS_OK);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);         // nothing new
    CHECK_EQ(mail_sync_stats(y)->index_records, 3);
    CHECK(fs_stat(&FS_SYSTEM, IDX, &after) == FS_OK);
    CHECK_EQ(before.size, after.size);
    CHECK(index_is_complete(3));
    // A header-only message (over the size cap) has its record too.
    size_cap = 60;
    add(14, 0, "big");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->header_only, 1);
    CHECK(index_is_complete(4));
}

// A delete or a move that waits keeps its summary, which nothing could make again: its file has gone.
TEST(the_index_keeps_what_waits_to_be_sent) {
    static const uint8_t waits[] = {MAIL_REC_DELETE, MAIL_REC_MOVE};
    for (unsigned k = 0; k < 2; k++) {
        fresh_card();
        add_n(1, 4);
        CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
        CHECK(index_is_complete(4));
        CHECK(load());
        mail_rec_t *m = mail_fstate_find(&loaded, 2);
        char name[MAIL_FILE_NAME_MAX + 1], p[160];
        mail_maildir_name(2, loaded.uidvalidity, mail_rec_name_flags(m), name, sizeof(name));
        snprintf(p, sizeof(p), "%s/cur/%s", maildir, name);
        CHECK_EQ(fs_remove(&FS_SYSTEM, p), FS_OK);
        m->state = waits[k];                            // no Trash and no targets: it can't be sent
        static uint8_t buf[MAIL_STATE_FILE_MAX];
        size_t n = mail_fstate_write(&loaded, buf, sizeof(buf));
        CHECK(n > 0 && card_write(STATE, buf, n, false));
        for (uint32_t more = 5; more <= 6; more++) {    // the index written again, and again
            add_n(more, 1);
            CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
            CHECK(load() && mail_fstate_find(&loaded, 2)->state == waits[k]);
            CHECK_EQ(mail_sync_stats(y)->index_records, more);
            static uint8_t idx[MAIL_INDEX_HEADER + MAIL_INDEX_RECORD * 8];
            size_t got = 0;
            mail_index_rec_t r;
            CHECK(card_read(IDX, idx, sizeof(idx), &got));
            CHECK(!mail_index_rec_parse(idx + MAIL_INDEX_HEADER + MAIL_INDEX_RECORD, &r));
            CHECK(r.uid == 2 && !strcmp(r.s.subject, "s2"));
        }
    }
}

// Records come in save by save, across batches and across the cap of `file` (a small account).
TEST(the_index_through_many_saves) {
    fresh_card();
    add_n(1, 57);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->index_made, 57);
    CHECK(index_is_complete(57));
    fresh_card();
    cap = 12;                                           // `file` holds 1 record
    add_n(1, 20);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->index_made, 12);
    CHECK(index_is_complete(12));
    fresh_card();
    cap = 8;                                            // no room: no index at all
    add_n(1, 8);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(!exists(IDX) && !exists(IDX_NEW));
}

// Stored messages without a record (adopted files, an index lost) get one from the backfill, at
// most opts.backfill a sync (a test's count limit), newest first.
TEST(the_backfill_completes_the_index) {
    fresh_card();
    add_n(1, 7);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(card_rm(IDX));
    backfill = 3;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->index_backfilled, 3);
    CHECK(index_is_complete(3));
    CHECK(load());
    // The newest three.
    static uint8_t b[MAIL_INDEX_HEADER + 3 * MAIL_INDEX_RECORD];
    size_t got = 0;
    CHECK(card_read(IDX, b, sizeof(b), &got));
    mail_index_rec_t r;
    CHECK(!mail_index_rec_parse(b + MAIL_INDEX_HEADER, &r) && r.uid == 5);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->index_backfilled, 3);
    CHECK(index_is_complete(6));
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->index_backfilled, 1);
    CHECK(index_is_complete(-1));
    // A lost state: the files are adopted, and the backfill makes their records.
    backfill = 0;
    // An empty file gets no record: `mail list` shows it as not on the card, as before.
    CHECK(card_rm(IDX));
    CHECK(load());
    char name[MAIL_FILE_NAME_MAX + 1], p[160];
    mail_maildir_name(loaded.r[2].uid, loaded.uidvalidity, mail_rec_name_flags(&loaded.r[2]), name,
                      sizeof(name));
    snprintf(p, sizeof(p), "%s/cur/%s", maildir, name);
    put_file(p, "", 0);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->index_backfilled, 6);
    CHECK(index_is_complete(6));
    CHECK(card_rm(STATE) && card_rm(IDX));
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->adopted, 7);
    CHECK_EQ(mail_sync_stats(y)->index_backfilled, 6);
    CHECK(index_is_complete(6));
}

// What any shell may leave: an index that isn't this folder's, isn't sorted, has bad records or
// the wrong size, or a .idx.new with a cut last record or another UIDVALIDITY.
TEST(an_index_from_any_shell) {
    static uint8_t b[MAIL_INDEX_HEADER + 8 * MAIL_INDEX_RECORD];
    size_t got = 0;
    fresh_card();
    add_n(1, 5);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(card_read(IDX, b, sizeof(b), &got));
    CHECK_EQ(got, MAIL_INDEX_HEADER + 5 * MAIL_INDEX_RECORD);
    static uint8_t w[sizeof(b)];
    // Not sorted: records 1 and 2 swapped.
    memcpy(w, b, got);
    memcpy(w + MAIL_INDEX_HEADER + MAIL_INDEX_RECORD, b + MAIL_INDEX_HEADER + 2 * MAIL_INDEX_RECORD,
           MAIL_INDEX_RECORD);
    memcpy(w + MAIL_INDEX_HEADER + 2 * MAIL_INDEX_RECORD, b + MAIL_INDEX_HEADER + MAIL_INDEX_RECORD,
           MAIL_INDEX_RECORD);
    put_file(IDX, w, got);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->index_backfilled, 5);
    CHECK(index_is_complete(5));
    // Another UIDVALIDITY in the header.
    memcpy(w, b, got);
    w[8] ^= 1;
    put_file(IDX, w, got);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->index_backfilled, 5);
    CHECK(index_is_complete(5));
    // A size that doesn't match its count.
    put_file(IDX, b, got - 1);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->index_backfilled, 5);
    CHECK(index_is_complete(5));
    // One bad record (an escape in its subject): only that one is made again.
    memcpy(w, b, got);
    w[MAIL_INDEX_HEADER + 3 * MAIL_INDEX_RECORD + 16 + 64] = 0x1b;
    put_file(IDX, w, got);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->index_backfilled, 1);
    CHECK(index_is_complete(5));
    // A record of a message the folder doesn't have: dropped at the next rewrite.
    memcpy(w, b, got);
    w[MAIL_INDEX_HEADER + 4 * MAIL_INDEX_RECORD] = 99;  // UID 5 -> 99
    put_file(IDX, w, got);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->index_backfilled, 1);
    CHECK(index_is_complete(5));
    // .idx.new with its count not 0, and with a cut last record.
    uint8_t h[MAIL_INDEX_HEADER];
    CHECK(card_rm(IDX));
    mail_index_header_write(h, srv.uidvalidity, 1);
    memcpy(w, h, sizeof(h));
    memcpy(w + MAIL_INDEX_HEADER, b + MAIL_INDEX_HEADER, MAIL_INDEX_RECORD);
    put_file(IDX_NEW, w, MAIL_INDEX_HEADER + MAIL_INDEX_RECORD);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->index_backfilled, 5);
    CHECK(index_is_complete(5));
    CHECK(card_rm(IDX));
    mail_index_header_write(h, srv.uidvalidity, 0);
    memcpy(w, h, sizeof(h));
    memcpy(w + MAIL_INDEX_HEADER, b + MAIL_INDEX_HEADER, 2 * MAIL_INDEX_RECORD);
    put_file(IDX_NEW, w, MAIL_INDEX_HEADER + 2 * MAIL_INDEX_RECORD - 7);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->index_backfilled, 4);  // the whole first record taken
    CHECK(index_is_complete(5));
}

// A new UIDVALIDITY: the old index goes with the old records.
TEST(a_new_uidvalidity_drops_the_index) {
    fresh_card();
    add_n(1, 4);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(index_is_complete(4));
    srv.uidvalidity = 2000;
    srv.n = 0;
    add_n(1, 2);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(mail_sync_stats(y)->reset);
    CHECK_EQ(mail_sync_stats(y)->index_made, 2);
    CHECK(index_is_complete(2));
}

// Stopped at any step (Ctrl-C), downloads and index pass alike: the next sync completes the
// index, and nothing of it is ever wrong.
TEST(the_index_after_a_stop_anywhere) {
    fresh_card();
    add_n(1, 23);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    int steps = last_steps;                             // a whole first sync, index pass and all
    CHECK(steps > 40);
    for (int i = 0; i <= steps; i++) {
        fresh_card();
        add_n(1, 23);
        stop_at_step = i;
        CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
        stop_at_step = -1;
        CHECK(index_check(-2));                         // whatever is there is right
        CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
        CHECK(index_is_complete(-1));
    }
    // The same through a backfill and its merge: an index lost, a few records still in .idx.
    fresh_card();
    add_n(1, 23);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    static uint8_t keep[MAIL_INDEX_HEADER + 23 * MAIL_INDEX_RECORD];
    size_t got = 0;
    CHECK(card_read(IDX, keep, sizeof(keep), &got));
    uint8_t h[MAIL_INDEX_HEADER];
    mail_index_header_write(h, srv.uidvalidity, 4);     // the oldest 4 only
    memcpy(keep, h, sizeof(h));
    put_file(IDX, keep, MAIL_INDEX_HEADER + 4 * MAIL_INDEX_RECORD);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->index_backfilled, 19);
    steps = last_steps;
    for (int i = 0; i <= steps; i++) {
        put_file(IDX, keep, MAIL_INDEX_HEADER + 4 * MAIL_INDEX_RECORD);
        stop_at_step = i;
        CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
        stop_at_step = -1;
        CHECK(index_check(-2));
        CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
        CHECK(index_is_complete(-1));
    }
}

// .idx.new is appended before each save, so a link cut right after a saved message (the session
// ends; no index pass) leaves records the next sync merges.
TEST(the_index_after_a_dropped_link) {
    fresh_card();
    add_n(1, 25);
    cut_at_saved = 12;
    CHECK_EQ(sync_once(false), MAIL_SYNC_FAILED);
    cut_at_saved = 0;
    CHECK(exists(IDX_NEW));
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(index_is_complete(25));
    CHECK(mail_sync_stats(y)->index_backfilled <= 2);  // the saved ones came from .idx.new
}

// Past the time limit the backfill waits for the next sync, without calling this folder's
// complete sync late (that would log it as cut).
TEST(the_time_limit_holds_the_backfill) {
    fresh_card();
    add_n(1, 5);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(card_rm("/var/mail/_state/work/INBOX.idx"));
    unsigned steps;
    int held;
    CHECK_EQ(sync_trickled(0, &steps, &held), MAIL_SYNC_DONE);
    CHECK(!mail_sync_stats(y)->late && !mail_sync_stats(y)->stopped);
    CHECK_EQ(mail_sync_stats(y)->index_backfilled, 0);
    mail_sync_end(y);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->index_backfilled, 5);
}

// #962: the backfill runs for MAIL_SYNC_BACKFILL_MS per folder and sync, not for a count: as
// many as fit, newest first; the rest wait for the next sync, which goes on from there. With no
// time limit and no count limit, a full fake server's 128 are all made in one sync.
TEST(the_backfill_runs_for_its_time) {
    fresh_card();
    add_n(1, 40);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(card_rm(IDX));
    // 100 ms a step and a 1 s budget: a few messages a sync, each one a few steps.
    step_ms = 100;
    backfill_ms = 1000;
    unsigned total = 0, syncs = 0;
    while (syncs < 40) {
        CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
        syncs++;
        const mail_sync_stats_t *st = mail_sync_stats(y);
        CHECK(!st->late && !st->stopped);
        unsigned got = st->index_backfilled;
        CHECK(got > 0);
        CHECK(got <= 10);                               // 10 steps: at most one message a step
        total += got;
        CHECK(index_is_complete(total < 40 ? (int)total : -1));
        if (total >= 40)
            break;
    }
    CHECK_EQ(total, 40u);
    CHECK(syncs > 4);
    // One more sync: nothing to backfill, the index stays.
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->index_backfilled, 0);
    CHECK(index_is_complete(-1));
    // The default (a minute) at 10 ms a step makes all 128 in one sync, with no count limit.
    step_ms = 10;
    backfill_ms = 0;
    add_n(41, FAKE_IMAP_MSGS_MAX - 40);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(card_rm(IDX));
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->index_backfilled, FAKE_IMAP_MSGS_MAX);
    CHECK(index_is_complete(-1));
}

// --- the index through power cuts and the real Ctrl-C (#1098 review) -----------------------------

// The messages a scenario had stored before the sync under test: UIDs 1 to ix_before.
static uint32_t ix_before;

// A scenario on a fresh card, ready for the sync under test.
static void ix_setup_plain(void) {
    fresh_card();
    add_n(1, 23);
    ix_before = 0;
}

// Each of those messages has its one file: under the flags it was stored with (none) or under
// the server's now, which the sync under test renames it to (a rename leaves one or the other,
// never both and never neither), and a file that is renamed is whole. `exact`: under the
// server's, as a complete sync leaves it. One walk of cur/ for the names (no look-up for each),
// and the renamed files read back.
static bool ix_old_files(bool exact) {
    static char buf[FAKE_IMAP_TEXT_MAX + 1];
    static fs_stat_t st;
    enum { MOST = 32 };
    unsigned files[MOST + 1] = {0};
    bool renamed[MOST + 1] = {false};
    char name[MAIL_FILE_NAME_MAX + 1], p[160];
    fs_dir_t d;
    if (ix_before == 0)
        return true;
    if (ix_before > MOST)
        return false;
    snprintf(p, sizeof(p), "%s/cur", maildir);
    if (fs_opendir(&d, &FS_SYSTEM, p) != FS_OK)
        return false;
    while (fs_readdir_name(&d, &st) == FS_OK && st.name[0]) {
        uint32_t uid, uv;
        if (!mail_maildir_parse(st.name, &uid, &uv) || uid > ix_before)
            continue;
        unsigned want = srv.msgs[uid - 1].flags & 0x1f;
        files[uid]++;
        mail_maildir_name(uid, uv, want, name, sizeof(name));
        renamed[uid] = !strcmp(st.name, name);
        mail_maildir_name(uid, uv, 0, name, sizeof(name));
        if (uv != srv.uidvalidity || (!renamed[uid] && strcmp(st.name, name) != 0))
            files[uid] = MOST;                          // under flags it never had
    }
    fs_closedir(&d);
    for (uint32_t u = 1; u <= ix_before; u++) {
        unsigned want = srv.msgs[u - 1].flags & 0x1f;
        if (srv.msgs[u - 1].uid != u || files[u] != 1 || (exact && !renamed[u]))
            return false;
        if (!want)
            continue;                                   // not renamed: the sweep reads it elsewhere
        size_t got = 0;
        mail_maildir_name(u, srv.uidvalidity, renamed[u] ? want : 0, name, sizeof(name));
        snprintf(p, sizeof(p), "%s/cur/%s", maildir, name);
        if (!card_read(p, buf, sizeof(buf) - 1, &got) || got != strlen(srv.msgs[u - 1].text) ||
            memcmp(buf, srv.msgs[u - 1].text, got) != 0)
            return false;
    }
    return true;
}

// Backfill and merge: a .idx with the oldest 4 of 15, and 3 new messages. Two of the 15 were read
// or flagged elsewhere since, so the sync under test renames their files (#1230).
static void ix_setup_backfill(void) {
    static uint8_t keep[MAIL_INDEX_HEADER + 15 * MAIL_INDEX_RECORD];
    fresh_card();
    add_n(1, 15);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    size_t got = 0;
    CHECK(card_read(IDX, keep, sizeof(keep), &got));
    uint8_t h[MAIL_INDEX_HEADER];
    mail_index_header_write(h, srv.uidvalidity, 4);
    memcpy(keep, h, sizeof(h));
    put_file(IDX, keep, MAIL_INDEX_HEADER + 4 * MAIL_INDEX_RECORD);
    add_n(16, 3);
    srv.msgs[4].flags = IMAP_FLAG_SEEN;                         // UID 5
    srv.msgs[8].flags = IMAP_FLAG_SEEN | IMAP_FLAG_FLAGGED;     // UID 9
    ix_before = 15;
}

#ifdef SOS_EXT4_TWIN_TEST
// The power cuts below are the ext4 twin's alone: its image records the writes it takes
// (tests/fs_mem_ext4.h), and the card in memory has none.

// The reviewer's find: a lost state, a new UIDVALIDITY, and an old .idx.new left with records
// of UIDs the server now gives to other messages.
static void ix_setup_stale_new(void) {
    static uint8_t b[MAIL_INDEX_HEADER + 12 * MAIL_INDEX_RECORD];
    fresh_card();
    add_n(1, 12);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    size_t got = 0;
    CHECK(card_read(IDX, b, sizeof(b), &got));
    uint8_t h[MAIL_INDEX_HEADER];
    mail_index_header_write(h, srv.uidvalidity, 0);  // the old one's, count 0: a .idx.new
    memcpy(b, h, sizeof(h));
    put_file(IDX_NEW, b, got);
    CHECK(card_rm(IDX) && card_rm(STATE));
    ix_before = 0;
    srv.uidvalidity = 3000;
    srv.n = 0;
    char subj[32];
    for (uint32_t u = 1; u <= 3; u++) {
        snprintf(subj, sizeof(subj), "other%u", (unsigned)u);
        add(u, 0, subj);
    }
}

// A power cut after every write the card took during the sync: after the cut (the image with
// the writes up to it and no others, mounted again, ext4's journal replayed, the staging swept)
// the volume is sound, whatever index is there is right, and the next sync leaves it right
// and complete. A message stored before has its one file all along, under its old flags or its
// new ones, and under the new ones once the next sync is complete. The sync runs once and its writes are recorded; each cut is made of the record,
// and the server is as that sync left it, which a sync doesn't change.
//
// Grouping is off for it: with it on, a whole stage commit lands in one transaction and no cut
// falls between its steps (the clock here never moves, so a group ends only at a sync). The
// sync's last writes are flushed before the record is counted, so the cuts reach the merged
// index: the last cut has it complete.
//
// Every stride-th cut from the first: a long sweep is several tests (each records the sync
// again, the same writes), so that ctest runs them side by side (tests/CMakeLists.txt).
static void ix_power_cuts(void (*setup)(void), const char *name, unsigned stride,
                          unsigned first) {
    fs_ext4_group_t group = fs_ext4_group_get();
    fs_ext4_group_set(&(fs_ext4_group_t){ FS_EXT4_GROUP_OFF, group.kb, group.ms, group.blocks });
    setup();
    fs_mem_ext4_record();
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(fs_sync_all(), FS_OK);
    unsigned total = fs_mem_ext4_recorded();
    CHECK(total > 200);
    unsigned wrong = 0, wrong_next = 0, unsound = 0, lost = 0, misnamed = 0;
    CHECK_EQ(mail_sync_stats(y)->renamed, ix_before ? 2 : 0);
    skip_damaged = true;
    for (unsigned k = first; k <= total; k += stride) {
        fs_mem_ext4_cut(k);
        if (!fs_mem_ext4_sound() && unsound++ < 3)
            printf("  %s: cut after write %u: e2fsck finds damage\n", name, k);
        stage_sweep(&FS_SYSTEM, NULL, NULL);
        if (!index_check(k == total ? -1 : -2) && wrong++ < 3)
            printf("  %s: cut after write %u: the index is wrong\n", name, k);
        if (!ix_old_files(k == total) && lost++ < 3)
            printf("  %s: cut after write %u: a stored message's file is lost or doubled\n", name,
                   k);
        // The next sync: the index right again, and complete when that sync is (one the cut's
        // damage fails leaves .idx.new for later, rightly).
        bool done = sync_once(false) == MAIL_SYNC_DONE && !mail_sync_stats(y)->stopped;
        if (!index_check(done ? -1 : -2) && wrong_next++ < 3)
            printf("  %s: cut after write %u: wrong after the next sync\n", name, k);
        if (!ix_old_files(done) && misnamed++ < 3)
            printf("  %s: cut after write %u: a file not under its flags after the next sync\n",
                   name, k);
    }
    skip_damaged = false;
    printf("  %s: %u writes, a cut after every %u from %u\n", name, total, stride, first);
    CHECK_EQ(unsound, 0u);
    CHECK_EQ(wrong, 0u);
    CHECK_EQ(wrong_next, 0u);
    CHECK_EQ(lost, 0u);
    CHECK_EQ(misnamed, 0u);
    fs_ext4_group_set(&group);
}

// One test per sync, the first sync's (the most writes) in two, so that ctest runs them side by
// side (tests/CMakeLists.txt).
TEST(the_index_through_power_cuts_even) {
    ix_power_cuts(ix_setup_plain, "first sync", 2, 0);
}

TEST(the_index_through_power_cuts_odd) {
    ix_power_cuts(ix_setup_plain, "first sync", 2, 1);
}

TEST(the_index_through_power_cuts_in_a_backfill) {
    ix_power_cuts(ix_setup_backfill, "backfill and merge", 1, 0);
}

TEST(the_index_through_power_cuts_past_an_old_idx_new) {
    ix_power_cuts(ix_setup_stale_new, "an old .idx.new", 1, 0);
}
#endif

// Ctrl-C as mail_cmd.c does it (mail_sync_save_now(), then mail_sync_end()) at every step: the
// index is always right, and the next sync completes it. Inside the index pass the state is
// already saved, so it says so. The backfill's two renames (ix_setup_backfill)
// are stopped before, between and after: each file is there once, and the next sync names it.
TEST(the_index_after_save_now_anywhere) {
    void (*const setups[])(void) = {ix_setup_plain, ix_setup_backfill};
    for (size_t s = 0; s < 2; s++) {
        setups[s]();
        CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
        int steps = last_steps;
        for (int i = 0; i < steps; i++) {
            setups[s]();
            save_now_at_step = i;
            sync_once(false);
            save_now_at_step = -1;
            CHECK(index_check(-2));
            CHECK(ix_old_files(false));                 // a renamed file is there, once
            CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
            CHECK(index_is_complete(-1));
            CHECK(ix_old_files(true));                  // and under the server's flags now
        }
    }
}

// The card changes during the index pass: the folder is done (its state is saved), its index
// left as it was; before the pass, the sync fails as before.
TEST(a_card_change_in_the_index_pass) {
    ix_setup_backfill();
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    int steps = last_steps;
    unsigned cut = 0;
    for (int i = 0; i < steps; i++) {
        ix_setup_backfill();
        with_gen = true;
        gen_begun = gen_now;
        gen_at_step = i;
        mail_sync_result_t r = sync_once(false);
        gen_at_step = -1;
        with_gen = false;
        if (mail_sync_stats(y)->index_cut) {
            cut++;
            CHECK_EQ(r, MAIL_SYNC_DONE);
        }
        CHECK(index_check(-2));
    }
    CHECK(cut > 5);
}

// Every file call goes as opts.who (ext4.md §4.6 rule 9): a folder in the protected /var/conf is
// refused to an SSH shell's sync, made and synced for the console's, and an SSH shell's sync of it
// then writes nothing there. A sync without a cred isn't started.
TEST(a_sync_goes_as_its_cred) {
    fresh_card();
    add(10, 0, "one");
    add(11, 0, "two");
    maildir = "/var/conf/box";
    state_file = "/var/conf/box/_state/INBOX.state";
    CHECK(fs_mkdir(&FS_SYSTEM, "/var/conf") == FS_OK);       // root's, as the layout makes it
    CHECK_EQ(sync_once(false), MAIL_SYNC_FAILED);
    CHECK(!strcmp(mail_sync_error(y), "the folder's directories can't be made: permission denied"));
    fs_stat_t st;
    CHECK(fs_stat(&FS_SYSTEM, "/var/conf/box", &st) == FS_NOENT);     // nothing made
    who = &FS_ROOT;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->downloaded, 2);
    CHECK(on_card(10, 0) && on_card(11, 0));
    CHECK(load());
    CHECK_EQ(loaded.n, 2);
    CHECK_EQ(files_in("/var/conf/tmp"), 0);             // staged there, and committed
    add(12, 0, "three");
    who = &FS_USER;
    CHECK_EQ(sync_once(false), MAIL_SYNC_FAILED);
    CHECK(!strcmp(mail_sync_error(y), "the folder's state can't be saved: permission denied"));
    CHECK(!on_card(12, 0));
    CHECK_EQ(files_in_sub("/tmp"), 0);
    CHECK(load());
    CHECK_EQ(loaded.n, 2);
    mail_sync_opts_t o = {.folder = "INBOX", .folder_len = 5, .maildir = maildir,
                          .state_file = state_file, .cap = cap};
    CHECK(!mail_sync_start(y, &sess, &o));
    CHECK(!strcmp(mail_sync_error(y), "the sync's options aren't valid"));
    maildir = "/var/mail/work";
    state_file = "/var/mail/_state/work/INBOX.state";
}

int main(int argc, char **argv) {
    if (test_args(argc, argv))
        return 2;
    RUN(a_first_sync_and_the_next);
    RUN(the_cap_keeps_the_newest);
    RUN(a_new_uidvalidity_starts_again);
    RUN(over_the_size_cap_only_the_header);
    RUN(stops_and_goes_on);
    RUN(a_lost_or_broken_state);
    RUN(a_message_gone_meanwhile);
    RUN(a_lying_server);
    RUN(an_oversized_message_is_skipped_alone);
    RUN(an_oversized_header_is_given_up);
    RUN(a_liar_under_the_batchs_largest_limit);
    RUN(the_sync_cap_holds_inside_a_message);
    RUN(two_folders_share_the_cap);
    RUN(timings_with_a_clock);
    RUN(a_lost_state_and_a_new_uidvalidity);
    RUN(a_lost_state_and_changed_flags);
    RUN(pruned_records_go_before_their_files);
    RUN(a_cut_right_after_a_saved_message);
    RUN(an_expunge_while_listing_removes_nothing);
    RUN(a_state_over_a_lowered_cap_is_trimmed);
    RUN(a_broken_state_is_reported);
    RUN(pending_changes_over_a_lowered_cap);
    RUN(a_broken_state_over_the_cap);
    RUN(a_vanished_file_is_downloaded_again);
    RUN(a_vanished_file_with_a_pending_change);
    RUN(a_pending_delete_is_not_downloaded);
    RUN(a_short_listing_removes_nothing);
    RUN(an_unreliable_listing_still_refreshes_flags);
    RUN(a_renamed_file_is_kept_under_its_records_name_and_a_duplicate_deleted);
    RUN(changed_flags_rename_the_files);
    RUN(a_file_is_named_by_the_servers_flags_and_the_change_not_yet_sent);
    RUN(large_messages_through_the_write_buffer);
    RUN(a_lost_state_keeps_what_is_there);
    RUN(a_renamed_file_and_a_lost_state);
    RUN(other_files_are_left_alone);
    RUN(the_open_files_hold_the_files_layer);
    RUN(sd_unmount_is_refused_until_the_state_is_saved);
    RUN(a_failed_save_leaves_the_folder_consistent);
    RUN(every_way_a_sync_ends_gives_its_hold_back);
    RUN(a_sync_goes_as_its_cred);
    RUN(a_changed_card_is_never_written);
    RUN(an_unreadable_state_fails_the_folder);
    RUN(an_older_state_fails_the_folder_and_is_left_alone);
    RUN(old_names_without_a_state_are_refused_and_left_alone);
    RUN(new_names_or_foreign_ones_without_a_state_are_synced);
    RUN(a_sync_cut_at_the_listings_renames_leaves_every_record_naming_its_file);
    RUN(a_refused_write_says_the_cards_reason);
    RUN(batches_of_messages);
    RUN(a_batch_is_of_one_kind);
    RUN(lies_within_a_batch);
    RUN(a_body_over_its_limit_mid_batch);
    RUN(a_cap_cut_saves_then_ends_the_session);
    RUN(the_time_limit_cuts_a_trickled_batch);
    RUN(the_time_limit_sends_no_batch_once_up);
    RUN(the_time_limit_leaves_a_sync_with_nothing_to_fetch_alone);
    RUN(past_compares_across_the_wrap);
    RUN(the_time_limit_holds_the_backfill);
    RUN(the_backfill_runs_for_its_time);
    RUN(the_index_follows_the_folder);
    RUN(the_index_keeps_what_waits_to_be_sent);
    RUN(the_index_through_many_saves);
    RUN(the_backfill_completes_the_index);
    RUN(an_index_from_any_shell);
    RUN(a_new_uidvalidity_drops_the_index);
    RUN(the_index_after_a_stop_anywhere);
    RUN(the_index_after_a_dropped_link);
#ifdef SOS_EXT4_TWIN_TEST
    RUN(the_index_through_power_cuts_even);
    RUN(the_index_through_power_cuts_odd);
    RUN(the_index_through_power_cuts_in_a_backfill);
    RUN(the_index_through_power_cuts_past_an_old_idx_new);
#endif
    RUN(the_index_after_save_now_anywhere);
    RUN(a_card_change_in_the_index_pass);
    free(y);
    if (test_unknown_names())
        return 2;
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
