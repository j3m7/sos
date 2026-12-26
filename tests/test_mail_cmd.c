// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The mail commands as typed (#516): src/mail/mail_cmd.c, mail_send.c and mail_read.c with the
// rest of src/mail/, the file layer over its card in memory (src/fs/fs_mem.c; over ext4 as its
// twin) and the fake IMAP and SMTP servers behind a stand-in for TLS (mail_cmd_stubs.c). Under ASan and UBSan with the other host tests, so the jobs' lifetimes
// across steps (the questions, Ctrl-C, the send's envelope, the Sent copy's early failures) are
// checked as the board runs them.

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/cardpaths.h"
#include "core/heap.h"
#include "core/heaptag.h"
#ifdef SOS_MAIL_PSRAM
#include "core/psheap.h"
#endif
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "files/files.h"
#include "mail/account.h"
#include "mail/answered.h"
#include "mail/change.h"
#include "mail/header.h"
#include "mail/imap.h"
#include "mail/index.h"
#include "mail/maildir.h"
#include "mail/mime.h"
#include "mail/mime_view.h"
#include "mail/mail_cmd.h"
#include "mail/mail_net.h"
#include "mail/mail_read.h"
#include "mail/mail_send.h"
#include "mail/mailkey.h"
#include "mail/reply.h"
#include "mail/state.h"
#include "mail/store.h"
#include "mail/sync.h"
#include "mail_cmd_stubs.h"
#include "shell/termtext.h"
#include "time/timeconv.h"

#include "core/heap.h"
#include "fs_own.h"
#include "test.h"
#ifdef SOS_EXT4_TWIN_TEST
#include "fs_mem_ext4.h"
#endif
#include "time/tzshow.h"

#define ACCOUNT "t1"
// The tests' account t1 is alice's (uid 1000, the shell's user unless W.ssh_root or W.console):
// permissions.md §9's layout, /var/conf/mail/<uid>/<name> and /var/mail/<uid>/....
#define OWNER_UID 1000
#define MAIL_TOP  CARD_MAIL "/1000"
#define MAILDIR   MAIL_TOP "/" ACCOUNT
#define STATEDIR  MAIL_TOP "/" CARD_MAIL_STATE_NAME "/" ACCOUNT
#define DRAFTS    MAIL_TOP "/" CARD_MAIL_DRAFTS_NAME "/" ACCOUNT
#define OUTDIR    MAIL_TOP "/" CARD_MAIL_OUT_NAME "/" ACCOUNT
#define ACCTDIR   CARD_MAIL_ACCOUNTS "/1000"
#define ACCTFILE  ACCTDIR "/" ACCOUNT
#define ALICES    "alice/" ACCOUNT      // how root names it

// uid's account `name`, as the store names it.
static mail_ref_t ref_of(uint16_t uid, const char *name) {
    mail_ref_t r;
    CHECK(mail_ref_make(uid, name, &r) == NULL);
    return r;
}

static const char *load_t1(mail_account_t *a) {
    mail_ref_t r = ref_of(OWNER_UID, ACCOUNT);
    return mail_store_load(&r, a);
}

// Whether `uid` has an account `name` (store.h), by its file.
static bool has(uint16_t uid, const char *name) {
    mail_ref_t r;
    return mail_ref_make(uid, name, &r) == NULL && mail_store_exists(&r);
}

// What the test lays down under the owner's /var/mail/1000 (and staging /var/tmp/1000) is hers,
// as the firmware leaves it.
static void own_mine(const char *path) {
    own_under(OWNER_UID, path, MAIL_TOP);
    own_under(OWNER_UID, path, CARD_VAR_TMP "/1000");
}

static void write_file(const char *path, const char *text) {
    CHECK_EQ(fs_mem_put(path, text, strlen(text)), FS_OK);
    own_mine(path);
}

static unsigned files_in(const char *dir) {
    fs_dir_t d;
    static fs_stat_t fi;
    unsigned n = 0;
    if (fs_opendir(&d, &FS_SYSTEM, dir) != FS_OK)
        return 0;
    while (fs_readdir(&d, &fi) == FS_OK && fi.name[0])
        n++;
    fs_closedir(&d);
    return n;
}

// The files staged under /var/tmp: at its top and in each user's staging directory (files/stage.h).
static unsigned staged_files(void) {
    fs_dir_t d;
    static fs_stat_t fi;
    char sub[16][32];
    unsigned n = 0, subs = 0;
    if (fs_opendir(&d, &FS_SYSTEM, CARD_VAR_TMP) != FS_OK)
        return 0;
    while (fs_readdir(&d, &fi) == FS_OK && fi.name[0]) {
        if (fi.kind != FS_KIND_DIR)
            n++;
        else if (subs < 16)
            snprintf(sub[subs++], sizeof(sub[0]), "%s/%.16s", CARD_VAR_TMP, fi.name);
    }
    fs_closedir(&d);
    for (unsigned i = 0; i < subs; i++)
        n += files_in(sub[i]);
    return n;
}

static void mkdirs(const char *path) {
    char p[256];
    snprintf(p, sizeof(p), "%s", path);
    for (char *s = p + 1; *s; s++) {
        if (*s == '/') {
            *s = '\0';
            (void)fs_mkdir(&FS_SYSTEM, p);
            *s = '/';
        }
    }
    (void)fs_mkdir(&FS_SYSTEM, p);
    own_mine(path);
}

// A card with account t1 (IMAP and SMTP at the fake servers), sent copies kept by the server
// unless `append`.
static void world(bool append) {
    stub_reset();
    mkdirs(ACCTDIR);
    mkdirs(CARD_CONF_TMP);
    mkdirs(DRAFTS);
    mail_account_t a;
    memset(&a, 0, sizeof(a));
    a.owner = OWNER_UID;
    snprintf(a.name, sizeof(a.name), "%s", ACCOUNT);
    snprintf(a.host, sizeof(a.host), "imap.example.com");
    a.port = STUB_IMAP_PORT;
    snprintf(a.smtp, sizeof(a.smtp), "smtp.example.com");
    a.smtp_port = STUB_SMTP_PORT;
    snprintf(a.user, sizeof(a.user), "me@example.com");
    snprintf(a.from, sizeof(a.from), "me@example.com");
    a.cap = 500;
    a.sent_append = append;
    CHECK(mailkey_seal(&a, "secret pw", 9) == NULL);    // what both fake servers take
    const char *err = mail_store_add(&a);
    if (err)
        printf("mail_store_add: %s\n", err);
    CHECK(err == NULL);
}

static const char draft[] = "To: Ana <ana@example.com>, bo@example.org, cy@example.net\n"
                            "Subject: Lunch\n\nHi Ana,\nsee you\n";

#ifdef SOS_MAIL_PSRAM
// A case about SRAM's edge runs with the pool full, so that HEAP_BULK blocks fall back to SRAM
// as they do on a board without PSRAM (the pool's own cases are at the end).
static void fill_pool(void);
static void drain(void);
#define SRAM_EDGE_BEGIN fill_pool()
#define SRAM_EDGE_END   drain()
#else
#define SRAM_EDGE_BEGIN do {} while (0)
#define SRAM_EDGE_END   do {} while (0)
#endif

static void show_output(void) {
    printf("--- output ---\n%s--- end ---\n", W.out);
}

// mail send, answered yes: the message reaches the SMTP server with every recipient, and the
// record in _out is settled (the server keeps the Sent copy).
TEST(send_delivers_to_every_recipient) {
    world(false);
    write_file(DRAFTS "/hello", draft);
    const char *yes[] = {"yes"};
    stub_answers(1, yes);
    W.sh.ahead.len = 1;                     // typed during the build: dropped before the question
    W.sh.ahead.lost = true;
    CHECK(MAIL("mail", "send", ACCOUNT, "hello"));
    CHECK(!W.sh.ahead.len && !W.sh.ahead.lost);
    CHECK(stub_most_holders >= 1);          // the draft, the .eml (#849)
    CHECK_EQ(stub_holders, 0);
    CHECK_EQ(W.asked, 1u);
    CHECK_EQ(W.smtp.messages, 1u);
    CHECK(strstr(W.smtp.log, "RCPT TO:<ana@example.com>") != NULL);
    CHECK(strstr(W.smtp.log, "RCPT TO:<bo@example.org>") != NULL);
    CHECK(strstr(W.smtp.log, "RCPT TO:<cy@example.net>") != NULL);
    CHECK(strstr(W.smtp.data, "Subject: Lunch") != NULL);
    CHECK_EQ(W.failed, 0u);
    CHECK_EQ(W.bigjobs, 0u);
    if (W.failed || W.smtp.messages != 1)
        show_output();
    stub_done();
}

// #481 (a): the envelope's recipients were pointers into a frame gone by the time RCPT TO went
// out. The server here hands its replies over a few bytes at a time and one read per step, so
// each RCPT goes out in a later step than the one that set the envelope up, and the harness
// writes junk over the stack between steps (STUB_STACK_JUNK): a dead frame's pointers send that.
TEST(send_envelope_outlives_its_setup_step) {
    world(false);
    W.smtp.chunk = 3;
    W.smtp.wchunk = 7;
    W.reads_per_step = 1;
    write_file(DRAFTS "/hello", draft);
    const char *yes[] = {"yes"};
    stub_answers(1, yes);
    CHECK(MAIL("mail", "send", ACCOUNT, "hello"));
    CHECK_EQ(W.smtp.messages, 1u);
    CHECK(strstr(W.smtp.log, "RCPT TO:<ana@example.com>") != NULL);
    CHECK(strstr(W.smtp.log, "RCPT TO:<cy@example.net>") != NULL);
    CHECK(strstr(W.smtp.log, STUB_STACK_JUNK) == NULL);
    if (W.smtp.messages != 1)
        show_output();
    stub_done();
}

// Not answered yes: nothing is sent, the draft stays, and the built record is removed.
TEST(send_not_confirmed) {
    world(false);
    write_file(DRAFTS "/hello", draft);
    const char *no[] = {"no"};
    stub_answers(1, no);
    CHECK(MAIL("mail", "send", ACCOUNT, "hello"));
    CHECK_EQ(W.smtp.messages, 0u);
    CHECK_EQ(W.smtp_opens, 0u);
    CHECK_EQ(files_in(DRAFTS), 1u);
    CHECK_EQ(files_in(OUTDIR), 0u);
    stub_done();
}

// The server can't be reached (the connection fails before the session starts): the reason is the
// connection's, not a refusal "(0 )" by a server that was never talked to.
TEST(send_to_a_server_that_cannot_be_reached_says_the_connections_reason) {
    world(false);
    W.smtp_fail_connect = true;
    write_file(DRAFTS "/hello", draft);
    const char *yes[] = {"yes"};
    stub_answers(1, yes);
    CHECK(MAIL("mail", "send", ACCOUNT, "hello"));
    CHECK_EQ(W.failed, 1u);
    CHECK(strstr(W.out, "mail send: not sent: connection refused (test)") != NULL);
    CHECK(strstr(W.out, "refused the message") == NULL);
    CHECK(strstr(W.out, "the draft is kept") != NULL);
    CHECK_EQ(files_in(DRAFTS), 1u);
    CHECK_EQ(files_in(OUTDIR), 0u);
    stub_done();
}

// Ctrl-C at the question: the same.
TEST(send_question_cancelled) {
    world(false);
    write_file(DRAFTS "/hello", draft);
    const char *ctrl_c[] = {NULL};
    stub_answers(1, ctrl_c);
    CHECK(MAIL("mail", "send", ACCOUNT, "hello"));
    CHECK_EQ(W.smtp_opens, 0u);
    CHECK_EQ(files_in(OUTDIR), 0u);
    // The lock is free again: a second send runs.
    const char *yes[] = {"yes"};
    stub_answers(1, yes);
    CHECK(MAIL("mail", "send", ACCOUNT, "hello"));
    CHECK_EQ(W.smtp.messages, 1u);
    stub_done();
}

// The Date: sent is in the saved zone, with its offset (#672): the same instant.
static const char *kolkata(void) { return "<+0530>-5:30"; }

TEST(send_dates_in_the_saved_zone) {
    world(false);
    write_file(DRAFTS "/hello", draft);
    tzshow_source(kolkata);
    const char *yes[] = {"yes"};
    stub_answers(1, yes);
    CHECK(MAIL("mail", "send", ACCOUNT, "hello"));
    tzshow_source(NULL);
    CHECK_EQ(W.smtp.messages, 1u);
    const char *date = strstr(W.smtp.data, "Date: ");
    const char *eol = date ? strstr(date, "\r\n") : NULL;
    CHECK(date && eol && eol - date > 6 && !strncmp(eol - 6, " +0530", 6));
    if (!date || !eol || strncmp(eol - 6, " +0530", 6))
        fprintf(stderr, "  sent: %.80s\n", date ? date : W.smtp.data);
    stub_done();
}

// #481 (b): sent=append, and the IMAP connection fails before LIST: the message went out, no
// copy is in Sent, the record is kept, and the job ends cleanly (its Sent-copy source was never
// opened).
TEST(send_append_fails_before_list) {
    world(true);
    W.imap_fail_connect = true;
    write_file(DRAFTS "/hello", draft);
    const char *yes[] = {"yes"};
    stub_answers(1, yes);
    CHECK(MAIL("mail", "send", ACCOUNT, "hello"));
    CHECK_EQ(W.smtp.messages, 1u);
    CHECK_EQ(W.imap_opens, 1u);
    CHECK(stub_said("no copy is in Sent"));
    CHECK_EQ(files_in(OUTDIR), 1u);         // the .eml, for a later copy by hand
    CHECK_EQ(W.bigjobs, 0u);
    if (!stub_said("no copy is in Sent"))
        show_output();
    stub_done();
}

// The same when the login is refused (the session fails before LIST).
TEST(send_append_login_refused) {
    world(true);
    W.imap.lie = FAKE_REFUSE;
    write_file(DRAFTS "/hello", draft);
    const char *yes[] = {"yes"};
    stub_answers(1, yes);
    CHECK(MAIL("mail", "send", ACCOUNT, "hello"));
    CHECK_EQ(W.smtp.messages, 1u);
    CHECK(stub_said("no copy is in Sent"));
    CHECK_EQ(files_in(OUTDIR), 1u);
    if (!stub_said("no copy is in Sent"))
        show_output();
    stub_done();
}

// --- mail sync, list, read -----------------------------------------------------------------------

// The server: three messages, and a folder marked Sent (SPECIAL-USE), so `mail sync` has two
// targets (INBOX and Sent; the fake serves the same messages in each).
static void three_messages(void) {
    W.imap.caps = FAKE_CAP_MOVE | FAKE_CAP_UIDPLUS | FAKE_CAP_SPECIALUSE;
    fake_box_t *sent = fake_imap_add_box(&W.imap, "Sent", false);
    CHECK(sent != NULL);
    if (sent)
        sent->sent = true;
    fake_imap_add_id(&W.imap, 11, 0, "First of three", "<m11@example.com>");
    fake_imap_add_id(&W.imap, 12, IMAP_FLAG_SEEN, "Second of three", "<m12@example.com>");
    fake_imap_add_id(&W.imap, 13, 0, "Third of three", "<m13@example.com>");  // a reply marks it
}

// mail sync over two folders, then mail list and mail read from the card.
TEST(sync_two_folders_then_list_and_read) {
    world(false);
    three_messages();
    W.reads_per_step = 2;                   // the sync spreads over many steps
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK(stub_most_holders >= 1);          // its downloads and directory walks (#849)
    CHECK_EQ(stub_holders, 0);
    CHECK(stub_said("INBOX: 3 new"));
    CHECK(stub_said("Sent: 3 new"));
    CHECK_EQ(W.failed, 0u);
    CHECK_EQ(files_in(MAILDIR "/cur"), 3u);
    if (!stub_said("Sent: 3 new"))
        show_output();

    W.out_len = 0;
    W.out[0] = '\0';
    CHECK(MAIL("mail", "list", ACCOUNT));
    CHECK(stub_said("Third of three"));
    CHECK(stub_said("First of three"));
    // Newest first: message 1 is the third.
    const char *one = strstr(W.out, "   1 ");
    CHECK(one && strstr(one, "Third of three") && strstr(one, "Third of three") < strstr(W.out, "   2 "));
    if (!one)
        show_output();

    CHECK(MAIL("mail", "read", ACCOUNT, "2"));
    CHECK_EQ(W.views, 1u);
    CHECK_EQ(W.failed, 0u);
    // A change that was cut before its file was renamed (the record has the flag, the file its
    // old name): still listed and read.
    size_t got = 0;
    static uint8_t raw[MAIL_STATE_FILE_MAX];
    static mail_rec_t recs[MAIL_STATE_MAX];
    mail_fstate_t st = {.cap = MAIL_STATE_MAX, .r = recs};
    CHECK_EQ(fs_mem_get(STATEDIR "/INBOX.state", raw, sizeof(raw), &got), FS_OK);
    CHECK(mail_fstate_parse(raw, got, &st) == NULL && st.n == 3);
    mail_rec_t *r = &recs[1];
    r->pending = (uint16_t)(r->pending | IMAP_FLAG_FLAGGED | IMAP_FLAG_FLAGGED << 8);
    size_t len = mail_fstate_write(&st, raw, sizeof(raw));
    CHECK_EQ(fs_mem_put(STATEDIR "/INBOX.state", raw, len), FS_OK);
    CHECK_EQ(fs_remove(&FS_SYSTEM, STATEDIR "/INBOX.idx"), FS_OK);  // the list reads the files
    W.out_len = 0;
    W.out[0] = '\0';
    CHECK(MAIL("mail", "list", ACCOUNT));
    CHECK(stub_said("Second of three") && stub_said("First of three"));
    CHECK(MAIL("mail", "read", ACCOUNT, "2"));
    CHECK_EQ(W.views, 2u);
    CHECK_EQ(W.failed, 0u);
    CHECK(MAIL("mail", "read", ACCOUNT, "9"));
    CHECK(stub_said("no message 9"));
    CHECK_EQ(W.failed, 1u);
    stub_done();
}

// `mail` and `mail open` hand over to the reader (mail/reader.c, test_mail_reader.c) with the
// account and folder as typed; any other shape is the usage text.
TEST(mail_and_mail_open_start_the_reader) {
    world(false);
    CHECK(MAIL("mail"));
    CHECK_EQ(W.readers, 1u);
    CHECK(!strcmp(W.reader_account, "") && !strcmp(W.reader_folder, ""));
    CHECK(MAIL("mail", "open", ACCOUNT));
    CHECK_EQ(W.readers, 2u);
    CHECK(!strcmp(W.reader_account, ACCOUNT) && !strcmp(W.reader_folder, ""));
    CHECK(MAIL("mail", "open", ACCOUNT, "Sent"));
    CHECK_EQ(W.readers, 3u);
    CHECK(!strcmp(W.reader_account, ACCOUNT) && !strcmp(W.reader_folder, "Sent"));
    CHECK_EQ(W.failed, 0u);
    CHECK(MAIL("mail", "open"));
    CHECK(MAIL("mail", "open", ACCOUNT, "Sent", "x"));
    CHECK_EQ(W.readers, 3u);
    CHECK_EQ(W.failed, 2u);
    CHECK(stub_said("usage: mail | mail open <name> [<folder>]"));
    stub_done();
}

// mail list, read and flag load the folder's state leaving HEAP_RESERVE free (#764).
TEST(the_folder_state_leaves_the_reserve) {
    world(false);
    three_messages();
    CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
    SRAM_EDGE_BEGIN;
    W.heap_free = HEAP_RESERVE;
    W.out_len = 0;
    W.out[0] = '\0';
    CHECK(MAIL("mail", "list", ACCOUNT));
    const char *no = "mail list: not enough free memory for the folder's state (";
    CHECK(stub_said(no));
    unsigned needed = 0, free_kb = 0;       // the reserve counted, as the allocation counts it
    const char *at = strstr(W.out, no);
    CHECK(at && sscanf(at + strlen(no), "%u KB needed, %u KB free)", &needed, &free_kb) == 2);
    CHECK(needed > HEAP_RESERVE / 1024 && needed < HEAP_RESERVE / 1024 + 16);
    CHECK_EQ(free_kb, HEAP_RESERVE / 1024);
    CHECK(!stub_said("First of three"));
    CHECK(MAIL("mail", "read", ACCOUNT, "2"));
    CHECK(stub_said("mail read: not enough free memory"));
    CHECK_EQ(W.views, 0u);
    CHECK(MAIL("mail", "flag", ACCOUNT, "2", "seen"));
    CHECK(stub_said("mail flag: not enough free memory"));
    CHECK_EQ(W.failed, 3u);
    W.heap_free = 256 * 1024;
    CHECK(MAIL("mail", "list", ACCOUNT));
    CHECK(stub_said("First of three"));
    SRAM_EDGE_END;
    stub_done();
}

// mail list on Gmail-shaped messages (#573): ~6 KB of ARC, DKIM and Received fields before Date,
// From and Subject, as on dev-1's card. The list used to read the first 2 KB only and show "-",
// no sender and no subject. Each synced file is rewritten in place (list reads the card).
static bool exists_file(const char *path);

static void gmail_shaped(const char *path, unsigned k) {
    static char msg[12000];
    size_t n = 0;
    for (int i = 0; i < 24; i++)
        n += (size_t)snprintf(msg + n, sizeof(msg) - n,
                              "ARC-Seal: i=%d; a=rsa-sha256; t=1764500000; cv=none; d=google.com; "
                              "s=arc-20240605; b=AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\r\n"
                              "\t BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB\r\n"
                              "Received: by 2002:a05:6000:%d with SMTP id x; Mon, 30 Nov 2026\r\n",
                              i, i);
    n += (size_t)snprintf(msg + n, sizeof(msg) - n,
                          "Date: Mon, 30 Nov 2026 10:%02u:00 +0000\r\n"
                          "From: Ana Example <ana@example.com>\r\n"
                          "Subject: Gmail-shaped %u\r\n\r\nBody.\r\n", k, k);
    CHECK(n > 4096 && n < sizeof(msg));
    write_file(path, msg);
}

static const char *madrid(void) { return "CET-1CEST,M3.5.0,M10.5.0/3"; }

TEST(list_reads_a_long_header_whole) {
    world(false);
    three_messages();
    CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
    fs_dir_t d;
    static fs_stat_t fi;
    unsigned k = 0;
    CHECK_EQ(fs_opendir(&d, &FS_SYSTEM, MAILDIR "/cur"), FS_OK);
    while (fs_readdir(&d, &fi) == FS_OK && fi.name[0]) {
        char path[320];
        snprintf(path, sizeof(path), "%s/%s", MAILDIR "/cur", fi.name);
        gmail_shaped(path, ++k);
    }
    fs_closedir(&d);
    CHECK_EQ(k, 3u);
    // The index (#961) still has what sync downloaded: without it the list reads the files; then
    // the next sync's backfill makes it again from the files, and the list shows the same.
    CHECK_EQ(fs_remove(&FS_SYSTEM, STATEDIR "/INBOX.idx"), FS_OK);
    for (int pass = 0; pass < 2; pass++) {
        if (pass)
            CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
        CHECK_EQ(exists_file(STATEDIR "/INBOX.idx"), pass == 1);
        W.out_len = 0;
        W.out[0] = '\0';
        CHECK(MAIL("mail", "list", ACCOUNT));
        for (unsigned i = 1; i <= 3; i++) {
            char want[64];
            snprintf(want, sizeof(want), "Nov 30 10:%02u UTC     Ana Example", i);  // no zone
            CHECK(stub_said(want));                                                 // (#672)
            snprintf(want, sizeof(want), "Gmail-shaped %u", i);
            CHECK(stub_said(want));
        }
        CHECK_EQ(W.failed, 0u);
        if (!stub_said("Gmail-shaped 3"))
            show_output();
    }
    // With a zone set, the saved zone's time and its name (#672).
    tzshow_source(madrid);
    W.out_len = 0;
    W.out[0] = '\0';
    CHECK(MAIL("mail", "list", ACCOUNT));
    CHECK(stub_said("Nov 30 11:01 CET     Ana Example"));
    tzshow_source(NULL);
    stub_done();
}

// --- mail list before the index (#961): the reference -------------------------------------------
// What `mail list` printed before #961, kept here as it was (read_head(), list_line(), sender()
// and cut() from mail_read.c at main 5ef60cd0): the first 16 KB of each file, up to the end of
// its header, through mail_header_field(). The list must print exactly this from the index and
// from the scan alike.

#define OLD_READ (16u << 10)

static void old_put(char *out, size_t *n, size_t cap, const char *s) {
    termtext_t t = TERMTEXT_INIT;
    char buf[128 + 3];
    size_t len = strlen(s);
    while (len) {
        size_t k = len < 128 ? len : 128;
        size_t w = termtext_filter(&t, (const uint8_t *)s, k, buf);
        if (*n + w < cap) {
            memcpy(out + *n, buf, w);
            *n += w;
        }
        s += k;
        len -= k;
    }
    size_t w = termtext_flush(&t, buf);
    if (*n + w < cap) {
        memcpy(out + *n, buf, w);
        *n += w;
    }
    out[*n] = '\0';
}

static void old_cut(char *s, size_t max) {
    size_t n = strlen(s);
    if (n <= max)
        return;
    while (max > 0 && ((unsigned char)s[max] & 0xc0) == 0x80)
        max--;
    s[max] = '\0';
}

static void old_sender(char *from) {
    char *lt = strchr(from, '<');
    if (lt && lt > from) {
        *lt = '\0';
        size_t n = strlen(from);
        while (n && (from[n - 1] == ' ' || from[n - 1] == '"'))
            from[--n] = '\0';
        if (from[0] == '"')
            memmove(from, from + 1, strlen(from));
    }
}

static bool old_header_ended(const char *buf, size_t n) {
    for (size_t i = 0; i + 1 < n; i++)
        if (buf[i] == '\n' && (buf[i + 1] == '\n' || (buf[i + 1] == '\r' && i + 2 < n &&
                                                       buf[i + 2] == '\n')))
            return true;
    return false;
}

static size_t old_read_head(const char *path, char *buf) {
    fs_file_t f;
    size_t got = 0;
    if (fs_open(&f, &FS_SYSTEM, path, FS_O_READ) != FS_OK)
        return 0;
    while (got < OLD_READ) {
        size_t n = 0;
        size_t want = OLD_READ - got < 2048 ? OLD_READ - got : 2048;
        if (fs_read(&f, buf + got, want, &n) != FS_OK || n == 0)
            break;
        size_t from = got > 2 ? got - 2 : 0;
        got += n;
        if (old_header_ended(buf + from, got - from))
            break;
    }
    fs_close(&f);
    return got;
}

static char old_out[STUB_OUT_MAX];

// The whole of the old `mail list` for INBOX, into old_out.
static void old_list(void) {
    static uint8_t raw[MAIL_STATE_FILE_MAX];
    static mail_rec_t recs[MAIL_STATE_MAX];
    static char buf[OLD_READ + 1];
    mail_fstate_t st = {.cap = MAIL_STATE_MAX, .r = recs};
    size_t got = 0;
    size_t n = 0;
    old_out[0] = '\0';
    CHECK_EQ(fs_mem_get(STATEDIR "/INBOX.state", raw, sizeof(raw), &got), FS_OK);
    if (got > sizeof(raw))
        got = sizeof(raw);
    CHECK(mail_fstate_parse(raw, got, &st) == NULL);
    tzrule_t tz = *tzshow_rule();
    unsigned long num = 0;
    for (uint32_t i = st.n; i-- > 0;) {
        const mail_rec_t *r = &st.r[i];
        if (!(r->state & MAIL_REC_STORED))
            continue;
        num++;
        char name[MAIL_FILE_NAME_MAX + 1], path[320];
        mail_maildir_name(r->uid, st.uidvalidity, mail_rec_name_flags(r), name, sizeof(name));
        snprintf(path, sizeof(path), MAILDIR "/cur/%s", name);
        size_t len = old_read_head(path, buf);
        char date[16 + TZRULE_ABBR_MAX] = "-", from[64] = "", subject[96] = "", field[200];
        if (mail_header_field(buf, len, "Date", field, sizeof(field))) {
            int64_t t;
            if (mail_date_parse(field, &t)) {
                static const char *const mon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                                  "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
                timeconv_cal_t c;
                tzrule_local_t l = tzrule_at(&tz, t);
                timeconv_to_cal(t + l.offset, &c);
                snprintf(date, sizeof(date), "%s %2d %02d:%02d %s", mon[(c.month - 1) % 12],
                         c.day % 100, c.hour % 100, c.min % 100, l.abbr);
            }
        }
        if (mail_header_field(buf, len, "From", field, sizeof(field))) {
            old_sender(field);
            mime_hdr_decode(field, from, sizeof(from));
            old_cut(from, 20);
        }
        if (mail_header_field(buf, len, "Subject", field, sizeof(field))) {
            mime_hdr_decode(field, subject, sizeof(subject));
            old_cut(subject, 60);
        }
        unsigned fl = mail_change_seen_flags(r->flags, r->pending);
        n += (size_t)snprintf(old_out + n, sizeof(old_out) - n, "%4lu %c%c%c  %-19s  ", num,
                              fl & IMAP_FLAG_SEEN ? ' ' : 'N', fl & IMAP_FLAG_FLAGGED ? 'F' : ' ',
                              fl & IMAP_FLAG_ANSWERED ? 'A' : ' ', date);
        old_put(old_out, &n, sizeof(old_out), len ? from : "(not on the card)");
        size_t cols = 0;
        for (const char *c = from; *c; c++)
            cols += ((unsigned char)*c & 0xc0) != 0x80;
        n += (size_t)snprintf(old_out + n, sizeof(old_out) - n, "%*s",
                              (int)(22 - (cols < 22 ? cols : 22)), "");
        old_put(old_out, &n, sizeof(old_out), subject);
        if (r->state & MAIL_REC_HEADER_ONLY)
            n += (size_t)snprintf(old_out + n, sizeof(old_out) - n, "  [header only]");
        n += (size_t)snprintf(old_out + n, sizeof(old_out) - n, "\n");
    }
}

static void put_bytes(const char *path, const char *data, size_t n) {
    CHECK_EQ(fs_mem_put(path, data, n), FS_OK);
    own_mine(path);
}

// The headers the cases are made of: what senders send, and what they shouldn't.
static const char *const list_cases[] = {
    "Date: Mon, 30 Nov 2026 10:01:00 +0000\r\nFrom: \"Ann Smith\" <ann@example.com>\r\n"
    "Subject: hello\r\n\r\nbody\r\n",
    "From: ann@example.com\r\nSubject: =?UTF-8?Q?Jos=C3=A9_P=C3=A9rez?=\r\nDate: never\r\n\r\n",
    "Subject: =?ISO-8859-1?Q?caf=E9?= =?UTF-8?B?4oKs?=\r\nFrom: =?UTF-8?B?w4FuZ2Vs?= <a@b>\r\n\r\n",
    "X: only\r\n\r\n",
    "Date: 1 Jan 1000 00:00:00 +9959\r\nSubject: the earliest\r\n\r\n",
    "Date: 31 Dec 9999 23:59:59 -9959\r\nSubject: the latest\r\n\r\n",
    "Date: 29 Feb 99 23:59:60 EST\r\nSubject: two-digit year, a leap second\r\n\r\n",
    "Date: 31 Feb 2026 10:00:00 +0000\r\nSubject: no such day\r\n\r\n",
    "Subject: \x1b]0;title\x07\x1b[2J escapes \xc2\x9b c1 \x7f del\r\nFrom: \x1b[31m <x@y>\r\n\r\n",
    "Subject: bad \xc3\x28 utf-8 \xed\xa0\x80 surrogate \xf4\x90\x80\x80 big \xff\r\n\r\n",
    "Subject: folded\r\n  over\r\n\tlines\r\nFrom: Fold\r\n  Ed <f@e>\r\n\r\n",
    "Subject: lone\rcr\r\nFrom: lf-only <l@f>\nDate: Tue, 1 Dec 2026 08:00:00 +0100\n\n",
    "subject: lower case\r\nFROM: UPPER <u@p>\r\nDATE: Wed, 2 Dec 2026 09:00:00 GMT\r\n\r\n",
    "Subject: first\r\nSubject: second\r\nFrom: one <1@x>\r\nFrom: two <2@x>\r\n\r\n",
    "Subjects: near miss\r\nFrom : spaced <s@x>\r\nSubject:no blank\r\n\r\n",
    "\r\nSubject: after an empty first line\r\n\r\n",
    "Subject:    \r\nFrom:\t\r\n\r\n",
    "From: \"\" <empty@name>\r\nSubject: \"quoted\" <not an address>\r\n\r\n",
    "From: <only@address>\r\nSubject: angle\r\n\r\n",
    "From: Name Without Address\r\nSubject: <starts with angle\r\n\r\n",
    "Subject: \xe2\x82\xac\xe2\x82\xac\xe2\x82\xac\xe2\x82\xac\xe2\x82\xac\xe2\x82\xac\xe2\x82\xac"
    "\xe2\x82\xac\xe2\x82\xac\xe2\x82\xac\xe2\x82\xac\xe2\x82\xac\xe2\x82\xac\xe2\x82\xac\xe2\x82"
    "\xac\xe2\x82\xac\xe2\x82\xac\xe2\x82\xac\xe2\x82\xac\xe2\x82\xac\xe2\x82\xac\xe2\x82\xac\r\n"
    "From: \xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9"
    " <long@utf8>\r\n\r\n",
};

// Message k's file: a case, a long Gmail-like header, one with Subject past the 16 KB, a NUL in
// a field, an empty file, or a random header.
static size_t list_message(unsigned k, char *out, size_t cap, uint32_t *seed) {
    size_t ncases = sizeof(list_cases) / sizeof(list_cases[0]);
    if (k < ncases) {
        snprintf(out, cap, "%s", list_cases[k]);
        return strlen(out);
    }
    size_t n = 0;
    switch (k - ncases) {
    case 0:                                         // Subject just inside the window, Date out
    case 1: {                                       // ...and just past it
        while (n < (16u << 10) - 40 - (k - ncases) * 40)
            n += (size_t)snprintf(out + n, cap - n, "X-Pad: %.60s\r\n",
                                  "padpadpadpadpadpadpadpadpadpadpadpadpadpadpadpadpadpadpadpad");
        n += (size_t)snprintf(out + n, cap - n,
                              "Subject: at the edge\r\nDate: Thu, 3 Dec 2026 07:00:00 +0000\r\n\r\n");
        return n;
    }
    case 2:                                         // a NUL inside the subject
        memcpy(out, "Subject: nul\0inside\r\nFrom: z <z@z>\r\n\r\n", 39);
        return 39;
    case 3:
        return 0;                                   // empty: "(not on the card)" both ways
    default:
        break;
    }
    static const char *const names[] = {"Subject", "From", "Date", "subject", "X-Other",
                                        "Subject ", "Fro"};
    static const char *const values[] = {
        "plain", "=?UTF-8?Q?=E2=82=AC?=", "\x1b[1m", "Ann <a@b>", "\"Q\" <q@q>",
        "Fri, 4 Dec 2026 12:34:56 -0700", "Sat, 5 Dec 2026 25:00:00 +0000", "\xc3", "\xc2\x85",
        "  spaced  ", "",
    };
    static const char *const ends[] = {"\r\n", "\n", "\r", "\r\n "};
    for (int f = 0; f < 6; f++) {
        *seed = *seed * 1103515245u + 12345u;
        uint32_t r = *seed >> 8;
        n += (size_t)snprintf(out + n, cap - n, "%s:%s%s%s", names[r % 7], r & 0x100 ? " " : "",
                              values[(r >> 3) % 11], ends[(r >> 10) % 4]);
    }
    n += (size_t)snprintf(out + n, cap - n, "\r\n");
    return n;
}

// #961: `mail list` prints exactly what it printed before the index, from the index and from the
// files alike, on every kind of header (and in a zone with summer time).
TEST(list_prints_what_it_printed_before) {
    static char msg[17 << 10];
    const unsigned total = 70;
    world(false);
    for (uint32_t u = 1; u <= total; u++)
        fake_imap_add(&W.imap, u, u % 3 ? 0 : IMAP_FLAG_SEEN, "x");
    CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
    // Each file becomes its case (the record's file name, from the state).
    static uint8_t raw[MAIL_STATE_FILE_MAX];
    static mail_rec_t recs[MAIL_STATE_MAX];
    mail_fstate_t st = {.cap = MAIL_STATE_MAX, .r = recs};
    size_t got = 0;
    CHECK_EQ(fs_mem_get(STATEDIR "/INBOX.state", raw, sizeof(raw), &got), FS_OK);
    if (got > sizeof(raw))
        got = sizeof(raw);
    CHECK(mail_fstate_parse(raw, got, &st) == NULL);
    CHECK_EQ(st.n, total);
    uint32_t seed = 961;
    for (uint32_t i = 0; i < st.n; i++) {
        char name[MAIL_FILE_NAME_MAX + 1], path[320];
        mail_maildir_name(st.r[i].uid, st.uidvalidity, mail_rec_name_flags(&st.r[i]), name,
                          sizeof(name));
        snprintf(path, sizeof(path), MAILDIR "/cur/%s", name);
        put_bytes(path, msg, list_message(i, msg, sizeof(msg), &seed));
    }
    const char *idx = STATEDIR "/INBOX.idx";
    for (int zone = 0; zone < 2; zone++) {
        CHECK_EQ(fs_remove(&FS_SYSTEM, idx), FS_OK);              // sync's is of the files before (or zone 0)
        tzshow_source(zone ? madrid : NULL);
        old_list();
        for (int pass = 0; pass < 2; pass++) {      // from the files, then from the index
            if (pass && !exists_file(idx))
                CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));      // the backfill makes it
            CHECK_EQ(exists_file(idx), pass == 1);
            W.out_len = 0;
            W.out[0] = '\0';
            CHECK(MAIL("mail", "list", ACCOUNT));
            CHECK_EQ(W.failed, 0u);
            bool same = !strcmp(W.out, old_out);
            CHECK(same);
            if (!same) {
                const char *a = W.out, *b = old_out;
                while (*a && *a == *b)
                    a++, b++;
                printf("  %s, zone %d: first difference at byte %zu:\n  new: %.120s\n  old: %.120s\n",
                       pass ? "index" : "files", zone, (size_t)(a - W.out), a, b);
            }
        }
    }
    tzshow_source(NULL);
    stub_done();
}

// The folder index's header: its UIDVALIDITY and count, and whether its size matches the count.
static bool index_header(const char *path, uint32_t *uv, uint32_t *n) {
    fs_file_t f;
    uint8_t h[MAIL_INDEX_HEADER];
    size_t got = 0;
    if (fs_open(&f, &FS_SYSTEM, path, FS_O_READ) != FS_OK)
        return false;
    bool ok = fs_read(&f, h, sizeof(h), &got) == FS_OK && got == sizeof(h) &&
              mail_index_header_parse(h, uv, n) == NULL && mail_index_size_ok(fs_size(&f), *n);
    fs_close(&f);
    return ok;
}

// #1101 review: `mail list` takes no mail lock and keeps INBOX.idx open between its steps, so a
// list paused mid-walk (a pager, a full pipe, a background job) can hold it while a whole sync
// runs. With .idx open (the layer's open-file table) that sync can't rename .idx away (the
// merge's commit) or unlink it (a new UIDVALIDITY). The sync must still end as it would, leave
// .idx as it was, keep .idx.new for the next sync, and leave nothing staged; the list then
// finishes; and the next sync, with .idx free, makes it right. Run with new mail, and with a new
// UIDVALIDITY (whose stale .idx no list uses).
TEST(a_sync_while_a_list_holds_the_index) {
    const char *idx = STATEDIR "/INBOX.idx";
    const char *idx_new = STATEDIR "/INBOX.idx.new";
    for (int new_uv = 0; new_uv < 2; new_uv++) {
        world(false);
        for (uint32_t u = 1; u <= 40; u++)
            fake_imap_add(&W.imap, u, 0, "x");
        CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
        uint32_t uv0 = 0, n0 = 0, uv = 0, n = 0;
        CHECK(index_header(idx, &uv0, &n0));
        CHECK_EQ(n0, 40u);
        // The list, a few lines in: the index is open (no writer may open it).
        W.out_len = 0;
        W.out[0] = '\0';
        CHECK(!MAIL_STEPS(5, "mail", "list", ACCOUNT));
        fs_file_t probe;
        CHECK_EQ(fs_open(&probe, files_cred(&W.sh), idx, FS_O_WRITE), FS_BUSY);
        shell_job_fn job = W.sh.job.fn;
        void *arg = W.sh.job.arg;
        int holds = stub_holders;
        W.sh.job.fn = NULL;
        W.sh.job.arg = NULL;
        stub_holders = 0;
        // The sync, run to its end while the list waits.
        if (new_uv)
            W.imap.uidvalidity++;
        for (uint32_t u = 41; u <= 45; u++)
            fake_imap_add(&W.imap, u, 0, "x");
        CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
        CHECK(stub_said(new_uv ? "INBOX: 45 new" : "INBOX: 5 new"));
        CHECK_EQ(stub_holders, 0);
        stub_holders = holds;
        CHECK(index_header(idx, &uv, &n));                  // as it was
        CHECK_EQ(uv, uv0);
        CHECK_EQ(n, n0);
        CHECK(exists_file(idx_new));                        // kept: the next sync merges it
        CHECK_EQ(staged_files(), 0u);               // the commit left nothing staged
        // The list goes on and ends.
        W.sh.job.fn = job;
        W.sh.job.arg = arg;
        CHECK(stub_continue(100000));
        CHECK_EQ(W.failed, 0u);
        // A list now reads a stale-UIDVALIDITY .idx not at all: it prints what the files give.
        old_list();
        W.out_len = 0;
        W.out[0] = '\0';
        CHECK(MAIL("mail", "list", ACCOUNT));
        CHECK(!strcmp(W.out, old_out));
        // The next sync, the index free: one record for each of the 45, of this UIDVALIDITY.
        CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
        CHECK(!exists_file(idx_new));
        CHECK(index_header(idx, &uv, &n));
        CHECK_EQ(uv, W.imap.uidvalidity);
        CHECK_EQ(n, 45u);
        CHECK_EQ(staged_files(), 0u);
        old_list();
        W.out_len = 0;
        W.out[0] = '\0';
        CHECK(MAIL("mail", "list", ACCOUNT));
        bool same = !strcmp(W.out, old_out);
        CHECK(same);
        if (!same)
            show_output();
        stub_done();
    }
}

// #1079: with no room for a line (a background job's held output full, a full ring into the
// next command, a slow client: all shell_write_space()), `mail list` waits, writes nothing and
// never hurries the main loop; given room, each step with a next message ready hurries.
TEST(list_waits_for_room_and_hurries_only_with_it) {
    world(false);
    three_messages();
    CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
    W.out_len = 0;
    W.out[0] = '\0';
    W.write_space = 0;
    W.hurries = 0;
    CHECK(!MAIL_STEPS(50, "mail", "list", ACCOUNT));    // still running: waiting for room
    CHECK_EQ(W.hurries, 0u);
    CHECK(!stub_said("of three"));
    W.write_space = 255;                                // less than a line: still waiting
    CHECK(!stub_continue(50));
    CHECK_EQ(W.hurries, 0u);
    W.write_space = 4096;
    CHECK(stub_continue(100));
    CHECK_EQ(W.hurries, 3u);                            // after each message; not the last step
    CHECK(stub_said("First of three") && stub_said("Third of three"));
    CHECK_EQ(W.failed, 0u);
    stub_done();
}

// What a mail job waits for (#1263). (Every test here also checks, in the stubs, that no step goes
// on without saying, and that none waits for bytes that are there already.) A server that has
// answered nothing yet: each step waits for the network, up to the loop's longest wait. Stopped by
// Ctrl-C.
TEST(a_silent_server_is_waited_for) {
    world(false);
    W.smtp.silent_after_dot = true;
    write_file(DRAFTS "/hello", draft);
    const char *yes[] = {"yes"};
    stub_answers(1, yes);
    CHECK(stub_mail_cancel(300, 4, (const char *[]){"mail", "send", ACCOUNT, "hello"}));
    CHECK(W.net_waits > 200);                           // from the dot on, every step
    CHECK_EQ(W.net_wait_min_us, (uint64_t)SHELL_WAIT_MAX_US);
    CHECK_EQ(W.net_wait_max_us, (uint64_t)SHELL_WAIT_MAX_US);
    CHECK(W.hurries < 100);                             // before it: the next step at once
    stub_done();
}

// The rule itself (mail/mail_net.h): a step that read nothing at all, as while the session is held
// for card work or has bytes left to parse, is followed at once, whatever the server owes.
TEST(a_step_that_asked_nothing_is_not_held) {
    world(false);
    mail_net_step();
    mail_net_next(&W.sh, true);
    CHECK_EQ(W.hurries, 1u);
    CHECK_EQ(W.net_waits, 0u);
    stub_done();
}

// A sync's card work (the state, the reconcile pass, the index) never waits: with nothing on its
// way from a server that answers at once, only steps after a command's answer do.
TEST(card_work_is_not_paced) {
    world(false);
    three_messages();
    CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
    CHECK(W.hurries > 20);
    CHECK_EQ(W.net_waits, 0u);
    stub_done();
}

// mail sync where the server sends far more for one INBOX message than it announced (#484): the
// report names its UID, the other INBOX messages arrive, and Sent (the next folder) is synced too;
// before, the batch was cut, the session ended and Sent was "not synced this time".
TEST(sync_skips_an_oversized_message_and_goes_on) {
    world(false);
    three_messages();
    W.imap.msgs[1].lie = FAKE_LIE_BIG;          // UID 12
    W.imap.big = 40000;
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK(stub_said("INBOX: 2 new"));
    CHECK(stub_said("UID 12: the server sent 40000 bytes for a message it announced as"));
    CHECK(stub_said("skipped, its header comes at the next sync"));
    CHECK(stub_said("Sent: 2 new"));               // synced too (the fake's Sent has the same lie)
    CHECK(!stub_said("not synced this time"));
    CHECK_EQ(W.failed, 0u);
    if (!stub_said("Sent: 2 new"))
        show_output();
    W.out_len = 0;
    W.out[0] = '\0';
    CHECK(MAIL("mail", "sync", ACCOUNT));        // its header now
    CHECK(stub_said("INBOX: 1 new (1 as header only: larger than the server announced)"));
    CHECK(stub_said("Sent: 1 new (1 as header only: larger than the server announced)"));
    W.imap.big = 0;
    stub_done();
}

// Ctrl-C in the middle of a sync: the job ends, nothing is left held (ASan's leak check), and the
// next sync runs and completes the folder.
TEST(sync_cancelled_then_again) {
    world(false);
    three_messages();
    W.reads_per_step = 1;
    const char *argv[] = {"mail", "sync", ACCOUNT};
    CHECK(stub_mail_cancel(25, 3, argv));
    CHECK_EQ(W.bigjobs, 0u);
    CHECK_EQ(stub_holders, 0);              // Ctrl-C gives the holds back (#849)
    W.reads_per_step = 0;
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK_EQ(files_in(MAILDIR "/cur"), 3u);
    if (files_in(MAILDIR "/cur") != 3)
        show_output();
    stub_done();
}

// The sync's time limit (MAIL_SYNC_TIME_LIMIT_MS, from the command's start): folders it stops
// say why, one log line says it, nothing stays held, and the next sync finishes the rest.
static unsigned count(const char *hay, const char *needle) {
    unsigned n = 0;
    for (const char *p = hay; (p = strstr(p, needle)); p += strlen(needle))
        n++;
    return n;
}

TEST(sync_stops_at_its_time_limit) {
    // How many steps the whole sync takes, at one read a step.
    world(false);
    three_messages();
    W.reads_per_step = 1;
    CHECK(MAIL("mail", "sync", ACCOUNT));
    unsigned all = W.steps;
    CHECK(all > 20);
    CHECK(!strstr(W.log, MAIL_SYNC_DEADLINE_WHY));
    stub_done();

    // The limit half way through: the rest of INBOX's downloads or Sent wait.
    world(false);
    three_messages();
    W.reads_per_step = 1;
    W.ms_per_step = MAIL_SYNC_TIME_LIMIT_MS / (all / 2);
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK(stub_said(MAIL_SYNC_DEADLINE_WHY));
    CHECK_EQ(count(W.log, MAIL_SYNC_DEADLINE_WHY), 1u);  // one log line for the sync
    CHECK(strstr(W.log, "mail: sync " ACCOUNT " ") != NULL);
    CHECK_EQ(stub_holders, 0);
    CHECK_EQ(stub_hold_leaks, 0u);
    CHECK_EQ(W.failed, 0u);                              // a clean stop, not a failure
    CHECK(W.steps < all);
    if (!stub_said(MAIL_SYNC_DEADLINE_WHY))
        show_output();

    // Up before the first folder: each folder says it wasn't synced.
    W.out_len = 0;
    W.out[0] = '\0';
    W.log_len = 0;
    W.log[0] = '\0';
    W.ms_per_step = MAIL_SYNC_TIME_LIMIT_MS;
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK(stub_said("INBOX: not synced this time: " MAIL_SYNC_DEADLINE_WHY));
    CHECK(stub_said("Sent: not synced this time: " MAIL_SYNC_DEADLINE_WHY));
    CHECK_EQ(count(W.log, MAIL_SYNC_DEADLINE_WHY), 1u);
    CHECK_EQ(stub_holders, 0);

    // In time: everything.
    W.ms_per_step = 0;
    W.reads_per_step = 0;
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK_EQ(files_in(MAILDIR "/cur"), 3u);
    CHECK_EQ(stub_holders, 0);
    stub_done();
}

// --- mail send's time limit (#941) ---------------------------------------------------------------

// A draft with a body of about `kb` KB (ASCII lines: sent as 7bit, as long on the wire).
static void big_draft(const char *name, unsigned kb) {
    static char text[64 << 10];
    size_t n = (size_t)snprintf(text, sizeof(text), "To: ana@example.com\nSubject: Big\n\n");
    for (unsigned i = 0; n + 80 < sizeof(text) && i < kb * 16; i++)
        n += (size_t)snprintf(text + n, sizeof(text) - n, "line %05u of the long message, "
                              "written to take its time on the wire.\n", i);
    char path[64];
    snprintf(path, sizeof(path), DRAFTS "/%s", name);
    write_file(path, text);
}

static void sent_box(void) {
    fake_box_t *b = fake_imap_add_box(&W.imap, "Sent", false);
    CHECK(b != NULL);
    if (b)
        b->sent = true;
}

// A server that takes no more now: the step waits too, but not as long, as no wake comes when it
// was lwIP that had no memory.
TEST(a_refused_write_is_tried_again_sooner) {
    world(false);
    write_file(DRAFTS "/hello", draft);
    W.smtp_write_blocked = true;                        // the greeting comes, EHLO can't go
    const char *yes[] = {"yes"};
    stub_answers(1, yes);
    CHECK(stub_mail_cancel(50, 4, (const char *[]){"mail", "send", ACCOUNT, "hello"}));
    CHECK(W.net_waits > 30);
    CHECK_EQ(W.net_wait_min_us, 100000u);
    CHECK_EQ(W.net_wait_max_us, 100000u);
    stub_done();
}

// A server that takes the message at 10 B/s: the send stops at its limit, before any dot, so
// the message isn't sent; the card is let go, one log line says why, and the draft stays to be
// sent again, which then works.
TEST(send_stops_at_its_time_limit) {
    world(false);
    big_draft("big", 20);
    W.ms_per_step = 1000;
    W.smtp_write_per_step = 10;
    const char *yes[] = {"yes"};
    stub_answers(1, yes);
    CHECK(MAIL("mail", "send", ACCOUNT, "big"));
    CHECK_EQ(W.smtp.messages, 0u);
    CHECK(stub_said("not sent: " MAIL_SEND_LIMIT_WHY));
    CHECK(stub_said("the draft is kept"));
    CHECK_EQ(count(W.log, MAIL_SEND_LIMIT_WHY), 1u);
    CHECK(strstr(W.log, "mail: send " ACCOUNT " message: ") != NULL);
    // Cut at the limit: about 600 s of the message at 10 B/s (the envelope took a little).
    CHECK(W.smtp.data_len > 5000 && W.smtp.data_len <= 6000);
    CHECK_EQ(stub_holders, 0);
    CHECK_EQ(stub_hold_leaks, 0u);
    CHECK_EQ(W.bigjobs, 0u);
    CHECK(exists_file(DRAFTS "/big"));
    CHECK(!exists_file(DRAFTS "/big.maybe"));   // not sent: no "may have been sent" mark
    CHECK_EQ(files_in(OUTDIR), 0u);             // nor its .eml
    if (W.smtp.messages || !stub_said(MAIL_SEND_LIMIT_WHY))
        show_output();
    printf("  cut after %zu bytes of the message\n", W.smtp.data_len);

    // At the server's usual pace: sent.
    W.ms_per_step = 0;
    W.smtp_write_per_step = 0;
    stub_answers(1, yes);
    CHECK(MAIL("mail", "send", ACCOUNT, "big"));
    CHECK_EQ(W.smtp.messages, 1u);
    CHECK(strstr(W.smtp.data, "line 00319 of the long message") != NULL);
    CHECK_EQ(stub_holders, 0);
    stub_done();
}

// The message read to its end gives the card back at once: the wait for the answer to the dot
// (up to SMTP_DOT_TIMEOUT_MS) holds nothing.
TEST(send_lets_the_card_go_before_the_answer) {
    world(false);
    write_file(DRAFTS "/hello", draft);
    W.smtp.silent_after_dot = true;
    W.ms_per_step = 1000;
    const char *yes[] = {"yes"};
    stub_answers(1, yes);
    CHECK(!MAIL_STEPS(200, "mail", "send", ACCOUNT, "hello"));     // still waiting for the 250
    CHECK_EQ(W.smtp.messages, 1u);                  // the dot is out
    CHECK_EQ(stub_holders, 0);
    CHECK(stub_continue(100000));
    CHECK(stub_said("may have been sent"));
    CHECK_EQ(stub_holders, 0);
    stub_done();
}

// A draft that may have been sent says so before the question of its next send, on the error
// output; the send itself goes as any other. A draft with no such mark says nothing.
TEST(sending_again_says_the_draft_may_have_been_sent) {
    static const char said[] = "mail send: this draft may have been sent already: check Sent first\n";
    world(false);
    write_file(DRAFTS "/hello", draft);
    W.smtp.close_after_dot = true;
    const char *yes[] = {"yes"};
    stub_answers(1, yes);
    CHECK(MAIL("mail", "send", ACCOUNT, "hello"));
    CHECK(!strstr(W.err, said) && exists_file(DRAFTS "/hello.maybe"));
    CHECK_EQ(W.failed, 1u);

    W.smtp.close_after_dot = false;
    stub_answers(1, yes);
    CHECK(MAIL("mail", "send", ACCOUNT, "hello"));
    CHECK(strstr(W.err, said) != NULL);
    const char *line = strstr(W.out, said);
    CHECK(line && strstr(line, "Send? Type yes: "));    // before the question
    CHECK(W.smtp_opens == 2 && W.smtp.messages == 1);   // counted by connection: it went
    CHECK_EQ(W.failed, 1u);                 // the first send's: a line, not a failure
    CHECK(!exists_file(DRAFTS "/hello") && !exists_file(DRAFTS "/hello.maybe"));

    write_file(DRAFTS "/hello.maybe", "");  // left by a draft that was removed: not a new one's
    CHECK(MAIL("mail", "compose", ACCOUNT, "hello"));
    CHECK(exists_file(DRAFTS "/hello") && !exists_file(DRAFTS "/hello.maybe"));
    stub_done();
}

// sent=append: the copy goes to Sent whole (the fake takes APPEND's literal).
TEST(send_copy_goes_to_sent) {
    world(true);
    sent_box();
    big_draft("big", 4);
    const char *yes[] = {"yes"};
    stub_answers(1, yes);
    CHECK(MAIL("mail", "send", ACCOUNT, "big"));
    CHECK_EQ(W.smtp.messages, 1u);
    CHECK_EQ(W.imap.appends, 1u);
    CHECK(W.imap.literal_bytes > 4000);
    CHECK(stub_said("a copy is in Sent"));
    CHECK_EQ(files_in(OUTDIR), 0u);
    CHECK_EQ(stub_holders, 0);
    if (W.imap.appends != 1)
        show_output();
    stub_done();
}

// ...and a Sent copy taken at 20 B/s (under that, a 512-byte piece takes more than the session's
// 30 s of silence) stops at the limit too: the message was sent, no copy is in Sent, the .eml is
// kept for it, the card is let go.
TEST(send_copy_stops_at_its_time_limit) {
    world(true);
    sent_box();
    big_draft("big", 20);
    W.ms_per_step = 1000;
    W.imap_write_per_step = 20;
    const char *yes[] = {"yes"};
    stub_answers(1, yes);
    CHECK(MAIL("mail", "send", ACCOUNT, "big"));
    CHECK_EQ(W.smtp.messages, 1u);
    CHECK_EQ(W.imap.appends, 0u);
    CHECK(stub_said("no copy is in Sent: " MAIL_SEND_LIMIT_WHY));
    CHECK(W.imap.literal_bytes > 10500 && W.imap.literal_bytes <= 12000);    // ~600 s at 20 B/s
    CHECK_EQ(count(W.log, MAIL_SEND_LIMIT_WHY), 1u);
    CHECK(strstr(W.log, "mail: send " ACCOUNT " copy to Sent: ") != NULL);
    CHECK_EQ(files_in(OUTDIR), 1u);
    CHECK_EQ(stub_holders, 0);
    CHECK_EQ(stub_hold_leaks, 0u);
    if (W.imap.appends || !stub_said(MAIL_SEND_LIMIT_WHY))
        show_output();
    printf("  copy cut after %zu bytes\n", W.imap.literal_bytes);
    stub_done();
}

// The card pulled and put back mid-sync: the sync ends, and its holds (the old card's) neither
// stay counted nor take from the card mounted now (#849).
TEST(sync_on_a_swapped_card_leaves_no_holds) {
    for (unsigned at = 5; at <= 45; at += 10) {
        world(false);
        three_messages();
        W.reads_per_step = 1;
        W.swap_at_step = at;
        CHECK(MAIL("mail", "sync", ACCOUNT));
        CHECK_EQ(stub_holders, 0);
        CHECK_EQ(stub_bad_releases, 0);
        stub_done();
    }
}

// mail folders: the server's folders, with Sent marked.
TEST(folders_lists_the_server) {
    world(false);
    three_messages();
    CHECK(MAIL("mail", "folders", ACCOUNT));
    CHECK(stub_said("INBOX"));
    CHECK(stub_said("Sent"));
    CHECK_EQ(W.failed, 0u);
    if (W.failed)
        show_output();
    stub_done();
}

// mail folders over names FAT took for one, and a name longer than the parser keeps (#564): FAT
// left all three of Work, work and WORK out, whatever the LIST order (the third used to stay
// eligible); ext4 keeps case, so all three are kept; Mail is kept; the cut name is refused for
// its length, and its card name is never read (it was never written: an uninitialised strlen,
// found by MemorySanitizer).
static bool folder_line(const char *name, const char *note) {
    char want[400];
    snprintf(want, sizeof(want), "  %s%s\n", name, note);
    return strstr(W.out, want) != NULL;
}

TEST(folders_case_groups_and_a_cut_name) {
    world(false);
    W.imap.caps = FAKE_CAP_SPECIALUSE;
    static const char *const names[] = {"Work", "Mail", "work", "WORK"};
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        CHECK(fake_imap_add_box(&W.imap, names[i], false) != NULL);
    char longname[300];
    memset(longname, 'L', sizeof(longname) - 1);
    longname[sizeof(longname) - 1] = '\0';
    CHECK(fake_imap_add_box(&W.imap, longname, false) != NULL);
    CHECK(MAIL("mail", "folders", ACCOUNT));
    // The card keeps case: three folders, and no word of a clash.
    CHECK(strstr(W.out, "apart from case") == NULL);
    CHECK(folder_line("Work", ""));
    CHECK(folder_line("work", ""));
    CHECK(folder_line("WORK", ""));
    CHECK(folder_line("Mail", ""));
    CHECK(strstr(W.out, "(not kept on the card: the server's name is too long)") != NULL);
    CHECK_EQ(W.failed, 0u);
    if (W.failed || !folder_line("Mail", ""))
        show_output();
    stub_done();
}

// mail reply's placeholder (#526): an empty draft-N a reset left is shown as empty by mail drafts
// and taken again by the next mail reply (F031); and a card swapped while the reply is written
// (its commit fails) doesn't lose the other card's draft-N (F052: the placeholder is removed
// only on the card it was made on).
static bool exists_on_card(const char *path) {
    fs_stat_t fi;
    return fs_stat(&FS_SYSTEM, path, &fi) == FS_OK;
}

TEST(drafts_shows_the_first_recipient_and_how_many) {
    world(false);
    write_file(DRAFTS "/hello", draft);
    CHECK(MAIL("mail", "drafts", ACCOUNT));
    CHECK(stub_said("to ana@example.com +2  Lunch\n"));
    stub_done();
}

TEST(reply_reuses_an_empty_placeholder) {
    world(false);
    three_messages();
    CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
    write_file(DRAFTS "/draft-1", "");                  // what a reset mid-reply leaves
    W.out_len = 0;
    W.out[0] = '\0';
    CHECK(MAIL("mail", "drafts", ACCOUNT));
    CHECK(stub_said("draft-1           0  (empty: the next mail reply reuses it)"));
    W.out_len = 0;
    W.out[0] = '\0';
    write_file(DRAFTS "/draft-1.maybe", "");    // a removed draft's
    CHECK(MAIL("mail", "reply", ACCOUNT, "1"));
    CHECK(!exists_file(DRAFTS "/draft-1.maybe"));
    CHECK(stub_said("draft draft-1"));
    CHECK(!exists_on_card(DRAFTS "/draft-2"));
    fs_stat_t fi;
    CHECK(fs_stat(&FS_SYSTEM, DRAFTS "/draft-1", &fi) == FS_OK && fi.size > 0);
    if (!stub_said("draft draft-1"))
        show_output();
    stub_done();
}

static bool draft_quotes(const char *path, const char *line) {
    static char raw[4096];
    size_t got = 0;
    if (fs_mem_get(path, raw, sizeof(raw) - 1, &got) != FS_OK)
        return false;
    raw[got] = '\0';
    return strstr(raw, line) != NULL;
}

// Root's reply on a user's account quotes the message as the user's own does.
TEST(roots_reply_on_a_users_account_quotes_the_message) {
    world(false);
    three_messages();
    CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
    CHECK(MAIL("mail", "reply", ACCOUNT, "1"));
    CHECK(draft_quotes(DRAFTS "/draft-1", "> Body of 13, long enough to see."));
    W.ssh_root = true;
    CHECK(MAIL("mail", "reply", ALICES, "1"));
    CHECK(draft_quotes(DRAFTS "/draft-2", "> Body of 13, long enough to see."));
    CHECK(!stub_said("nothing quoted"));
    CHECK_EQ(W.failed, 0u);
    stub_done();
}

TEST(reply_on_a_swapped_card_leaves_its_draft) {
    world(false);
    three_messages();
    CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
    CHECK(MAIL("mail", "reply", ACCOUNT, "1"));         // how many steps a reply takes
    unsigned whole = W.steps;
    CHECK(whole >= 2);
    CHECK_EQ(fs_remove(&FS_SYSTEM, DRAFTS "/draft-1"), FS_OK);
    W.swap_at_step = whole - 1;                         // just before the commit
    W.out_len = 0;
    W.out[0] = '\0';
    MAIL("mail", "reply", ACCOUNT, "1");
    // "Another card" here is the same RAM card under a new generation: the placeholder is now
    // its file, and must still be there (an empty draft-1, reused next time).
    CHECK(exists_on_card(DRAFTS "/draft-1"));
    if (!exists_on_card(DRAFTS "/draft-1"))
        show_output();
    stub_done();
}

// --- mail add ------------------------------------------------------------------------------------

static const char *const add_answers[] = {
    "imap.example.com", "",                 // IMAP server, port 993
    "", "", "",                             // SMTP server (smtp.example.com offered), port 465, tls
    "me@example.com",                       // user
    "",                                     // From: the user
    "",                                     // messages kept per folder: the default
    "secret pw",                            // the app password
};

// mail add on the console: the questions in turn, the password asked without echo, both logins
// tried, then the account saved; `mail accounts` shows it.
TEST(add_on_the_console) {
    stub_reset();
    mkdirs(CARD_CONF_TMP);
    W.console = true;
    stub_answers(9, add_answers);
    CHECK(MAIL("mail", "add", "new1"));
    CHECK(W.secret_asked);
    CHECK_EQ(W.answered, 9u);
    CHECK_EQ(W.imap_opens, 1u);
    CHECK_EQ(W.smtp_opens, 1u);
    CHECK(has(0, "new1"));
    if (!has(0, "new1"))
        show_output();
    CHECK(MAIL("mail", "accounts"));
    CHECK(stub_said("new1"));
    stub_done();
}

// --- STARTTLS (docs/design/email.md §10) -----------------------------------------------------------

#define CLEAR_LINES "EHLO [127.0.0.1]\r\nSTARTTLS\r\n"

static const char *const add_587[] = {
    "imap.example.com", "", "", "587",
    "",                                     // starttls is offered for 587
    "me@example.com", "", "", "secret pw",
};

// 587 offers starttls: both logins, the account saved with it, listed and checked.
// In the clear go two lines, each time, and nothing else.
TEST(starttls_from_mail_add_to_mail_check) {
    stub_reset();
    mkdirs(CARD_CONF_TMP);
    W.console = true;
    stub_answers(9, add_587);
    CHECK(MAIL("mail", "add", "new1"));
    CHECK_EQ(W.answered, 9u);
    CHECK_EQ(W.smtp_opens, 1u);
    CHECK(!strcmp(W.clear_sent, CLEAR_LINES));
    CHECK(strstr(W.smtp.log, "AUTH PLAIN") != NULL);
    mail_account_t a;
    mail_ref_t r = ref_of(0, "new1");
    CHECK(mail_store_load(&r, &a) == NULL && a.smtp_starttls && a.smtp_port == 587);
    memset(&a, 0, sizeof(a));
    CHECK(MAIL("mail", "accounts"));
    CHECK(stub_said("smtp smtp.example.com:587 starttls  user me@example.com"));
    CHECK(MAIL("mail", "check", "new1"));
    CHECK(!strcmp(W.clear_sent, CLEAR_LINES CLEAR_LINES));
    stub_done();
}

// The question: another word is asked again, and what is answered is what is saved, whatever the port.
TEST(the_security_question) {
    static const struct {
        const char *port, *first, *second;
        bool starttls;
    } cases[] = {{"465", "none", "", false}, {"587", "ssl", "", true}, {"587", "TLS", NULL, false},
                 {"2525", "StartTLS", NULL, true}, {"", "", NULL, false}};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        stub_reset();
        mkdirs(CARD_CONF_TMP);
        W.console = true;
        const char *ans[10] = {"imap.example.com", "", "", cases[i].port, cases[i].first};
        unsigned n = 5;
        if (cases[i].second)
            ans[n++] = cases[i].second;
        ans[n++] = "me@example.com";
        ans[n++] = "";
        ans[n++] = "";
        ans[n++] = "secret pw";
        stub_answers(n, ans);
        CHECK(MAIL("mail", "add", "new1"));
        CHECK_EQ(W.answered, n);
        CHECK_EQ(stub_said("there is no login without TLS"), cases[i].second != NULL);
        mail_account_t a;
        mail_ref_t r = ref_of(0, "new1");
        CHECK(mail_store_load(&r, &a) == NULL);
        CHECK_EQ(a.smtp_starttls, cases[i].starttls);
        CHECK_EQ(W.clear_sent_len != 0, cases[i].starttls);
        stub_done();
    }
}

// No STARTTLS offered, refused, more sent than the answer, silence: nothing is saved, the server
// never hears the user's name, and the message says why.
TEST(starttls_refused_saves_nothing) {
    static const struct {
        const char *caps, *go, *why;
    } cases[] = {
        {"250-x\r\n250 SIZE 1000\r\n", "220 go\r\n", "doesn't offer TLS on this port"},
        {"250-x\r\n250 AUTH PLAIN LOGIN\r\n", "220 go\r\n", "doesn't offer TLS on this port"},
        {"501 no literals\r\n", "220 go\r\n", "refused EHLO: no literals"},
        {"250-x\r\n250 STARTTLS\r\n", "454 later\r\n", "refused to start TLS: later"},
        {"250-x\r\n250 STARTTLS\r\n", "454 4.7.0 TLS not available due to a temporary reason, try "
         "again in a few minutes\r\n", "TLS not available due to a temporary reason, try again in a "
         "few minutes\n"},
        {"250-x\r\n250 STARTTLS\r\n", "220 go\r\n250 AUTH PLAIN\r\n", "more than its answer"},
        {"250-x\r\n250 STARTTLS\r\n", NULL, "asking for TLS (STARTTLS) timed out"},
        {NULL, NULL, "asking for TLS (STARTTLS) timed out"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        stub_reset();
        mkdirs(CARD_CONF_TMP);
        W.console = true;
        W.clear_caps = cases[i].caps;
        W.clear_go = cases[i].go;
        stub_answers(9, add_587);
        MAIL("mail", "add", "new1");
        CHECK(W.failed != 0);
        CHECK(stub_said(cases[i].why));
        CHECK(stub_said("mail add: the account isn't saved"));
        if (!stub_said(cases[i].why))
            show_output();
        CHECK(!has(0, "new1"));
        CHECK(!strncmp(CLEAR_LINES, W.clear_sent, W.clear_sent_len));
        CHECK_EQ(W.smtp.log_len, 0u);
        stub_done();
    }
}

// Account t1 of world(), with STARTTLS.
static void world_starttls(void) {
    world(false);
    mail_account_t a;
    mail_ref_t r = ref_of(OWNER_UID, ACCOUNT);
    CHECK(mail_store_load(&r, &a) == NULL);
    CHECK(mail_store_remove(&r) == NULL);
    a.smtp_port = STUB_STARTTLS_PORT;
    a.smtp_starttls = true;
    CHECK(mailkey_seal(&a, "secret pw", 9) == NULL);
    CHECK(mail_store_add(&a) == NULL);
    memset(&a, 0, sizeof(a));
    write_file(DRAFTS "/hello", draft);
}

TEST(a_send_with_starttls) {
    world_starttls();
    const char *yes[] = {"yes"};
    stub_answers(1, yes);
    CHECK(MAIL("mail", "send", ACCOUNT, "hello"));
    CHECK_EQ(W.smtp.messages, 1u);
    CHECK(!strcmp(W.clear_sent, CLEAR_LINES));
    CHECK(!exists_file(DRAFTS "/hello"));
    stub_done();
}

// The offer gone on the way: not sent, the reason said, the draft kept and not marked.
TEST(a_send_without_the_offer_of_tls) {
    world_starttls();
    W.clear_caps = "250-x\r\n250 AUTH PLAIN LOGIN\r\n";
    const char *yes[] = {"yes"};
    stub_answers(1, yes);
    MAIL("mail", "send", ACCOUNT, "hello");
    CHECK(stub_said("the server doesn't offer TLS on this port (no STARTTLS)"));
    CHECK(W.failed != 0);
    CHECK_EQ(W.smtp.messages, 0u);
    CHECK_EQ(W.smtp.log_len, 0u);
    CHECK(!strcmp(W.clear_sent, "EHLO [127.0.0.1]\r\n"));
    CHECK(exists_file(DRAFTS "/hello"));
    CHECK(!exists_file(DRAFTS "/hello.maybe"));
    stub_done();
}

TEST(the_server_leaves_before_tls) {
    world_starttls();
    W.clear_close = true;
    MAIL("mail", "check", ACCOUNT);
    CHECK(stub_said("smtp.example.com:587: the server closed the connection before TLS began"));
    CHECK_EQ(W.smtp.log_len, 0u);
    stub_done();
}

// Ctrl-C while the server is silent in the clear, at any step: not sent, the draft as it was.
TEST(ctrl_c_before_tls) {
    unsigned in_clear = 0;
    for (unsigned steps = 1; steps < 40; steps++) {
        world_starttls();
        W.clear_go = NULL;
        const char *yes[] = {"yes"};
        stub_answers(1, yes);
        const char *const argv[] = {"mail", "send", ACCOUNT, "hello"};
        CHECK(stub_mail_cancel(steps, 4, argv));
        in_clear += W.clear_sent_len == strlen(CLEAR_LINES);
        CHECK_EQ(W.smtp.messages, 0u);
        CHECK(exists_file(DRAFTS "/hello") && !exists_file(DRAFTS "/hello.maybe"));
        CHECK_EQ(W.tls_up, 0);
        CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
        stub_done();
    }
    CHECK(in_clear > 5);
}

// One question at a time (users.md §8.1): `mail add` and `mail remove` keep one question's state
// (the form, the name to remove), so while a root shell has one open a second root shell's is
// refused, saying who has it, and changes nothing; the first's answers go on to the end. Two root
// shells here are the console and root over SSH, `root/2`: the first asks, the second is refused,
// and the other way round.
static const char *const busy_says =
    "mail add: busy: console has a question open: try again when it is answered";

TEST(a_second_add_is_refused_while_the_first_is_asking) {
    stub_reset();
    mkdirs(CARD_CONF_TMP);
    W.console = true;
    W.other_ssh = true;
    stub_begin(false, 3, (const char *[]){"mail", "add", "new1"});
    CHECK(W.sh.ask.fn != NULL);
    unsigned asked = W.asked;
    unsigned failed = W.failed;
    stub_begin(true, 3, (const char *[]){"mail", "add", "new2"});
    CHECK(stub_said(busy_says));
    CHECK_EQ(W.failed, failed + 1);
    CHECK_EQ(W.asked, asked);                       // no question of its own
    CHECK(W.other.ask.fn == NULL);
    // The first goes on to the end, untouched.
    stub_answers(9, add_answers);
    W.answered = 0;
    CHECK(stub_continue(100000));
    CHECK(has(0, "new1") && !has(0, "new2"));
    // Answered: nothing is held, the second may start.
    stub_begin(true, 3, (const char *[]){"mail", "add", "new2"});
    CHECK(W.other.ask.fn != NULL);
    // And a question dropped unanswered (the session ended) holds nothing.
    W.other.ask.fn = NULL;
    W.out_len = 0;
    W.out[0] = '\0';
    stub_begin(false, 3, (const char *[]){"mail", "add", "new3"});
    CHECK(!stub_said("busy") && W.sh.ask.fn != NULL);
    W.sh.ask.fn = NULL;
    stub_done();
}

// The other way round: root over SSH has the question, and the console is told who (`root/2`).
TEST(root_over_ssh_holds_the_question_and_the_console_is_refused) {
    stub_reset();
    mkdirs(CARD_CONF_TMP);
    W.ssh_root = true;
    stub_begin(false, 3, (const char *[]){"mail", "add", "new1"});
    CHECK(W.sh.ask.fn != NULL);
    W.sh.slot = 2;
    W.other_ssh = false;                                // the second is the console
    stub_begin(true, 3, (const char *[]){"mail", "add", "new2"});
    CHECK(stub_said("mail add: busy: root/2 has a question open: try again when it is answered"));
    CHECK(W.other.ask.fn == NULL);
    W.sh.ask.fn = NULL;
    stub_done();
}

TEST(a_second_remove_is_refused_while_the_first_is_asking) {
    world(false);
    W.console = true;
    W.other_ssh = true;
    stub_begin(false, 3, (const char *[]){"mail", "remove", ALICES});
    CHECK(W.sh.ask.fn != NULL);
    stub_begin(true, 3, (const char *[]){"mail", "remove", ALICES});
    CHECK(stub_said("mail remove: busy: console has a question open: try again when it is "
                    "answered"));
    CHECK(W.other.ask.fn == NULL);
    stub_begin(true, 3, (const char *[]){"mail", "add", "new2"});         // a different command
    CHECK(W.other.ask.fn != NULL);                 // asks: remove's question is not add's
    W.other.ask.fn = NULL;
    const char *yes[] = {"y"};
    stub_answers(1, yes);
    CHECK(stub_continue(100000));
    CHECK(!has(OWNER_UID, ACCOUNT));
    stub_done();
}

// The server's folders kept on the card (mail-reader-2.md §2): saved by a sync, written again only
// when LIST says something else, and what tells the commands a server's own delimiter.
#define FLIST STATEDIR "/server-folders"

static bool flist_is(const char *want) {
    char have[512];
    size_t got = 0;
    if (fs_mem_get(FLIST, have, sizeof(have) - 1, &got) != FS_OK || got >= sizeof(have))
        return false;
    have[got] = '\0';
    if (strcmp(have, want))
        printf("server-folders:\n%s", have);
    return !strcmp(have, want);
}

TEST(a_sync_keeps_the_servers_folder_list) {
    world(false);
    three_messages();
    CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
    CHECK_EQ(W.failed, 0u);
    CHECK(exists_file(FLIST));
    char first[512];
    size_t got = 0;
    CHECK_EQ(fs_mem_get(FLIST, first, sizeof(first) - 1, &got), FS_OK);
    first[got < sizeof(first) ? got : 0] = '\0';
    CHECK(!strncmp(first, "SOSFLD1\n0008 2f INBOX\n", 22));
    CHECK(strstr(first, " 2f Sent\n") != NULL);
    fs_id_t a, b;
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, FLIST, FS_O_READ), FS_OK);
    CHECK_EQ(fs_file_id(&f, &a), FS_OK);
    fs_close(&f);
    CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));              // the same LIST: not written
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, FLIST, FS_O_READ), FS_OK);
    CHECK_EQ(fs_file_id(&f, &b), FS_OK);
    fs_close(&f);
    CHECK(!memcmp(&a, &b, sizeof(a)));
    CHECK(fake_imap_add_box(&W.imap, "Later", false) != NULL);  // a new folder: written
    CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
    size_t n = strlen(first);
    snprintf(first + n, sizeof(first) - n, "0008 2f Later\n");
    CHECK(flist_is(first));
    CHECK(fake_imap_add_box(&W.imap, "Third", false) != NULL);
    static const fs_mem_op_t at[] = {FS_MEM_WRITE, FS_MEM_RENAME};
    for (unsigned i = 0; i < 2; i++) {                          // can't be written, or put in place
        fs_mem_fail(at[i], 1, FS_IO);
        CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
        fs_mem_fail(at[i], 0, FS_OK);
        CHECK_EQ(W.failed, 0u);                                 // the sync goes on
        CHECK(flist_is(first));                                 // the old one stays whole
    }
    CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
    n = strlen(first);
    snprintf(first + n, sizeof(first) - n, "0008 2f Third\n");
    write_file(FLIST, "not a list\n");                         // spoilt: made good
    CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
    CHECK(flist_is(first));
    CHECK_EQ(W.failed, 0u);
    stub_done();
}

// "a.b" and "a/b" are two folders; the one not synced yet is never taken for the other.
TEST(a_listed_folder_not_synced_is_not_another_one) {
    world(false);
    three_messages();
    CHECK(fake_imap_add_box(&W.imap, "a/b", false) != NULL);
    CHECK(fake_imap_add_box(&W.imap, "a.b", false) != NULL);
    CHECK(MAIL("mail", "sync", ACCOUNT, "a/b"));
    CHECK(MAIL("mail", "list", ACCOUNT, "a/b"));
    CHECK_EQ(W.failed, 0u);
    CHECK(MAIL("mail", "list", ACCOUNT, "a.b"));
    CHECK_EQ(W.failed, 1u);
    CHECK(stub_said("hasn't been synced"));
    CHECK(MAIL("mail", "sync", ACCOUNT, "a.b"));
    CHECK(MAIL("mail", "list", ACCOUNT, "a.b"));
    CHECK_EQ(W.failed, 1u);
    stub_done();
}

TEST(a_folder_of_a_server_with_another_delimiter_is_found) {
    world(false);
    three_messages();
    W.imap.delim = ':';
    fake_box_t *b = fake_imap_add_box(&W.imap, "Work:2024", false);
    CHECK(b != NULL);
    CHECK(MAIL("mail", "sync", ACCOUNT, "Work:2024"));
    CHECK_EQ(W.failed, 0u);
    CHECK(exists_file(STATEDIR "/.Work.2024.state"));
    CHECK(MAIL("mail", "list", ACCOUNT, "Work:2024"));
    CHECK_EQ(W.failed, 0u);
    CHECK_EQ(fs_remove(&FS_SYSTEM, FLIST), FS_OK);              // without the list: as before it
    CHECK(MAIL("mail", "list", ACCOUNT, "Work:2024"));
    CHECK_EQ(W.failed, 1u);
    CHECK(stub_said("hasn't been synced"));
    write_file(FLIST, "SOSFLD1\n0000 3a Work:2024\nbroken\n"); // a broken list is none
    CHECK(MAIL("mail", "list", ACCOUNT, "Work:2024"));
    CHECK_EQ(W.failed, 2u);
    stub_done();
}

// #527 (F047): a name that was another mailbox before (mail remove keeps the state on the card)
// gets that mailbox's sync state removed at mail add, its pending changes counted; the same
// mailbox, or a state from before the stamp, keeps it.
static void write_state(const char *path, uint32_t pending_uid) {
    static mail_rec_t recs[3];
    mail_fstate_t st = {.uidvalidity = 77, .uidnext = 10, .cap = 3, .r = recs, .n = 3};
    for (uint32_t i = 0; i < 3; i++)
        recs[i] = (mail_rec_t){.uid = i + 1, .size = 10, .state = MAIL_REC_STORED};
    if (pending_uid)
        recs[pending_uid - 1].pending = IMAP_FLAG_SEEN | (IMAP_FLAG_SEEN << 8);
    static uint8_t buf[MAIL_STATE_HEADER + 3 * MAIL_STATE_RECORD];
    size_t n = mail_fstate_write(&st, buf, sizeof(buf));
    CHECK(n > 0);
    CHECK_EQ(fs_mem_put(path, buf, n), FS_OK);
    own_mine(path);
}

static bool exists_file(const char *path) {
    fs_stat_t fi;
    return fs_stat(&FS_SYSTEM, path, &fi) == FS_OK;
}

#define NEW1_STATE CARD_MAIL "/0/" CARD_MAIL_STATE_NAME "/new1"       // root's new1

TEST(add_drops_another_mailboxs_state) {
    stub_reset();
    mkdirs(CARD_CONF_TMP);
    mkdirs(NEW1_STATE);
    write_file(NEW1_STATE "/owner", "imap.other.org\nold@other.org\n");
    write_state(NEW1_STATE "/INBOX.state", 2);
    write_file(NEW1_STATE "/folders", "Archive\n");
    write_file(NEW1_STATE "/server-folders", "SOSFLD1\n0000 2f Old\n");
    write_file(NEW1_STATE "/INBOX.idx", "x");          // its summary index (#961)
    write_file(NEW1_STATE "/INBOX.idx.new", "x");
    write_file(NEW1_STATE "/notes.txt", "x");           // not the sync's: left alone
    W.console = true;
    stub_answers(9, add_answers);
    CHECK(MAIL("mail", "add", "new1"));
    CHECK(stub_said("'new1' was another mailbox before: its sync state here (1 folder(s), 1 "
                    "local change(s) not sent) was removed"));
    CHECK(!exists_file(NEW1_STATE "/INBOX.state") && !exists_file(NEW1_STATE "/folders"));
    CHECK(!exists_file(NEW1_STATE "/INBOX.idx") && !exists_file(NEW1_STATE "/INBOX.idx.new"));
    CHECK(!exists_file(NEW1_STATE "/server-folders"));  // the old mailbox's (mail-reader-2.md §2)
    CHECK(exists_file(NEW1_STATE "/notes.txt"));
    char own[128] = "";
    size_t got = 0;
    CHECK_EQ(fs_mem_get(NEW1_STATE "/owner", own, sizeof(own) - 1, &got), FS_OK);
    if (got > sizeof(own) - 1)
        got = sizeof(own) - 1;
    CHECK(!strcmp(own, "imap.example.com\nme@example.com\n"));
    stub_done();
}

TEST(add_keeps_the_same_mailboxs_state) {
    stub_reset();
    mkdirs(CARD_CONF_TMP);
    mkdirs(NEW1_STATE);
    write_file(NEW1_STATE "/owner", "imap.example.com\nme@example.com\n");
    write_state(NEW1_STATE "/INBOX.state", 2);
    W.console = true;
    stub_answers(9, add_answers);
    CHECK(MAIL("mail", "add", "new1"));
    CHECK(!stub_said("was another mailbox"));
    CHECK(exists_file(NEW1_STATE "/INBOX.state"));
    stub_done();

    stub_reset();                               // before stamps: kept, and stamped now
    mkdirs(CARD_CONF_TMP);
    mkdirs(NEW1_STATE);
    write_state(NEW1_STATE "/INBOX.state", 0);
    W.console = true;
    stub_answers(9, add_answers);
    CHECK(MAIL("mail", "add", "new1"));
    CHECK(exists_file(NEW1_STATE "/INBOX.state") && exists_file(NEW1_STATE "/owner"));
    stub_done();
}

// The same mailbox added again: its stamp isn't written. Another's: the new stamp is staged, so a
// cut after any write leaves a whole one, the old or the new.
TEST(add_keeps_the_mailboxs_stamp_whole) {
    stub_reset();
    mkdirs(CARD_CONF_TMP);
    mkdirs(NEW1_STATE);
    write_file(NEW1_STATE "/owner", "imap.example.com\nme@example.com\n");
    write_state(NEW1_STATE "/INBOX.state", 2);
    fs_stat_t st;                               // an old time: any write would change it
    CHECK_EQ(fs_set_times(&FS_SYSTEM, NEW1_STATE "/owner", fs_time_s(1000000000)), FS_OK);
    W.console = true;
    stub_answers(9, add_answers);
    CHECK(MAIL("mail", "add", "new1"));
    CHECK(!stub_said("was another mailbox"));
    CHECK(exists_file(NEW1_STATE "/INBOX.state"));
    CHECK_EQ(fs_stat(&FS_SYSTEM, NEW1_STATE "/owner", &st), FS_OK);
    CHECK_EQ(st.mtime.sec, 1000000000);
    stub_done();
    // The new stamp can't be put in place: said, and the other mailbox's doesn't stay.
    stub_reset();
    mkdirs(CARD_CONF_TMP);
    mkdirs(NEW1_STATE);
    write_file(NEW1_STATE "/owner", "imap.other.org\nold@other.org\n");
    W.console = true;
    stub_answers(9, add_answers);
    unsigned saves = 0;
    for (; saves < 4; saves++) {                // the accounts file's own renames come first
        fs_mem_fail(FS_MEM_RENAME, saves + 1, FS_NOSPC);
        MAIL("mail", "add", "new1");
        fs_mem_fail(FS_MEM_RENAME, 0, FS_OK);
        if (stub_said("couldn't be noted"))
            break;
        stub_answers(9, add_answers);
    }
    CHECK(saves < 4);
    CHECK_EQ(fs_stat(&FS_SYSTEM, NEW1_STATE "/owner", &st), FS_OK);
    CHECK_EQ(st.size, 0);
    stub_done();
#ifdef SOS_EXT4_TWIN_TEST
    static const char old[] = "imap.other.org\nold@other.org\n", new[] = "imap.example.com\nme@example.com\n";
    stub_reset();
    mkdirs(CARD_CONF_TMP);
    mkdirs(NEW1_STATE);
    write_file(NEW1_STATE "/owner", old);
    W.console = true;
    stub_answers(9, add_answers);
    CHECK_EQ(fs_sync_all(), FS_OK);
    fs_mem_ext4_record();
    CHECK(MAIL("mail", "add", "new1"));
    CHECK(stub_said("was another mailbox"));
    CHECK_EQ(fs_sync_all(), FS_OK);
    unsigned n = fs_mem_ext4_recorded(), was_new = 0;
    for (unsigned k = 0; k <= n; k++) {
        char have[64] = "";
        size_t got = 0;
        fs_mem_ext4_cut(k);
        CHECK_EQ(fs_mem_get(NEW1_STATE "/owner", have, sizeof(have) - 1, &got), FS_OK);
        have[got < sizeof(have) ? got : 0] = '\0';
        CHECK(!strcmp(have, old) || !strcmp(have, new));
        was_new += !strcmp(have, new);
    }
    CHECK(was_new > 0 && was_new <= n);
    stub_done();
#endif
}

// The move targets file the sync reads (read_targets()): missing or a directory is none, over
// MAIL_TARGETS_FILE_MAX bytes breaks the rules and no move is sent. Each sync still runs.
TEST(sync_reads_the_targets_file) {
    world(false);
    three_messages();
    mkdirs(STATEDIR "/folders");         // a directory where the file goes
    CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
    CHECK(stub_said("INBOX: 3 new"));
    CHECK(!stub_said("move targets file isn't valid"));
    CHECK_EQ(W.failed, 0u);
    stub_done();

    world(false);
    three_messages();
    mkdirs(STATEDIR);
    static char big[MAIL_TARGETS_FILE_MAX + 2];
    memset(big, 'a', sizeof(big) - 1);
    big[sizeof(big) - 2] = '\n';
    write_file(STATEDIR "/folders", big);
    CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
    CHECK(stub_said("mail sync: " ACCOUNT "'s move targets file isn't valid: no move is sent "
                    "this time"));
    CHECK(stub_said("INBOX: 3 new"));
    stub_done();
}

// Tab after `mail check`: the account files on the card, not a directory or a name that isn't an
// account's (tab_accounts()).
static void take_name(const char *value, const char *note, void *arg) {
    (void)note;
    char *names = arg;
    strcat(names, value);
    strcat(names, " ");
}

TEST(tab_offers_the_accounts_on_the_card) {
    world(false);
    write_file(ACCTDIR "/Not-An-Account", "x");
    mkdirs(ACCTDIR "/sub");
    const shell_word_t *check = NULL;
    for (const shell_word_t *w = mail_commands[0].words; w->name; w++)
        if (!strcmp(w->name, "check"))
            check = w;
    CHECK(check != NULL && check->words && (check->words->flags & SHELL_VALUES));
    if (!check || !check->words)
        return;
    char names[256] = "";
    ((const shell_values_t *)check->words)->list(&W.sh, take_name, names);
    CHECK(!strcmp(names, ACCOUNT " "));
    if (strcmp(names, ACCOUNT " "))
        printf("offered: '%s'\n", names);
    stub_done();
}

// A card that isn't adopted (permissions.md §6): the account files are read as the firmware, so
// the command itself refuses an ordinary user, and Tab offers no names; root's goes on.
TEST(a_card_that_isnt_adopted_shows_its_accounts_to_root_alone) {
    world(false);
    fs_set_card_owners(FS_OWNERS_OTHER);
    CHECK(MAIL("mail", "accounts"));
    CHECK(stub_said("mail: the card's owners aren't this configuration's"));
    CHECK(!stub_said(ACCOUNT));
    const shell_word_t *check = NULL;
    for (const shell_word_t *w = mail_commands[0].words; w->name; w++)
        if (!strcmp(w->name, "check"))
            check = w;
    CHECK(check != NULL && check->words);
    if (!check || !check->words)
        return;
    char names[256] = "";
    ((const shell_values_t *)check->words)->list(&W.sh, take_name, names);
    CHECK(!strcmp(names, ""));
    W.ssh_root = true;
    CHECK(MAIL("mail", "accounts"));                    // the shell is root's now
    CHECK(stub_said(ACCOUNT));
    ((const shell_values_t *)check->words)->list(&W.sh, take_name, names);
    CHECK(!strcmp(names, ""));                          // Tab offers the caller's own: root has none
    fs_set_card_owners(FS_OWNERS_UNSET);
    stub_done();
}

// #527 (F048): the account removed and added again with another From while the send's question
// was open: refused, nothing sent.
static void change_the_account(void) {
    CHECK(mail_store_remove((mail_ref_t[]){ref_of(OWNER_UID, ACCOUNT)}) == NULL);
    mail_account_t a;
    memset(&a, 0, sizeof(a));
    snprintf(a.name, sizeof(a.name), "%s", ACCOUNT);
    snprintf(a.host, sizeof(a.host), "imap.example.com");
    a.port = STUB_IMAP_PORT;
    snprintf(a.smtp, sizeof(a.smtp), "smtp.example.com");
    a.smtp_port = STUB_SMTP_PORT;
    snprintf(a.user, sizeof(a.user), "me@example.com");
    snprintf(a.from, sizeof(a.from), "other@example.com");
    a.cap = 500;
    a.owner = OWNER_UID;
    CHECK(mailkey_seal(&a, "secret pw", 9) == NULL);
    CHECK(mail_store_add(&a) == NULL);
}

// The store's writes are the firmware's (permissions.md §9): the account files are in root's
// private /var/conf/mail/<uid>, so the commands that change them check who asks (`mail add`,
// `remove`, `sent`: the account's owner, or root: mail_cmd.c) and the store writes. The file goes
// to its owner, and a user's own credential reads nothing of it.
TEST(store_writes_are_the_firmwares) {
    world(false);
    mail_account_t a;
    mail_ref_t t1 = ref_of(OWNER_UID, ACCOUNT), t2 = ref_of(OWNER_UID, "t2");
    CHECK(mail_store_load(&t1, &a) == NULL && a.owner == OWNER_UID);
    snprintf(a.name, sizeof(a.name), "t2");
    CHECK(mailkey_seal(&a, "secret pw", 9) == NULL);    // sealed for t2: the name is bound
    CHECK(mail_store_add(&a) == NULL);
    CHECK(has(OWNER_UID, "t2"));
    bool changed = false;
    CHECK(mail_store_set_sent(&t2, true, &changed) == NULL && changed);
    CHECK(mail_store_load(&t2, &a) == NULL && a.sent_append);
    CHECK(mail_store_remove(&t2) == NULL);
    CHECK(!has(OWNER_UID, "t2"));
    memset(&a, 0, sizeof(a));
}

TEST(send_refused_when_the_account_changed) {
    world(false);
    write_file(DRAFTS "/hello", draft);
    const char *yes[] = {"yes"};
    stub_answers(1, yes);
    W.before_answer = change_the_account;
    MAIL("mail", "send", ACCOUNT, "hello");
    CHECK(stub_said("not sent: the account was changed meanwhile; send it again"));
    CHECK_EQ(W.smtp.messages, 0u);
    CHECK(exists_file(DRAFTS "/hello"));
    stub_done();
}

// The owner and mode of `path`, as the card has them (-1 if it isn't there).
static int owner_of(const char *path, unsigned *mode) {
    fs_stat_t st;
    if (fs_stat(&FS_SYSTEM, path, &st) != FS_OK)
        return -1;
    if (mode)
        *mode = st.mode;
    return st.uid;
}

// Every entry of `dir` is owned by `uid`: how many there are (-1 if one is not).
static int all_owned_by(const char *dir, unsigned uid) {
    fs_dir_t d;
    static fs_stat_t fi;
    int n = 0;
    if (fs_opendir(&d, &FS_SYSTEM, dir) != FS_OK)
        return -1;
    while (fs_readdir(&d, &fi) == FS_OK && fi.name[0]) {
        if (fi.uid != uid) {
            printf("  %s/%s is uid %u, not %u\n", dir, fi.name, (unsigned)fi.uid, uid);
            n = -1;
            break;
        }
        n++;
    }
    fs_closedir(&d);
    return n;
}

// An ordinary user adds an account of their own (permissions.md §9, §10): the questions are
// asked, the password typed at one the shell does not echo, and the account is theirs, private.
// A user can't add one for another (`alice/new1`) or one that is there.
TEST(add_by_an_ordinary_user_makes_their_own_account) {
    stub_reset();
    mkdirs(CARD_CONF_TMP);
    stub_answers(9, add_answers);
    CHECK(MAIL("mail", "add", "new1"));
    CHECK(W.asked > 0u);
    CHECK(W.secret_asked);
    CHECK(!stub_said("needs root"));
    CHECK(has(OWNER_UID, "new1") && !has(0, "new1"));
    unsigned mode = 0;
    CHECK_EQ(owner_of("/var/conf/mail/1000/new1", &mode), 1000);
    CHECK_EQ(mode, 0600u);
    stub_done();
    // Not for another user, and not over one she has.
    stub_reset();
    stub_answers(9, add_answers);
    CHECK(MAIL("mail", "add", "bob/new2"));
    CHECK(stub_said("named by its name alone"));
    CHECK_EQ(W.asked, 0u);
    CHECK(!has(1001, "new2"));
    stub_done();
}

TEST(add_by_root_over_ssh) {
    stub_reset();
    mkdirs(CARD_CONF_TMP);
    W.ssh_root = true;                                  // not the console: root over SSH
    stub_answers(9, add_answers);
    CHECK(MAIL("mail", "add", "new1"));
    CHECK(W.asked > 0u);
    CHECK(W.secret_asked);                              // the password is asked secret (no echo)
    CHECK(!stub_said("needs root"));
    CHECK(has(0, "new1"));
    stub_done();
}

// The other account changes are the owner's too: an ordinary user's `mail remove` and `mail sent`
// work on their own accounts, and name nobody else's (root's form `alice/t1` is refused them).
TEST(remove_and_sent_by_an_ordinary_user_on_their_own_account) {
    world(false);
    CHECK(MAIL("mail", "sent", ACCOUNT, "append"));
    CHECK(!stub_said("needs root"));
    mail_account_t a;
    CHECK(load_t1(&a) == NULL && a.sent_append);
    memset(&a, 0, sizeof(a));
    CHECK(MAIL("mail", "sent", ALICES, "server"));
    CHECK(stub_said("named by its name alone"));
    CHECK(load_t1(&a) == NULL && a.sent_append);        // unchanged
    memset(&a, 0, sizeof(a));
    stub_done();
    world(false);
    stub_answers(1, (const char *[]){"y"});
    CHECK(MAIL("mail", "remove", "nosuch"));
    CHECK(stub_said("no such account"));
    CHECK(has(OWNER_UID, ACCOUNT));
    stub_done();
    world(false);
    stub_answers(1, (const char *[]){"y"});
    CHECK(MAIL("mail", "remove", ACCOUNT));
    CHECK(!stub_said("needs root"));
    CHECK(!has(OWNER_UID, ACCOUNT));
    stub_done();
    // Bob (1001) has no t1 of his: Alice's isn't his to change or remove.
    world(false);
    W.user = 1001;
    CHECK(MAIL("mail", "sent", ACCOUNT, "append"));
    CHECK(stub_said("no such account"));
    stub_answers(1, (const char *[]){"y"});
    CHECK(MAIL("mail", "remove", ACCOUNT));
    CHECK(stub_said("no such account"));
    CHECK(has(OWNER_UID, ACCOUNT));
    mail_account_t t;
    CHECK(load_t1(&t) == NULL && !t.sent_append);
    memset(&t, 0, sizeof(t));
    stub_done();
}

TEST(remove_and_sent_by_root_over_ssh) {
    world(false);
    W.ssh_root = true;
    CHECK(MAIL("mail", "sent", ALICES, "append"));
    CHECK(!stub_said("needs root"));
    mail_account_t a;
    CHECK(load_t1(&a) == NULL && a.sent_append);
    memset(&a, 0, sizeof(a));
    stub_done();
    world(false);
    W.ssh_root = true;
    stub_answers(1, (const char *[]){"y"});
    CHECK(MAIL("mail", "remove", ALICES));
    CHECK(!stub_said("needs root"));
    CHECK(!has(OWNER_UID, ACCOUNT));
    stub_done();
}

// --- accounts per user (permissions.md §9) ---------------------------------------------------------

TEST(an_account_is_made_in_its_owners_directory_with_its_owners_files) {
    stub_reset();
    mkdirs(CARD_CONF_TMP);
    W.ssh_root = true;                              // root adds an account on alice's behalf
    stub_answers(9, add_answers);
    CHECK(MAIL("mail", "add", "alice/new1"));
    CHECK_EQ(W.failed, 0u);
    CHECK(has(1000, "new1") && !has(0, "new1"));
    unsigned mode = 0;
    CHECK_EQ(owner_of("/var/conf/mail/1000", &mode), 0);        // the directory is root's, closed
    CHECK_EQ(mode, 0700u);
    CHECK_EQ(owner_of("/var/conf/mail/1000/new1", &mode), 1000);   // the file is alice's, private
    CHECK_EQ(mode, 0600u);
    // The password opens for her, and is bound to her: the file moved into another user's
    // directory opens nothing.
    mail_account_t a;
    mail_ref_t r = ref_of(1000, "new1");
    char pw[MAIL_PASSWORD_MAX + 1];
    CHECK(mail_store_load(&r, &a) == NULL && a.owner == 1000);
    CHECK(mailkey_open(&a, pw, sizeof(pw)) == NULL && !strcmp(pw, "secret pw"));
    a.owner = 1001;
    CHECK(mailkey_open(&a, pw, sizeof(pw)) != NULL);
    memset(pw, 0, sizeof(pw));
    memset(&a, 0, sizeof(a));
    stub_done();
    // Root's own: under uid 0.
    stub_reset();
    mkdirs(CARD_CONF_TMP);
    W.console = true;
    stub_answers(9, add_answers);
    CHECK(MAIL("mail", "add", "new1"));
    CHECK(has(0, "new1") && !has(1000, "new1"));
    CHECK_EQ(owner_of("/var/conf/mail/0/new1", &mode), 0);
    CHECK_EQ(mode, 0600u);
    stub_done();
}

TEST(what_a_sync_writes_is_the_owners_whoever_ran_it) {
    world(false);
    three_messages();
    W.ssh_root = true;
    CHECK(MAIL("mail", "sync", "alice/" ACCOUNT));              // root, for alice
    CHECK(stub_said("INBOX: 3 new"));
    CHECK_EQ(W.failed, 0u);
    CHECK_EQ(files_in(MAILDIR "/cur"), 3u);
    CHECK_EQ(all_owned_by(MAILDIR "/cur", 1000), 3);
    CHECK(all_owned_by(STATEDIR, 1000) > 0);
    CHECK_EQ(owner_of(MAIL_TOP, NULL), 1000);                   // her own directory, made for her
    stub_done();
    // And alice's own sync, then her listing, the same.
    world(false);
    three_messages();
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK_EQ(all_owned_by(MAILDIR "/cur", 1000), 3);
    CHECK(MAIL("mail", "list", ACCOUNT));
    CHECK(stub_said("Third of three"));
    stub_done();
}

// A session left after `user del` or `config reset` (its uid has no credential record): every
// mail command is refused, saying so, never run as "nobody" or another user (permissions.md §8).
TEST(a_user_with_no_credential_record_is_refused) {
    world(false);
    three_messages();
    W.user = 1002;
    const char *cmds[][3] = {{"sync", ACCOUNT, NULL}, {"list", ACCOUNT, NULL},
                             {"sent", ACCOUNT, "append"}, {"remove", ACCOUNT, NULL},
                             {"check", ACCOUNT, NULL}, {"drafts", ACCOUNT, NULL}};
    for (unsigned i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        W.out_len = 0;
        W.out[0] = '\0';
        if (cmds[i][2])
            CHECK(MAIL("mail", cmds[i][0], cmds[i][1], cmds[i][2]));
        else
            CHECK(MAIL("mail", cmds[i][0], cmds[i][1]));
        if (!stub_said("no credential record for this user: the board needs a restart")) {
            printf("mail %s: said \"%s\"\n", cmds[i][0], W.out);
            CHECK(0);
        }
    }
    CHECK_EQ(files_in(MAILDIR "/cur"), 0u);
    W.out_len = 0;
    W.out[0] = '\0';
    CHECK(MAIL("mail", "add", "new1"));
    CHECK(stub_said("no credential record for this user"));
    CHECK_EQ(W.asked, 0u);
    CHECK(!has(1002, "new1"));
    mail_account_t a;
    CHECK(load_t1(&a) == NULL && !a.sent_append);        // alice's t1, untouched
    memset(&a, 0, sizeof(a));
    CHECK(has(OWNER_UID, ACCOUNT));
    stub_done();
}

TEST(a_user_has_only_their_own_accounts) {
    world(false);
    three_messages();
    // alice cannot name bob's, nor her own with the form only root types.
    CHECK(MAIL("mail", "sync", "bob/" ACCOUNT));
    CHECK(stub_said("named by its name alone"));
    CHECK_EQ(W.failed, 1u);
    CHECK(MAIL("mail", "sync", ALICES));
    CHECK(stub_said("named by its name alone"));
    stub_done();
    // bob has none called t1: alice's isn't his.
    world(false);
    three_messages();
    W.user = 1001;
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK(stub_said("no such account"));
    CHECK_EQ(files_in(MAILDIR "/cur"), 0u);
    CHECK(!has(1001, ACCOUNT));
    stub_done();
    // Both may have a `t1` of their own: bob's sync touches only /var/mail/1001.
    world(false);
    three_messages();
    mail_account_t a;
    CHECK(load_t1(&a) == NULL);
    a.owner = 1001;
    CHECK(mailkey_seal(&a, "secret pw", 9) == NULL);
    CHECK(mail_store_add(&a) == NULL);
    memset(&a, 0, sizeof(a));
    W.user = 1001;
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/mail/1001"), FS_OK);       // the mount makes it, hers
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/var/mail/1001", 1001, 1001), FS_OK);
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK(stub_said("INBOX: 3 new"));
    CHECK_EQ(files_in("/var/mail/1001/" ACCOUNT "/cur"), 3u);
    CHECK_EQ(all_owned_by("/var/mail/1001/" ACCOUNT "/cur", 1001), 3);
    CHECK_EQ(files_in(MAILDIR "/cur"), 0u);
    stub_done();
}

TEST(root_names_any_account_and_sees_them_all) {
    world(false);
    mail_account_t a;
    CHECK(load_t1(&a) == NULL);
    a.owner = 1001;                                             // bob's t1, and root's own t2
    CHECK(mailkey_seal(&a, "secret pw", 9) == NULL);
    CHECK(mail_store_add(&a) == NULL);
    a.owner = 0;
    snprintf(a.name, sizeof(a.name), "t2");
    CHECK(mailkey_seal(&a, "secret pw", 9) == NULL);
    CHECK(mail_store_add(&a) == NULL);
    memset(&a, 0, sizeof(a));
    // alice lists hers alone.
    CHECK(MAIL("mail", "accounts"));
    CHECK(stub_said(ACCOUNT));
    CHECK(!stub_said("bob/") && !stub_said("t2") && !stub_said("alice/"));
    stub_done();
    // Root lists everyone's, each as it is typed again.
    world(false);
    CHECK(load_t1(&a) == NULL);
    a.owner = 1001;
    CHECK(mailkey_seal(&a, "secret pw", 9) == NULL);
    CHECK(mail_store_add(&a) == NULL);
    a.owner = 0;
    snprintf(a.name, sizeof(a.name), "t2");
    CHECK(mailkey_seal(&a, "secret pw", 9) == NULL);
    CHECK(mail_store_add(&a) == NULL);
    memset(&a, 0, sizeof(a));
    W.ssh_root = true;
    CHECK(MAIL("mail", "accounts"));
    CHECK(stub_said("alice/" ACCOUNT));
    CHECK(stub_said("bob/" ACCOUNT));
    CHECK(stub_said("t2"));
    CHECK(!stub_said("root/t2"));
    // Root names alice's `mail check` by the name it shows.
    CHECK(MAIL("mail", "check", "alice/" ACCOUNT));
    CHECK_EQ(W.imap_opens, 1u);
    CHECK_EQ(W.failed, 0u);
    // A user who isn't, a name that isn't one, and one by uid for a user who is gone.
    CHECK(MAIL("mail", "check", "carol/" ACCOUNT));
    CHECK(stub_said("no such user"));
    CHECK(MAIL("mail", "check", "alice/../x"));
    CHECK(stub_said("an account name is"));
    CHECK(MAIL("mail", "check", "1000/" ACCOUNT));
    CHECK_EQ(W.imap_opens, 2u);
    stub_done();
}

// A scheduled mail command is its entry's user's (permissions.md §8.1, §9): cron's runner has
// that user, so it syncs their accounts, can't name another user's (or root's) and can't give
// one away. Root's runner is root's, which names any.
TEST(a_scheduled_mail_command_is_its_users) {
    world(false);
    three_messages();
    W.cron_runner = true;                           // alice's entry
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK_EQ(W.failed, 0u);
    CHECK_EQ(W.imap_opens, 1u);
    CHECK(files_in(MAILDIR "/cur") > 0u);           // her account's, under her own directory
    W.out_len = 0;
    W.out[0] = '\0';
    CHECK(MAIL("mail", "sync", "bob/" ACCOUNT));
    CHECK(stub_said("named by its name alone"));
    CHECK(MAIL("mail", "sync", "root/" ACCOUNT));
    CHECK(stub_said("named by its name alone"));
    CHECK(MAIL("mail", "sync", "0/" ACCOUNT));
    CHECK(stub_said("named by its name alone"));
    CHECK_EQ(W.imap_opens, 1u);                     // none of them reached a server
    W.out_len = 0;
    W.out[0] = '\0';
    CHECK(MAIL("mail", "owner", "alice/" ACCOUNT, "bob"));
    CHECK(stub_said("mail owner: needs root"));
    CHECK(has(1000, ACCOUNT) && !has(1001, ACCOUNT));
    stub_done();

    // Bob's entry finds none of alice's accounts: his own are what he has (none here).
    world(false);
    three_messages();
    W.cron_runner = true;
    W.user = 1001;
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK(!stub_said("syncing"));
    CHECK_EQ(W.imap_opens, 0u);
    CHECK(MAIL("mail", "sync", "alice/" ACCOUNT));
    CHECK(stub_said("named by its name alone"));
    CHECK_EQ(W.imap_opens, 0u);
    stub_done();

    // Root's entry runs as root, who names any account by <user>/<name>.
    world(false);
    three_messages();
    W.cron_runner = true;
    W.ssh_root = true;
    CHECK(MAIL("mail", "sync", "alice/" ACCOUNT));
    CHECK_EQ(W.failed, 0u);
    CHECK_EQ(W.imap_opens, 1u);
    stub_done();
}

// A card in the shape from before mail was per user, in either form: every `mail` command is
// refused, saying root removes it and adds the accounts again.
TEST(a_store_in_the_old_shape_is_refused_in_both_forms) {
    world(false);
    write_file(CARD_MAIL_ACCOUNTS "/work", "v=2\nhost=imap.example.com\n");   // an account's file at the top
    CHECK(MAIL("mail", "accounts"));
    CHECK(stub_said("from before mail was per user"));
    CHECK(stub_said("adds the accounts again"));
    CHECK_EQ(W.failed, 1u);
    W.out_len = 0;
    W.out[0] = '\0';
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK(stub_said("from before mail was per user"));
    CHECK_EQ(files_in(MAILDIR "/cur"), 0u);
    W.ssh_root = true;                                  // root's too: nothing is moved or read
    CHECK(MAIL("mail", "accounts"));
    CHECK(stub_said("from before mail was per user"));
    CHECK(has(OWNER_UID, ACCOUNT));                     // and nothing is touched
    stub_done();
    // The other: mail's state in the one directory of old.
    world(false);
    mkdirs(CARD_MAIL_OLD_STATE "/work");
    write_file(CARD_MAIL_OLD_STATE "/work/INBOX.state", "x");
    CHECK(MAIL("mail", "accounts"));
    CHECK(stub_said("from before mail was per user"));
    CHECK(stub_said("/var/mail/_state"));
    stub_done();
    // An empty /var/mail/_state is not old shape (the mount removes it).
    world(false);
    mkdirs(CARD_MAIL_OLD_STATE);
    CHECK(MAIL("mail", "accounts"));
    CHECK(!stub_said("from before mail was per user"));
    CHECK(stub_said(ACCOUNT));
    stub_done();
}

// --- the mail of an SOS from before #1230 ------------------------------------------------------

// Everything under `dir`, by name and by byte: how many entries, and a sum over each one's path,
// kind, owner, mode, time and bytes that doesn't depend on the order they are listed in.
typedef struct {
    unsigned n;
    uint64_t sum;
} tree_t;

static uint64_t fnv(uint64_t h, const void *data, size_t n) {
    for (size_t i = 0; i < n; i++)
        h = (h ^ ((const uint8_t *)data)[i]) * 1099511628211ull;
    return h;
}

static void tree_of(const char *dir, tree_t *t) {
    static uint8_t body[65536];
    fs_dir_t d;
    fs_stat_t fi;
    if (fs_opendir(&d, &FS_SYSTEM, dir) != FS_OK)
        return;
    while (fs_readdir(&d, &fi) == FS_OK && fi.name[0]) {
        char p[512];
        snprintf(p, sizeof(p), "%s/%s", dir, fi.name);
        uint64_t h = fnv(1469598103934665603ull, p, strlen(p));
        h = fnv(h, &fi.kind, sizeof(fi.kind));
        h = fnv(h, &fi.uid, sizeof(fi.uid));
        h = fnv(h, &fi.mode, sizeof(fi.mode));
        if (fi.kind == FS_KIND_DIR) {
            tree_of(p, t);
        } else {
            size_t n = 0;
            CHECK_EQ(fs_mem_get(p, body, sizeof(body), &n), FS_OK);
            h = fnv(h, &fi.mtime.sec, sizeof(fi.mtime.sec));
            h = fnv(h, body, n);
        }
        t->n++;
        t->sum += h;
    }
    fs_closedir(&d);
}

// What `rm -r` does, as the firmware.
static void remove_tree(const char *path) {
    fs_dir_t d;
    fs_stat_t fi;
    char p[512];
    for (;;) {                                      // the first entry until none is left
        if (fs_opendir(&d, &FS_SYSTEM, path) != FS_OK)
            break;
        fs_err_t err = fs_readdir(&d, &fi);
        fs_closedir(&d);
        if (err != FS_OK || !fi.name[0])
            break;
        snprintf(p, sizeof(p), "%s/%s", path, fi.name);
        if (fi.kind == FS_KIND_DIR)
            remove_tree(p);
        else
            CHECK_EQ(fs_remove(&FS_SYSTEM, p), FS_OK);
    }
    CHECK_EQ(fs_remove(&FS_SYSTEM, path), FS_OK);
}

// The message files of `dir` named as before #1230 (";2," for ":2,"). How many.
static unsigned name_as_before(const char *dir) {
    fs_dir_t d;
    fs_stat_t fi;
    char names[8][MAIL_FILE_NAME_MAX + 1];
    unsigned n = 0;
    if (fs_opendir(&d, &FS_SYSTEM, dir) != FS_OK)
        return 0;
    while (n < 8 && fs_readdir(&d, &fi) == FS_OK && fi.name[0])
        if (strstr(fi.name, ":2,") && strlen(fi.name) < sizeof(names[0]))
            strcpy(names[n++], fi.name);
    fs_closedir(&d);
    for (unsigned i = 0; i < n; i++) {
        char from[640], to[640];                    // room for any name (the Fortify build asks)
        snprintf(from, sizeof(from), "%s/%s", dir, names[i]);
        snprintf(to, sizeof(to), "%s/%s", dir, names[i]);
        *strstr(to + strlen(dir), ":2,") = ';';
        CHECK_EQ(fs_rename(&FS_SYSTEM, from, to, 0), FS_OK);
    }
    return n;
}

// The state file at `path` in the form before #1230: the old magic, and in each record the byte
// that held the flags of the file's name.
static void state_as_before(const char *path) {
    static uint8_t raw[MAIL_STATE_FILE_MAX];
    size_t got = 0;
    CHECK_EQ(fs_mem_get(path, raw, sizeof(raw), &got), FS_OK);
    CHECK(got >= MAIL_STATE_HEADER && raw[6] == '2');
    raw[6] = '1';
    for (size_t at = MAIL_STATE_HEADER; at + MAIL_STATE_RECORD <= got; at += MAIL_STATE_RECORD)
        raw[at + 14] = raw[at + 8] & 0x1f;
    CHECK_EQ(fs_mem_put(path, raw, got), FS_OK);
    own_mine(path);
}

// Whether the last command was refused as an older SOS's mail, with the words that say what to
// remove (or, `other_words` given, with those), and reached no server.
static const char *other_words;
static bool refused_as_old(const char *what) {
    bool ok = (other_words ? stub_said(other_words) && !stub_said("rm -r")
                           : stub_said("its mail was stored by an older SOS and is not read") &&
                             stub_said("rm -r " MAILDIR " " STATEDIR ", then mail sync")) &&
              W.imap_opens == 0 && W.smtp_opens == 0 && W.asked == 0 && W.failed >= 1;
    if (!ok) {
        printf("  %s: failed %u, imap %u, smtp %u, asked %u\n", what, W.failed, W.imap_opens,
               W.smtp_opens, W.asked);
        show_output();
    }
    W.out_len = W.err_len = 0;
    W.out[0] = W.err[0] = '\0';
    W.failed = 0;
    return ok;
}

// Every command that names the account, typed by its owner, run by cron for her and typed by
// root, is refused as another version's mail. Afterwards every file of the user's mail is what it
// was, by name and by byte, nothing is left in staging, the account is still hers, and neither
// server was connected to: so no STORE, EXPUNGE, APPEND, MOVE or COPY.
static void every_command_is_refused_and_nothing_changes(void) {
    tree_t before = {0}, after = {0};
    tree_of(MAIL_TOP, &before);
    CHECK(before.n > 5);
    W.imap.log_len = 0;
    W.imap.log[0] = '\0';
    W.imap_opens = W.smtp_opens = 0;
    W.imap.appends = W.smtp.messages = 0;
    W.asked = 0;
    W.out_len = W.err_len = 0;
    W.out[0] = W.err[0] = '\0';
    W.failed = 0;
    static const char *const typed[][6] = {
        {"mail", "sync", ACCOUNT},
        {"mail", "sync", ACCOUNT, "Sent"},
        {"mail", "sync", ACCOUNT, "Fresh"},         // a folder with no state of its own
        {"mail", "list", ACCOUNT},
        {"mail", "list", ACCOUNT, "Sent"},
        {"mail", "read", ACCOUNT, "1"},
        {"mail", "read", "-r", ACCOUNT, "1"},
        {"mail", "save", ACCOUNT, "1", "1"},
        {"mail", "flag", ACCOUNT, "1", "seen"},
        {"mail", "delete", ACCOUNT, "1"},
        {"mail", "move", ACCOUNT, "1", "Sent"},
        {"mail", "reply", ACCOUNT, "1"},
        {"mail", "reply", "-a", ACCOUNT, "1"},
        {"mail", "compose", ACCOUNT},
        {"mail", "drafts", ACCOUNT},
        {"mail", "send", ACCOUNT, "d1"},
        {"mail", "check", ACCOUNT},
        {"mail", "folders", ACCOUNT},
        {"mail", "sent", ACCOUNT, "server"},
        {"mail", "remove", ACCOUNT},
        {"mail", "add", ACCOUNT},
    };
    for (size_t i = 0; i < sizeof(typed) / sizeof(typed[0]); i++) {
        int argc = 0;
        while (argc < 6 && typed[i][argc])
            argc++;
        CHECK(stub_mail(100000, argc, typed[i]));
        CHECK(refused_as_old(typed[i][1]));
    }
    W.cron_runner = true;                           // her scheduled sync
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK(refused_as_old("cron's sync"));
    W.cron_runner = false;
    W.ssh_root = true;                              // root's, for her
    CHECK(MAIL("mail", "sync", ALICES));
    CHECK(refused_as_old("root's sync"));
    CHECK(MAIL("mail", "owner", ALICES, "bob"));
    CHECK(refused_as_old("owner"));
    W.ssh_root = false;
    CHECK(MAIL("mail", "accounts"));                // names no account: lists them as ever
    CHECK(stub_said(ACCOUNT) && !stub_said("older SOS") && !stub_said("another version"));
    CHECK_EQ(W.failed, 0u);

    tree_of(MAIL_TOP, &after);
    CHECK_EQ(after.n, before.n);
    CHECK(after.sum == before.sum);
    CHECK_EQ(staged_files(), 0u);
    CHECK(has(OWNER_UID, ACCOUNT) && !has(1001, ACCOUNT));
    CHECK_EQ(W.imap_opens, 0u);
    CHECK_EQ(W.smtp_opens, 0u);
    CHECK_EQ(W.imap.log_len, 0u);                   // not one command, so none that changes
    CHECK_EQ(W.imap.appends, 0u);
    CHECK_EQ(W.smtp.messages, 0u);
    W.out_len = W.err_len = 0;
    W.out[0] = W.err[0] = '\0';
    W.failed = 0;
}

// An account whose mail an SOS from before #1230 stored (message files named ";2,", the state in
// its old form), with a flag change and a delete waiting to be sent. Nothing converts it: every
// command that names the account is refused with the words that say what to remove, whoever types
// it and cron's runner too. Afterwards every file of the user's mail is what it was, by name and
// by byte, and neither server was connected to: so no STORE, EXPUNGE, APPEND, MOVE or COPY. The
// same when the INBOX's state is gone (another folder's says it) and when the whole state
// directory is (the INBOX's files say it). Once the two directories are removed by hand, a sync
// fetches the mail again.
TEST(the_mail_of_an_older_sos_is_refused_and_left_alone) {
    world(true);                                    // a sent message's copy would be APPENDed
    three_messages();
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK(MAIL("mail", "flag", ACCOUNT, "1", "flagged"));
    CHECK(MAIL("mail", "delete", ACCOUNT, "3"));
    CHECK_EQ(W.failed, 0u);
    write_file(DRAFTS "/d1", draft);
    CHECK_EQ(name_as_before(MAILDIR "/cur"), 2u);   // the deleted one's file is gone
    CHECK_EQ(name_as_before(MAILDIR "/.Sent/cur"), 3u);
    state_as_before(STATEDIR "/INBOX.state");
    state_as_before(STATEDIR "/.Sent.state");
    other_words = NULL;
    every_command_is_refused_and_nothing_changes();

    // An account whose INBOX has no state (never synced, or its state lost): another folder's
    // state says it.
    CHECK_EQ(fs_remove(&FS_SYSTEM, STATEDIR "/INBOX.state"), FS_OK);
    every_command_is_refused_and_nothing_changes();

    // The state directory removed and the Maildir left: the files are still an older SOS's. A
    // sync would fetch every message again beside them. With someone's own file listed before
    // them, too.
    remove_tree(STATEDIR);
    every_command_is_refused_and_nothing_changes();
    CHECK(!exists_file(STATEDIR));
    write_file(MAILDIR "/cur/0notes.txt", "mine");
    every_command_is_refused_and_nothing_changes();
    CHECK(!exists_file(STATEDIR));
    CHECK_EQ(files_in(MAILDIR "/cur"), 3u);

    // What the words say to do, done by hand: the two directories go, and a sync fetches the
    // mail again. The draft, in its own directory, is still there.
    remove_tree(MAILDIR);                           // (the state directory went above)
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK(stub_said("INBOX: 3 new") && stub_said("Sent: 3 new"));
    CHECK_EQ(W.failed, 0u);
    CHECK_EQ(name_as_before(MAILDIR "/cur"), 3u);   // three files named ":2,"
    CHECK_EQ(files_in(DRAFTS), 1u);
    stub_done();
}

// A state that begins "SOSMST" and is neither this form nor the one before is another version
// of SOS's (a later one's, most likely). It is not a broken state, which a sync starts again:
// every command is refused, with words that name nothing to remove, and nothing changes. The
// change it had waiting is still in it.
TEST(the_mail_of_another_version_is_refused_and_left_alone) {
    world(true);
    three_messages();
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK(MAIL("mail", "flag", ACCOUNT, "1", "flagged"));
    CHECK_EQ(W.failed, 0u);
    write_file(DRAFTS "/d1", draft);
    static const char *const states[] = {STATEDIR "/INBOX.state", STATEDIR "/.Sent.state"};
    for (int i = 0; i < 2; i++) {
        static uint8_t raw[MAIL_STATE_FILE_MAX];
        size_t got = 0;
        CHECK_EQ(fs_mem_get(states[i], raw, sizeof(raw), &got), FS_OK);
        raw[6] = '3';                               // "SOSMST3\n"
        CHECK_EQ(fs_mem_put(states[i], raw, got), FS_OK);
        own_mine(states[i]);
    }
    other_words = "its mail was stored by another version of SOS and is not read by this one "
                  "(man mail)";
    every_command_is_refused_and_nothing_changes();
    CHECK_EQ(fs_remove(&FS_SYSTEM, STATEDIR "/INBOX.state"), FS_OK);    // Sent's says it too
    every_command_is_refused_and_nothing_changes();
    other_words = NULL;
    stub_done();
}

// A store that is this form's in its INBOX and an older SOS's in another folder (put together by
// hand): the account's commands run, and that folder alone is refused, by its state or, with
// its state gone, by its files. Nothing of it changes: no state is made for it, no directory, and
// no message of it is fetched again.
TEST(a_folder_of_an_older_sos_in_a_store_of_this_form_is_refused_alone) {
    world(true);
    three_messages();
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK_EQ(W.failed, 0u);
    CHECK_EQ(name_as_before(MAILDIR "/.Sent/cur"), 3u);
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 0)
            state_as_before(STATEDIR "/.Sent.state");
        else
            CHECK_EQ(fs_remove(&FS_SYSTEM, STATEDIR "/.Sent.state"), FS_OK);
        write_file(MAILDIR "/.Sent/tmp/batch.part", "half");    // a sync would remove it
        tree_t before = {0}, after = {0};
        tree_of(MAILDIR "/.Sent", &before);
        W.imap.log_len = 0;
        W.imap.log[0] = '\0';
        W.out_len = W.err_len = 0;
        W.out[0] = W.err[0] = '\0';
        W.failed = 0;
        CHECK(MAIL("mail", "sync", ACCOUNT));
        CHECK(stub_said("Sent: the folder was stored by an older SOS and is not read: remove the "
                        "account's mail and state directories (man mail), then mail sync"));
        CHECK(stub_said("INBOX: "));                // the INBOX is synced as ever
        CHECK(W.failed >= 1);
        unsigned opened = 0;                        // the folders the server was asked to open
        for (const char *at = W.imap.log; (at = strstr(at, "EXAMINE")) != NULL; at++)
            opened++;
        for (const char *at = W.imap.log; (at = strstr(at, "SELECT")) != NULL; at++)
            opened++;
        CHECK_EQ(opened, 1u);                       // the INBOX, and not Sent
        if (pass == 0) {                            // its list says the same, not "sync it again"
            W.out_len = W.err_len = 0;
            W.out[0] = W.err[0] = '\0';
            CHECK(MAIL("mail", "list", ACCOUNT, "Sent"));
            CHECK(stub_said("mail list: the folder was stored by an older SOS and is not read"));
            CHECK(!stub_said("sync it again"));
        }
        tree_of(MAILDIR "/.Sent", &after);
        CHECK(after.n == before.n && after.sum == before.sum);
        CHECK_EQ(files_in(MAILDIR "/.Sent/cur"), 3u);
        CHECK(pass == 0 || !exists_file(STATEDIR "/.Sent.state"));
    }
    stub_done();
}

// This form's files with no state directory (it was removed, or the first sync was cut before
// its first save), and someone's own file among them: not an older SOS's mail. The sync goes on,
// fetches nothing twice, and stamps the state directory it makes with whose mailbox it is, as
// `mail add` does: a later `mail add` of the name for another mailbox then drops these states.
TEST(mail_of_this_form_without_its_state_is_synced_and_stamped) {
    world(false);
    three_messages();
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK_EQ(W.failed, 0u);
    remove_tree(STATEDIR);
    write_file(MAILDIR "/cur/0notes.txt", "mine");
    write_file(MAILDIR "/cur/1700000000.M1P1.host;2,S", "another program's");
    W.out_len = W.err_len = 0;
    W.out[0] = W.err[0] = '\0';
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK_EQ(W.failed, 0u);
    CHECK(!stub_said("older SOS") && !stub_said("3 new"));
    CHECK_EQ(files_in(MAILDIR "/cur"), 5u);
    CHECK(exists_file(STATEDIR "/INBOX.state"));
    char own[160];
    size_t got = 0;
    CHECK_EQ(fs_mem_get(STATEDIR "/owner", own, sizeof(own) - 1, &got), FS_OK);
    own[got] = '\0';
    CHECK(!strcmp(own, "imap.example.com\nme@example.com\n"));
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_SYSTEM, STATEDIR "/owner", &st), FS_OK);
    CHECK_EQ(st.uid, OWNER_UID);
    int64_t stamped = st.mtime.sec;
    CHECK_EQ(fs_set_times(&FS_SYSTEM, STATEDIR "/owner", fs_time_s(1000000000)), FS_OK);
    CHECK(MAIL("mail", "sync", ACCOUNT));           // there already: not written again
    CHECK_EQ(fs_stat(&FS_SYSTEM, STATEDIR "/owner", &st), FS_OK);
    CHECK(st.mtime.sec == 1000000000 && stamped != 1000000000);
    CHECK_EQ(W.failed, 0u);
    stub_done();
}

// --- mail owner --------------------------------------------------------------------------------

static void synced_for_alice(void) {
    world(false);
    three_messages();
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK_EQ(files_in(MAILDIR "/cur"), 3u);
    write_file(DRAFTS "/hello", draft);
    mkdirs(OUTDIR);
    write_file(OUTDIR "/one", "x");
    mkdirs(MAIL_TOP "/" CARD_MAIL_SAVED_NAME "/" ACCOUNT);
    write_file(MAIL_TOP "/" CARD_MAIL_SAVED_NAME "/" ACCOUNT "/f.txt", "saved");
    W.out_len = 0;                                      // the card stays in: the next command is root's
    W.out[0] = '\0';
    W.failed = 0;
}

TEST(mail_owner_gives_an_account_and_its_mail_to_another_user) {
    synced_for_alice();
    W.ssh_root = true;
    CHECK(MAIL("mail", "owner", "alice/" ACCOUNT, "bob"));
    CHECK_EQ(W.failed, 0u);
    CHECK(stub_said("account 'alice/" ACCOUNT "' is now 'bob/" ACCOUNT "'"));
    CHECK(!mail_lock_take() == false);                  // the session is free again
    mail_lock_release();
    // The account is bob's, and alice has none.
    CHECK(has(1001, ACCOUNT) && !has(1000, ACCOUNT));
    unsigned mode = 0;
    CHECK_EQ(owner_of("/var/conf/mail/1001/" ACCOUNT, &mode), 1001);
    CHECK_EQ(mode, 0600u);
    CHECK_EQ(owner_of("/var/conf/mail/1001", &mode), 0);
    CHECK_EQ(mode, 0700u);
    CHECK_EQ(owner_of("/var/conf/mail/1000/" ACCOUNT, NULL), -1);
    CHECK_EQ(owner_of("/var/conf/mail/1001/" ACCOUNT ".from", NULL), -1);   // the mark is gone
    // The five trees are in bob's directory, every inode his, and gone from alice's.
    static const char *const trees[] = {"", "_state/", "_drafts/", "_out/", "_saved/"};
    for (size_t i = 0; i < 5; i++) {
        char old[96], now[96];
        snprintf(old, sizeof(old), "/var/mail/1000/%s%s", trees[i], ACCOUNT);
        snprintf(now, sizeof(now), "/var/mail/1001/%s%s", trees[i], ACCOUNT);
        CHECK_EQ(owner_of(old, NULL), -1);
        CHECK_EQ(owner_of(now, NULL), 1001);
    }
    CHECK_EQ(all_owned_by("/var/mail/1001/" ACCOUNT "/cur", 1001), 3);
    CHECK(all_owned_by("/var/mail/1001/_state/" ACCOUNT, 1001) > 0);
    CHECK_EQ(all_owned_by("/var/mail/1001/_drafts/" ACCOUNT, 1001), 1);
    CHECK_EQ(all_owned_by("/var/mail/1001/_out/" ACCOUNT, 1001), 1);
    CHECK_EQ(all_owned_by("/var/mail/1001/_saved/" ACCOUNT, 1001), 1);
    CHECK_EQ(owner_of("/var/mail/1001", &mode), 1001);          // the parents are bob's, private
    CHECK_EQ(mode & 07777u, 0700u);
    CHECK_EQ(owner_of("/var/mail/1001/_state", NULL), 1001);
    // The password was sealed for bob without being asked: his sync opens it, and finds nothing new.
    W.ssh_root = false;
    W.user = 1001;
    W.out_len = 0;
    W.out[0] = '\0';
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK_EQ(W.failed, 0u);
    CHECK(stub_said("INBOX: 0 new"));
    CHECK_EQ(W.imap_opens, 2u);                         // alice's first sync, and this
    CHECK(MAIL("mail", "list", ACCOUNT));
    CHECK(stub_said("Third of three"));
    stub_done();
}

TEST(mail_owner_is_roots_and_refuses_what_it_cannot_do) {
    synced_for_alice();
    CHECK(MAIL("mail", "owner", ACCOUNT, "bob"));               // alice
    CHECK(stub_said("mail owner: needs root"));
    CHECK(has(1000, ACCOUNT));
    stub_done();
    synced_for_alice();
    W.ssh_root = true;
    CHECK(MAIL("mail", "owner", "alice/" ACCOUNT, "carol"));
    CHECK(stub_said("no such user"));
    CHECK(MAIL("mail", "owner", "alice/" ACCOUNT, "alice"));
    CHECK(stub_said("that user's already"));
    CHECK(MAIL("mail", "owner", "alice/nothing", "bob"));
    CHECK(stub_said("no such account"));
    CHECK(MAIL("mail", "owner", "alice/../x", "bob"));
    CHECK(has(1000, ACCOUNT));
    CHECK_EQ(files_in(MAILDIR "/cur"), 3u);
    // The destination has one of that name: refused, nothing moved or changed.
    mail_account_t a;
    CHECK(load_t1(&a) == NULL);
    a.owner = 1001;
    CHECK(mailkey_seal(&a, "secret pw", 9) == NULL);
    CHECK(mail_store_add(&a) == NULL);
    memset(&a, 0, sizeof(a));
    W.out_len = 0;
    W.out[0] = '\0';
    CHECK(MAIL("mail", "owner", "alice/" ACCOUNT, "bob"));
    CHECK(stub_said("that user has an account of that name"));
    CHECK(has(1000, ACCOUNT) && has(1001, ACCOUNT));
    CHECK_EQ(files_in(MAILDIR "/cur"), 3u);
    CHECK_EQ(owner_of("/var/mail/1001", NULL), -1);
    CHECK(mail_lock_take());                            // and the session was let go
    mail_lock_release();
    stub_done();
    // The destination keeps mail under that name (mail remove leaves it): refused.
    synced_for_alice();
    W.ssh_root = true;
    mkdirs("/var/mail/1001/" ACCOUNT "/cur");
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/var/mail/1001", 1001, 1001), FS_OK);
    CHECK(MAIL("mail", "owner", "alice/" ACCOUNT, "bob"));
    CHECK(stub_said("keeps mail under that name already"));
    CHECK(has(1000, ACCOUNT) && !has(1001, ACCOUNT));
    CHECK_EQ(files_in(MAILDIR "/cur"), 3u);
    stub_done();
    // The one mail session busy in another shell: refused.
    synced_for_alice();
    W.ssh_root = true;
    CHECK(mail_lock_take());
    CHECK(MAIL("mail", "owner", "alice/" ACCOUNT, "bob"));
    CHECK(stub_said("busy"));
    CHECK(has(1000, ACCOUNT) && !has(1001, ACCOUNT));
    mail_lock_release();
    stub_done();
}

// A /var/conf/mail that can't be read (a file where the directory goes) is refused, not taken
// for an empty one; one that is not there at all is an empty one.
TEST(an_unreadable_store_is_refused_not_taken_for_empty) {
    stub_reset();
    mkdirs(CARD_CONF_TMP);
    write_file(CARD_MAIL_ACCOUNTS, "x");
    CHECK(MAIL("mail", "accounts"));
    CHECK(stub_said("can't be checked"));
    CHECK_EQ(W.failed, 1u);
    stub_done();
    stub_reset();
    mkdirs(CARD_CONF_TMP);
    write_file(CARD_MAIL_OLD_STATE, "x");                       // /var/mail/_state a file
    CHECK(MAIL("mail", "accounts"));
    CHECK(stub_said("can't be checked") || stub_said("from before mail was per user"));
    CHECK_EQ(W.failed, 1u);
    stub_done();
    stub_reset();
    mkdirs(CARD_CONF_TMP);
    CHECK(MAIL("mail", "accounts"));                            // nothing at all: fine
    CHECK_EQ(W.failed, 0u);
    stub_done();
}

// The walk lists accounts, not the marks of a move in progress or what a write left.
TEST(the_listing_skips_marks_and_leftovers) {
    world(false);
    write_file(ACCTDIR "/" ACCOUNT ".from", "1001\n");
    write_file(ACCTDIR "/" ACCOUNT ".new", "x");
    W.ssh_root = true;
    CHECK(MAIL("mail", "accounts"));
    CHECK(stub_said("alice/" ACCOUNT));
    CHECK(!stub_said("not an account name"));
    CHECK(!stub_said(".from") && !stub_said(".new"));
    CHECK_EQ(W.failed, 0u);
    stub_done();
}

// The new owner's /var/mail/<uid> must be theirs and a directory: anything else is refused before
// anything is written; theirs at another mode is put right to 0700.
TEST(mail_owner_checks_the_new_owners_directory) {
    unsigned mode = 0;
    synced_for_alice();                                         // a directory root's: refused
    W.ssh_root = true;
    mkdirs("/var/mail/1001");
    CHECK(MAIL("mail", "owner", "alice/" ACCOUNT, "bob"));
    CHECK(stub_said("isn't a directory of theirs"));
    CHECK(has(1000, ACCOUNT) && !has(1001, ACCOUNT));
    CHECK_EQ(owner_of("/var/conf/mail/1001/" ACCOUNT ".from", NULL), -1);   // nothing written
    CHECK_EQ(files_in(MAILDIR "/cur"), 3u);
    stub_done();
    synced_for_alice();                                         // a file
    W.ssh_root = true;
    write_file("/var/mail/1001", "x");
    CHECK(MAIL("mail", "owner", "alice/" ACCOUNT, "bob"));
    CHECK(stub_said("isn't a directory of theirs"));
    CHECK(has(1000, ACCOUNT) && !has(1001, ACCOUNT));
    stub_done();
    synced_for_alice();                                         // another user's
    W.ssh_root = true;
    mkdirs("/var/mail/1001");
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/var/mail/1001", 1000, 1000), FS_OK);
    CHECK(MAIL("mail", "owner", "alice/" ACCOUNT, "bob"));
    CHECK(stub_said("isn't a directory of theirs"));
    CHECK(has(1000, ACCOUNT) && !has(1001, ACCOUNT));
    stub_done();
    synced_for_alice();                                         // bob's, open: put right
    W.ssh_root = true;
    mkdirs("/var/mail/1001");
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/var/mail/1001", 1001, 1001), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/mail/1001", 0755), FS_OK);
    CHECK(MAIL("mail", "owner", "alice/" ACCOUNT, "bob"));
    CHECK(stub_said("is now 'bob/" ACCOUNT "'"));
    CHECK_EQ(owner_of("/var/mail/1001", &mode), 1001);
    CHECK_EQ(mode & 07777u, 0700u);
    CHECK_EQ(owner_of("/var/mail/1001/_state", &mode), 1001);
    CHECK_EQ(mode & 07777u, 0700u);                             // the parents made are private too
    stub_done();
}

// Stopped part way (Ctrl-C at every pass in turn), and run again: the mark and the half-moved
// files make it go on, and it ends the same as a run that wasn't stopped.
TEST(mail_owner_stopped_goes_on_when_run_again) {
    unsigned stopped_runs = 0;
    for (unsigned stop = 1; stop <= 40; stop++) {
        synced_for_alice();
        W.ssh_root = true;
        bool ended = stub_mail_cancel(stop, 4, (const char *[]){"mail", "owner", "alice/" ACCOUNT, "bob"});
        (void)ended;
        bool stopped = stub_said("stopped: run it again");
        if (stopped) {
            // Half done: the new file and its mark are there, and the old file still is.
            CHECK(has(1001, ACCOUNT) && has(1000, ACCOUNT));
            CHECK_EQ(owner_of("/var/conf/mail/1001/" ACCOUNT ".from", NULL), 0);
            CHECK(mail_lock_take());
            mail_lock_release();
            W.out_len = 0;
            W.out[0] = '\0';
            CHECK(MAIL("mail", "accounts"));                    // the mark is no account
            CHECK(!stub_said("not an account name"));
            W.out_len = 0;
            W.out[0] = '\0';
            CHECK(MAIL("mail", "owner", "alice/" ACCOUNT, "bob"));
            CHECK(stub_said("is now 'bob/" ACCOUNT "'"));
            CHECK_EQ(W.failed, 1u);                         // the stopped run's, no more
        }
        CHECK(has(1001, ACCOUNT) && !has(1000, ACCOUNT));
        CHECK_EQ(all_owned_by("/var/mail/1001/" ACCOUNT "/cur", 1001), 3);
        CHECK_EQ(owner_of("/var/mail/1000/" ACCOUNT, NULL), -1);
        CHECK_EQ(owner_of("/var/conf/mail/1001/" ACCOUNT ".from", NULL), -1);
        stub_done();
        if (!stopped)
            break;
        stopped_runs++;
    }
    CHECK(stopped_runs >= 1);
}

// A power cut late in the move: one tree is renamed already, the rest are alice's still, the
// mark and the new file are there. Run again, the move ends with every tree bob's.
TEST(mail_owner_after_a_cut_between_the_renames) {
    synced_for_alice();
    W.ssh_root = true;
    CHECK(stub_mail_cancel(1, 4, (const char *[]){"mail", "owner", "alice/" ACCOUNT, "bob"}) || true);
    CHECK(stub_said("stopped: run it again"));
    CHECK(has(1001, ACCOUNT) && has(1000, ACCOUNT));
    // What a cut after the first tree's rename leaves: the Maildir moved (and given), the top
    // directory made for bob, the other four trees alice's.
    CHECK_EQ(mail_make_dirs(&FS_SYSTEM, "/var/mail/1001"), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/var/mail/1001", 1001, 1001), FS_OK);
    CHECK_EQ(fs_rename(&FS_SYSTEM, MAILDIR, "/var/mail/1001/" ACCOUNT, 0), FS_OK);
    W.out_len = 0;
    W.out[0] = '\0';
    CHECK(MAIL("mail", "owner", "alice/" ACCOUNT, "bob"));
    CHECK(stub_said("is now 'bob/" ACCOUNT "'"));
    CHECK(has(1001, ACCOUNT) && !has(1000, ACCOUNT));
    CHECK_EQ(all_owned_by("/var/mail/1001/" ACCOUNT "/cur", 1001), 3);
    CHECK(all_owned_by("/var/mail/1001/_state/" ACCOUNT, 1001) > 0);
    CHECK_EQ(all_owned_by("/var/mail/1001/_drafts/" ACCOUNT, 1001), 1);
    CHECK_EQ(owner_of("/var/mail/1000/_drafts/" ACCOUNT, NULL), -1);
    CHECK_EQ(owner_of("/var/conf/mail/1001/" ACCOUNT ".from", NULL), -1);
    stub_done();
}

// Ctrl-C at the password: nothing saved, nothing connected, and mail add can start again.
TEST(add_cancelled_at_the_password) {
    stub_reset();
    mkdirs(CARD_CONF_TMP);
    W.console = true;
    const char *answers[8];
    memcpy(answers, add_answers, sizeof(answers));
    answers[7] = NULL;
    stub_answers(8, answers);
    CHECK(MAIL("mail", "add", "new1"));
    CHECK_EQ(W.imap_opens, 0u);
    CHECK(!has(0, "new1"));
    stub_answers(9, add_answers);
    CHECK(MAIL("mail", "add", "new1"));
    CHECK(has(0, "new1"));
    stub_done();
}

// A login that fails: the account isn't saved.
TEST(add_login_refused) {
    stub_reset();
    mkdirs(CARD_CONF_TMP);
    W.console = true;
    W.imap.lie = FAKE_REFUSE;
    stub_answers(9, add_answers);
    CHECK(MAIL("mail", "add", "new1"));
    CHECK(!has(0, "new1"));
    CHECK_EQ(W.smtp_opens, 0u);
    stub_done();
}

// --- short of memory -----------------------------------------------------------------------------

// The command run again and again with the heap short (heap_alloc_reserved() failing) from job
// step k on, for every k from before it starts to past its end: each run ends, nothing of
// HEAP_MAIL is left held, and at least one run said that memory was short: an admission's words
// (#1373), or "out of memory" past it.
static void short_sweep(void (*setup)(void), int argc, const char *const *argv) {
    setup();
    CHECK(stub_mail(100000, argc, argv));
    unsigned whole = W.steps;
    bool said = false;
    for (unsigned k = 0; k <= whole + 1; k++) {
        setup();
        W.out_len = 0;
        W.out[0] = '\0';
        if (k == 0)
            W.heap_free = HEAP_RESERVE;
        else
            W.short_at_step = k;
        bool ended = stub_mail(100000, argc, argv);
        CHECK(ended);
        CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
        if (!ended || heap_tag_used(HEAP_MAIL)) {
            printf("%s, short from step %u of %u:\n", argv[1], k, whole);
            show_output();
        }
        said |= stub_said("out of memory") || stub_said("not enough free memory");
    }
    CHECK(said);
    stub_done();
}

static void synced(void) {
    world(false);
    three_messages();
    CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
}

static void unsynced(void) {
    world(false);
    three_messages();
}

static void adding(void) {
    stub_reset();
    mkdirs(CARD_CONF_TMP);
    W.console = true;
    stub_answers(9, add_answers);
}

static void drafted(void) {
    world(false);
    write_file(DRAFTS "/hello", draft);
    static const char *const yes[] = {"yes"};
    stub_answers(1, yes);
}

// A reply's draft, with its mark, to send: its \Answered is set after sending (answered()).
static void replied(void) {
    synced();
    write_file(DRAFTS "/re", "To: ana@example.com\nIn-Reply-To: <m1@example.com>\n"
                             "Subject: Re: First\n\nyes\n");
    mail_reply_mark_t m = {.folder = "", .uid = 11, .uidvalidity = W.imap.uidvalidity,
                           .message_id = "<m1@example.com>"};
    char text[MAIL_REPLY_MARK_MAX + 1];
    size_t n = mail_reply_mark_format(&m, text, sizeof(text));
    CHECK(n > 0);
    text[n] = '\0';
    write_file(DRAFTS "/re.re", text);
    static const char *const yes[] = {"yes"};
    stub_answers(1, yes);
}

TEST(send_short_of_memory) {
    short_sweep(drafted, 4, (const char *const[]){"mail", "send", ACCOUNT, "hello"});
}

TEST(send_reply_short_of_memory) {
    short_sweep(replied, 4, (const char *const[]){"mail", "send", ACCOUNT, "re"});
}

TEST(compose_short_of_memory) {
    short_sweep(unsynced, 3, (const char *const[]){"mail", "compose", ACCOUNT});
}

TEST(drafts_short_of_memory) {
    short_sweep(drafted, 3, (const char *const[]){"mail", "drafts", ACCOUNT});
}

// The same for a command done within its first call: short from heap_free()'s n-th call, for
// n = 1, 2, ... until a run goes through without being short.
static void call_sweep(void (*setup)(void), int argc, const char *const *argv) {
    unsigned shorts = 0;
    for (unsigned n = 1; n < 40; n++) {
        setup();
        W.out_len = 0;
        W.out[0] = '\0';
        W.short_from_call = n;
        bool ended = stub_mail(100000, argc, argv);
        CHECK(ended);
        CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
        // An admission's refusal (mail move's, before its LIST table) is a short run too.
        if (!stub_said("out of memory") && !stub_said("not enough free memory"))
            break;                          // every allocation had its room
        shorts++;
    }
    CHECK(shorts >= 2);                     // more than the first allocation was tried short
    stub_done();
}

static void synced_console(void) {
    synced();
    W.ssh_root = true;                      // mail sent is root's, over SSH too
}

TEST(sent_short_of_memory) {               // mail_store_set_sent(): the account rewritten
    call_sweep(synced_console, 4, (const char *const[]){"mail", "sent", ALICES, "append"});
}

TEST(move_short_of_memory) {               // mail_targets_add(), then staged_write()
    call_sweep(synced, 5, (const char *const[]){"mail", "move", ACCOUNT, "1", "Sent"});
}

TEST(sync_short_of_memory) {
    short_sweep(unsynced, 3, (const char *const[]){"mail", "sync", ACCOUNT});
}

TEST(reply_short_of_memory) {
    short_sweep(synced, 4, (const char *const[]){"mail", "reply", ACCOUNT, "1"});
}

TEST(add_short_of_memory) {
    short_sweep(adding, 3, (const char *const[]){"mail", "add", "new1"});
}

// --- the admission's figure is enough (#915) ----------------------------------------------------

// The smallest budget (W.budget, 1 KB steps) at which `mail sync` is admitted.
static size_t sync_edge(void) {
    size_t lo = 32 * 1024, hi = 512 * 1024;     // refused at lo, admitted at hi
    while (hi - lo > 1024) {
        size_t mid = (lo + hi) / 2 / 1024 * 1024;
        unsynced();
        W.budget = mid;
        CHECK(MAIL("mail", "sync", ACCOUNT));
        if (W.imap_opens == 0)
            lo = mid;
        else
            hi = mid;
    }
    return hi;
}

// Admitted at its edge: it runs through. Before #915 the Trash and targets' block was
// taken after login with the reserve, which the IMAP connection's heap left no room for: "out of
// memory" after LIST.
TEST(sync_admitted_runs_through) {
    size_t edge = sync_edge();
    unsynced();
    W.budget = edge;
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK(!stub_said("out of memory"));
    CHECK(stub_said("INBOX: 3 new"));
    CHECK_EQ(W.failed, 0u);
    unsynced();
    W.budget = edge - 1024;                 // under its need: refused before it starts, as ever
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK(stub_said("not enough free memory for a sync ("));
    CHECK_EQ(W.imap_opens, 0u);
    stub_done();
}

static void lock_is_free(void) {
    CHECK(mail_lock_take());
    mail_lock_release();
}

// A heap with enough free in all and no piece large enough (#1369): refused before anything is
// taken, with the piece's figures, on a board whose blocks are SRAM's.
TEST(sync_refused_on_a_heap_in_pieces) {
    unsynced();
    SRAM_EDGE_BEGIN;
    W.heap_free = 400 * 1024;
    W.largest = 20 * 1024;
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK(stub_said("not enough free memory for a sync ("));
    CHECK(stub_said(" KB needed in one piece, 20 KB the largest free; "));
    CHECK_EQ(W.failed, 1u);
    CHECK_EQ(W.imap_opens, 0u);
    CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
    lock_is_free();
    W.largest = 0;                          // the same heap in one piece
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK(stub_said("INBOX: 3 new"));
    SRAM_EDGE_END;
    stub_done();
}

// The folders' block is taken after LIST, once its table is given back (#1374): the two are never
// held together, and when the memory went meanwhile, in all or in one piece, the sync ends there
// with figures, having opened no folder and written nothing.
TEST(sync_takes_its_block_after_list) {
    unsynced();
    SRAM_EDGE_BEGIN;
    CHECK(!MAIL_STEPS(0, "mail", "sync", ACCOUNT));
    size_t first = heap_tag_used(HEAP_MAIL), most = first;
    while (!stub_continue(1))
        if (heap_tag_used(HEAP_MAIL) > most)
            most = heap_tag_used(HEAP_MAIL);
    CHECK(stub_said("INBOX: 3 new"));
    CHECK(first > 48 * 1024 && first < 72 * 1024);      // the login, the table, the work state
    CHECK(most < first + 8 * 1024);
    for (int piece = 0; piece < 2; piece++) {
        unsynced();
        W.out_len = 0;
        W.out[0] = '\0';
        CHECK(!MAIL_STEPS(0, "mail", "sync", ACCOUNT));
        if (piece)
            W.largest = 20 * 1024;
        else
            W.heap_free = 40 * 1024;
        CHECK(stub_continue(100000));
        CHECK(stub_said("mail sync: " ACCOUNT ": not enough free memory for a sync ("));
        CHECK(stub_said(piece ? " KB needed in one piece, 20 KB the largest free; "
                              : " KB needed, 40 KB free; "));
        CHECK_EQ(W.failed, 1u);
        CHECK(strstr(W.imap.log, "LIST") != NULL);
        CHECK(strstr(W.imap.log, "EXAMINE") == NULL);
        CHECK_EQ(files_in(STATEDIR), 2u);           // what LIST said, the stamp, no folder's state
        CHECK(exists_file(STATEDIR "/server-folders") && exists_file(STATEDIR "/owner"));
        CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
        lock_is_free();
    }
    SRAM_EDGE_END;
    stub_done();
}

// --- every command's admission (#1373) ----------------------------------------------------------

static size_t memory_left;

static void memory_goes(void) {
    W.budget = memory_left;
}

static void emptied(void) {                 // the output so far, forgotten
    W.out_len = W.err_len = 0;
    W.out[0] = W.err[0] = '\0';
}

static void synced_reading(void) {
    synced();
    emptied();
}

static const struct admitted {
    void (*setup)(void);
    int argc;
    const char *argv[6];
    const char *what;                       // the refusal's words
    const char *then;                       // or a later refusal's, still before it connects
} admitted[] = {
    {unsynced, 3, {"mail", "check", ACCOUNT}, "for the login", NULL},
    {adding, 3, {"mail", "add", "new1"}, "for the login", NULL},
    {unsynced, 3, {"mail", "folders", ACCOUNT}, "for the folder list", NULL},
    {synced_reading, 5, {"mail", "move", ACCOUNT, "1", "Sent"}, "for a move",
     "mail move: not enough free memory for the folder's state ("},
    {synced_reading, 4, {"mail", "read", ACCOUNT, "1"}, "to read this message", NULL},
    {synced_reading, 4, {"mail", "reply", ACCOUNT, "1"}, "to reply", NULL},
    {drafted, 4, {"mail", "send", ACCOUNT, "hello"}, "to send", NULL},
    {unsynced, 3, {"mail", "compose", ACCOUNT}, "to read the account", NULL},
    {drafted, 3, {"mail", "drafts", ACCOUNT}, "to list the drafts", NULL},
    {synced_console, 4, {"mail", "sent", ALICES, "append"}, "to read the account", NULL},
};
#define ADMITTED (sizeof(admitted) / sizeof(admitted[0]))

// Refused with what it needs and what is free, never a bare "out of memory", before it connects,
// opens the editor or the pager or asks anything; nothing is held and the lock is free. The same
// for a heap with room in all and no piece for its largest block.
TEST(every_command_says_what_it_needs) {
    SRAM_EDGE_BEGIN;
    for (unsigned i = 0; i < ADMITTED; i++) {
        const struct admitted *c = &admitted[i];
        for (int piece = 0; piece < 2; piece++) {
            if (piece && !strcmp(c->what, "to read the account"))
                continue;                   // under 2 KB: not asked for in one piece
            c->setup();
            emptied();
            unsigned imap = W.imap_opens, failed = W.failed, drafts = files_in(DRAFTS);
            if (piece) {
                W.heap_free = 400 * 1024;
                W.largest = 2 * 1024;
            } else {
                W.heap_free = 60 * 1024;
            }
            CHECK(stub_mail(100000, c->argc, c->argv));
            char want[96];
            snprintf(want, sizeof(want), "not enough free memory %s (", c->what);
            bool ok = stub_said(want) && !stub_said("out of memory") &&
                      stub_said(piece ? " KB needed in one piece, 2 KB the largest free; "
                                      : " KB needed, 60 KB free; ");
            CHECK(ok);
            if (!ok) {
                printf("mail %s, piece %d\n", c->argv[1], piece);
                show_output();
            }
            CHECK_EQ(W.failed, failed + 1);
            CHECK_EQ(W.imap_opens, imap);
            CHECK_EQ(W.smtp_opens, 0u);
            CHECK_EQ(W.views, 0u);
            CHECK_EQ(W.asked, 0u);          // mail add: before its eight questions
            CHECK_EQ(files_in(DRAFTS), drafts);
            CHECK_EQ(files_in(OUTDIR), 0u);
            CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
            lock_is_free();
        }
    }
    SRAM_EDGE_END;
    stub_done();
}

// `mail drafts` counts its own block, not only the account read before it.
TEST(drafts_count_their_block) {
    SRAM_EDGE_BEGIN;
    drafted();
    W.heap_free = HEAP_RESERVE + 4 * 1024;
    CHECK(MAIL("mail", "drafts", ACCOUNT));
    CHECK(stub_said("mail drafts: not enough free memory to list the drafts ("));
    CHECK_EQ(W.failed, 1u);
    SRAM_EDGE_END;
    stub_done();
}

// `mail add` asks again once the password is in: the memory may have gone during the questions.
TEST(add_says_the_memory_went_during_its_questions) {
    adding();
    memory_left = 40 * 1024;
    W.before_answer = memory_goes;
    CHECK(MAIL("mail", "add", "new1"));
    CHECK_EQ(W.asked, 9u);
    CHECK(stub_said("mail add: not enough free memory for the login ("));
    CHECK_EQ(W.imap_opens, 0u);
    CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
    lock_is_free();
    W.before_answer = NULL;
    stub_done();
}

// The sync's second admission leaves room for another connection that started opening since the
// first (#914), as the first does.
TEST(sync_block_leaves_room_for_a_connection_opening) {
    SRAM_EDGE_BEGIN;
    for (unsigned opening = 0; opening < 2; opening++) {
        unsynced();
        emptied();
        CHECK(!MAIL_STEPS(0, "mail", "sync", ACCOUNT));
        W.heap_free = 90 * 1024;            // the block and the 32 KB kept; not 64 KB more
        heap_reserve_opening(opening);
        CHECK(stub_continue(100000));
        heap_reserve_opening(0);
        CHECK(stub_said("INBOX: 3 new") == !opening);
        CHECK(stub_said("not enough free memory for a sync (") == (opening == 1));
        CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
        lock_is_free();
        stub_done();
    }
    SRAM_EDGE_END;
}

// The admission's figure is enough: at the smallest budget that admits a command, it runs through.
TEST(every_admitted_command_runs_through) {
    SRAM_EDGE_BEGIN;
    for (unsigned i = 0; i < ADMITTED; i++) {
        const struct admitted *c = &admitted[i];
        char refused[96];                   // the admission's words, not the pager's
        snprintf(refused, sizeof(refused), "not enough free memory %s (", c->what);
        size_t lo = 32 * 1024, hi = 512 * 1024;
        while (hi - lo > 1024) {
            size_t mid = (lo + hi) / 2 / 1024 * 1024;
            c->setup();
            emptied();
            W.budget = mid;
            unsigned opens = W.imap_opens;
            CHECK(stub_mail(100000, c->argc, c->argv));
            if (stub_said(refused) || (c->then && stub_said(c->then) && W.imap_opens == opens))
                lo = mid;
            else
                hi = mid;
        }
        c->setup();
        emptied();
        unsigned failed = W.failed;
        W.budget = hi;
        CHECK(stub_mail(100000, c->argc, c->argv));
        bool ok = !stub_said("memory") && W.failed == failed;
        CHECK(ok);
        if (!ok) {
            printf("mail %s, admitted at %zu KB\n", c->argv[1], hi / 1024);
            show_output();
        }
    }
    SRAM_EDGE_END;
    stub_done();
}

static uint32_t fill_state(bool trash);

// A move in a full folder, whose state takes more than the connection leaves (#1509): at every
// amount of memory it is refused before it connects, with figures and nothing written, or it runs
// through.
TEST(move_in_a_full_folder_is_refused_first_or_runs) {
    SRAM_EDGE_BEGIN;
    unsigned refused = 0, moved = 0;
    for (size_t kb = 72; kb <= 240; kb += 2) {
        synced();
        fill_state(false);
        emptied();
        unsigned opens = W.imap_opens, failed = W.failed;
        W.budget = kb * 1024;
        CHECK(MAIL("mail", "move", ACCOUNT, "1", "Sent"));
        W.budget = 0;
        bool ran = stub_said("mail: message 1 moved here"), ok;
        if (ran)
            ok = W.failed == failed && !stub_said("memory") && exists_file(STATEDIR "/folders");
        else
            ok = W.failed == failed + 1 && W.imap_opens == opens && stub_said(" KB needed") &&
                 !exists_file(STATEDIR "/folders");
        CHECK(ok);
        if (!ok) {
            printf("at %zu KB\n", kb);
            show_output();
        }
        ran ? moved++ : refused++;
        CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
        lock_is_free();
    }
    CHECK(refused > 0 && moved > 0);
    SRAM_EDGE_END;
    stub_done();
}

// A move whose message went while the server was asked adds no folder to the targets file.
TEST(a_refused_move_adds_no_target) {
    synced();
    const char *const argv[] = {"mail", "move", ACCOUNT, "1", "Sent"};
    stub_begin(false, 5, argv);
    mail_change_t c = {.who = &FS_SYSTEM, .maildir = MAILDIR,
                       .state_file = STATEDIR "/INBOX.state"};
    CHECK(mail_change_delete(&c, 13) == NULL);
    CHECK(stub_continue(100000));
    CHECK(stub_said("mail move: no such message here"));
    CHECK(!exists_file(STATEDIR "/folders"));
    lock_is_free();
    stub_done();
}

#define KEPT_DIR STATEDIR "/answered"

// The smallest budget (1 KB steps) at which a reply's send is admitted.
static size_t send_edge(void) {
    size_t lo = 32 * 1024, hi = 512 * 1024;     // refused at lo, admitted at hi
    while (hi - lo > 1024) {
        size_t mid = (lo + hi) / 2 / 1024 * 1024;
        replied();
        W.budget = mid;
        CHECK(MAIL("mail", "send", ACCOUNT, "re"));
        if (W.smtp_opens == 0)
            lo = mid;
        else
            hi = mid;
    }
    return hi;
}

// The sync after, with memory to spare: whether it sent \Answered for UID 11.
static bool answered_pushed(void) {
    W.budget = 0;
    heap_reserve_opening(0);
    W.opening_after_open = false;
    CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
    return strstr(W.imap.log, "UID STORE 11 +FLAGS (\\Answered)") != NULL;
}

// A reply sent at its admission's edge: its original is marked. Before #915 the mark was applied
// with the SMTP connection still open, short of the reserve, and then deleted: \Answered lost.
TEST(reply_marked_at_the_send_edge) {
    size_t edge = send_edge();
    replied();
    W.budget = edge;
    CHECK(MAIL("mail", "send", ACCOUNT, "re"));
    CHECK(stub_said("mail send: sent to 1 recipient"));
    CHECK(!stub_said("isn't marked so"));
    CHECK_EQ(files_in(KEPT_DIR), 0u);
    CHECK(answered_pushed());
    stub_done();
}

// Short again when the mark's turn comes (another connection opening): the mark is kept, out of
// the drafts (a new draft of the same name leaves it), and the next sync applies it (D6).
TEST(reply_mark_kept_when_short) {
    size_t edge = send_edge();
    replied();
    W.budget = edge;
    W.opening_after_open = true;
    CHECK(MAIL("mail", "send", ACCOUNT, "re"));
    CHECK(stub_said("mail send: sent to 1 recipient"));
    CHECK(stub_said("isn't marked so yet: "));
    CHECK(stub_said("(the next mail sync marks it)"));
    CHECK_EQ(files_in(KEPT_DIR), 1u);
    fs_stat_t fi;
    CHECK(fs_stat(&FS_SYSTEM, DRAFTS "/re.re", &fi) != FS_OK);
    (void)fs_remove(&FS_SYSTEM, DRAFTS "/re");
    CHECK(MAIL("mail", "compose", ACCOUNT, "re"));  // the name again: removes a stale <draft>.re
    CHECK_EQ(files_in(KEPT_DIR), 1u);
    W.out_len = 0;
    W.out[0] = '\0';
    CHECK(answered_pushed());
    CHECK(stub_said("replies sent earlier: 1 marked \\Answered"));
    CHECK_EQ(files_in(KEPT_DIR), 0u);
    stub_done();
}

// A final reason (here the folder never synced on this card): the mark goes, said, nothing kept.
TEST(reply_mark_dropped_when_final) {
    replied();
    CHECK_EQ(fs_remove(&FS_SYSTEM, STATEDIR "/INBOX.state"), FS_OK);
    CHECK(MAIL("mail", "send", ACCOUNT, "re"));
    CHECK(stub_said("isn't marked so: the folder hasn't been synced"));
    CHECK_EQ(files_in(KEPT_DIR), 0u);
    fs_stat_t fi;
    CHECK(fs_stat(&FS_SYSTEM, DRAFTS "/re.re", &fi) != FS_OK);
    stub_done();
}

// A kept mark whose folder was reset since (another UIDVALIDITY): dropped by the sync, logged.
TEST(kept_mark_dropped_after_a_reset) {
    replied();
    mkdirs(KEPT_DIR);
    mail_reply_mark_t m = {.folder = "", .uid = 12, .uidvalidity = 77,
                           .message_id = "<m12@example.com>"};
    char text[MAIL_REPLY_MARK_MAX + 1];
    size_t n = mail_reply_mark_format(&m, text, sizeof(text));
    CHECK(n > 0);
    text[n] = '\0';
    write_file(KEPT_DIR "/0000004d-12-811c9dc5.re", text);
    CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
    CHECK(stub_said("replies sent earlier: 0 marked \\Answered, 1 no longer can be"));
    CHECK(strstr(W.log, "was dropped: the folder was reset since") != NULL);
    CHECK(strstr(W.imap.log, "+FLAGS (\\Answered)") == NULL);
    CHECK_EQ(files_in(KEPT_DIR), 0u);
    stub_done();
}

static void kept_mark(const char *name, const char *folder, uint32_t uid, uint32_t uidvalidity) {
    mkdirs(KEPT_DIR);
    mail_reply_mark_t m = {.uid = uid, .uidvalidity = uidvalidity,
                           .message_id = "<m1@example.com>"};
    snprintf(m.folder, sizeof(m.folder), "%s", folder);
    char text[MAIL_REPLY_MARK_MAX + 1], path[128];
    size_t n = mail_reply_mark_format(&m, text, sizeof(text));
    CHECK(n > 0);
    text[n] = '\0';
    snprintf(path, sizeof(path), "%s/%s", KEPT_DIR, name);
    write_file(path, text);
}

// A mark left by a draft no longer there (a reset between the send and its \Answered): the
// next draft of that name removes it, and the log says so (#915 review).
TEST(compose_logs_an_orphan_mark) {
    replied();
    CHECK_EQ(fs_remove(&FS_SYSTEM, DRAFTS "/re"), FS_OK);
    CHECK(MAIL("mail", "compose", ACCOUNT, "re"));
    fs_stat_t fi;
    CHECK(fs_stat(&FS_SYSTEM, DRAFTS "/re.re", &fi) != FS_OK);
    CHECK(strstr(W.log, "a reply mark left by a draft no longer there was removed") != NULL);
    stub_done();
}

// INBOX's state filled up to MAIL_STATE_MAX records (their messages have no files), and marked as
// the Trash with `trash`. Its UIDVALIDITY.
static uint32_t fill_state(bool trash) {
    const char *sp = STATEDIR "/INBOX.state";
    static uint8_t buf[MAIL_STATE_FILE_MAX];
    static mail_rec_t recs[MAIL_STATE_MAX];
    size_t got = 0;
    CHECK_EQ(fs_mem_get(sp, buf, sizeof(buf), &got), FS_OK);
    if (got > sizeof(buf))
        got = sizeof(buf);
    mail_fstate_t st = {.cap = MAIL_STATE_MAX, .r = recs};
    CHECK(mail_fstate_parse(buf, got, &st) == NULL);
    for (uint32_t uid = 1000; st.n < MAIL_STATE_MAX; uid++) {
        mail_rec_t r = {.uid = uid, .size = 10, .state = MAIL_REC_STORED};
        mail_fstate_add(&st, &r);
    }
    CHECK_EQ(st.n, (unsigned)MAIL_STATE_MAX);
    if (st.uidnext < 1000 + MAIL_STATE_MAX)
        st.uidnext = 1000 + MAIL_STATE_MAX;
    st.trash = trash;
    size_t n = mail_fstate_write(&st, buf, sizeof(buf));
    CHECK(n > 0);
    CHECK_EQ(fs_mem_put(sp, buf, n), FS_OK);
    own_mine(sp);
    return st.uidvalidity;
}

// A kept mark on a folder of MAIL_STATE_MAX records, at the sync's admission edge: applied. It
// runs before the sync's own blocks are taken, so loading that state has their room (#915
// review: after them, a folder over ~800 records kept its mark for ever).
TEST(kept_mark_on_a_full_folder_at_the_edge) {
    size_t edge = sync_edge();
    synced();
    uint32_t uidvalidity = fill_state(false);
    kept_mark("0000004d-11-811c9dc5.re", "", 11, uidvalidity);
    W.out_len = 0;
    W.out[0] = '\0';
    W.budget = edge;
    CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
    CHECK(stub_said("replies sent earlier: 1 marked \\Answered\n"));
    CHECK_EQ(files_in(KEPT_DIR), 0u);
    stub_done();
}

// SRAM for one copy of a full folder's state over the reserve, and not for two.
static void room_for_one_state(void) {
    W.out_len = 0;
    W.out[0] = '\0';
    W.budget = HEAP_RESERVE + 100 * 1024;       // a copy is some 68 KB
    for (unsigned t = 0; t < HEAP_TAGS; t++)
        W.budget += heap_tag_used_in((heap_tag_t)t, HEAP_POOL_SRAM);
}

// `mail read`, `flag`, `delete` and `move` hold one copy of the folder's state at a time (#1370):
// each goes through on a full folder with room for one.
TEST(a_change_holds_one_copy_of_the_state) {
    synced();
    uint32_t uidvalidity = fill_state(false);
    SRAM_EDGE_BEGIN;
    room_for_one_state();
    CHECK(MAIL("mail", "flag", ACCOUNT, "3", "flagged"));
    CHECK(stub_said("mail: message 3 flagged; sent at the next sync"));
    CHECK(MAIL("mail", "delete", ACCOUNT, "2"));
    CHECK(stub_said("mail: message 2 deleted here"));
    CHECK(mail_move_local(&W.sh, ACCOUNT, NULL, 1000, uidvalidity, "Sent"));
    CHECK_EQ(W.failed, 0u);
    if (W.failed)
        show_output();
    fill_state(true);                           // in Trash: after the question
    room_for_one_state();
    static const char *const yes[] = {"y"};
    stub_answers(1, yes);
    CHECK(MAIL("mail", "delete", ACCOUNT, "1"));
    CHECK(stub_said("mail: deleted here; deleted for good on the server"));
    CHECK_EQ(W.failed, 0u);
    SRAM_EDGE_END;
    stub_done();
    synced();
    uidvalidity = fill_state(false);
    SRAM_EDGE_BEGIN;
    room_for_one_state();
    char oldest[8];                             // UID 11, the one with a file: not seen yet
    snprintf(oldest, sizeof(oldest), "%u", (unsigned)MAIL_STATE_MAX);
    CHECK(MAIL("mail", "read", ACCOUNT, oldest));
    CHECK(!stub_said("not marked seen"));
    char seen[MAIL_SYNC_PATH_MAX];
    CHECK(mail_maildir_path(MAILDIR, 11, uidvalidity, IMAP_FLAG_SEEN, seen, sizeof(seen)));
    CHECK(exists_file(seen));                   // marked: renamed
    CHECK_EQ(W.views, 1u);
    CHECK_EQ(W.failed, 0u);
    SRAM_EDGE_END;
    stub_done();
}

// A folder's state the card won't give: the lookup says the card's reason (#1371), and doesn't
// call the state invalid.
TEST(a_state_that_cannot_be_read_says_the_cards_reason) {
    synced();
    fs_mem_fail(FS_MEM_READ, 2, FS_NOMEM);      // the first read is the look for an older SOS's mail
    CHECK(MAIL("mail", "list", ACCOUNT));
    CHECK(stub_said("mail list: the folder's state can't be read: "
                    "not enough memory for the file system\n"));
    fs_mem_fail(FS_MEM_OPEN, 2, FS_NOMEM);
    CHECK(MAIL("mail", "flag", ACCOUNT, "3", "seen"));
    CHECK(stub_said("mail flag: the folder's state can't be read: "
                    "not enough memory for the file system\n"));
    CHECK_EQ(W.failed, 2u);
    // That look, refused by the card, refuses the command: a state that can't be read is not
    // taken for one that isn't an older SOS's.
    fs_mem_fail(FS_MEM_READ, 1, FS_NOMEM);
    CHECK(MAIL("mail", "list", ACCOUNT));
    CHECK(stub_said("mail list: " ACCOUNT ": its mail on the card can't be looked at: "
                    "not enough memory for the file system\n"));
    fs_mem_fail(FS_MEM_OPEN, 1, FS_BUSY);
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK(stub_said("mail sync: " ACCOUNT ": its mail on the card can't be looked at: "));
    CHECK_EQ(W.failed, 4u);
    CHECK_EQ(W.imap_opens, 1u);                 // synced()'s alone
    stub_done();
}

// UID 11's flags as `mail list` shows them: whether it is new.
static bool first_is_new(void) {
    W.out_len = 0;
    W.out[0] = '\0';
    CHECK(MAIL("mail", "list", ACCOUNT));
    return stub_said("   3 N");
}

// `mail read` whose \Seen mark is refused shows the message and says why it isn't marked (#1370),
// before the pager and as no failure; the next read marks it.
TEST(read_says_why_the_seen_mark_was_refused) {
    synced();
    fs_mem_fail(FS_MEM_WRITE, 1, FS_ROFS);      // the change's first save
    CHECK(MAIL("mail", "read", ACCOUNT, "3"));
    CHECK(strstr(W.err, "mail read: not marked seen: the card is read-only after an error: "
                        "sd unmount, then sd mount\n") != NULL);
    CHECK_EQ(W.views, 1u);
    CHECK_EQ(W.failed, 0u);
    CHECK(first_is_new());
    CHECK(MAIL("mail", "read", ACCOUNT, "3"));
    CHECK(!stub_said("not marked seen"));
    CHECK_EQ(W.views, 2u);
    CHECK(!first_is_new());
    stub_done();
    // The rename refused, after the save: the mark stands (the state is the truth), nothing is
    // said, and the message is shown from the file under its old name.
    synced();
    fs_mem_fail(FS_MEM_RENAME, 2, FS_IO);       // the first rename puts the state in place
    CHECK(MAIL("mail", "read", ACCOUNT, "3"));
    fs_mem_fail(FS_MEM_RENAME, 0, FS_OK);
    CHECK(!stub_said("not marked seen"));
    CHECK_EQ(W.views, 1u);
    CHECK_EQ(W.failed, 0u);
    char old_name[MAIL_SYNC_PATH_MAX];
    CHECK(mail_maildir_path(MAILDIR, 11, W.imap.uidvalidity, 0, old_name, sizeof(old_name)));
    CHECK(exists_file(old_name));
    CHECK(!first_is_new());
    CHECK(MAIL("mail", "read", ACCOUNT, "3"));  // and read again from there
    CHECK_EQ(W.views, 2u);
    CHECK_EQ(W.failed, 0u);
    stub_done();
#ifndef SOS_MAIL_PSRAM                          // (a pool takes the state: no reserve to run into)
    synced();
    W.short_from_call = 5;                      // room for the render's admission (two asked) and
                                                // the lookup's two, none for the change
    CHECK(MAIL("mail", "read", ACCOUNT, "3"));
    CHECK(strstr(W.err, "mail read: not marked seen: not enough free memory") != NULL);
    CHECK_EQ(W.views, 1u);
    CHECK_EQ(W.failed, 0u);
    stub_done();
#endif
}

// Marks left in place for a reason that may pass (here their folder's state is open elsewhere:
// FS_BUSY) don't hold back those behind them: the next sync starts past them (#915 review).
TEST(kept_marks_stuck_dont_block_the_rest) {
    synced();
    for (unsigned i = 1; i <= MAIL_ANSWERED_PER_SYNC; i++) {
        char name[32];
        snprintf(name, sizeof(name), "00000001-%u-0000abcd.re", i);
        kept_mark(name, ".Held", i, 1);
    }
    kept_mark("0000004d-11-811c9dc5.re", "", 11, W.imap.uidvalidity);
    fs_file_t held;
    CHECK_EQ(fs_open(&held, &FS_SYSTEM, STATEDIR "/.Held.state",
                     FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
    W.out_len = 0;
    W.out[0] = '\0';
    CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
    // Over ext4 a listing is in hash order (docs/design/ext4.md §15): the good mark is among the
    // first sync's four or the second's, and either way the stuck ones don't hold it back.
    bool first = stub_said("replies sent earlier: 1 marked \\Answered, 4 for a later sync");
    CHECK(first || stub_said("replies sent earlier: 0 marked \\Answered, 5 for a later sync"));
    W.out_len = 0;
    W.out[0] = '\0';
    CHECK(MAIL("mail", "sync", ACCOUNT, "INBOX"));
    CHECK(stub_said(first ? "replies sent earlier: 0 marked \\Answered, 4 for a later sync"
                          : "replies sent earlier: 1 marked \\Answered, 4 for a later sync"));
    CHECK(strstr(W.imap.log, "UID STORE 11 +FLAGS (\\Answered)") != NULL);
    fs_close(&held);
    CHECK_EQ(files_in(KEPT_DIR), (unsigned)MAIL_ANSWERED_PER_SYNC);
    stub_done();
}

#ifdef SOS_MAIL_PSRAM
// --- over a PSRAM pool (test_mail_cmd_psram; psram.md §7 phase 3, #1161) ------------------------
//
// Every case above runs again over a pool (core/psheap.c over a buffer), so the blocks the mail
// commands take as HEAP_BULK land there: LIST's table (folders_t, about 30 KB) and the targets'
// choice in a sync, `mail folders`' table, `mail move`'s block (a table and the names typed) and
// the reply head's strings. The sync's work state (its targets file is read into it) and the
// folder's state (its FILs) stay in SRAM. Then: which blocks those are, a full pool's fallback and
// the sync's admission counting SRAM's part only. The fallback's own rule (the reserve kept) is
// test_heaptag_psram's.

#define POOL (256 * 1024)
static _Alignas(16) uint64_t region[POOL / sizeof(uint64_t)];

static void fresh_pool(void) {
    psheap_reset_for_test();
    CHECK(psheap_init(region, POOL));
}

// Take all the pool will give, under HEAP_HEALTH; give it back with drain().
static void *fill[64];
static void fill_pool(void) {
    for (int i = 0; i < 64 && psheap_largest_free(); i++)
        fill[i] = heap_alloc_in(HEAP_HEALTH, HEAP_BULK, psheap_largest_free());
    CHECK_EQ(psheap_largest_free(), 0);
}

static void drain(void) {
    for (int i = 0; i < 64; i++) {
        heap_release(HEAP_HEALTH, fill[i]);
        fill[i] = NULL;
    }
}

static size_t mail_in(heap_pool_t pool) {
    return heap_tag_used_in(HEAP_MAIL, pool);
}

// A sync takes its first blocks when the command starts, before its first step: LIST's table and
// the targets' choice (about 33 KB) in the pool; its work state, and after LIST the folder's state
// (mail_sync_size()) in the table's place, in the pool too on the Plus 2 W's ext4 build (#1166), in
// SRAM elsewhere. The pool's part is given back once the sync is done, and the sync runs through.
TEST(sync_blocks_land_in_the_pool) {
    fresh_pool();
    unsynced();
    CHECK(!MAIL_STEPS(0, "mail", "sync", ACCOUNT));
    size_t pool = mail_in(HEAP_POOL_PSRAM), sram = mail_in(HEAP_POOL_SRAM);
#if SOS_BOARD_PLUS2
    // Its work state too (#1166). SRAM keeps only the login job, which holds the account's
    // secrets (psram.md §3.3): about 8 KB here.
    CHECK(pool >= 44 * 1024 && pool < 56 * 1024);
    CHECK(sram > 0 && sram < 12 * 1024);
#else
    CHECK(pool >= 32 * 1024 && pool < 40 * 1024);
    CHECK(sram >= 20 * 1024 && sram < 32 * 1024);
#endif
    CHECK_EQ(heap_tag_used(HEAP_MAIL), pool + sram);
    size_t in_pool = 0, in_sram = 0;            // once the folders sync: the most of each
    while (!stub_continue(1)) {
        if (stub_said("INBOX: 3 new") || !strstr(W.imap.log, "EXAMINE"))
            continue;
        in_pool = mail_in(HEAP_POOL_PSRAM);
        in_sram = mail_in(HEAP_POOL_SRAM);
    }
#if SOS_BOARD_PLUS2
    CHECK(in_pool >= mail_sync_size(500) + 12 * 1024 && in_pool < mail_sync_size(500) + 20 * 1024);
    CHECK_EQ(in_sram, sram);
#else
    CHECK_EQ(in_pool, 0);
    CHECK(in_sram >= sram + mail_sync_size(500) && in_sram < sram + mail_sync_size(500) + 1024);
#endif
    CHECK(stub_said("INBOX: 3 new"));
    CHECK_EQ(W.failed, 0u);
    CHECK_EQ(mail_in(HEAP_POOL_PSRAM), 0);
    stub_done();
}

// `mail folders`' table and `mail move`'s block are in the pool while they run.
TEST(folders_and_move_tables_land_in_the_pool) {
    fresh_pool();
    unsynced();
    CHECK(!MAIL_STEPS(0, "mail", "folders", ACCOUNT));
    CHECK(mail_in(HEAP_POOL_PSRAM) >= 29 * 1024);
    CHECK(stub_continue(100000));
    CHECK(stub_said("INBOX"));
    CHECK_EQ(W.failed, 0u);
    synced();
    CHECK(!MAIL_STEPS(0, "mail", "move", ACCOUNT, "1", "Sent"));
    CHECK(mail_in(HEAP_POOL_PSRAM) >= 30 * 1024);
    CHECK(stub_continue(100000));
    CHECK(!stub_said("out of memory"));
    CHECK_EQ(W.failed, 0u);
    CHECK_EQ(mail_in(HEAP_POOL_PSRAM), 0);
    stub_done();
}

// The pool full: a sync's two blocks fall back to SRAM, counted as fallbacks, and it runs through.
// And `mail folders`' admission counts its table as SRAM's then: with 24 KB over the reserve free
// (enough for the account's read, #1106) it is refused, saying what was short, and takes nothing;
// with the pool free again the same heap admits it, the table being the pool's.
TEST(a_full_pool_sends_the_blocks_to_sram) {
    fresh_pool();
    fill_pool();
    unsynced();
    size_t fb = heap_bulk_fallbacks();
    CHECK(!MAIL_STEPS(0, "mail", "sync", ACCOUNT));
    CHECK_EQ(mail_in(HEAP_POOL_PSRAM), 0);
    CHECK(mail_in(HEAP_POOL_SRAM) >= 52 * 1024);
    CHECK(heap_bulk_fallbacks() >= fb + 2);
    CHECK(stub_continue(100000));
    CHECK(stub_said("INBOX: 3 new"));
    CHECK_EQ(W.failed, 0u);
    unsynced();
    W.heap_free = HEAP_RESERVE + 24 * 1024;
    CHECK(MAIL("mail", "folders", ACCOUNT));
    CHECK(stub_said("not enough free memory for the folder list ("));
    CHECK_EQ(W.imap_opens, 0u);
    CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
    drain();
    unsynced();
    W.heap_free = HEAP_RESERVE + 24 * 1024;
    CHECK(MAIL("mail", "folders", ACCOUNT));
    CHECK(stub_said("INBOX"));
    CHECK_EQ(W.imap_opens, 1u);
    CHECK_EQ(W.failed, 0u);
    stub_done();
}

// `mail move`'s admission, as `mail folders`' above: with the pool full its block counts as
// SRAM's, so 24 KB over the reserve free is refused, saying what was short, before any connection
// and with nothing held; with the pool free again the same heap admits it, the block being the
// pool's, and the move is made.
TEST(move_admitted_on_its_sram_part) {
    fresh_pool();
    fill_pool();
    synced();                               // its own sync opens a connection: counted from here
    unsigned opens = W.imap_opens;
    W.heap_free = HEAP_RESERVE + 24 * 1024;
    CHECK(MAIL("mail", "move", ACCOUNT, "1", "Sent"));
    CHECK(stub_said("not enough free memory for a move ("));
    CHECK_EQ(W.imap_opens, opens);
    CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
    drain();
    synced();
    opens = W.imap_opens;
    W.heap_free = HEAP_RESERVE + 24 * 1024;
    CHECK(MAIL("mail", "move", ACCOUNT, "1", "Sent"));
    CHECK(stub_said("moved here"));
    CHECK(!stub_said("not enough free memory"));
    CHECK_EQ(W.imap_opens, opens + 1);
    CHECK_EQ(W.failed, 0u);
    stub_done();
}

// The reply head's strings are a reply's only HEAP_BULK block: with room in the pool they land
// there (no fallback); with the pool full they fall back to SRAM, counted, and the reply still
// writes its draft.
TEST(reply_head_lands_in_the_pool) {
    fresh_pool();
    synced();
    size_t fb = heap_bulk_fallbacks();
    CHECK(MAIL("mail", "reply", ACCOUNT, "1"));
    CHECK(stub_said("draft draft-1"));
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    CHECK_EQ(mail_in(HEAP_POOL_PSRAM), 0);
    fill_pool();
    synced();
    fb = heap_bulk_fallbacks();
    CHECK(MAIL("mail", "reply", ACCOUNT, "1"));
    CHECK(stub_said("draft draft-1"));
#if SOS_BOARD_PLUS2
    CHECK_EQ(heap_bulk_fallbacks(), fb + 5);    // and its file blocks (file_blocks_take_...)
#else
    CHECK_EQ(heap_bulk_fallbacks(), fb + 1);
#endif
    CHECK_EQ(W.failed, 0u);
    drain();
    stub_done();
}

// The admission counts SRAM's part: the smallest budget that admits a sync is lower with the pool
// than with it full (by what the pool holds and SRAM then must), a budget between the two admits
// with the pool and is refused with it full, and one under the pool's edge is refused with the
// pool too.
TEST(sync_admitted_on_its_sram_part) {
    fresh_pool();
    size_t with_pool = sync_edge();
    fill_pool();
    size_t full = sync_edge();
    drain();
    // On the Plus 2 W the work state (13 KB) and LIST's blocks (33 KB on the board, about 37 KB
    // here, their pointers being 8 bytes), larger than the folder's state at this cap that follows
    // them (#1374). Elsewhere the folder's state is SRAM's either way: what LIST's are larger by.
#if SOS_BOARD_PLUS2
    CHECK(with_pool + 44 * 1024 <= full && full <= with_pool + 56 * 1024);
#else
    CHECK(with_pool + 2 * 1024 <= full && full <= with_pool + 10 * 1024);
#endif
    size_t between = (with_pool + full) / 2 / 1024 * 1024;
    unsynced();
    W.budget = between;
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK(stub_said("INBOX: 3 new"));
    CHECK(!stub_said("out of memory"));
    CHECK_EQ(W.failed, 0u);
    fill_pool();
    unsynced();
    W.budget = between;
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK(stub_said("not enough free memory for a sync ("));
    CHECK_EQ(W.imap_opens, 0u);
    drain();
    unsynced();
    W.budget = with_pool - 1024;
    CHECK(MAIL("mail", "sync", ACCOUNT));
    CHECK(stub_said("not enough free memory for a sync ("));
    CHECK_EQ(W.imap_opens, 0u);
    stub_done();
}

// The blocks that hold file handles or are a file's buffer (FS_HEAP_FILES, #1166) by the
// fallbacks they make with the pool full: on the Plus 2 W's ext4 build they ask for the pool, so
// each falls back; on the Pico 2 W's they are SRAM's from the start (a fallback there would keep
// the 64 KB reserve, which these blocks never kept) and make none. With room
// in the pool none falls back. Each command still does its work either way.
static size_t fallbacks_of(bool full, void (*setup)(void), void (*run)(void)) {
    fresh_pool();
    setup();
    if (full)
        fill_pool();
    size_t fb = heap_bulk_fallbacks();
    run();
    size_t n = heap_bulk_fallbacks() - fb;
    if (full)
        drain();
    stub_done();
    return n;
}

static void setup_draft(void) {
    world(false);
    write_file(DRAFTS "/hello", draft);
    const char *no[] = {"no"};
    stub_answers(1, no);
}

static void run_list(void) {
    CHECK(MAIL("mail", "list", ACCOUNT));
    CHECK(stub_said("Third of three"));
    CHECK_EQ(W.failed, 0u);
}

static void run_read(void) {
    CHECK(MAIL("mail", "read", ACCOUNT, "1"));  // a new one: marked
    CHECK_EQ(W.views, 1u);
    CHECK_EQ(W.failed, 0u);
}

static void run_flag(void) {
    CHECK(MAIL("mail", "flag", ACCOUNT, "2", "flagged"));
    CHECK_EQ(W.failed, 0u);
}

static void run_send_build(void) {
    CHECK(MAIL("mail", "send", ACCOUNT, "hello"));
    CHECK_EQ(W.asked, 1u);
    CHECK_EQ(W.smtp_opens, 0u);
}

static void run_reply(void) {
    CHECK(MAIL("mail", "reply", ACCOUNT, "1"));
    CHECK(stub_said("draft draft-1"));
    CHECK_EQ(W.failed, 0u);
}

// With the pool full, each request for it falls back once. On the Plus 2 W: `mail list` loads the
// folder's state (1); `mail read` loads it, marks the message seen (the change loads it too)
// and opens the render and the pager (4); `mail flag` loads it and changes it (2); a send's build
// (1); a reply: its job, the state, the header's fields, the head's strings and the viewer for
// the quote (5). On the Pico 2 W only the pager's window and the head's strings ask
// for the pool (phase 3, #1161).
TEST(file_blocks_take_the_pool_on_the_plus2_only) {
#if SOS_BOARD_PLUS2
    const size_t list = 1, read = 4, flag = 2, build = 1, reply = 5;
#else
    const size_t list = 0, read = 1, flag = 0, build = 0, reply = 1;
#endif
    CHECK_EQ(fallbacks_of(true, synced, run_list), list);
    CHECK_EQ(fallbacks_of(true, synced, run_read), read);
    CHECK_EQ(fallbacks_of(true, synced, run_flag), flag);
    CHECK_EQ(fallbacks_of(true, setup_draft, run_send_build), build);
    CHECK_EQ(fallbacks_of(true, synced, run_reply), reply);
    CHECK_EQ(fallbacks_of(false, synced, run_list), 0);
    CHECK_EQ(fallbacks_of(false, synced, run_read), 0);
    CHECK_EQ(fallbacks_of(false, synced, run_flag), 0);
    CHECK_EQ(fallbacks_of(false, setup_draft, run_send_build), 0);
    CHECK_EQ(fallbacks_of(false, synced, run_reply), 0);
}

#if SOS_BOARD_PLUS2
// On the Plus 2 W a command isn't refused for SRAM its pool blocks don't take (#1373): with 16 KB
// over the reserve, where a Pico 2 W has no room for them, a message is read, a reply is drafted
// and a send is built. Its answer, which needs a connection, is refused.
TEST(pool_blocks_ask_nothing_of_sram) {
    synced();
    emptied();
    W.budget = HEAP_RESERVE + 16 * 1024;
    CHECK(MAIL("mail", "read", ACCOUNT, "1"));
    CHECK_EQ(W.views, 1u);
    CHECK(MAIL("mail", "reply", ACCOUNT, "1"));
    CHECK_EQ(files_in(DRAFTS), 2u);         // the draft and its mark
    CHECK(!stub_said("memory"));
    CHECK_EQ(W.failed, 0u);
    stub_done();
    drafted();
    W.budget = HEAP_RESERVE + 16 * 1024;
    CHECK(MAIL("mail", "send", ACCOUNT, "hello"));
    CHECK_EQ(W.asked, 1u);
    CHECK(stub_said("mail send: not enough free memory to send ("));
    CHECK(stub_said("; not sent\n"));
    CHECK_EQ(files_in(OUTDIR), 0u);
    stub_done();
}
#define PLUS2_CASES FREED(RUN(pool_blocks_ask_nothing_of_sram));
#else
#define PLUS2_CASES
#endif

#define OVER_THE_POOL fresh_pool();
#define POOL_CASES                                                                          \
    FREED(RUN(sync_blocks_land_in_the_pool));                                               \
    FREED(RUN(folders_and_move_tables_land_in_the_pool));                                   \
    FREED(RUN(a_full_pool_sends_the_blocks_to_sram));                                       \
    FREED(RUN(move_admitted_on_its_sram_part));                                             \
    FREED(RUN(reply_head_lands_in_the_pool));                                               \
    FREED(RUN(sync_admitted_on_its_sram_part));                                            \
    FREED(RUN(file_blocks_take_the_pool_on_the_plus2_only));                                \
    PLUS2_CASES
#else
#define OVER_THE_POOL
#define POOL_CASES
#endif

// --- the reader's entries, run under shell_capture_call() (mail-reader.md §4, #967) -------------------
//
// The jobs the reader starts are the commands' own: each is called the way the reader calls it,
// through the capture, and what the command prints is what the capture holds. The host's own job
// (the reader's) is put aside around them, a failure is the capture's, and the mail lock is free
// when they end.

typedef struct {
    const char *account, *folder, *target;
    uint32_t uid, uidvalidity;
    bool all;
} entry_t;

static void in_sync(shell_t *sh, void *arg) {
    const entry_t *e = arg;
    mail_sync_run(sh, e->account, e->folder);
}

static void in_move(shell_t *sh, void *arg) {
    const entry_t *e = arg;
    mail_move_run(sh, e->account, e->folder, e->uid, e->uidvalidity, e->target);
}

static bool host_job(shell_t *sh, void *arg, bool cancel) {     // the reader's own: never stepped
    (void)sh, (void)arg, (void)cancel;
    CHECK(false);
    return false;
}

// The host's job context around a capture: put aside while it runs, back as it was after.
static void host_set(void) {
    W.sh.job.fn = host_job;
    W.sh.job.arg = &W;
    W.sh.job.failed = false;
}

static void host_intact(void) {
    CHECK(W.sh.job.fn == host_job);
    CHECK(W.sh.job.arg == &W);
    CHECK(!W.sh.job.failed);                // a failed captured job isn't the host's
    W.sh.job.fn = NULL;
    W.sh.job.arg = NULL;
}

TEST(entry_sync_runs_under_the_capture) {
    world(false);
    three_messages();
    host_set();
    entry_t e = {.account = ACCOUNT, .folder = "INBOX"};
    char progress[64];
    CHECK(!mail_sync_progress(progress, sizeof(progress)));
    CHECK_EQ(stub_capture(100000, in_sync, &e, 4096), SHELL_CAPTURE_DONE);
    CHECK(!W.cap_failed);
    CHECK(strstr(W.cap_text, "INBOX: 3 new") != NULL);
    CHECK(strstr(W.cap_text, "Sent: ") == NULL);        // the one folder named, not the default two
    CHECK_EQ(W.out_len, 0u);                // nothing reached the terminal
    CHECK_EQ(W.failed, 0u);
    host_intact();
    lock_is_free();
    CHECK(!mail_sync_progress(progress, sizeof(progress)));     // cleared with the job
    CHECK_EQ(files_in(MAILDIR "/cur"), 3u);
    if (!strstr(W.cap_text, "INBOX: 3 new"))
        printf("%s", W.cap_text);
    stub_done();
}

// The sync's progress is readable every pass while it runs, and its Ctrl-C leaves the lock free.
TEST(entry_sync_progress_and_ctrl_c) {
    world(false);
    three_messages();
    W.reads_per_step = 1;                   // many steps
    entry_t e = {.account = ACCOUNT, .folder = "INBOX"};
    char progress[64];
    CHECK_EQ(stub_capture(1, in_sync, &e, 4096), SHELL_CAPTURE_MORE);
    CHECK(mail_sync_progress(progress, sizeof(progress)));
    CHECK(!strncmp(progress, "syncing: ", 9));
    CHECK(!mail_lock_take());               // held until it ends
    bool counted = false;
    shell_capture_t r = SHELL_CAPTURE_MORE;
    for (unsigned i = 0; i < 2000 && r == SHELL_CAPTURE_MORE; i++) {
        r = stub_capture_more(1);
        if (r == SHELL_CAPTURE_MORE && mail_sync_progress(progress, sizeof(progress)) &&
            !strncmp(progress, "syncing: 1 new, ", 16))
            counted = true;                 // the downloads are counted as they come
        if (counted)
            break;
    }
    CHECK(counted);
    CHECK_EQ(stub_capture_cancel(), SHELL_CAPTURE_GONE);
    CHECK(!mail_sync_progress(progress, sizeof(progress)));
    lock_is_free();
    CHECK_EQ(stub_holders, 0);
    // What was downloaded is kept: the next sync finishes the folder.
    CHECK_EQ(stub_capture(100000, in_sync, &e, 4096), SHELL_CAPTURE_DONE);
    CHECK(!W.cap_failed);
    CHECK_EQ(files_in(MAILDIR "/cur"), 3u);
    stub_done();
}

TEST(entry_sync_failures_are_the_captures) {
    world(false);
    three_messages();
    host_set();
    entry_t e = {.account = ACCOUNT, .folder = "Nope"};
    CHECK_EQ(stub_capture(100000, in_sync, &e, 4096), SHELL_CAPTURE_DONE);
    unsigned opens = W.imap_opens;
    CHECK(W.cap_failed);
    CHECK(strstr(W.cap_text, "no such folder that can be synced") != NULL);
    CHECK_EQ(W.failed, 0u);
    host_intact();
    lock_is_free();
    // Another shell's mail command holds the lock: said, nothing started, the lock still theirs.
    CHECK(mail_lock_take());
    e.folder = "INBOX";
    CHECK_EQ(stub_capture(100000, in_sync, &e, 4096), SHELL_CAPTURE_DONE);
    CHECK(W.cap_failed);
    CHECK(strstr(W.cap_text, "busy: a mail command is running in another shell") != NULL);
    CHECK(!mail_lock_take());
    mail_lock_release();
    // Short of memory: the sync's own sentence, before anything is taken.
    W.budget = 100 * 1024;                  // room for small blocks, not for a sync
    CHECK_EQ(stub_capture(100000, in_sync, &e, 4096), SHELL_CAPTURE_DONE);
    CHECK(W.cap_failed);
    CHECK(strstr(W.cap_text, "not enough free memory for a sync (") != NULL);
    W.budget = 0;
    lock_is_free();
    CHECK_EQ(W.imap_opens, opens);          // nothing started after the first
    stub_done();
}

// The reader's move: by UID, to a folder the server lists. The UIDVALIDITY it chose the message
// under goes with it: a folder reset since refuses the move.
TEST(entry_move_by_uid) {
    synced();
    W.out_len = 0;
    host_set();
    entry_t e = {.account = ACCOUNT, .folder = "INBOX", .target = "Sent", .uid = 12,
                 .uidvalidity = W.imap.uidvalidity + 1};
    CHECK_EQ(stub_capture(100000, in_move, &e, 4096), SHELL_CAPTURE_DONE);
    CHECK(W.cap_failed);
    CHECK(strstr(W.cap_text, "the folder was reset since") != NULL);
    host_intact();
    host_set();
    lock_is_free();
    e.uidvalidity = W.imap.uidvalidity;
    CHECK_EQ(stub_capture(100000, in_move, &e, 4096), SHELL_CAPTURE_DONE);
    CHECK(!W.cap_failed);
    CHECK(strstr(W.cap_text, "message moved here") != NULL);    // no number: it never had one
    CHECK_EQ(W.out_len, 0u);
    host_intact();
    lock_is_free();
    CHECK(MAIL("mail", "list", ACCOUNT));
    CHECK(strstr(W.out, "Second of three") == NULL);            // moved away
    CHECK(strstr(W.out, "Third of three") && strstr(W.out, "First of three"));
    // No folder given is INBOX, and a UID that isn't there is refused as the change says.
    e.folder = NULL;
    e.uid = 99;
    CHECK_EQ(stub_capture(100000, in_move, &e, 4096), SHELL_CAPTURE_DONE);
    CHECK(W.cap_failed);
    CHECK(strstr(W.cap_text, "no such message here") != NULL);
    stub_done();
}

// The reader's move in a full folder without the memory for its state: figures, and no connection.
TEST(entry_move_without_memory_is_refused_before_it_connects) {
    SRAM_EDGE_BEGIN;
    synced();
    uint32_t uidvalidity = fill_state(false);
    entry_t e = {.account = ACCOUNT, .folder = "INBOX", .target = "Sent", .uid = 1000,
                 .uidvalidity = uidvalidity};
    unsigned opens = W.imap_opens;
    W.budget = 150 * 1024;                      // the admission passes; the state doesn't fit
    CHECK_EQ(stub_capture(100000, in_move, &e, 4096), SHELL_CAPTURE_DONE);
    CHECK(W.cap_failed);
    CHECK(strstr(W.cap_text, "not enough free memory for the folder's state (") != NULL);
    CHECK_EQ(W.imap_opens, opens);
    CHECK(!exists_file(STATEDIR "/folders"));
    W.budget = 0;
    lock_is_free();
    SRAM_EDGE_END;
    stub_done();
}

// A move stopped at any step, the logout's included: nothing moved and no target added, or ended.
TEST(a_move_stopped_at_any_step_has_moved_nothing) {
    const char *const argv[] = {"mail", "move", ACCOUNT, "1", "Sent"};
    unsigned stopped = 0, in_logout = 0;
    for (unsigned stop = 1; stop < 1000; stop++) {
        synced();
        emptied();
        W.reads_per_step = 1;
        size_t before = strlen(W.imap.log);
        CHECK(stub_mail_cancel(stop, 5, argv));
        W.reads_per_step = 0;
        bool moved = stub_said("mail: message 1 moved here");
        CHECK_EQ(exists_file(STATEDIR "/folders"), moved);
        CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
        lock_is_free();
        CHECK_EQ(stub_said("mail: stopped"), !moved);
        if (moved)
            break;
        stopped++;
        in_logout += strstr(W.imap.log + before, "LOGOUT") != NULL;
    }
    printf("  mail move stopped at %u steps, %u in the logout\n", stopped, in_logout);
    CHECK(in_logout > 0 && stopped > in_logout && stopped < 900);
    stub_done();
}

// `mail move <n>`: the number is the message's UID when the command is typed, not when the server
// has answered LIST: a list that is renumbered meanwhile (a delete here) doesn't move another one.
TEST(move_resolves_its_number_before_the_network) {
    synced();
    const char *const argv[] = {"mail", "move", ACCOUNT, "1", "Sent"};
    stub_begin(false, 5, argv);             // started, nothing stepped: no login yet
    // Message 1 is UID 13. Delete it from another shell's side (the job holds the lock, the
    // change itself doesn't take it): message 1 is now UID 12.
    mail_change_t c = {.who = &FS_SYSTEM, .maildir = MAILDIR,
                       .state_file = STATEDIR "/INBOX.state"};
    CHECK(mail_change_delete(&c, 13) == NULL);
    CHECK(stub_continue(100000));
    // It went for UID 13, which is gone: refused. It did not move 12, which "1" now names.
    CHECK(stub_said("mail move: no such message here"));
    CHECK(!stub_said("moved here"));
    CHECK(W.failed >= 1);
    W.out_len = 0;
    W.out[0] = '\0';
    CHECK(MAIL("mail", "list", ACCOUNT));
    CHECK(strstr(W.out, "Second of three") != NULL);
    CHECK(strstr(W.out, "First of three") != NULL);
    // A number that isn't there is said before the network, as `mail move 9` always said it.
    unsigned opens = W.imap_opens;
    W.out_len = 0;
    W.out[0] = '\0';
    CHECK(MAIL("mail", "move", ACCOUNT, "9", "Sent"));
    CHECK(stub_said("mail move: no message 9"));
    CHECK_EQ(W.imap_opens, opens);
    lock_is_free();
    stub_done();
}

// --- reading by UID ------------------------------------------------------------------------------

typedef struct {
    unsigned calls;
    mime_view_status_t st;
    char out[MIME_VIEW_PATH_MAX];
    bool lock_was_free;
    uint32_t uid;
    bool header_only;
} read_t;

static void rendered(shell_t *sh, mime_view_status_t st, const char *out_path, void *arg) {
    (void)sh;
    read_t *r = arg;
    r->calls++;
    r->st = st;
    snprintf(r->out, sizeof(r->out), "%s", out_path);
    r->lock_was_free = mail_lock_take();    // the render gave it back before `done`
    if (r->lock_was_free)
        mail_lock_release();
}

// What the reader does to read: the lock, the path by UID, the render with `done` only recording.
static void in_read(shell_t *sh, void *arg) {
    read_t *r = arg;
    if (!mail_lock_take()) {
        shell_eprintf(sh, "busy\n");
        shell_job_failed(sh);
        return;
    }
    char path[MAIL_SYNC_PATH_MAX], out[MIME_VIEW_PATH_MAX];
    if (!mail_msg_path_uid(sh, "mail read", ACCOUNT, r->uid, NULL, path, sizeof(path),
                           &r->header_only) ||
        !mime_view_path(sh, out)) {
        mail_lock_release();
        return;
    }
    mime_view_render(sh, "mail read", path, out, r->header_only ? MIME_VIEW_HEADER_ONLY : 0,
                     rendered, r);
}

TEST(entry_read_by_uid_renders_under_the_capture) {
    synced();
    host_set();
    read_t r = {.uid = 12};
    CHECK_EQ(stub_capture(100000, in_read, &r, 4096), SHELL_CAPTURE_DONE);
    CHECK(!W.cap_failed);
    CHECK_EQ(r.calls, 1u);
    CHECK_EQ(r.st, MIME_VIEW_DONE);
    CHECK(r.lock_was_free);
    CHECK_EQ(W.views, 0u);                  // `done` only recorded: the pager is the reader's
    CHECK(exists_on_card(r.out));
    host_intact();
    lock_is_free();
    // A message that isn't there, by UID: said, nothing rendered, the lock free again.
    r = (read_t){.uid = 99};
    CHECK_EQ(stub_capture(100000, in_read, &r, 4096), SHELL_CAPTURE_DONE);
    CHECK(W.cap_failed);
    CHECK(strstr(W.cap_text, "mail read: no message with UID 99 on the card") != NULL);
    CHECK_EQ(r.calls, 0u);
    lock_is_free();
    // A deleted one has no file: the same.
    mail_change_t c = {.who = &FS_SYSTEM, .maildir = MAILDIR,
                       .state_file = STATEDIR "/INBOX.state"};
    CHECK(mail_change_delete(&c, 12) == NULL);
    r = (read_t){.uid = 12};
    CHECK_EQ(stub_capture(100000, in_read, &r, 4096), SHELL_CAPTURE_DONE);
    CHECK(W.cap_failed);
    CHECK(strstr(W.cap_text, "no message with UID 12 on the card") != NULL);
    stub_done();
}

TEST(entry_read_admission_is_said_in_words) {
    char why[160];
    SRAM_EDGE_BEGIN;
    CHECK(mail_read_admission(why, sizeof(why)) == NULL);
    W.heap_free = HEAP_RESERVE;
    const char *said = mail_read_admission(why, sizeof(why));
    CHECK(said != NULL);
    CHECK(said && !strncmp(said, "not enough free memory to read this message (", 45));
    CHECK(said && strstr(said, " KB needed, 64 KB free; closing an SSH session may help)"));
    W.heap_free = 256 * 1024;
    SRAM_EDGE_END;
}

// --- reply ---------------------------------------------------------------------------------------

typedef struct {
    unsigned calls;
    char path[OUTBOX_PATH_MAX];
    bool lock_free;                         // the render's lock is long gone at the last step
    bool host_job_aside;                    // the host's own job is not what is running now
    uint32_t feeds_before;
} made_t;

static void reply_done(shell_t *sh, const char *draft_path, void *arg) {
    made_t *m = arg;
    m->calls++;
    snprintf(m->path, sizeof(m->path), "%s", draft_path);
    m->lock_free = mail_lock_take();
    if (m->lock_free)
        mail_lock_release();
    m->host_job_aside = sh->job.fn != host_job;
    m->feeds_before = W.cap_feeds;
}

typedef struct {
    entry_t e;
    made_t *made;
} reply_args_t;

static void in_reply(shell_t *sh, void *arg) {
    const reply_args_t *a = arg;
    mail_reply_make(sh, a->e.account, a->e.folder, a->e.uid, a->e.all, reply_done, a->made);
}

TEST(entry_reply_hands_over_and_calls_done) {
    synced();
    W.out_len = 0;
    host_set();
    made_t made = {0};
    reply_args_t a = {.e = {.account = ACCOUNT, .uid = 13}, .made = &made};
    CHECK_EQ(stub_capture(100000, in_reply, &a, 4096), SHELL_CAPTURE_DONE);
    CHECK(!W.cap_failed);
    CHECK_EQ(made.calls, 1u);               // `done` ran, once, in the quote step's end
    CHECK(!strcmp(made.path, DRAFTS "/draft-1"));
    CHECK(made.lock_free && made.host_job_aside);
    CHECK(W.cap_feeds >= 2);                // the render, then the quote step it handed over to
    CHECK(strstr(W.cap_text, "draft draft-1") != NULL);     // what the command prints, captured
    CHECK_EQ(W.out_len, 0u);
    CHECK_EQ(W.views, 0u);                  // no pager, no editor: the reader opens its own
    host_intact();
    lock_is_free();
    // The draft is the command's: addressed, subject, quoted, and its mark names the message.
    char raw[2048];
    size_t got = 0;
    CHECK_EQ(fs_mem_get(DRAFTS "/draft-1", raw, sizeof(raw) - 1, &got), FS_OK);
    raw[got] = '\0';
    CHECK(strstr(raw, "Subject: Re: Third of three") != NULL);
    CHECK(exists_on_card(DRAFTS "/draft-1.re"));
    // Reply to all, by the folder's shown name, another message.
    made = (made_t){0};
    a.e = (entry_t){.account = ACCOUNT, .folder = "INBOX", .uid = 11, .all = true};
    CHECK_EQ(stub_capture(100000, in_reply, &a, 4096), SHELL_CAPTURE_DONE);
    CHECK(!W.cap_failed);
    CHECK_EQ(made.calls, 1u);
    CHECK(!strcmp(made.path, DRAFTS "/draft-2"));
    CHECK_EQ(W.imap_opens, 1u);             // the sync's, none since
    stub_done();
}

TEST(entry_reply_refusals) {
    synced();
    host_set();
    made_t made = {0};
    reply_args_t a = {.e = {.account = ACCOUNT, .uid = 99}, .made = &made};
    // A UID that isn't on the card: said, no draft left, the lock free, `done` not called.
    CHECK_EQ(stub_capture(100000, in_reply, &a, 4096), SHELL_CAPTURE_DONE);
    CHECK(W.cap_failed);
    CHECK(strstr(W.cap_text, "mail reply: no message with UID 99 on the card") != NULL);
    CHECK_EQ(made.calls, 0u);
    CHECK_EQ(files_in(DRAFTS), 0u);
    host_intact();
    lock_is_free();
    // Short of memory: said in words before the lock is taken, with the figures.
    a.e.uid = 13;
    W.heap_free = HEAP_RESERVE;
    CHECK_EQ(stub_capture(100000, in_reply, &a, 4096), SHELL_CAPTURE_DONE);
    CHECK(W.cap_failed);
    CHECK(strstr(W.cap_text, "mail reply: not enough free memory to reply (") != NULL);
    CHECK(strstr(W.cap_text, " KB needed, 64 KB free; closing an SSH session may help)") != NULL);
    CHECK_EQ(made.calls, 0u);
    lock_is_free();
    // Another shell's mail command holds the lock.
    W.heap_free = 256 * 1024;
    CHECK(mail_lock_take());
    CHECK_EQ(stub_capture(100000, in_reply, &a, 4096), SHELL_CAPTURE_DONE);
    CHECK(W.cap_failed);
    CHECK(strstr(W.cap_text, "busy: a mail command is running in another shell") != NULL);
    mail_lock_release();
    // Ctrl-C mid-way: no draft, the placeholder gone, the lock free.
    CHECK_EQ(stub_capture(2, in_reply, &a, 4096), SHELL_CAPTURE_MORE);
    CHECK_EQ(stub_capture_cancel(), SHELL_CAPTURE_GONE);
    CHECK_EQ(made.calls, 0u);
    CHECK_EQ(files_in(DRAFTS), 0u);
    lock_is_free();
    stub_done();
}

// `mail reply` as typed still refuses a line with stages, and it is the capture alone that isn't one.
TEST(mail_reply_by_hand_still_works) {
    synced();
    CHECK(MAIL("mail", "reply", ACCOUNT, "2"));
    CHECK(stub_said("draft draft-1"));
    CHECK_EQ(W.failed, 0u);
    stub_done();
}

// --- compose, silent -----------------------------------------------------------------------------

TEST(entry_compose_prints_nothing) {
    world(false);
    char path[OUTBOX_PATH_MAX];
    CHECK(mail_compose_make(&W.sh, ACCOUNT, NULL, path) == NULL);
    CHECK(!strcmp(path, DRAFTS "/draft-1"));
    CHECK(exists_on_card(path));
    CHECK_EQ(W.out_len, 0u);
    CHECK_EQ(W.err_len, 0u);
    CHECK_EQ(W.failed, 0u);
    CHECK(W.sh.job.fn == NULL);             // no editor
    // Named: made if not there, kept as it is if there; the next new one is the next number.
    CHECK(mail_compose_make(&W.sh, ACCOUNT, "mine", path) == NULL);
    CHECK(!strcmp(path, DRAFTS "/mine"));
    write_file(DRAFTS "/mine", "To: a@example.com\nSubject: kept\n\nbody\n");
    CHECK(mail_compose_make(&W.sh, ACCOUNT, "mine", path) == NULL);
    char raw[128];
    size_t got = 0;
    CHECK_EQ(fs_mem_get(DRAFTS "/mine", raw, sizeof(raw) - 1, &got), FS_OK);
    CHECK(got > 20 && !strncmp(raw, "To: a@example.com", 17));
    CHECK(mail_compose_make(&W.sh, ACCOUNT, NULL, path) == NULL);
    CHECK(!strcmp(path, DRAFTS "/draft-2"));
    // Refusals are reasons, and still nothing is printed.
    const char *why = mail_compose_make(&W.sh, "no/such", NULL, path);
    CHECK(why && strstr(why, "named by its name alone"));    // only root names `user/name`
    why = mail_compose_make(&W.sh, ACCOUNT, "Bad Name", path);
    CHECK(why && strstr(why, "a draft's name is 1-32"));
    why = mail_compose_make(&W.sh, "ghost", NULL, path);
    CHECK(why != NULL);
    CHECK_EQ(W.out_len, 0u);
    CHECK_EQ(W.err_len, 0u);
    CHECK_EQ(W.failed, 0u);
    // The command says the same things as before around the same code.
    CHECK(MAIL("mail", "compose", ACCOUNT, "Bad Name"));
    CHECK(stub_said("mail compose: Bad Name: a draft's name is 1-32 of a-z, 0-9, '-' and '_'"));
    CHECK(MAIL("mail", "compose", "ghost"));
    CHECK(stub_said("mail compose: ghost: "));
    stub_done();
}

// --- the send, split -----------------------------------------------------------------------------

typedef struct {
    unsigned calls;
    uint32_t seq;
    unsigned nrcpt;
    char subject[DRAFT_SUBJECT_MAX + 1];
    char rcpt0[DRAFT_ADDR_MAX + 1], smtp[64];
    unsigned port;
    bool lock_held;                         // the build's: it ends when the build does
} ready_t;

static void ready_cb(shell_t *sh, const mail_send_ready_t *r, void *arg) {
    (void)sh;
    ready_t *m = arg;
    m->calls++;
    m->seq = r->seq;
    m->nrcpt = r->env->nrcpt;
    snprintf(m->subject, sizeof(m->subject), "%s", r->env->subject);
    snprintf(m->rcpt0, sizeof(m->rcpt0), "%s", r->env->rcpt[0]);
    snprintf(m->smtp, sizeof(m->smtp), "%s", r->smtp);
    m->port = r->smtp_port;
    m->lock_held = !mail_lock_take();
    if (!m->lock_held)
        mail_lock_release();
}

typedef struct {
    ready_t *ready;
    uint32_t seq;
    bool plain;                             // mail send's own `ready`
} send_args_t;

static void in_build(shell_t *sh, void *arg) {
    const send_args_t *a = arg;
    mail_send_make(sh, ACCOUNT, "hello", a->plain ? NULL : ready_cb, a->ready);
}

static void in_answer(shell_t *sh, void *arg) {
    const send_args_t *a = arg;
    mail_send_answer(sh, a->seq);
}

static ready_t build_for_reader(void) {
    ready_t r = {0};
    send_args_t a = {.ready = &r};
    CHECK_EQ(stub_capture(100000, in_build, &a, 4096), SHELL_CAPTURE_DONE);
    CHECK(!W.cap_failed);
    return r;
}

TEST(entry_send_ready_then_yes) {
    world(false);
    write_file(DRAFTS "/hello", draft);
    host_set();
    ready_t r = build_for_reader();
    CHECK_EQ(r.calls, 1u);
    CHECK_EQ(r.nrcpt, 3u);
    CHECK(!strcmp(r.subject, "Lunch"));
    CHECK(!strcmp(r.rcpt0, "ana@example.com"));
    CHECK(!strcmp(r.smtp, "smtp.example.com") && r.port == STUB_SMTP_PORT);
    CHECK(r.lock_held);                     // inside the build
    CHECK_EQ(W.asked, 0u);                  // nothing asked, nothing shown: the reader's to do
    CHECK_EQ(W.out_len, 0u);
    CHECK(strstr(W.cap_text, "Send? Type yes") == NULL);
    CHECK_EQ(files_in(OUTDIR), 1u);         // the built .eml waits for the answer
    CHECK_EQ(W.smtp_opens, 0u);
    host_intact();
    host_set();
    lock_is_free();                         // a question open holds nothing
    // "yes": the command's own checks and send, as a job with the handover into send_step.
    send_args_t a = {.seq = r.seq};
    CHECK_EQ(stub_capture(100000, in_answer, &a, 4096), SHELL_CAPTURE_DONE);
    CHECK(!W.cap_failed);
    CHECK(strstr(W.cap_text, "mail send: sent to 3 recipients") != NULL);
    CHECK_EQ(W.smtp.messages, 1u);
    CHECK(strstr(W.smtp.log, "RCPT TO:<cy@example.net>") != NULL);
    CHECK_EQ(files_in(OUTDIR), 0u);         // settled
    CHECK_EQ(files_in(DRAFTS), 0u);         // a sent draft is removed
    CHECK_EQ(W.bigjobs, 0u);
    CHECK_EQ(stub_holders, 0);
    host_intact();
    lock_is_free();
    // The answer is for that question only.
    CHECK_EQ(stub_capture(100000, in_answer, &a, 4096), SHELL_CAPTURE_DONE);
    CHECK(W.cap_failed);
    CHECK(strstr(W.cap_text, "not sent: another send replaced this question") != NULL);
    CHECK_EQ(W.smtp.messages, 1u);
    stub_done();
}

TEST(entry_send_later_and_edit_drop_the_question) {
    world(false);
    write_file(DRAFTS "/hello", draft);
    ready_t r = build_for_reader();
    CHECK_EQ(files_in(OUTDIR), 1u);
    mail_send_drop(r.seq + 1);              // not the one waiting: nothing
    CHECK_EQ(files_in(OUTDIR), 1u);
    mail_send_drop(r.seq);                  // "later" or "edit": the built message goes
    CHECK_EQ(files_in(OUTDIR), 0u);
    CHECK_EQ(files_in(DRAFTS), 1u);         // the draft stays
    mail_send_drop(r.seq);                  // twice is nothing
    CHECK_EQ(W.out_len, 0u);                // prints nothing
    send_args_t a = {.seq = r.seq};
    CHECK_EQ(stub_capture(100000, in_answer, &a, 4096), SHELL_CAPTURE_DONE);
    CHECK(W.cap_failed);                    // a dropped question can't be answered yes
    CHECK_EQ(W.smtp_opens, 0u);
    CHECK_EQ(W.smtp.messages, 0u);
    lock_is_free();
    stub_done();
}

TEST(entry_send_a_newer_build_replaces_the_question) {
    world(false);
    write_file(DRAFTS "/hello", draft);
    ready_t first = build_for_reader();
    ready_t second = build_for_reader();
    CHECK(second.seq != first.seq);
    CHECK_EQ(files_in(OUTDIR), 1u);         // the first's .eml went with its question
    send_args_t a = {.seq = first.seq};
    CHECK_EQ(stub_capture(100000, in_answer, &a, 4096), SHELL_CAPTURE_DONE);
    CHECK(W.cap_failed);
    CHECK_EQ(W.smtp_opens, 0u);
    CHECK_EQ(files_in(OUTDIR), 1u);         // the second's still waits
    a.seq = second.seq;
    CHECK_EQ(stub_capture(100000, in_answer, &a, 4096), SHELL_CAPTURE_DONE);
    CHECK(!W.cap_failed);
    CHECK_EQ(W.smtp.messages, 1u);
    stub_done();
}

TEST(entry_send_answer_refusals_drop_the_question) {
    world(false);
    write_file(DRAFTS "/hello", draft);
    // Short of memory: said in words with the figures, nothing sent, the question dropped.
    ready_t r = build_for_reader();
    send_args_t a = {.seq = r.seq};
    W.budget = 100 * 1024;
    CHECK_EQ(stub_capture(100000, in_answer, &a, 4096), SHELL_CAPTURE_DONE);
    CHECK(W.cap_failed);
    CHECK(strstr(W.cap_text, "mail send: not enough free memory to send (") != NULL);
    CHECK(strstr(W.cap_text, " KB needed, ") && strstr(W.cap_text, " KB free; closing an SSH "
                                                                    "session may help)"));
    W.budget = 0;
    CHECK_EQ(files_in(OUTDIR), 0u);
    CHECK_EQ(W.smtp_opens, 0u);
    lock_is_free();
    // The account changed while the question was open.
    r = build_for_reader();
    CHECK_EQ(fs_remove(&FS_SYSTEM, ACCTFILE), FS_OK);
    a.seq = r.seq;
    CHECK_EQ(stub_capture(100000, in_answer, &a, 4096), SHELL_CAPTURE_DONE);
    CHECK(W.cap_failed);
    CHECK(strstr(W.cap_text, "the account was removed meanwhile") != NULL);
    CHECK_EQ(files_in(OUTDIR), 0u);
    stub_done();
}

// Under a capture mail send's own `ready` would ask: the capture ends it, and the question is
// dropped with its built message.
TEST(entry_send_the_commands_question_is_refused_by_the_capture) {
    world(false);
    write_file(DRAFTS "/hello", draft);
    ready_t r = {0};
    send_args_t a = {.ready = &r, .plain = true};
    CHECK_EQ(stub_capture(100000, in_build, &a, 4096), SHELL_CAPTURE_GONE);
    CHECK(W.cap_why && !strcmp(W.cap_why, "it asks a question"));
    CHECK_EQ(files_in(OUTDIR), 0u);
    lock_is_free();
    stub_done();
}

// --- Ctrl-C and a full block, at every stage (the review of #967 PR 5) ------------------------------

// Ctrl-C of a sync while its connection, login or LIST is still running: the sync hasn't started,
// so there is no folder state to save. Through the capture at each of the first passes, and as the
// command typed.
TEST(sync_ctrl_c_before_the_sync_started) {
    unsigned starting = 0;
    for (unsigned n = 1; n <= 8; n++) {
        world(false);
        three_messages();
        W.reads_per_step = 1;               // the login and LIST take many passes
        host_set();
        entry_t e = {.account = ACCOUNT, .folder = "INBOX"};
        CHECK_EQ(stub_capture(n, in_sync, &e, 4096), SHELL_CAPTURE_MORE);
        char progress[64];
        CHECK(mail_sync_progress(progress, sizeof(progress)));
        starting += !strcmp(progress, "syncing: starting");     // the folder isn't opened yet
        CHECK_EQ(stub_capture_cancel(), SHELL_CAPTURE_GONE);
        CHECK(!mail_sync_progress(progress, sizeof(progress)));
        host_intact();
        lock_is_free();
        CHECK_EQ(stub_holders, 0);
        CHECK_EQ(files_in(MAILDIR "/cur"), 0u);
        // The same as the command: Ctrl-C at its n-th pass ends it, nothing left held.
        world(false);
        three_messages();
        W.reads_per_step = 1;
        const char *argv[] = {"mail", "sync", ACCOUNT, "INBOX"};
        CHECK(stub_mail_cancel(n, 4, argv));
        lock_is_free();
        CHECK_EQ(stub_holders, 0);
    }
    CHECK(starting >= 2);                   // the passes this is about
    stub_done();
}

// A full block (shell_core.c's `p->done`): the job running is ended as `head` ends one, and one
// handed over to never runs. The stand-in models both; each job ends through its cancel path, and
// leaves the lock free, no draft or placeholder, and no question to answer.
static void in_fill(shell_t *sh) {          // what the block's size leaves no room for
    shell_printf(sh, "the block is full with this text, and more of it than 16 bytes");
}

static void in_sync_filled(shell_t *sh, void *arg) {
    in_fill(sh);
    in_sync(sh, arg);
}

static void in_reply_filled(shell_t *sh, void *arg) {
    in_fill(sh);
    in_reply(sh, arg);
}

static void in_answer_filled(shell_t *sh, void *arg) {
    in_fill(sh);
    in_answer(sh, arg);
}

TEST(a_full_block_ends_the_sync) {
    world(false);
    three_messages();
    host_set();
    entry_t e = {.account = ACCOUNT, .folder = "INBOX"};
    CHECK_EQ(stub_capture(100000, in_sync_filled, &e, 16), SHELL_CAPTURE_DONE);
    host_intact();
    lock_is_free();
    CHECK_EQ(stub_holders, 0);
    char progress[64];
    CHECK(!mail_sync_progress(progress, sizeof(progress)));
    stub_done();
}

TEST(a_full_block_ends_the_reply_unrun) {
    synced();
    host_set();
    made_t made = {0};
    reply_args_t a = {.e = {.account = ACCOUNT, .uid = 13}, .made = &made};
    CHECK_EQ(stub_capture(100000, in_reply_filled, &a, 16), SHELL_CAPTURE_DONE);
    CHECK_EQ(made.calls, 0u);               // no draft: `done` never ran
    CHECK_EQ(files_in(DRAFTS), 0u);         // no placeholder left
    host_intact();
    lock_is_free();
    // The block is the reader's to size: with room the same call goes through.
    CHECK_EQ(stub_capture(100000, in_reply, &a, 4096), SHELL_CAPTURE_DONE);
    CHECK_EQ(made.calls, 1u);
    stub_done();
}

TEST(a_full_block_ends_the_send_job) {
    world(false);
    write_file(DRAFTS "/hello", draft);
    host_set();
    ready_t r = build_for_reader();
    send_args_t a = {.seq = r.seq};
    // The question is consumed by the answer; the job it started is ended before it connects.
    CHECK_EQ(stub_capture(100000, in_answer_filled, &a, 16), SHELL_CAPTURE_DONE);
    CHECK_EQ(W.smtp.messages, 0u);
    unsigned opens = W.smtp_opens;
    CHECK_EQ(files_in(OUTDIR), 0u);         // settled as not sent
    CHECK_EQ(files_in(DRAFTS), 1u);         // the draft is kept
    CHECK_EQ(W.bigjobs, 0u);
    host_intact();
    host_set();
    lock_is_free();
    // And the answer after it: the question is gone, nothing is sent.
    CHECK_EQ(stub_capture(100000, in_answer, &a, 4096), SHELL_CAPTURE_DONE);
    CHECK(W.cap_failed);
    CHECK(strstr(W.cap_text, "not sent: another send replaced this question") != NULL);
    CHECK_EQ(W.smtp_opens, opens);
    host_intact();
    lock_is_free();
    stub_done();
}

// A job handed over to by a step that fills the block: ended unrun (the stand-in's own branch,
// with the shell's: a job the capture never stepped is told it was cancelled, once).
static unsigned unrun_ended, unrun_ran;

static bool second_job(shell_t *sh, void *arg, bool cancel) {
    (void)sh, (void)arg;
    if (cancel)
        unrun_ended++;
    else
        unrun_ran++;
    return false;
}

static bool first_job(shell_t *sh, void *arg, bool cancel) {
    (void)arg;
    if (!cancel) {
        in_fill(sh);
        shell_run_job(sh, second_job, NULL);
    }
    return true;                            // "keep going": a step that replaced itself
}

static void in_handover(shell_t *sh, void *arg) {
    (void)arg;
    shell_run_job(sh, first_job, NULL);
}

TEST(a_job_handed_over_to_with_a_full_block_never_runs) {
    world(false);
    unrun_ended = unrun_ran = 0;
    CHECK_EQ(stub_capture(100, in_handover, NULL, 16), SHELL_CAPTURE_DONE);
    CHECK_EQ(unrun_ran, 0u);
    CHECK_EQ(unrun_ended, 1u);
    CHECK_EQ(stub_capture(100, in_handover, NULL, 4096), SHELL_CAPTURE_DONE);
    CHECK_EQ(unrun_ran, 1u);                // with room, it runs
    stub_done();
}

// Ctrl-C at every pass of the reply's render, quote step and the draft's commit: no draft, no
// placeholder, `done` never called, the lock free; and it ends in a draft once nothing stops it.
TEST(reply_ctrl_c_at_every_pass) {
    synced();
    unsigned cancelled = 0;
    bool finished = false;
    for (unsigned n = 1; n <= 60 && !finished; n++) {
        W.out_len = 0;
        host_set();
        made_t made = {0};
        reply_args_t a = {.e = {.account = ACCOUNT, .uid = 13}, .made = &made};
        shell_capture_t r = stub_capture(n, in_reply, &a, 4096);
        if (r == SHELL_CAPTURE_MORE) {
            CHECK_EQ(stub_capture_cancel(), SHELL_CAPTURE_GONE);
            CHECK_EQ(made.calls, 0u);
            CHECK_EQ(files_in(DRAFTS), 0u);
            cancelled++;
        } else {
            CHECK_EQ(r, SHELL_CAPTURE_DONE);
            CHECK_EQ(made.calls, 1u);
            finished = true;
        }
        host_intact();
        lock_is_free();
        CHECK_EQ(stub_holders, 0);
    }
    CHECK(finished);
    CHECK(cancelled >= 4);                  // the render's passes and the quote step's
    stub_done();
}

// The send's build: Ctrl-C ends it, `ready` is never told, and the question waiting before it
// is untouched (a newer build only replaces it when it is ready).
TEST(send_build_ctrl_c) {
    world(false);
    write_file(DRAFTS "/hello", draft);
    ready_t first = build_for_reader();
    ready_t second = {0};
    send_args_t a = {.ready = &second};
    CHECK_EQ(stub_capture(1, in_build, &a, 4096), SHELL_CAPTURE_MORE);
    CHECK(!mail_lock_take());               // the build holds it
    CHECK_EQ(stub_capture_cancel(), SHELL_CAPTURE_GONE);
    CHECK_EQ(second.calls, 0u);
    lock_is_free();
    CHECK_EQ(files_in(OUTDIR), 1u);         // the first's, still waiting
    send_args_t y = {.seq = first.seq};
    CHECK_EQ(stub_capture(100000, in_answer, &y, 4096), SHELL_CAPTURE_DONE);
    CHECK(!W.cap_failed);
    CHECK_EQ(W.smtp.messages, 1u);
    stub_done();
}

// The send job after "yes": Ctrl-C at each of its first passes (the connection, the login, the
// envelope, the data): the lock and the big-job slot come back, nothing is held, and before the
// data goes the message is not sent and the draft stays.
TEST(send_job_ctrl_c_at_every_pass) {
    unsigned cancelled = 0;
    for (unsigned n = 1; n <= 40; n++) {
        world(false);
        write_file(DRAFTS "/hello", draft);
        ready_t r = build_for_reader();
        send_args_t a = {.seq = r.seq};
        shell_capture_t res = stub_capture(n, in_answer, &a, 4096);
        if (res == SHELL_CAPTURE_DONE)
            break;
        CHECK_EQ(stub_capture_cancel(), SHELL_CAPTURE_GONE);
        cancelled++;
        if (n == 1) {
            CHECK_EQ(W.smtp.messages, 0u);
            CHECK_EQ(files_in(OUTDIR), 0u);
            CHECK_EQ(files_in(DRAFTS), 1u);
        }
        CHECK(W.smtp.messages <= 1);
        CHECK_EQ(W.bigjobs, 0u);
        CHECK_EQ(stub_holders, 0);
        lock_is_free();
    }
    CHECK(cancelled >= 3);
    stub_done();
}

// `mail send` at the prompt: the question answered yes with memory short is refused in words,
// before the lock, saying nothing was sent, and the built message goes.
TEST(mail_send_at_the_prompt_says_its_memory_refusal) {
    // The second: not even the room to read the account again, refused in the same words (#1373).
    static const size_t left[] = {100 * 1024, 40 * 1024};
    for (unsigned i = 0; i < 2; i++) {
        world(false);
        write_file(DRAFTS "/hello", draft);
        const char *yes[] = {"yes"};
        stub_answers(1, yes);
        memory_left = left[i];
        W.before_answer = memory_goes;
        CHECK(MAIL("mail", "send", ACCOUNT, "hello"));
        W.before_answer = NULL;
        W.budget = 0;
        CHECK(stub_said("mail send: not enough free memory to send ("));
        CHECK(stub_said(" KB needed, "));
        CHECK(stub_said(" KB free; closing an SSH session may help); not sent\n"));
        CHECK(!stub_said("out of memory"));
        CHECK_EQ(W.smtp_opens, 0u);
        CHECK_EQ(files_in(OUTDIR), 0u);
        CHECK_EQ(files_in(DRAFTS), 1u);
        CHECK(W.failed >= 1);
        CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
        lock_is_free();
        stub_done();
    }
}

// The reader never passes 0 as a folder's UIDVALIDITY: it would switch the reset check off.
TEST(entry_move_refuses_an_unknown_uidvalidity) {
    synced();
    entry_t e = {.account = ACCOUNT, .folder = "INBOX", .target = "Sent", .uid = 12};
    unsigned opens = W.imap_opens;
    CHECK_EQ(stub_capture(100000, in_move, &e, 4096), SHELL_CAPTURE_DONE);
    CHECK(W.cap_failed);
    CHECK(strstr(W.cap_text, "the folder's UIDVALIDITY isn't known") != NULL);
    CHECK_EQ(W.imap_opens, opens);
    lock_is_free();
    stub_done();
}

// Each case, then nothing of HEAP_MAIL left held: every block a command takes is given back,
// on its error paths too. So are the files holds of every command that ended (#849).
#define FREED(run) do {                                                                     \
        run;                                                                                \
        CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);                                              \
        CHECK_EQ(stub_hold_leaks, 0u);                                                      \
        CHECK_EQ(stub_bad_releases, 0);                                                     \
    } while (0)

TEST_MAIN(
    OVER_THE_POOL
    FREED(RUN(send_delivers_to_every_recipient));
    FREED(RUN(send_envelope_outlives_its_setup_step));
    FREED(RUN(send_not_confirmed));
    FREED(RUN(send_to_a_server_that_cannot_be_reached_says_the_connections_reason));
    FREED(RUN(send_question_cancelled));
    FREED(RUN(send_dates_in_the_saved_zone));
    FREED(RUN(send_append_fails_before_list));
    FREED(RUN(send_append_login_refused));
    FREED(RUN(sync_two_folders_then_list_and_read));
    FREED(RUN(sync_stops_at_its_time_limit));
    FREED(RUN(send_stops_at_its_time_limit));
    FREED(RUN(send_lets_the_card_go_before_the_answer));
    FREED(RUN(sending_again_says_the_draft_may_have_been_sent));
    FREED(RUN(send_copy_goes_to_sent));
    FREED(RUN(send_copy_stops_at_its_time_limit));
    FREED(RUN(mail_and_mail_open_start_the_reader));
    FREED(RUN(the_folder_state_leaves_the_reserve));
    FREED(RUN(list_reads_a_long_header_whole));
    FREED(RUN(list_prints_what_it_printed_before));
    FREED(RUN(a_sync_while_a_list_holds_the_index));
    FREED(RUN(list_waits_for_room_and_hurries_only_with_it));
    FREED(RUN(a_silent_server_is_waited_for));
    FREED(RUN(a_refused_write_is_tried_again_sooner));
    FREED(RUN(card_work_is_not_paced));
    FREED(RUN(a_step_that_asked_nothing_is_not_held));
    FREED(RUN(sync_cancelled_then_again));
    FREED(RUN(sync_on_a_swapped_card_leaves_no_holds));
    FREED(RUN(sync_skips_an_oversized_message_and_goes_on));
    FREED(RUN(folders_lists_the_server));
    FREED(RUN(drafts_shows_the_first_recipient_and_how_many));
    FREED(RUN(reply_reuses_an_empty_placeholder));
    FREED(RUN(roots_reply_on_a_users_account_quotes_the_message));
    FREED(RUN(reply_on_a_swapped_card_leaves_its_draft));
    FREED(RUN(folders_case_groups_and_a_cut_name));
    FREED(RUN(add_on_the_console));
    FREED(RUN(starttls_from_mail_add_to_mail_check));
    FREED(RUN(the_security_question));
    FREED(RUN(starttls_refused_saves_nothing));
    FREED(RUN(a_send_with_starttls));
    FREED(RUN(a_send_without_the_offer_of_tls));
    FREED(RUN(the_server_leaves_before_tls));
    FREED(RUN(ctrl_c_before_tls));
    FREED(RUN(add_keeps_the_mailboxs_stamp_whole));
    FREED(RUN(a_second_add_is_refused_while_the_first_is_asking));
    FREED(RUN(a_second_remove_is_refused_while_the_first_is_asking));
    FREED(RUN(a_sync_keeps_the_servers_folder_list));
    FREED(RUN(a_listed_folder_not_synced_is_not_another_one));
    FREED(RUN(a_folder_of_a_server_with_another_delimiter_is_found));
    FREED(RUN(add_drops_another_mailboxs_state));
    FREED(RUN(add_keeps_the_same_mailboxs_state));
    FREED(RUN(sync_reads_the_targets_file));
    FREED(RUN(tab_offers_the_accounts_on_the_card));
    FREED(RUN(a_card_that_isnt_adopted_shows_its_accounts_to_root_alone));
    FREED(RUN(store_writes_are_the_firmwares));
    FREED(RUN(send_refused_when_the_account_changed));
    FREED(RUN(add_by_an_ordinary_user_makes_their_own_account));
    FREED(RUN(add_by_root_over_ssh));
    FREED(RUN(remove_and_sent_by_an_ordinary_user_on_their_own_account));
    FREED(RUN(remove_and_sent_by_root_over_ssh));
    FREED(RUN(an_account_is_made_in_its_owners_directory_with_its_owners_files));
    FREED(RUN(what_a_sync_writes_is_the_owners_whoever_ran_it));
    FREED(RUN(a_user_with_no_credential_record_is_refused);
    RUN(a_user_has_only_their_own_accounts));
    FREED(RUN(root_names_any_account_and_sees_them_all));
    FREED(RUN(a_scheduled_mail_command_is_its_users));
    FREED(RUN(the_mail_of_an_older_sos_is_refused_and_left_alone));
    FREED(RUN(the_mail_of_another_version_is_refused_and_left_alone));
    FREED(RUN(a_folder_of_an_older_sos_in_a_store_of_this_form_is_refused_alone));
    FREED(RUN(mail_of_this_form_without_its_state_is_synced_and_stamped));
    FREED(RUN(a_store_in_the_old_shape_is_refused_in_both_forms));
    FREED(RUN(mail_owner_gives_an_account_and_its_mail_to_another_user));
    FREED(RUN(mail_owner_is_roots_and_refuses_what_it_cannot_do));
    FREED(RUN(an_unreadable_store_is_refused_not_taken_for_empty));
    FREED(RUN(the_listing_skips_marks_and_leftovers));
    FREED(RUN(mail_owner_checks_the_new_owners_directory));
    FREED(RUN(mail_owner_stopped_goes_on_when_run_again));
    FREED(RUN(mail_owner_after_a_cut_between_the_renames));
    FREED(RUN(root_over_ssh_holds_the_question_and_the_console_is_refused));
    FREED(RUN(add_cancelled_at_the_password));
    FREED(RUN(add_login_refused));
    FREED(RUN(sync_short_of_memory));
    FREED(RUN(reply_short_of_memory));
    FREED(RUN(sync_admitted_runs_through));
    FREED(RUN(sync_refused_on_a_heap_in_pieces));
    FREED(RUN(sync_takes_its_block_after_list));
    FREED(RUN(every_command_says_what_it_needs));
    FREED(RUN(every_admitted_command_runs_through));
    FREED(RUN(move_in_a_full_folder_is_refused_first_or_runs));
    FREED(RUN(a_refused_move_adds_no_target));
    FREED(RUN(drafts_count_their_block));
    FREED(RUN(add_says_the_memory_went_during_its_questions));
    FREED(RUN(sync_block_leaves_room_for_a_connection_opening));
    FREED(RUN(reply_marked_at_the_send_edge));
    FREED(RUN(reply_mark_kept_when_short));
    FREED(RUN(reply_mark_dropped_when_final));
    FREED(RUN(kept_mark_dropped_after_a_reset));
    FREED(RUN(compose_logs_an_orphan_mark));
    FREED(RUN(kept_mark_on_a_full_folder_at_the_edge));
    FREED(RUN(a_change_holds_one_copy_of_the_state));
    FREED(RUN(read_says_why_the_seen_mark_was_refused));
    FREED(RUN(a_state_that_cannot_be_read_says_the_cards_reason));
    FREED(RUN(kept_marks_stuck_dont_block_the_rest));
    FREED(RUN(add_short_of_memory));
    FREED(RUN(send_short_of_memory));
    FREED(RUN(send_reply_short_of_memory));
    FREED(RUN(compose_short_of_memory));
    FREED(RUN(drafts_short_of_memory));
    FREED(RUN(sent_short_of_memory));
    FREED(RUN(move_short_of_memory));
    FREED(RUN(entry_sync_runs_under_the_capture));
    FREED(RUN(entry_sync_progress_and_ctrl_c));
    FREED(RUN(entry_sync_failures_are_the_captures));
    FREED(RUN(entry_move_by_uid));
    FREED(RUN(entry_move_without_memory_is_refused_before_it_connects));
    FREED(RUN(a_move_stopped_at_any_step_has_moved_nothing));
    FREED(RUN(move_resolves_its_number_before_the_network));
    FREED(RUN(entry_read_by_uid_renders_under_the_capture));
    FREED(RUN(entry_read_admission_is_said_in_words));
    FREED(RUN(entry_reply_hands_over_and_calls_done));
    FREED(RUN(entry_reply_refusals));
    FREED(RUN(mail_reply_by_hand_still_works));
    FREED(RUN(entry_compose_prints_nothing));
    FREED(RUN(entry_send_ready_then_yes));
    FREED(RUN(entry_send_later_and_edit_drop_the_question));
    FREED(RUN(entry_send_a_newer_build_replaces_the_question));
    FREED(RUN(entry_send_answer_refusals_drop_the_question));
    FREED(RUN(entry_send_the_commands_question_is_refused_by_the_capture));
    FREED(RUN(sync_ctrl_c_before_the_sync_started));
    FREED(RUN(a_full_block_ends_the_sync));
    FREED(RUN(a_full_block_ends_the_reply_unrun));
    FREED(RUN(a_full_block_ends_the_send_job));
    FREED(RUN(a_job_handed_over_to_with_a_full_block_never_runs));
    FREED(RUN(reply_ctrl_c_at_every_pass));
    FREED(RUN(send_build_ctrl_c));
    FREED(RUN(send_job_ctrl_c_at_every_pass));
    FREED(RUN(mail_send_at_the_prompt_says_its_memory_refusal));
    FREED(RUN(entry_move_refuses_an_unknown_uidvalidity));
    POOL_CASES
)
