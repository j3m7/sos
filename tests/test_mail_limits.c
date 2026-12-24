// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The time limits of a sync and of a session while a command is out: MAIL_SYNC_TIME_LIMIT_MS in
// every phase that waits (email-sync.md P9), MAIL_SESSION_CMD_MS and MAIL_SESSION_LOGOUT_MS. The
// server is mail_fake_server.c's with its connection wrapped. The clock is the test's, a second a
// step.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "files/sdcard.h"
#include "files/stage.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "mail_fake_server.h"
#include "mail/maildir.h"
#include "mail/sync.h"

#include "fs_own.h"
#include "test.h"

static fake_imap_t srv;
static mail_session_t sess;
static uint32_t now = 1000;
static mail_sync_t *y;
extern int stub_holders, stub_bad_releases;

static const char *maildir = "/var/mail/work";
static const char *state_file = "/var/mail/_state/work/INBOX.state";

// --- the trickling server ----------------------------------------------------------------------

static struct {
    mail_io_t inner;
    const char *trigger;            // in a command line: that command is never completed
    bool on;
    uint32_t every_ms, last_ms;     // an untagged line each every_ms
    size_t text;                    // ...of this many bytes of text
    char pend[600];
    size_t pend_len, pend_pos;
    char cmd[2048];
    size_t cmd_len;
    char hit[128];                  // the command line that started it
    unsigned lines;
    uint64_t bytes;
} tr;

static uint32_t answer_after_ms;     // an honest answer comes this long after a command (not in the login)
static uint32_t sent_at;

static int tr_read(void *ctx, uint8_t *buf, size_t cap) {
    (void)ctx;
    if (!tr.on && sess.st == MAIL_S_BUSY && (uint32_t)(now - sent_at) < answer_after_ms)
        return 0;
    if (!tr.on)
        return tr.inner.read(tr.inner.ctx, buf, cap);
    if (tr.pend_pos >= tr.pend_len) {
        if ((uint32_t)(now - tr.last_ms) < tr.every_ms)
            return 0;
        tr.last_ms = now;
        size_t n;
        n = (size_t)snprintf(tr.pend, sizeof(tr.pend), "* OK ");
        memset(tr.pend + n, 'x', tr.text);
        n += tr.text;
        memcpy(tr.pend + n, "\r\n", 2);
        tr.pend_len = n + 2;
        tr.pend_pos = 0;
        tr.lines++;
    }
    size_t n = tr.pend_len - tr.pend_pos;
    if (n > cap)
        n = cap;
    memcpy(buf, tr.pend + tr.pend_pos, n);
    tr.pend_pos += n;
    tr.bytes += n;
    return (int)n;
}

// Whole lines go on to the fake server; the one with the trigger doesn't (so it is never answered).
static int tr_write(void *ctx, const uint8_t *buf, size_t n) {
    (void)ctx;
    for (size_t i = 0; i < n; i++) {
        if (tr.cmd_len < sizeof(tr.cmd) - 1)
            tr.cmd[tr.cmd_len++] = (char)buf[i];
        if (buf[i] != '\n')
            continue;
        sent_at = now;
        tr.cmd[tr.cmd_len] = '\0';
        if (!tr.on && tr.trigger && strstr(tr.cmd, tr.trigger)) {
            tr.on = true;
            tr.last_ms = now;
            snprintf(tr.hit, sizeof(tr.hit), "%.*s", (int)strcspn(tr.cmd, "\r\n"), tr.cmd);
        } else if (!tr.on) {
            tr.inner.write(tr.inner.ctx, (const uint8_t *)tr.cmd, tr.cmd_len);
        }
        tr.cmd_len = 0;
    }
    return (int)n;
}

// --- the card ------------------------------------------------------------------------------------

static mail_rec_t recs[MAIL_STATE_MAX];
static mail_fstate_t loaded = {.cap = MAIL_STATE_MAX, .r = recs};

static void fresh_card(void) {
    fs_mem_reset();
    fs_mem_set_capacity(16u << 20);
    fs_init(&fs_mem_backend);
    CHECK(fs_mkdir(&FS_SYSTEM, "/var") == FS_OK);
    CHECK(fs_mkdir(&FS_SYSTEM, "/var/mail") == FS_OK);
    own_paths(FS_UID_NOBODY, "/var/mail", NULL);
    srv.n = 0;
    srv.uidvalidity = 1000;
    srv.lie = 0;
}

// One sync against the server; with `trigger`, the command holding it is trickled at instead of
// answered. A second of the clock a step, for at most `seconds`. The time limit is set as mail_cmd.c
// sets it (from the start). Gives back the result and, in *ran_s, how long it ran.

static uint32_t limit_ms = MAIL_SYNC_TIME_LIMIT_MS;
static const char *trash;

static mail_sync_result_t sync_for(const char *trigger, uint32_t seconds, uint32_t *ran_s) {
    fake_imap_connect(&srv);
    memset(&tr, 0, sizeof(tr));
    tr.inner = fake_imap_io(&srv);
    tr.trigger = trigger;
    tr.every_ms = 25000;
    tr.text = 300;
    mail_io_t io = {tr_read, tr_write, NULL};
    uint32_t t0 = now;
    CHECK(mail_session_start(&sess, &io, "me", "pw", 2, now));
    for (int i = 0; i < 1000 && mail_session_step(&sess, now) != MAIL_S_READY; i++)
        ;
    CHECK_EQ(sess.st, MAIL_S_READY);
    free(y);
    y = malloc(mail_sync_size(500));
    mail_sync_opts_t o = {
        .who = &FS_USER,
        .folder = "INBOX", .folder_len = 5, .maildir = maildir, .state_file = state_file,
        .cap = 500, .deadline = true, .deadline_ms = now + limit_ms, .trash = trash,
    };
    CHECK(mail_sync_start(y, &sess, &o));
    mail_sync_result_t r = MAIL_SYNC_RUNNING;
    while (r == MAIL_SYNC_RUNNING && (now - t0) / 1000 < seconds) {
        r = mail_sync_step(y, now);
        now += 1000;
    }
    *ran_s = (now - t0) / 1000;
    return r;
}

static void finish(void) {
    mail_sync_end(y);                       // what Ctrl-C's job_free() comes to
    CHECK_EQ(stub_holders, 0);
    CHECK_EQ(stub_bad_releases, 0);
}

#define DAY_S (24u * 60 * 60)
#define LIMIT_S (MAIL_SYNC_TIME_LIMIT_MS / 1000)

#define GRACE_S (MAIL_SYNC_WAIT_GRACE_MS / 1000)

// Cut at the limit, `grace` seconds later at most: a clean stop that says why, the files hold given
// back and the session over.
static void cut_at_the_limit(const char *trigger, uint32_t grace) {
    uint32_t ran;
    CHECK_EQ(sync_for(trigger, DAY_S, &ran), MAIL_SYNC_DONE);
    const mail_sync_stats_t *st = mail_sync_stats(y);
    CHECK(tr.on);                           // the command was sent, and trickled at
    CHECK(ran >= LIMIT_S + grace && ran <= LIMIT_S + grace + 5);
    CHECK(st->late && st->stopped && st->cut);
    CHECK(st->stop_why && !strcmp(st->stop_why, MAIL_SYNC_DEADLINE_WHY));
    CHECK_EQ(stub_holders, 0);
    CHECK_EQ(sess.st, MAIL_S_DONE);
    finish();
}

static void read_state(void) {
    static uint8_t buf[MAIL_STATE_FILE_MAX];
    fs_file_t f;
    size_t got = 0;
    CHECK(fs_open(&f, &FS_SYSTEM, state_file, FS_O_READ) == FS_OK);
    CHECK(fs_read(&f, buf, sizeof(buf), &got) == FS_OK);
    fs_close(&f);
    CHECK(mail_fstate_parse(buf, got, &loaded) == NULL);
}

static void write_state(void) {
    static uint8_t buf[MAIL_STATE_FILE_MAX];
    fs_file_t f;
    size_t put = 0;
    size_t n = mail_fstate_write(&loaded, buf, sizeof(buf));
    CHECK(n > 0);
    CHECK(fs_open(&f, &FS_SYSTEM, state_file, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC) == FS_OK);
    CHECK(fs_write(&f, buf, n, &put) == FS_OK && put == n);
    CHECK(fs_close(&f) == FS_OK);
    own_paths(FS_USER.uid, state_file, NULL);
}

// \Seen to set on every message, waiting to be pushed.
static void mark_seen(void) {
    read_state();
    for (uint32_t i = 0; i < loaded.n; i++)
        loaded.r[i].pending = (uint16_t)(IMAP_FLAG_SEEN | (IMAP_FLAG_SEEN << 8));
    write_state();
}

static void a_synced_message(void) {
    fresh_card();
    fake_imap_add(&srv, 1, 0, "m");
    uint32_t ran;
    CHECK_EQ(sync_for(NULL, DAY_S, &ran), MAIL_SYNC_DONE);
    finish();
}

TEST(a_download_is_cut_at_the_limit) {
    fresh_card();
    fake_imap_add(&srv, 1, 0, "m");
    cut_at_the_limit("BODY.PEEK[", 0);
}

TEST(opening_the_folder_is_cut) {
    a_synced_message();
    cut_at_the_limit(" EXAMINE ", GRACE_S);
    read_state();                           // as it was
    CHECK_EQ(loaded.n, 1);
}

TEST(opening_the_folder_is_cut_with_a_change_waiting) {
    a_synced_message();
    mark_seen();
    cut_at_the_limit(" SELECT ", GRACE_S);
    CHECK_EQ(mail_sync_stats(y)->left_pending, 1);
    read_state();
    CHECK(loaded.r[0].pending != 0);
}

TEST(the_listing_is_cut) {
    a_synced_message();
    cut_at_the_limit(" FETCH ", GRACE_S);
    read_state();                           // nothing taken for gone
    CHECK_EQ(loaded.n, 1);
}

TEST(a_push_is_cut_and_stays_pending) {
    a_synced_message();
    mark_seen();
    cut_at_the_limit(" UID STORE ", GRACE_S);
    CHECK_EQ(mail_sync_stats(y)->left_pending, 1);
    read_state();
    CHECK_EQ(loaded.n, 1);
    CHECK(loaded.r[0].pending != 0);
    uint32_t ran;
    CHECK_EQ(sync_for(NULL, DAY_S, &ran), MAIL_SYNC_DONE);     // the next sync pushes it
    CHECK(!mail_sync_stats(y)->late);
    finish();
    read_state();
    CHECK_EQ(loaded.r[0].pending, 0);
}

// Past the limit no push begins: the session stays good, the change stays pending.
TEST(no_push_begins_past_the_limit) {
    a_synced_message();
    mark_seen();
    fake_imap_connect(&srv);
    mail_io_t io = fake_imap_io(&srv);
    CHECK(mail_session_start(&sess, &io, "me", "pw", 2, now));
    for (int i = 0; i < 1000 && mail_session_step(&sess, now) != MAIL_S_READY; i++)
        ;
    free(y);
    y = malloc(mail_sync_size(500));
    mail_sync_opts_t o = {
        .who = &FS_USER,
        .folder = "INBOX", .folder_len = 5, .maildir = maildir, .state_file = state_file,
        .cap = 500, .deadline = true, .deadline_ms = now,
    };
    CHECK(mail_sync_start(y, &sess, &o));
    mail_sync_result_t r;
    while ((r = mail_sync_step(y, now)) == MAIL_SYNC_RUNNING)
        ;
    const mail_sync_stats_t *st = mail_sync_stats(y);
    CHECK_EQ(r, MAIL_SYNC_DONE);
    CHECK(st->late && st->stopped && !st->cut);
    CHECK_EQ(st->left_pending, 1);
    CHECK_EQ(sess.st, MAIL_S_READY);
    finish();
    read_state();
    CHECK_EQ(loaded.n, 1);
    CHECK(loaded.r[0].pending != 0);
}

// A delete goes out in three commands to a server without MOVE. Each answer takes 25 s and the limit
// comes during the first: all three are sent, so that the message is copied once.
TEST(a_push_in_steps_is_finished) {
    a_synced_message();
    read_state();
    loaded.r[0].state = MAIL_REC_DELETE;
    write_state();
    memset(srv.boxes, 0, sizeof(srv.boxes));
    snprintf(srv.boxes[0].name, sizeof(srv.boxes[0].name), "Trash");
    srv.boxes[0].trash = true;
    srv.boxes[0].uidnext = 1;
    srv.nboxes = 1;
    srv.caps = FAKE_CAP_UIDPLUS;
    srv.nops = 0;
    trash = "Trash";
    answer_after_ms = 25000;
    limit_ms = 30000;                       // the folder is open after 25 s, the copy out until 50
    uint32_t ran;
    CHECK_EQ(sync_for(NULL, DAY_S, &ran), MAIL_SYNC_DONE);
    CHECK(!mail_sync_stats(y)->cut);
    CHECK_EQ(mail_sync_stats(y)->pushed_deletes, 1);
    finish();
    answer_after_ms = 0;
    limit_ms = MAIL_SYNC_TIME_LIMIT_MS;
    CHECK_EQ(sync_for(NULL, DAY_S, &ran), MAIL_SYNC_DONE);     // the next has nothing to repeat
    finish();
    CHECK_EQ(srv.nops, 1);
    CHECK_EQ(srv.boxes[0].n, 1);
    CHECK_EQ(srv.n, 0);
    trash = NULL;
    srv.caps = 0;
    srv.nboxes = 0;
}

// --- the session's own limits --------------------------------------------------------------------

// Logged in, then `trigger`'s command sent by the caller.
static void log_in(const char *trigger) {
    fake_imap_connect(&srv);
    memset(&tr, 0, sizeof(tr));
    tr.inner = fake_imap_io(&srv);
    tr.trigger = trigger;
    tr.every_ms = 25000;
    tr.text = 300;
    mail_io_t io = {tr_read, tr_write, NULL};
    CHECK(mail_session_start(&sess, &io, "me", "pw", 2, now));
    for (int i = 0; i < 1000 && mail_session_step(&sess, now) != MAIL_S_READY; i++)
        ;
    CHECK_EQ(sess.st, MAIL_S_READY);
}

static uint32_t step_until_over(void) {
    uint32_t t0 = now;
    mail_state_t st = sess.st;
    while (st != MAIL_S_DONE && st != MAIL_S_FAILED && st != MAIL_S_READY && now - t0 < DAY_S * 1000) {
        now += 1000;
        st = mail_session_step(&sess, now);
    }
    return now - t0;
}

TEST(a_logout_has_a_time_limit) {
    log_in(" LOGOUT");
    mail_session_logout(&sess, now);
    uint32_t took = step_until_over();
    CHECK(tr.on);
    CHECK_EQ(sess.st, MAIL_S_FAILED);
    CHECK(took > MAIL_SESSION_LOGOUT_MS && took <= MAIL_SESSION_LOGOUT_MS + 1000);
    CHECK(!strcmp(mail_session_error(&sess), "the logout took too long: timed out"));
}

TEST(a_command_has_a_time_limit) {
    log_in(" NOOP");
    now += 2 * MAIL_SESSION_CMD_MS;         // idle time before it doesn't count
    CHECK_EQ(mail_session_step(&sess, now), MAIL_S_READY);
    CHECK(mail_session_command(&sess, "NOOP") != NULL);
    CHECK(mail_session_send(&sess, now));
    uint32_t took = step_until_over();
    CHECK(tr.on);
    CHECK_EQ(sess.st, MAIL_S_FAILED);
    CHECK(took > MAIL_SESSION_CMD_MS && took <= MAIL_SESSION_CMD_MS + 1000);
    CHECK(!strcmp(mail_session_error(&sess), "the server took too long over a command: timed out"));
}

int main(int argc, char **argv) {
    if (test_args(argc, argv))
        return 2;
    fake_imap_init(&srv);
    RUN(a_download_is_cut_at_the_limit);
    RUN(opening_the_folder_is_cut);
    RUN(opening_the_folder_is_cut_with_a_change_waiting);
    RUN(the_listing_is_cut);
    RUN(a_push_is_cut_and_stays_pending);
    RUN(no_push_begins_past_the_limit);
    RUN(a_push_in_steps_is_finished);
    RUN(a_logout_has_a_time_limit);
    RUN(a_command_has_a_time_limit);
    free(y);
    fake_imap_free(&srv);
    if (test_unknown_names())
        return 2;
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
