// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Phase 2d (docs/design/email-sync.md §6a): src/mail/change.c's local changes, a cut before each
// of their card steps, and src/mail/sync.c pushing them, against the fake IMAP server
// (tests/mail_fake_server.c), through the file layer over its card in memory (src/fs/fs_mem.c;
// over ext4 as its twin).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/heap.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "mail_fake_server.h"
#include "mail/change.h"
#include "mail/maildir.h"
#include "mail/sync.h"

#include "fs_own.h"
#include "test.h"

#define MAILDIR "/var/mail/work"
#define STATE   "/var/mail/_state/work/INBOX.state"
#define TARGETS "/var/mail/_state/work/folders"

static fake_imap_t srv;
static mail_session_t sess;
static mail_sync_t *y;
static uint32_t now = 1000;
static const char *trash;
static bool in_trash;
static const char *targets[MAIL_TARGETS_MAX];
static unsigned ntargets;
static unsigned sync_cap = 500;
static int sync_steps = 200000;       // the sync is stopped after so many
static const mail_change_t change = {.who = &FS_USER, .maildir = MAILDIR,
                                     .state_file = STATE};

static mail_sync_result_t sync_once(void) {
    fake_imap_connect(&srv);
    mail_io_t io = fake_imap_io(&srv);
    CHECK(mail_session_start(&sess, &io, "me", "pw", 2, now));
    for (int i = 0; i < 1000 && mail_session_step(&sess, now) != MAIL_S_READY; i++)
        ;
    free(y);
    y = malloc(mail_sync_size(500));
    mail_sync_opts_t o = {
        .who = &FS_USER,
        .folder = "INBOX", .folder_len = 5, .maildir = MAILDIR, .state_file = STATE, .cap = sync_cap,
        .trash = trash, .in_trash = in_trash, .targets = targets, .ntargets = ntargets,
    };
    CHECK(mail_sync_start(y, &sess, &o));
    mail_sync_result_t r = MAIL_SYNC_RUNNING;
    for (int i = 0; i < sync_steps && r == MAIL_SYNC_RUNNING; i++)
        r = mail_sync_step(y, now);
    if (r == MAIL_SYNC_FAILED)
        printf("  sync failed: %s\n", mail_sync_error(y));
    mail_sync_end(y);
    return r;
}

static void fresh(void) {
    fs_mem_reset();
    fs_mem_set_capacity(16u << 20);
    fs_init(&fs_mem_backend);    // the sync's calls go through the layer to this card
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var"), FS_OK);   // as sd format makes it: protected
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/mail"), FS_OK);     // the user's area: nobody's (FS_USER's)
    own_paths(FS_UID_NOBODY, "/var/mail", NULL);
    fake_imap_free(&srv);
    fake_imap_init(&srv);
    trash = NULL;
    in_trash = false;
    ntargets = 0;
    sync_cap = 500;
}

static mail_rec_t recs[MAIL_STATE_MAX];
static mail_fstate_t st = {.cap = MAIL_STATE_MAX, .r = recs};

static bool load(void) {
    static uint8_t buf[MAIL_STATE_FILE_MAX];
    size_t got = 0;
    if (fs_mem_get(STATE, buf, sizeof(buf), &got) != FS_OK)
        return false;
    if (got > sizeof(buf))
        got = sizeof(buf);
    return mail_fstate_parse(buf, got, &st) == NULL;
}

static bool on_card(uint32_t uid, unsigned flags) {
    char name[MAIL_FILE_NAME_MAX + 1], p[128];
    fs_stat_t fi;
    mail_maildir_name(uid, srv.uidvalidity, flags & 0x1f, name, sizeof(name));
    snprintf(p, sizeof(p), MAILDIR "/cur/%s", name);
    return fs_stat(&FS_SYSTEM, p, &fi) == FS_OK;
}

static unsigned files_in_cur(void) {
    fs_dir_t d;
    fs_stat_t fi;
    unsigned n = 0;
    if (fs_opendir(&d, &FS_SYSTEM, MAILDIR "/cur") != FS_OK)
        return 0;
    while (fs_readdir(&d, &fi) == FS_OK && fi.name[0])
        n++;
    fs_closedir(&d);
    return n;
}

// Every STORED record's file exists, under the name its flags give.
static bool records_have_files(void) {
    if (!load())
        return true;
    for (uint32_t i = 0; i < st.n; i++)
        if ((st.r[i].state & MAIL_REC_STORED) &&
            !on_card(st.r[i].uid, mail_rec_name_flags(&st.r[i])))
            return false;
    return true;
}

// Every STORED record's file is found (mail_rec_file()), under its flags or, after a rename left
// undone, under others.
static bool records_find_files(void) {
    char p[MAIL_SYNC_PATH_MAX];
    fs_stat_t fi;
    if (!load())
        return true;
    for (uint32_t i = 0; i < st.n; i++)
        if ((st.r[i].state & MAIL_REC_STORED) &&
            !(mail_rec_file(&FS_SYSTEM, MAILDIR, st.uidvalidity, &st.r[i], p, sizeof(p)) &&
              fs_stat(&FS_SYSTEM, p, &fi) == FS_OK))
            return false;
    return true;
}

static unsigned server_flags(uint32_t uid) {
    for (unsigned i = 0; i < srv.n; i++)
        if (srv.msgs[i].uid == uid)
            return srv.msgs[i].flags;
    return 0xffff;                                      // not there
}

static bool logged(const char *line) {
    return strstr(srv.log, line) != NULL;
}

// No plain EXPUNGE ever (§6a): no "aN EXPUNGE" line, only "aN UID EXPUNGE ...".
static bool no_plain_expunge(void) {
    for (const char *p = srv.log; (p = strstr(p, " EXPUNGE")) != NULL; p++) {
        const char *ls = p;
        while (ls > srv.log && ls[-1] != '\n')
            ls--;
        if (p - ls < 4 || strncmp(p - 4, " UID", 4) != 0)
            return false;
    }
    return true;
}

static void three(void) {
    fake_imap_add(&srv, 1, 0, "one");
    fake_imap_add(&srv, 2, 0, "two");
    fake_imap_add(&srv, 3, IMAP_FLAG_SEEN, "three");
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    srv.log_len = 0;
    srv.log[0] = '\0';
}

// --- flags ---------------------------------------------------------------------------------------

// heap_free() as the board would say it (heaptag.c's reserve check reads it; weak there).
static size_t free_now = SIZE_MAX;
size_t heap_free(void) {
    return free_now;
}

// Loading the folder's state leaves HEAP_RESERVE free (#764): refused, and nothing changed.
TEST(a_change_without_room_for_the_state_is_refused) {
    fresh();
    three();
    free_now = HEAP_RESERVE;                    // not a byte over the reserve
    const char *why = mail_change_flag(&change, 1, IMAP_FLAG_SEEN, true);
    free_now = SIZE_MAX;
    CHECK(why && strstr(why, "not enough free memory"));
    CHECK(on_card(1, 0) && !on_card(1, IMAP_FLAG_SEEN));             // not renamed
    CHECK(load() && st.r[0].pending == 0);
    CHECK(mail_change_flag(&change, 1, IMAP_FLAG_SEEN, true) == NULL);  // with room: done
}


TEST(a_flag_change_is_pushed) {
    fresh();
    three();
    CHECK(mail_change_flag(&change, 1, IMAP_FLAG_SEEN, true) == NULL);
    CHECK(on_card(1, IMAP_FLAG_SEEN) && !on_card(1, 0));            // renamed
    CHECK(load() && st.r[0].pending == 0x0101);
    CHECK(mail_change_flag(&change, 3, IMAP_FLAG_SEEN, false) == NULL);  // and one cleared
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK(logged(" SELECT \"INBOX\""));
    CHECK(logged(" UID STORE 1 +FLAGS (\\Seen)"));
    CHECK(logged(" UID STORE 3 -FLAGS (\\Seen)"));
    CHECK_EQ(server_flags(1), IMAP_FLAG_SEEN);
    CHECK_EQ(server_flags(3), 0);
    CHECK_EQ(mail_sync_stats(y)->pushed_flags, 2);
    CHECK(load() && st.r[0].pending == 0 && st.r[2].pending == 0);
    CHECK(records_have_files());
    srv.log_len = 0;
    srv.log[0] = '\0';
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);                          // nothing pending
    CHECK(logged(" EXAMINE \"INBOX\"") && !logged("STORE"));
    CHECK(no_plain_expunge());
}

// A flag change from a reply mark (\Answered after a send) names the folder's UIDVALIDITY: a
// folder reset since (the same UID now another message) is left alone.
TEST(answered_with_uidvalidity) {
    fresh();
    three();
    CHECK(load());
    uint32_t uv = st.uidvalidity;
    mail_change_t c = change;
    c.uidvalidity = uv + 1;
    const char *why = mail_change_flag(&c, 2, IMAP_FLAG_ANSWERED, true);
    CHECK(why && !strcmp(why, "the folder was reset since"));
    CHECK(load() && st.r[1].pending == 0 && on_card(2, 0));
    c.uidvalidity = uv;
    CHECK(mail_change_flag(&c, 2, IMAP_FLAG_ANSWERED, true) == NULL);
    CHECK(on_card(2, IMAP_FLAG_ANSWERED));
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK(logged(" UID STORE 2 +FLAGS (\\Answered)"));
    CHECK_EQ(server_flags(2), IMAP_FLAG_ANSWERED);
}

static unsigned cut_at;
static bool cut_hook(void *arg, unsigned step) {
    (void)arg;
    return step < cut_at;
}

// The state is saved first (step 1), then the file renamed (step 2). A cut between leaves the
// file under its old flags: it is still found, and the next complete sync renames it.
TEST(a_flag_change_cut_at_every_step) {
    for (cut_at = 1; cut_at <= 3; cut_at++) {
        fresh();
        three();
        mail_change_t c = change;
        c.hook = cut_hook;
        const char *why = mail_change_flag(&c, 2, IMAP_FLAG_FLAGGED, true);
        CHECK(cut_at == 3 ? why == NULL : !strcmp(why, "cut"));
        CHECK(load() && st.r[1].pending == (cut_at == 1 ? 0 : 0x0404));
        CHECK(on_card(2, cut_at == 3 ? IMAP_FLAG_FLAGGED : 0));
        CHECK(records_find_files());
        CHECK_EQ(files_in_cur(), 3);
        CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
        // Cut before step 1: nothing happened. After 1 (or later): the change is pushed.
        CHECK_EQ(server_flags(2), cut_at == 1 ? 0u : (unsigned)IMAP_FLAG_FLAGGED);
        CHECK(records_have_files());
        CHECK_EQ(files_in_cur(), 3);
        CHECK(load() && st.r[1].pending == 0);
        CHECK_EQ(mail_sync_stats(y)->renamed, cut_at == 2 ? 1u : 0u);   // the name left behind
    }
    cut_at = 0;
}

static unsigned refuse_store(void *arg, const char *cmd) {
    (void)arg;
    return !strcmp(cmd, "UID STORE") ? FAKE_REFUSE : 0;
}

TEST(a_refused_store_keeps_the_change) {
    fresh();
    three();
    CHECK(mail_change_flag(&change, 1, IMAP_FLAG_FLAGGED, true) == NULL);
    srv.choose = refuse_store;
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    srv.choose = NULL;
    CHECK_EQ(server_flags(1), 0);
    CHECK_EQ(mail_sync_stats(y)->left_pending, 1);
    CHECK(load() && st.r[0].pending == 0x0404);                     // still waiting
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK_EQ(server_flags(1), IMAP_FLAG_FLAGGED);
    CHECK(load() && st.r[0].pending == 0);
}

// --- deletes -------------------------------------------------------------------------------------

TEST(a_delete_goes_to_trash) {
    fresh();
    fake_box_t *t = fake_imap_add_box(&srv, "Trash", true);
    three();
    CHECK(mail_change_delete(&change, 2) == NULL);
    CHECK(!on_card(2, 0) && records_have_files());
    trash = "Trash";
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK(logged(" UID MOVE 2 \"Trash\""));
    CHECK_EQ(server_flags(2), 0xffff);                              // gone from INBOX
    CHECK_EQ(t->n, 1);                                              // arrived in Trash
    CHECK_EQ(mail_sync_stats(y)->pushed_deletes, 1);
    CHECK(load() && st.n == 2 && !mail_fstate_find(&st, 2));
    CHECK_EQ(files_in_cur(), 2);
    CHECK(no_plain_expunge());
}

TEST(a_delete_cut_after_its_save) {
    fresh();
    fake_imap_add_box(&srv, "Trash", true);
    three();
    mail_change_t c = change;
    cut_at = 2;                                                     // saved, not yet unlinked
    c.hook = cut_hook;
    CHECK(!strcmp(mail_change_delete(&c, 1), "cut"));
    cut_at = 0;
    CHECK(on_card(1, 0) && records_have_files());                   // DELETE isn't STORED
    trash = "Trash";
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK(!on_card(1, 0));                                          // reconcile deleted it
    CHECK_EQ(server_flags(1), 0xffff);
    CHECK_EQ(files_in_cur(), 2);
}

TEST(deletes_without_move) {
    fresh();
    fake_box_t *t = fake_imap_add_box(&srv, "Trash", true);
    srv.caps = FAKE_CAP_UIDPLUS | FAKE_CAP_SPECIALUSE;
    three();
    CHECK(mail_change_delete(&change, 1) == NULL);
    trash = "Trash";
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK(logged(" UID COPY 1 \"Trash\""));
    CHECK(logged(" UID STORE 1 +FLAGS (\\Deleted)"));
    CHECK(logged(" UID EXPUNGE 1"));
    CHECK_EQ(server_flags(1), 0xffff);
    CHECK_EQ(t->n, 1);
    CHECK(no_plain_expunge());

    fresh();                                                        // and without UIDPLUS
    fake_imap_add_box(&srv, "Trash", true);
    srv.caps = FAKE_CAP_NONE;
    three();
    CHECK(mail_change_delete(&change, 1) == NULL);
    trash = "Trash";
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK(logged(" UID COPY 1 \"Trash\"") && logged(" UID STORE 1 +FLAGS (\\Deleted)"));
    CHECK(!logged("EXPUNGE"));                                      // not even UID EXPUNGE
    CHECK(server_flags(1) & IMAP_FLAG_DELETED);                     // left flagged
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK(!on_card(1, 0) && !on_card(1, IMAP_FLAG_DELETED));        // not downloaded again
    CHECK(no_plain_expunge());
}

TEST(a_delete_in_trash_is_permanent) {
    fresh();
    three();
    in_trash = true;                                                // this folder is Trash
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK(load() && st.trash);                                      // mail delete will ask
    uint32_t uv = st.uidvalidity;
    CHECK(mail_change_delete_permanent(&change, 3, uv + 1) != NULL);  // a stale question
    CHECK(on_card(3, IMAP_FLAG_SEEN));                              // nothing deleted
    CHECK(mail_change_delete_permanent(&change, 3, uv) == NULL);    // confirmed
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK(logged(" UID STORE 3 +FLAGS (\\Deleted)") && logged(" UID EXPUNGE 3"));
    CHECK(!logged("MOVE") && !logged("COPY"));
    CHECK_EQ(server_flags(3), 0xffff);
    CHECK_EQ(mail_sync_stats(y)->permanent, 1);
    CHECK(no_plain_expunge());
}

// An unconfirmed delete in Trash (nothing was asked) is never expunged: it is dropped and the
// message comes back, to be deleted again with the question.
TEST(an_unconfirmed_delete_in_trash_comes_back) {
    fresh();
    three();
    in_trash = true;
    CHECK(mail_change_delete(&change, 2) == NULL);                  // not confirmed
    CHECK(!on_card(2, 0));
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK(!logged("EXPUNGE") && !logged("STORE"));
    CHECK_EQ(server_flags(2), 0);                                   // untouched on the server
    CHECK_EQ(mail_sync_stats(y)->unconfirmed, 1);
    CHECK(on_card(2, 0));                                           // back in the list
    CHECK(records_have_files());
}

// Outside Trash a confirmed-permanent record is only moved to Trash (the folder isn't Trash).
TEST(permanent_only_in_trash) {
    fresh();
    fake_imap_add_box(&srv, "Trash", true);
    three();
    CHECK(load());
    CHECK(mail_change_delete_permanent(&change, 1, st.uidvalidity) == NULL);
    trash = "Trash";
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK(logged(" UID MOVE 1 \"Trash\"") && !logged("EXPUNGE"));
    CHECK_EQ(mail_sync_stats(y)->permanent, 0);
    CHECK_EQ(mail_sync_stats(y)->pushed_deletes, 1);
}

TEST(trash_without_uidplus_is_only_flagged) {
    fresh();
    srv.caps = FAKE_CAP_NONE;
    three();
    in_trash = true;
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK(load() && mail_change_delete_permanent(&change, 1, st.uidvalidity) == NULL);
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK(logged(" UID STORE 1 +FLAGS (\\Deleted)") && !logged("EXPUNGE"));
    CHECK_EQ(mail_sync_stats(y)->flagged_only, 1);
    CHECK_EQ(mail_sync_stats(y)->permanent, 0);
    CHECK(server_flags(1) & IMAP_FLAG_DELETED);
}

// A 255-byte target name of quotes and backslashes (510 escaped) and 128 moves: every command
// fits the session's buffer, the sets cut to make room.
TEST(a_long_awkward_target_and_many_moves) {
    fresh();
    static char name[256];
    for (int i = 0; i < 255; i++)
        name[i] = i % 2 ? '"' : '\\';
    name[255] = '\0';
    fake_box_t *box = fake_imap_add_box(&srv, name, false);
    for (uint32_t i = 0; i < 128; i++)
        fake_imap_add(&srv, 1000000000u + i, 0, "m");
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    int index = -1;
    CHECK(mail_targets_add(&FS_USER, TARGETS, name, &index, NULL, NULL) == NULL && index == 0);
    for (uint32_t i = 0; i < 128; i++)
        CHECK(mail_change_move(&change, 1000000000u + i, 0) == NULL);
    targets[0] = name;
    ntargets = 1;
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->pushed_moves, 128);
    CHECK_EQ(box->n, 128 > FAKE_IMAP_BOX_MSGS ? FAKE_IMAP_BOX_MSGS : 128);
    CHECK_EQ(srv.n, 0);
}

TEST(no_trash_leaves_deletes_pending) {
    fresh();
    three();
    CHECK(mail_change_delete(&change, 1) == NULL);
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->left_pending, 1);
    CHECK_EQ(server_flags(1), 0);
    CHECK(load() && mail_fstate_find(&st, 1) && (mail_fstate_find(&st, 1)->state & MAIL_REC_DELETE));
    CHECK_EQ(files_in_cur(), 2);                                    // not downloaded again
}

// --- moves ---------------------------------------------------------------------------------------

// A move not sent yet is taken back as a delete is: the server never hears of it, and the message is
// downloaded again.
TEST(a_move_taken_back_before_the_sync) {
    fresh();
    fake_box_t *to = fake_imap_add_box(&srv, "Archive", false);
    three();
    targets[0] = "Archive";
    ntargets = 1;
    CHECK(mail_change_move(&change, 2, 0) == NULL);
    CHECK(mail_change_move(&change, 3, 0) == NULL);
    CHECK_EQ(files_in_cur(), 1u);
    CHECK(mail_change_undelete(&change, 2) == NULL);
    CHECK(load() && st.r[1].state == 0 && st.r[1].move_to == 0);
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK_EQ(to->n, 1);
    CHECK(server_flags(2) != 0xffff && server_flags(3) == 0xffff);
    CHECK(on_card(2, 0) && records_have_files());
    const char *why = mail_change_undelete(&change, 3);         // that one has gone
    CHECK(why && !strcmp(why, "no such message here"));
}

// #528 (F044): a move-target map that is there but can't be read (held open for writing:
// FS_BUSY) isn't taken for "no map": a fresh map would give the new target index 0 while
// queued moves use the old indexes. The move is refused and the map left as it was.
TEST(an_unreadable_target_map_refuses_the_move) {
    fresh();
    three();                                    // the account's state directory, as a sync makes
    int index = -1;
    CHECK(mail_targets_add(&FS_USER, TARGETS, "Archive", &index, NULL, NULL) == NULL && index == 0);
    fs_file_t held;
    CHECK_EQ(fs_open(&held, &FS_SYSTEM, TARGETS, FS_O_WRITE), FS_OK);
    const char *why = mail_targets_add(&FS_USER, TARGETS, "Work", &index, NULL, NULL);
    CHECK(why && !strcmp(why, "in use by another command"));
    fs_close(&held);
    CHECK(mail_targets_add(&FS_USER, TARGETS, "Archive", &index, NULL, NULL) == NULL && index == 0);
    CHECK(mail_targets_add(&FS_USER, TARGETS, "Work", &index, NULL, NULL) == NULL && index == 1);
}

// A map the card won't open or read is refused with the card's reason (#1371); only contents that
// break the rules are "isn't valid".
TEST(a_target_map_the_card_refuses_says_why) {
    fresh();
    three();
    int index = -1;
    CHECK(mail_targets_add(&FS_USER, TARGETS, "Archive", &index, NULL, NULL) == NULL && index == 0);
    static const fs_mem_op_t at[] = {FS_MEM_OPEN, FS_MEM_READ};
    for (size_t k = 0; k < sizeof(at) / sizeof(at[0]); k++) {
        index = -1;
        fs_mem_fail(at[k], 1, FS_NOMEM);
        const char *why = mail_targets_add(&FS_USER, TARGETS, "Work", &index, NULL, NULL);
        fs_mem_fail(at[k], 0, FS_OK);
        CHECK(why && !strcmp(why, "not enough memory for the file system") && index == -1);
    }
    CHECK(mail_targets_add(&FS_USER, TARGETS, "Work", &index, NULL, NULL) == NULL && index == 1);
    static char big[MAIL_TARGETS_FILE_MAX + 1];         // too large: refused unread
    memset(big, 'a', sizeof(big));
    const struct {
        const char *text;
        size_t n;
    } bad[] = {{"no newline", 10}, {big, sizeof(big)}};
    for (size_t k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
        CHECK_EQ(fs_mem_put(TARGETS, bad[k].text, bad[k].n), FS_OK);
        const char *why = mail_targets_add(&FS_ROOT, TARGETS, "Work", &index, NULL, NULL);
        CHECK(why && !strcmp(why, "the move targets file isn't valid"));
    }
}

TEST(a_move_with_an_awkward_name) {
    fresh();
    static const char odd[] = "Odd \"q\" \\b";
    fake_box_t *box = fake_imap_add_box(&srv, odd, false);
    three();
    int index = -1;
    CHECK(mail_targets_add(&FS_USER, TARGETS, odd, &index, NULL, NULL) == NULL && index == 0);
    CHECK(mail_targets_add(&FS_USER, TARGETS, odd, &index, NULL, NULL) == NULL &&
          index == 0);                                                                // again
    CHECK(mail_targets_add(&FS_USER, TARGETS, "Archive", &index, NULL, NULL) == NULL && index == 1);
    CHECK(mail_targets_add(&FS_USER, TARGETS, "bad\r\nname", &index, NULL, NULL) != NULL);
    CHECK(mail_change_move(&change, 2, 0) == NULL);
    targets[0] = odd;
    targets[1] = NULL;                                              // not in this LIST
    ntargets = 2;
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK(logged(" UID MOVE 2 \"Odd \\\"q\\\" \\\\b\""));          // quoted, escaped
    CHECK_EQ(box->n, 1);
    CHECK_EQ(mail_sync_stats(y)->pushed_moves, 1);
    CHECK(mail_change_move(&change, 1, 1) == NULL);                 // to a target not in LIST
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->left_pending, 1);
    CHECK_EQ(server_flags(1), 0);
    CHECK(no_plain_expunge());
}

// A move or delete whose destination is the folder itself (a Trash LIST doesn't mark, a target
// that is the folder) can't be done: dropped, the message back in the list, nothing sent.
TEST(self_targets_come_back) {
    fresh();
    three();
    int index = -1;
    CHECK(mail_targets_add(&FS_USER, TARGETS, "INBOX", &index, NULL, NULL) == NULL);
    CHECK(mail_change_move(&change, 1, (unsigned)index) == NULL);
    targets[index] = "INBOX";
    ntargets = (unsigned)index + 1;
    CHECK(mail_change_delete(&change, 2) == NULL);
    trash = "INBOX";                                    // this folder is a name-only Trash
    in_trash = false;
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->self_dropped, 2);
    CHECK(!logged("MOVE") && !logged("COPY") && !logged("EXPUNGE") && !logged("STORE"));
    CHECK(on_card(1, 0) && on_card(2, 0));              // back in the list
    CHECK(records_have_files());
}

// Build Improvements' fuzzer (#444): in the marked Trash, a move whose target is Trash itself is
// a self-target too (only a delete there is the permanent kind).
TEST(a_move_into_the_trash_being_synced) {
    fresh();
    three();
    int index = -1;
    CHECK(mail_targets_add(&FS_USER, TARGETS, "INBOX", &index, NULL, NULL) == NULL);
    CHECK(mail_change_move(&change, 1, (unsigned)index) == NULL);
    targets[index] = "INBOX";
    ntargets = (unsigned)index + 1;
    trash = "INBOX";
    in_trash = true;                                    // INBOX plays the marked Trash
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->self_dropped, 1);
    CHECK_EQ(mail_sync_stats(y)->left_pending, 0);
    CHECK(!logged("MOVE") && !logged("COPY") && !logged("EXPUNGE"));
    CHECK(on_card(1, 0));
}

// --- big sets, resets ----------------------------------------------------------------------------

TEST(long_uid_sets_are_cut) {
    fresh();
    for (uint32_t i = 0; i < 120; i++)
        fake_imap_add(&srv, 1000000000u + i, 0, "m");
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    srv.log_len = 0;
    srv.log[0] = '\0';
    for (uint32_t i = 0; i < 120; i++)
        CHECK(mail_change_flag(&change, 1000000000u + i, IMAP_FLAG_SEEN, true) == NULL);
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    unsigned stores = 0;
    for (const char *p = srv.log; (p = strstr(p, "UID STORE ")) != NULL; p++) {
        const char *set = p + 10, *sp = strchr(set, ' ');
        CHECK(sp && sp - set <= 1000);
        stores++;
    }
    CHECK(stores >= 2);                                             // 120 x 11 > 1000
    CHECK_EQ(mail_sync_stats(y)->pushed_flags, 120);
    for (uint32_t i = 0; i < 120; i++)
        CHECK(server_flags(1000000000u + i) & IMAP_FLAG_SEEN);
}

TEST(a_reset_drops_pending_changes) {
    fresh();
    three();
    CHECK(mail_change_flag(&change, 1, IMAP_FLAG_FLAGGED, true) == NULL);
    CHECK(mail_change_delete(&change, 2) == NULL);
    srv.uidvalidity = 2000;
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK(mail_sync_stats(y)->reset);
    CHECK_EQ(mail_sync_stats(y)->dropped_pending, 2);
    CHECK(!logged("STORE") && !logged("MOVE"));
    CHECK(records_have_files());
}

TEST(a_message_gone_on_the_server_drops_its_change) {
    fresh();
    three();
    CHECK(mail_change_flag(&change, 1, IMAP_FLAG_FLAGGED, true) == NULL);
    fake_imap_drop(&srv, 1);
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    // A STORE to a UID that's gone is answered OK (RFC 3501): pushed, then pruned with it.
    CHECK_EQ(mail_sync_stats(y)->dropped_pending + mail_sync_stats(y)->pushed_flags, 1);
    CHECK(load() && !mail_fstate_find(&st, 1));
}

// --- undelete (mail reader, docs/design/mail-reader.md §4) -------------------------------------

// A delete taken back: the record has no state bit, so the next sync downloads the message again,
// its flags as the server has them now, and pushes nothing for it.
TEST(an_undelete_is_downloaded_again_by_the_next_sync) {
    fresh();
    fake_imap_add_box(&srv, "Trash", true);
    three();
    CHECK(mail_change_flag(&change, 2, IMAP_FLAG_FLAGGED, true) == NULL);   // a pending change...
    CHECK(mail_change_delete(&change, 2) == NULL);                          // ...lost with it
    CHECK(!on_card(2, 0) && !on_card(2, IMAP_FLAG_FLAGGED));
    CHECK(load() && st.r[1].state == MAIL_REC_DELETE && st.r[1].pending == 0);
    CHECK(mail_change_undelete(&change, 2) == NULL);
    CHECK(load() && st.n == 3 && st.r[1].uid == 2 && st.r[1].state == 0 && st.r[1].pending == 0);
    CHECK(!on_card(2, 0));                                                  // not on the card yet
    CHECK(records_have_files());
    fake_imap_set_flags(&srv, 2, IMAP_FLAG_ANSWERED);                       // the server's flags
    trash = "Trash";
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK(!logged("MOVE") && !logged("COPY") && !logged("STORE"));          // nothing pushed
    CHECK_EQ(mail_sync_stats(y)->downloaded, 1);
    CHECK(on_card(2, IMAP_FLAG_ANSWERED) && records_have_files());
    CHECK(load() && st.r[1].state == MAIL_REC_STORED && st.r[1].flags == IMAP_FLAG_ANSWERED);
    CHECK_EQ(files_in_cur(), 3);
    CHECK_EQ(server_flags(2), IMAP_FLAG_ANSWERED);
    // Now an ordinary message again: it can be changed and deleted.
    CHECK(mail_change_flag(&change, 2, IMAP_FLAG_SEEN, true) == NULL);
    CHECK(mail_change_delete(&change, 2) == NULL);
}

// The same against a server with no extensions, and when the message has left the server meanwhile
// (the sync drops its record: nothing to download).
TEST(an_undelete_is_downloaded_on_every_sync_path) {
    fresh();
    three();
    CHECK(mail_change_delete(&change, 1) == NULL);
    CHECK(mail_change_undelete(&change, 1) == NULL);
    srv.caps = FAKE_CAP_NONE;                                               // no UIDPLUS, CONDSTORE
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK(on_card(1, 0) && records_have_files() && files_in_cur() == 3);
    // A message gone from the server before the sync: the record goes, nothing is downloaded.
    CHECK(mail_change_delete(&change, 3) == NULL);
    CHECK(mail_change_undelete(&change, 3) == NULL);
    fake_imap_drop(&srv, 3);
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK(load() && !mail_fstate_find(&st, 3));
    CHECK_EQ(files_in_cur(), 2);
}

// A message that has fallen out of the newest `cap` is not listed: the sync drops its record (a
// due one included) rather than download it.
TEST(a_due_record_past_the_cap_is_pruned_not_downloaded) {
    fresh();
    three();
    CHECK(mail_change_delete(&change, 1) == NULL);
    CHECK(mail_change_undelete(&change, 1) == NULL);
    sync_cap = 2;                                                           // 2 and 3 are listed
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->downloaded, 0);
    CHECK(load() && st.n == 2 && !mail_fstate_find(&st, 1));
    CHECK(!on_card(1, 0) && files_in_cur() == 2 && records_have_files());
}

TEST(an_undelete_takes_back_a_permanent_delete) {
    fresh();
    three();
    in_trash = true;
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK(load());
    CHECK(mail_change_delete_permanent(&change, 3, st.uidvalidity) == NULL);
    CHECK(load() && st.r[2].state == (MAIL_REC_DELETE | MAIL_REC_PERMANENT));
    CHECK(mail_change_undelete(&change, 3) == NULL);
    CHECK(load() && st.r[2].state == 0);
    srv.log_len = 0;
    srv.log[0] = '\0';
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK(!logged("EXPUNGE") && !logged("STORE"));
    CHECK(server_flags(3) != 0xffff && on_card(3, IMAP_FLAG_SEEN));
}

TEST(an_undelete_refuses_what_is_not_a_delete) {
    fresh();
    three();
    const char *why = mail_change_undelete(&change, 1);                     // stored
    CHECK(why && !strcmp(why, "that message isn't deleted or moved") && mail_change_final(why));
    why = mail_change_undelete(&change, 99);
    CHECK(why && !strcmp(why, "no such message here") && mail_change_final(why));
    CHECK(load() && st.r[0].state == MAIL_REC_STORED);
    CHECK(mail_change_delete(&change, 1) == NULL);
    CHECK(mail_change_undelete(&change, 1) == NULL);
    why = mail_change_undelete(&change, 1);                                 // twice: due now
    CHECK(why && !strcmp(why, "that message isn't deleted or moved"));
    why = mail_change_flag(&change, 1, IMAP_FLAG_SEEN, true);               // a due row can't be
    CHECK(why && !strcmp(why, "no such message here"));                     // flagged either
    // No state file, a state that doesn't parse.
    fresh();
    why = mail_change_undelete(&change, 1);
    CHECK(why && !strcmp(why, "the folder hasn't been synced") && mail_change_final(why));
    CHECK_EQ(fs_mem_put(STATE, "not a state", 11), FS_OK);
    why = mail_change_undelete(&change, 1);
    CHECK(why && strstr(why, "isn't valid") && mail_change_final(why));
}

TEST(an_undelete_cut_before_its_save_changes_nothing) {
    fresh();
    fake_imap_add_box(&srv, "Trash", true);
    three();
    CHECK(mail_change_delete(&change, 2) == NULL);
    mail_change_t c = change;
    c.hook = cut_hook;
    cut_at = 1;                                                             // before the save
    CHECK(!strcmp(mail_change_undelete(&c, 2), "cut"));
    cut_at = 0;
    CHECK(load() && st.r[1].state == MAIL_REC_DELETE);                      // still a delete
    trash = "Trash";
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);                                  // and it is pushed
    CHECK(logged(" UID MOVE 2 \"Trash\"") && server_flags(2) == 0xffff);
    CHECK(records_have_files() && files_in_cur() == 2);
    // The step runs: cut_at 2 lets step 1 through.
    fresh();
    fake_imap_add_box(&srv, "Trash", true);
    three();
    CHECK(mail_change_delete(&change, 2) == NULL);
    c.hook = cut_hook;
    cut_at = 2;
    CHECK(mail_change_undelete(&c, 2) == NULL);
    cut_at = 0;
    trash = "Trash";
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK(!logged("MOVE") && on_card(2, 0) && records_have_files() && files_in_cur() == 3);
}

// A change made from what a reader showed: a folder another shell's sync has reset since (its
// UIDs are other messages) refuses a delete, a move and an undelete, as it refuses a flag.
TEST(a_reset_folder_refuses_every_change_from_a_chosen_message) {
    fresh();
    three();
    CHECK(load());
    mail_change_t c = change;
    c.uidvalidity = st.uidvalidity + 1;
    const char *why = mail_change_delete(&c, 1);
    CHECK(why && !strcmp(why, "the folder was reset since") && mail_change_final(why));
    why = mail_change_move(&c, 1, 0);
    CHECK(why && !strcmp(why, "the folder was reset since"));
    why = mail_change_flag(&c, 1, IMAP_FLAG_SEEN, true);
    CHECK(why && !strcmp(why, "the folder was reset since"));
    CHECK(on_card(1, 0) && load() && st.r[0].state == MAIL_REC_STORED);
    CHECK(mail_change_delete(&change, 1) == NULL);                          // 0: the commands
    why = mail_change_undelete(&c, 1);
    CHECK(why && !strcmp(why, "the folder was reset since"));
    CHECK(load() && st.r[0].state == MAIL_REC_DELETE);
    c.uidvalidity = st.uidvalidity;                                         // the same: goes
    CHECK(mail_change_undelete(&c, 1) == NULL);
    CHECK(mail_change_delete(&c, 3) == NULL);
    CHECK(mail_change_move(&c, 2, 0) == NULL);
}

// A change the card refuses says its reason in the words of fs_strerror() (#1371), from the state's
// read and from its save alike, and none is final (a kept \Answered mark waits, #915).
TEST(a_refused_change_says_the_cards_reason) {
    static const struct {
        fs_err_t err;
        const char *words;
    } c[] = {
        {FS_ROFS, "the card is read-only after an error: sd unmount, then sd mount"},
        {FS_NOMEM, "not enough memory for the file system"},
        {FS_BUSY, "in use by another command"},
        {FS_STALE, "The file/directory object is invalid"},
    };
    static const fs_mem_op_t at[] = {FS_MEM_OPEN, FS_MEM_READ, FS_MEM_WRITE, FS_MEM_RENAME};
    fresh();
    three();
    for (size_t i = 0; i < sizeof(c) / sizeof(c[0]); i++)
        for (size_t k = 0; k < sizeof(at) / sizeof(at[0]); k++) {
            fs_mem_fail(at[k], 1, c[i].err);
            const char *why = mail_change_flag(&change, 1, IMAP_FLAG_SEEN, true);
            fs_mem_fail(at[k], 0, FS_OK);
            CHECK(why && !strcmp(why, c[i].words) && !mail_change_final(why));
            CHECK(on_card(1, 0) && load() && st.r[0].pending == 0);
        }
    CHECK(mail_change_flag(&change, 1, IMAP_FLAG_SEEN, true) == NULL);
}

// --- the cred (docs/design/ext4.md §4.6 rule 9) --------------------------------------------------

// A copy of `from` at `to`, beside the layer, for a folder placed where the sync doesn't write.
static bool copy_file(const char *from, const char *to) {
    static uint8_t buf[MAIL_STATE_FILE_MAX];
    size_t got = 0;
    if (fs_mem_get(from, buf, sizeof(buf), &got) != FS_OK || got > sizeof(buf))
        return false;
    return fs_mem_put(to, buf, got) == FS_OK;
}

// Every card call goes as c->who (mail_targets_add()'s `who`): the folder copied into the
// protected /var/conf, a user's change is refused there and leaves it as it was, the console's
// goes through. Under /var/mail both are the same (the tests above, as FS_USER).
// --- many at once (mail-reader-2.md §4) ---------------------------------------------------------

#define MANY 12u
static void dozen(void) {
    for (uint32_t u = 1; u <= MANY; u++)
        fake_imap_add(&srv, u, 0, "many");
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    srv.log_len = 0;
    srv.log[0] = '\0';
}

static const uint32_t all[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};

// Runs a change to its end, or `steps` steps of it and a stop.
static const char *many(const mail_change_t *c, mail_many_what_t what, const uint32_t *uids,
                        uint32_t n, unsigned steps, mail_many_result_t *res) {
    const char *why;
    mail_many_t *m = mail_many_start(c, what, uids, n, &why);
    memset(res, 0, sizeof(*res));
    if (!m)
        return why;
    while (steps-- && mail_many_step(m))
        ;
    return mail_many_end(m, res);
}

static const mail_many_what_t seen = {.op = MAIL_MANY_FLAG, .flag = IMAP_FLAG_SEEN, .on = true};
static const mail_many_what_t flagged = {.op = MAIL_MANY_FLAG, .flag = IMAP_FLAG_FLAGGED,
                                         .on = true};
static const mail_many_what_t deleted = {.op = MAIL_MANY_DELETE};

// A state of another version of SOS (the form before #1230, an older SOS's; any other "SOSMST",
// another version's): every change is refused with the words that say so, one message or many,
// and neither the state nor a file is touched. The refusal is not a final one: a kept \Answered
// mark waits (answered.h).
TEST(a_change_to_an_older_state_is_refused_and_nothing_touched) {
    fresh();
    three();
    static uint8_t was[MAIL_STATE_FILE_MAX], is[MAIL_STATE_FILE_MAX];
    size_t n_was = 0, n_is = 0;
    CHECK_EQ(fs_mem_get(STATE, was, sizeof(was), &n_was), FS_OK);
    for (int form = 0; form < 2; form++) {
        was[6] = form ? '3' : '1';                                  // "SOSMST1\n", "SOSMST3\n"
        CHECK_EQ(fs_mem_put(STATE, was, n_was), FS_OK);
        own_paths(FS_UID_NOBODY, STATE, NULL);
        unsigned renames = fs_mem_calls(FS_MEM_RENAME);
        const uint32_t uids[] = {1, 2};
        mail_many_result_t res;
        const char *why[] = {
            mail_change_flag(&change, 1, IMAP_FLAG_SEEN, true),
            mail_change_delete(&change, 2),
            mail_change_undelete(&change, 2),
            mail_change_move(&change, 3, 0),
            many(&change, seen, uids, 2, 100, &res),
            many(&change, deleted, uids, 2, 100, &res),
        };
        for (size_t i = 0; i < sizeof(why) / sizeof(why[0]); i++)
            CHECK(why[i] && !strcmp(why[i], form ? MAIL_OTHER_STATE : MAIL_OLD_STATE) &&
                  !mail_change_final(why[i]));
        CHECK_EQ(fs_mem_calls(FS_MEM_RENAME), renames);
        CHECK_EQ(fs_mem_get(STATE, is, sizeof(is), &n_is), FS_OK);
        CHECK(n_is == n_was && !memcmp(is, was, n_was));
        CHECK_EQ(files_in_cur(), 3u);
        CHECK(on_card(1, 0) && on_card(2, 0) && on_card(3, IMAP_FLAG_SEEN));
    }
}

TEST(a_change_of_many_saves_the_state_once_and_is_pushed) {
    fresh();
    dozen();
    trash = "Trash";
    mail_many_result_t res;
    unsigned renames = fs_mem_calls(FS_MEM_RENAME);
    CHECK(many(&change, seen, all, MANY, UINT32_MAX, &res) == NULL);
    CHECK(res.saved && res.done == MANY && !res.gone && !res.passed && !res.left);
    // The files' renames and the state's one save (put in place by a rename).
    CHECK_EQ(fs_mem_calls(FS_MEM_RENAME) - renames, MANY + 1);
    for (uint32_t u = 1; u <= MANY; u++)
        CHECK(on_card(u, IMAP_FLAG_SEEN) && !on_card(u, 0));
    CHECK(records_have_files());
    renames = fs_mem_calls(FS_MEM_RENAME);
    CHECK(many(&change, seen, all, MANY, UINT32_MAX, &res) == NULL);     // already so
    CHECK(res.done == MANY && !res.saved);
    CHECK_EQ(fs_mem_calls(FS_MEM_RENAME), renames);
    renames = fs_mem_calls(FS_MEM_RENAME);
    CHECK(many(&change, deleted, all, 5, UINT32_MAX, &res) == NULL);
    CHECK_EQ(fs_mem_calls(FS_MEM_RENAME) - renames, 1);
    CHECK_EQ(res.done, 5u);
    CHECK_EQ(files_in_cur(), MANY - 5);
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    for (uint32_t u = 1; u <= MANY; u++)
        CHECK_EQ(server_flags(u), u <= 5 ? 0xffffu : (unsigned)IMAP_FLAG_SEEN);
    CHECK(records_have_files() && no_plain_expunge());
}

TEST(a_change_of_many_counts_what_went_and_what_it_does_not_apply_to) {
    fresh();
    dozen();
    mail_many_result_t res;
    CHECK(mail_change_delete(&change, 2) == NULL);
    CHECK(mail_change_move(&change, 3, 0) == NULL);
    CHECK(mail_change_delete(&change, 4) == NULL && mail_change_undelete(&change, 4) == NULL);
    static const uint32_t some[] = {1, 2, 3, 4, 5, 99};
    CHECK(many(&change, seen, some, 6, UINT32_MAX, &res) == NULL);
    CHECK(res.done == 2 && res.gone == 1 && res.passed == 3);   // 99 gone; 2, 3 and 4 passed
    CHECK(many(&change, (mail_many_what_t){.op = MAIL_MANY_UNDELETE}, some, 6, UINT32_MAX,
               &res) == NULL);
    CHECK(res.done == 2 && res.gone == 1 && res.passed == 3);
    CHECK(load() && st.r[1].state == 0 && st.r[2].state == 0 && st.r[2].move_to == 0);
    CHECK(many(&change, seen, &some[5], 1, UINT32_MAX, &res) == NULL);
    CHECK(!res.saved && res.gone == 1 && !res.done);
    CHECK(many(&change, seen, some, 0, UINT32_MAX, &res) == NULL && !res.saved);
    // Refusals of the whole.
    mail_change_t c = change;
    c.uidvalidity = st.uidvalidity + 1;
    CHECK(!strcmp(many(&c, deleted, some, 6, 1, &res), "the folder was reset since"));
    CHECK(many(&change, (mail_many_what_t){.op = MAIL_MANY_FLAG, .flag = 3}, some, 6, 1,
               &res) != NULL);
    CHECK(many(&change, (mail_many_what_t){.op = MAIL_MANY_MOVE, .target = MAIL_TARGETS_MAX}, some,
               6, 1, &res) != NULL);
}

// Stopped after any number of steps: before the save nothing changed, after it the whole change
// stands, whatever files were done; the files not renamed are still found, and the sync does the
// rest.
TEST(a_change_of_many_stopped_anywhere_is_nothing_or_all_of_it) {
    for (unsigned op = 0; op < 2; op++)
        for (unsigned steps = 0; steps < MANY + 5; steps++) {
            fresh();
            dozen();
            trash = "Trash";
            mail_many_result_t res;
            CHECK(many(&change, op ? deleted : flagged, all, MANY, steps, &res) == NULL);
            CHECK_EQ(res.done, res.saved ? MANY : 0u);
            CHECK_EQ(res.saved, steps >= 1);                    // the save comes first
            CHECK(records_find_files());
            CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
            for (uint32_t u = 1; u <= MANY; u++)
                CHECK_EQ(server_flags(u), !res.saved ? 0u
                                          : op       ? 0xffffu
                                                     : (unsigned)IMAP_FLAG_FLAGGED);
            CHECK(records_have_files());
            CHECK_EQ(files_in_cur(), op && res.saved ? 0u : MANY);
        }
}

// Every kind of change cut before every step (nothing more is written: the power, or the card), then
// a sync abandoned after some steps (as by a power cut: it saves nothing on its way out, as Ctrl-C
// would have it do), then a complete one: nothing or all of it, and no file without a record.
TEST(every_change_of_many_cut_then_a_stopped_sync_then_a_complete_one) {
    static const mail_many_op_t ops[] = {MAIL_MANY_FLAG, MAIL_MANY_DELETE, MAIL_MANY_UNDELETE,
                                         MAIL_MANY_DELETE_PERMANENT, MAIL_MANY_MOVE};
    static const int stops[] = {0, 3, 10, 30, 80};
    for (unsigned op = 0; op < 5; op++)
        for (unsigned steps = 0; steps < MANY + 5; steps++)
            for (unsigned k = 0; k < 5; k++) {
                fresh();
                fake_box_t *box = fake_imap_add_box(&srv, "Trash", true);
                fake_box_t *to = fake_imap_add_box(&srv, "Archive", false);
                in_trash = ops[op] == MAIL_MANY_DELETE_PERMANENT;
                dozen();
                trash = in_trash ? NULL : "Trash";
                targets[0] = "Archive";
                ntargets = 1;
                mail_many_result_t res;
                if (ops[op] == MAIL_MANY_UNDELETE)
                    CHECK(many(&change, deleted, all, MANY, UINT32_MAX, &res) == NULL);
                CHECK(load());
                mail_change_t c = change;
                c.uidvalidity = st.uidvalidity;
                mail_many_what_t what = {.op = ops[op], .flag = IMAP_FLAG_FLAGGED, .on = true};
                CHECK(many(&c, what, all, MANY, steps, &res) == NULL);
                sync_steps = stops[k];
                (void)sync_once();
                sync_steps = 200000;
                CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
                bool stays = ops[op] == MAIL_MANY_FLAG || res.saved == (ops[op] == MAIL_MANY_UNDELETE);
                for (uint32_t u = 1; u <= MANY; u++)
                    CHECK_EQ(server_flags(u), !stays                                 ? 0xffffu
                                              : ops[op] == MAIL_MANY_FLAG && res.saved
                                                  ? (unsigned)IMAP_FLAG_FLAGGED
                                                  : 0u);
                CHECK(records_have_files());
                CHECK_EQ(files_in_cur(), stays ? MANY : 0u);
                CHECK_EQ(to->n, ops[op] == MAIL_MANY_MOVE && !stays ? MANY : 0u);
                CHECK_EQ(box->n, (ops[op] == MAIL_MANY_DELETE || ops[op] == MAIL_MANY_UNDELETE) &&
                                     !stays ? MANY : 0u);
            }
}

// The same with the power cut, or the card gone, instead of a stop: nothing more is written.
TEST(a_change_of_many_with_the_card_gone_writes_no_more_and_the_sync_repairs_it) {
    for (unsigned op = 0; op < 2; op++)
        for (unsigned steps = 0; steps < MANY + 5; steps++) {
            fresh();
            dozen();
            trash = "Trash";
            mail_many_result_t res;
            const char *why;
            mail_many_t *m = mail_many_start(&change, op ? deleted : flagged, all, MANY, &why);
            CHECK(m != NULL);
            for (unsigned i = 0; i < steps && mail_many_step(m); i++)
                ;
            unsigned writes = fs_mem_calls(FS_MEM_WRITE), renames = fs_mem_calls(FS_MEM_RENAME);
            CHECK(mail_many_end(m, &res) == NULL);
            CHECK_EQ(fs_mem_calls(FS_MEM_WRITE), writes);
            CHECK_EQ(fs_mem_calls(FS_MEM_RENAME), renames);
            CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
            for (uint32_t u = 1; u <= MANY; u++)
                CHECK_EQ(server_flags(u), !res.saved ? 0u
                                          : op       ? 0xffffu
                                                     : (unsigned)IMAP_FLAG_FLAGGED);
            CHECK(records_have_files());
            CHECK_EQ(files_in_cur(), op && res.saved ? 0u : MANY);
        }
}

// A change cut before its rename leaves the file under its old flags. Others after it, cut in
// their turn, still find the file: the rename and the removal look for it under the other flags.
TEST(changes_cut_one_after_another_never_lose_the_file) {
    for (unsigned second = 1; second <= 3; second++)
        for (unsigned last = 0; last < 2; last++) {
            fresh();
            three();
            trash = "Trash";
            mail_change_t c = change;
            c.hook = cut_hook;
            cut_at = 2;                                         // saved, the file not renamed
            CHECK(!strcmp(mail_change_flag(&c, 2, IMAP_FLAG_SEEN, true), "cut"));
            CHECK(load() && st.r[1].pending == 0x0101 && on_card(2, 0));
            cut_at = second;
            (void)mail_change_flag(&c, 2, IMAP_FLAG_FLAGGED, true);
            if (last) {
                CHECK(mail_change_delete(&change, 2) == NULL);
                CHECK_EQ(files_in_cur(), 2u);                   // it was found, and removed
            } else {
                CHECK(mail_change_flag(&change, 2, IMAP_FLAG_ANSWERED, true) == NULL);
                CHECK(records_have_files());
                CHECK_EQ(files_in_cur(), 3u);
                CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
                CHECK_EQ(server_flags(2),
                         (unsigned)(IMAP_FLAG_SEEN | IMAP_FLAG_ANSWERED |
                                    (second > 1 ? IMAP_FLAG_FLAGGED : 0)));
            }
        }
}

TEST(a_change_of_many_that_the_card_refuses) {
    fresh();
    dozen();
    mail_many_result_t res;
    fs_mem_fail(FS_MEM_WRITE, 1, FS_IO);                        // the save: nothing changed
    CHECK(many(&change, seen, all, MANY, UINT32_MAX, &res) != NULL);
    CHECK(!res.saved && !res.done);
    CHECK(load() && st.r[0].pending == 0 && on_card(1, 0));
    fs_mem_fail(FS_MEM_RENAME, 3, FS_IO);                       // the second file: it waits
    CHECK(many(&change, seen, all, MANY, UINT32_MAX, &res) == NULL);
    CHECK(res.saved && res.done == MANY);
    CHECK(on_card(1, IMAP_FLAG_SEEN) && on_card(2, 0) && on_card(3, IMAP_FLAG_SEEN));
    CHECK(records_find_files());
    CHECK_EQ(sync_once(), MAIL_SYNC_DONE);
    CHECK_EQ(server_flags(2), IMAP_FLAG_SEEN);
    CHECK(records_have_files());                                // the sync renamed it
}

TEST(a_change_goes_as_its_cred) {
    fresh();
    three();
    char name[MAIL_FILE_NAME_MAX + 1], from[128], to[128];
    mail_maildir_name(1, srv.uidvalidity, 0, name, sizeof(name));
    snprintf(from, sizeof(from), MAILDIR "/cur/%s", name);
    snprintf(to, sizeof(to), "/var/conf/box/cur/%s", name);
    (void)fs_mkdir(&FS_SYSTEM, "/var/conf");
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/conf/box"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/conf/box/cur"), FS_OK);
    CHECK(copy_file(STATE, "/var/conf/box/INBOX.state") && copy_file(from, to));
    mail_change_t c = {.who = &FS_USER, .maildir = "/var/conf/box",
                       .state_file = "/var/conf/box/INBOX.state"};
    const char *why = mail_change_flag(&c, 1, IMAP_FLAG_SEEN, true);
    CHECK(why && !strcmp(why, "permission denied"));
    fs_stat_t fi;
    CHECK(fs_stat(&FS_SYSTEM, to, &fi) == FS_OK);                                // not renamed
    int index = -1;
    why = mail_targets_add(&FS_USER, "/var/conf/box/folders", "Archive", &index, NULL, NULL);
    CHECK(why && !strcmp(why, "permission denied") && index == -1);
    CHECK(fs_stat(&FS_SYSTEM, "/var/conf/box/folders", &fi) == FS_NOENT);
    c.who = &FS_ROOT;
    CHECK(mail_change_flag(&c, 1, IMAP_FLAG_SEEN, true) == NULL);
    CHECK(fs_stat(&FS_SYSTEM, to, &fi) == FS_NOENT);                           // renamed
    mail_maildir_name(1, srv.uidvalidity, IMAP_FLAG_SEEN, name, sizeof(name));
    snprintf(to, sizeof(to), "/var/conf/box/cur/%s", name);
    CHECK(fs_stat(&FS_SYSTEM, to, &fi) == FS_OK);
    CHECK(mail_targets_add(&FS_ROOT, "/var/conf/box/folders", "Archive", &index, NULL,
                           NULL) == NULL && index == 0);
    CHECK(mail_change_delete(&c, 1) == NULL);
    CHECK(fs_stat(&FS_SYSTEM, to, &fi) == FS_NOENT);                           // removed as the console
}

int main(int argc, char **argv) {
    if (test_args(argc, argv))
        return 2;
    fake_imap_init(&srv);
    RUN(a_change_without_room_for_the_state_is_refused);
    RUN(a_flag_change_is_pushed);
    RUN(answered_with_uidvalidity);
    RUN(a_flag_change_cut_at_every_step);
    RUN(a_refused_store_keeps_the_change);
    RUN(a_delete_goes_to_trash);
    RUN(a_delete_cut_after_its_save);
    RUN(deletes_without_move);
    RUN(a_delete_in_trash_is_permanent);
    RUN(an_unconfirmed_delete_in_trash_comes_back);
    RUN(permanent_only_in_trash);
    RUN(trash_without_uidplus_is_only_flagged);
    RUN(a_long_awkward_target_and_many_moves);
    RUN(no_trash_leaves_deletes_pending);
    RUN(a_move_taken_back_before_the_sync);
    RUN(an_unreadable_target_map_refuses_the_move);
    RUN(a_target_map_the_card_refuses_says_why);
    RUN(a_move_with_an_awkward_name);
    RUN(self_targets_come_back);
    RUN(a_move_into_the_trash_being_synced);
    RUN(long_uid_sets_are_cut);
    RUN(a_reset_drops_pending_changes);
    RUN(a_message_gone_on_the_server_drops_its_change);
    RUN(an_undelete_is_downloaded_again_by_the_next_sync);
    RUN(an_undelete_is_downloaded_on_every_sync_path);
    RUN(a_due_record_past_the_cap_is_pruned_not_downloaded);
    RUN(an_undelete_takes_back_a_permanent_delete);
    RUN(an_undelete_refuses_what_is_not_a_delete);
    RUN(an_undelete_cut_before_its_save_changes_nothing);
    RUN(a_reset_folder_refuses_every_change_from_a_chosen_message);
    RUN(a_refused_change_says_the_cards_reason);
    RUN(a_change_to_an_older_state_is_refused_and_nothing_touched);
    RUN(a_change_of_many_saves_the_state_once_and_is_pushed);
    RUN(a_change_of_many_counts_what_went_and_what_it_does_not_apply_to);
    RUN(a_change_of_many_stopped_anywhere_is_nothing_or_all_of_it);
    RUN(every_change_of_many_cut_then_a_stopped_sync_then_a_complete_one);
    RUN(a_change_of_many_with_the_card_gone_writes_no_more_and_the_sync_repairs_it);
    RUN(changes_cut_one_after_another_never_lose_the_file);
    RUN(a_change_of_many_that_the_card_refuses);
    RUN(a_change_goes_as_its_cred);
    fake_imap_free(&srv);
    free(y);
    if (test_unknown_names())
        return 2;
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
