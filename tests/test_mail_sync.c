// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/sync.c end to end: a session against a small IMAP server in this file (it answers
// each command line as it arrives, from a message list the test changes between syncs), and a
// real FatFs card in RAM (tests/fsck_disk.c).

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fsck_disk.h"
#include "mail/maildir.h"
#include "mail/sync.h"

#include "test.h"

// --- the server ----------------------------------------------------------------------------------

#define MSGS_MAX 16
static struct {
    uint32_t uid;
    unsigned flags;                 // IMAP_FLAG_*
    char body[200];
} msgs[MSGS_MAX];
static unsigned nmsgs;
static uint32_t uidvalidity = 1000;
static bool fetch_fails;            // UID FETCH answers NO
static enum { HONEST, LIE_BIG, LIE_TWICE, LIE_OTHER_SEQ, LIE_SECTION, NO_EXISTS } lie;

static struct {
    char in[1 << 16];               // what the server sends
    size_t in_len, in_pos;
    char line[1024];                // the client's line being received
    size_t line_len;
    bool closed;
} srv;

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    srv.in_len += (size_t)vsnprintf(srv.in + srv.in_len, sizeof(srv.in) - srv.in_len, fmt, ap);
    va_end(ap);
}

static const char *flags_text(unsigned f) {
    static char out[64];
    snprintf(out, sizeof(out), "%s%s%s", f & IMAP_FLAG_SEEN ? "\\Seen " : "",
             f & IMAP_FLAG_FLAGGED ? "\\Flagged " : "", f & IMAP_FLAG_ANSWERED ? "\\Answered" : "");
    size_t n = strlen(out);
    if (n && out[n - 1] == ' ')
        out[n - 1] = '\0';
    return out;
}

static void answer(const char *line) {
    char tag[16], cmd[32];
    if (sscanf(line, "%15s %31s", tag, cmd) != 2)
        return;
    const char *rest = line + strlen(tag) + 1 + strlen(cmd);
    if (!strcmp(cmd, "AUTHENTICATE")) {
        say("%s OK [CAPABILITY IMAP4rev1 LITERAL+] in\r\n", tag);
    } else if (!strcmp(cmd, "EXAMINE")) {
        uint32_t next = nmsgs ? msgs[nmsgs - 1].uid + 1 : 1;
        if (lie != NO_EXISTS)
            say("* %u EXISTS\r\n", nmsgs);
        say("* OK [UIDVALIDITY %u] ok\r\n* OK [UIDNEXT %u] ok\r\n"
            "%s OK [READ-ONLY] done\r\n", (unsigned)uidvalidity, (unsigned)next, tag);
    } else if (!strcmp(cmd, "FETCH")) {
        unsigned from = (unsigned)atoi(rest);
        for (unsigned s = from; s >= 1 && s <= nmsgs; s++)
            say("* %u FETCH (UID %u FLAGS (%s) RFC822.SIZE %zu)\r\n", s,
                (unsigned)msgs[s - 1].uid, flags_text(msgs[s - 1].flags),
                strlen(msgs[s - 1].body));
        say("%s OK done\r\n", tag);
    } else if (!strcmp(cmd, "UID")) {
        unsigned uid = 0;
        char what[32] = "";
        sscanf(rest, " FETCH %u %31s", &uid, what);
        for (unsigned s = 1; s <= nmsgs && !fetch_fails; s++) {
            if (msgs[s - 1].uid != uid)
                continue;
            const char *b = msgs[s - 1].body;
            size_t n = strlen(b);
            bool header = !strcmp(what, "BODY.PEEK[HEADER]");
            if (header) {
                const char *end = strstr(b, "\r\n\r\n");
                n = end ? (size_t)(end - b) + 4 : n;
            }
            if (lie == LIE_BIG) {           // announced small, sent huge
                size_t big = 40000;
                say("* %u FETCH (UID %u BODY[] {%zu}\r\n", s, uid, big);
                memset(srv.in + srv.in_len, 'x', big);
                srv.in_len += big;
                say(")\r\n");
                continue;
            }
            const char *sect = lie == LIE_SECTION ? "BODY[1]" : header ? "BODY[HEADER]" : "BODY[]";
            say("* %u FETCH (UID %u %s {%zu}\r\n", s, uid, sect, n);
            memcpy(srv.in + srv.in_len, b, n);
            srv.in_len += n;
            say(")\r\n");
            if (lie == LIE_TWICE || lie == LIE_OTHER_SEQ) {   // more data, to be ignored
                say("* %u FETCH (UID %u BODY[] {5}\r\nEXTRA)\r\n",
                    lie == LIE_TWICE ? s : s + 1, uid);
            }
        }
        say(fetch_fails ? "%s NO gone\r\n" : "%s OK done\r\n", tag);
    } else if (!strcmp(cmd, "LOGOUT")) {
        say("* BYE bye\r\n%s OK done\r\n", tag);
    } else {
        say("%s BAD what?\r\n", tag);
    }
}

static int srv_read(void *ctx, uint8_t *buf, size_t cap) {
    (void)ctx;
    size_t left = srv.in_len - srv.in_pos;
    if (left == 0)
        return srv.closed ? -1 : 0;
    size_t n = left < cap ? left : cap;
    if (n > 97)
        n = 97;                     // uneven pieces
    memcpy(buf, srv.in + srv.in_pos, n);
    srv.in_pos += n;
    return (int)n;
}

static int srv_write(void *ctx, const uint8_t *buf, size_t n) {
    (void)ctx;
    for (size_t i = 0; i < n; i++) {
        srv.line[srv.line_len++] = (char)buf[i];
        if (srv.line_len >= 2 && srv.line[srv.line_len - 2] == '\r' &&
            srv.line[srv.line_len - 1] == '\n') {
            srv.line[srv.line_len - 2] = '\0';
            answer(srv.line);
            srv.line_len = 0;
        }
    }
    return (int)n;
}

static const mail_io_t io = {srv_read, srv_write, NULL};

// --- the client ----------------------------------------------------------------------------------

static mail_session_t sess;
static uint32_t now = 1000;
static fsck_disk_t *disk;
static mail_sync_t *y;
static unsigned cap = 500;
static uint32_t size_cap, bytes_cap;
static uint64_t fake_us;
static uint64_t tick_clock(void) {
    return fake_us += 1000;                             // a millisecond a reading
}
static bool with_clock;

static const char *maildir = "/var/mail/work";
static const char *state_file = "/var/mail/_state/work/INBOX.state";
#define MAILDIR maildir
#define STATE   state_file

static void add(uint32_t uid, unsigned flags, const char *subject) {
    msgs[nmsgs].uid = uid;
    msgs[nmsgs].flags = flags;
    snprintf(msgs[nmsgs].body, sizeof(msgs[nmsgs].body),
             "Subject: %s\r\nFrom: a@example.com\r\n\r\nBody of %u, long enough to see.\r\n",
             subject, (unsigned)uid);
    nmsgs++;
}

static void drop(uint32_t uid) {
    for (unsigned i = 0; i < nmsgs; i++)
        if (msgs[i].uid == uid) {
            memmove(&msgs[i], &msgs[i + 1], (nmsgs - i - 1) * sizeof(msgs[0]));
            nmsgs--;
            return;
        }
}

static mail_sync_result_t sync_once(bool stop_after_first) {
    memset(&srv, 0, sizeof(srv));
    say("* OK [CAPABILITY IMAP4rev1 SASL-IR AUTH=PLAIN] hi\r\n");
    CHECK(mail_session_start(&sess, &io, "me", "pw", 2, now));
    for (int i = 0; i < 1000 && mail_session_step(&sess, now) != MAIL_S_READY; i++)
        ;
    CHECK_EQ(sess.st, MAIL_S_READY);
    free(y);
    y = malloc(mail_sync_size(cap));
    mail_sync_opts_t o = {
        .folder = "INBOX", .folder_len = 5, .maildir = maildir, .state_file = state_file,
        .cap = cap, .size_cap = size_cap, .bytes_cap = bytes_cap,
        .clock_us = with_clock ? tick_clock : NULL,
    };
    CHECK(mail_sync_start(y, &sess, &o));
    mail_sync_result_t r = MAIL_SYNC_RUNNING;
    for (int i = 0; i < 100000 && r == MAIL_SYNC_RUNNING; i++) {
        r = mail_sync_step(y, now);
        if (stop_after_first && mail_sync_stats(y)->downloaded == 1)
            mail_sync_stop(y);
    }
    if (r == MAIL_SYNC_FAILED)
        printf("  sync failed: %s\n", mail_sync_error(y));
    mail_sync_end(y);
    return r;
}

static bool on_card(uint32_t uid, unsigned flags) {
    char name[MAIL_FILE_NAME_MAX + 1], p[128];
    FILINFO fi;
    mail_maildir_name(uid, uidvalidity, flags & 0x1f, name, sizeof(name));
    snprintf(p, sizeof(p), "%s/cur/%s", maildir, name);
    return f_stat(p, &fi) == FR_OK;
}

static unsigned files_in(const char *dir) {
    DIR d;
    FILINFO fi;
    unsigned n = 0;
    if (f_opendir(&d, dir) != FR_OK)
        return 0;
    while (f_readdir(&d, &fi) == FR_OK && fi.fname[0])
        n++;
    f_closedir(&d);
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
    FIL f;
    UINT got = 0;
    if (f_open(&f, STATE, FA_READ) != FR_OK)
        return false;
    f_read(&f, buf, sizeof(buf), &got);
    f_close(&f);
    return mail_fstate_parse(buf, got, &loaded) == NULL;
}

static void fresh_card(void) {
    if (disk) {
        fsck_disk_unmount();
        fsck_disk_free(disk);
    }
    disk = fsck_disk_fat32(1);
    CHECK(fsck_disk_mount(disk));
    nmsgs = 0;
    uidvalidity = 1000;
    cap = 500;
    size_cap = bytes_cap = 0;
    fetch_fails = false;
    lie = HONEST;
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
    CHECK_EQ(loaded.r[0].name_flags, IMAP_FLAG_SEEN);
    // The file holds the message as sent.
    char name[64], p[128];
    mail_maildir_name(11, 1000, 0, name, sizeof(name));
    snprintf(p, sizeof(p), "%s/cur/%s", maildir, name);
    FIL f;
    char got[256] = "";
    UINT n = 0;
    CHECK(f_open(&f, p, FA_READ) == FR_OK);
    f_read(&f, got, sizeof(got) - 1, &n);
    f_close(&f);
    CHECK(!strcmp(got, msgs[1].body));

    // Next: 11 gone on the server, 13 new, 10 now flagged (its file keeps its name).
    drop(11);
    add(13, 0, "four");
    msgs[0].flags |= IMAP_FLAG_FLAGGED;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->downloaded, 1);
    CHECK_EQ(mail_sync_stats(y)->removed, 1);
    CHECK(!on_card(11, 0) && on_card(13, 0) && on_card(10, IMAP_FLAG_SEEN));
    CHECK(load());
    CHECK_EQ(loaded.n, 3);
    CHECK_EQ(loaded.r[0].flags, IMAP_FLAG_SEEN | IMAP_FLAG_FLAGGED);
    CHECK_EQ(loaded.r[0].name_flags, IMAP_FLAG_SEEN);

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
    nmsgs = 0;                                          // the folder emptied
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(files_in_sub("/cur"), 0);
}

TEST(a_new_uidvalidity_starts_again) {
    fresh_card();
    add(1, 0, "a");
    add(2, 0, "b");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    uidvalidity = 2000;
    msgs[0].uid = 5;
    msgs[1].uid = 6;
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

TEST(a_lost_or_broken_state) {
    fresh_card();
    add(1, 0, "a");
    add(2, 0, "b");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    FIL f;                                              // someone writes rubbish into it
    UINT w;
    CHECK(f_open(&f, STATE, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK);
    f_write(&f, "junk", 4, &w);
    f_close(&f);
    char leftover[128];
    snprintf(leftover, sizeof(leftover), "%s/tmp/leftover", maildir);
    CHECK(f_open(&f, leftover, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK);
    f_close(&f);
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);         // starts again; the files were there
    CHECK(load());
    CHECK_EQ(loaded.n, 2);
    CHECK_EQ(files_in_sub("/cur"), 2);
    CHECK_EQ(files_in_sub("/tmp"), 0);              // the leftover is gone
    FILINFO fi;
    CHECK_EQ(files_in("/var/tmp"), 0);                  // nothing left staged
    CHECK(f_stat(STATE, &fi) == FR_OK);
}

TEST(a_message_gone_meanwhile) {
    fresh_card();
    add(1, 0, "a");
    fetch_fails = true;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(mail_sync_stats(y)->downloaded, 0);
    CHECK_EQ(files_in_sub("/tmp"), 0);
    CHECK_EQ(files_in_sub("/cur"), 0);
}

static bool card_file_is(uint32_t uid, const char *want) {
    char name[64], p[128], got[512] = "";
    mail_maildir_name(uid, uidvalidity, 0, name, sizeof(name));
    snprintf(p, sizeof(p), "%s/cur/%s", maildir, name);
    FIL f;
    UINT n = 0;
    if (f_open(&f, p, FA_READ) != FR_OK)
        return false;
    f_read(&f, got, sizeof(got) - 1, &n);
    f_close(&f);
    return !strcmp(got, want);
}

TEST(a_lying_server) {
    fresh_card();                                       // much more than RFC822.SIZE said
    add(1, 0, "a");
    lie = LIE_BIG;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(mail_sync_stats(y)->stopped);
    CHECK(strstr(mail_sync_stats(y)->stop_why, "more for a message than it announced") != NULL);
    CHECK_EQ(files_in_sub("/cur"), 0);
    CHECK_EQ(files_in_sub("/tmp"), 0);
    CHECK(mail_sync_stats(y)->bytes < 40000);

    fresh_card();                                       // the section again: ignored
    add(1, 0, "a");
    lie = LIE_TWICE;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(card_file_is(1, msgs[0].body));

    fresh_card();                                       // another message's data: ignored
    add(1, 0, "a");
    lie = LIE_OTHER_SEQ;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK(card_file_is(1, msgs[0].body));

    fresh_card();                                       // another section only: not stored
    add(1, 0, "a");
    lie = LIE_SECTION;
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    CHECK_EQ(files_in_sub("/cur"), 0);

    fresh_card();                                       // no EXISTS: refused, nothing deleted
    add(1, 0, "a");
    CHECK_EQ(sync_once(false), MAIL_SYNC_DONE);
    lie = NO_EXISTS;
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

int main(void) {
    RUN(a_first_sync_and_the_next);
    RUN(the_cap_keeps_the_newest);
    RUN(a_new_uidvalidity_starts_again);
    RUN(over_the_size_cap_only_the_header);
    RUN(stops_and_goes_on);
    RUN(a_lost_or_broken_state);
    RUN(a_message_gone_meanwhile);
    RUN(a_lying_server);
    RUN(the_sync_cap_holds_inside_a_message);
    RUN(two_folders_share_the_cap);
    RUN(timings_with_a_clock);
    free(y);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
