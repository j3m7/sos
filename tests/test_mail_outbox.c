// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/outbox.c through the file layer over its card in memory (src/fs/fs_mem.c; over ext4
// as its twin) with the fake SMTP server (docs/design/
// email-send.md §4, §5.2, §7): the build from a draft file, the envelope it leaves, the send bound
// to the built bytes (a changed or grown .eml never gets its dot), a draft that changes between
// the parses, Ctrl-C mid-build, and the files after each outcome.

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/sha256.h>

#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "mail/outbox.h"
#include "mail/smtp.h"
#include "smtp_fake_server.h"

#include "fs_own.h"
#include "test.h"
#ifdef SOS_EXT4_TWIN_TEST
#include "fs_mem_ext4.h"
#endif

#define DRAFTS "/var/mail/_drafts/t1"
#define OUT    "/var/mail/_out/t1"
#define DRAFT  DRAFTS "/hello"

// FS_USER's staging directory, where a build stages (files/stage.h).
#define STAGED "/var/tmp/65534"

static outbox_build_t *b;
static outbox_env_t env;

// The layout's /var, /var/tmp and /var/conf are root's; the mail directories and files are
// nobody's (FS_USER's own).
static void own_mail(const char *path) {
    if (!strncmp(path, "/var/mail", 9))
        own_paths(FS_UID_NOBODY, path, NULL);
}

static void mkdir_(const char *path) {
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, path), FS_OK);
    own_mail(path);
}

static void fresh_card(void) {
    fs_mem_reset();
    fs_mem_set_capacity(16u << 20);
    fs_init(&fs_mem_backend);    // stage.c's calls go through the layer to this card
    mkdir_("/var");
    mkdir_("/var/mail");
    mkdir_("/var/mail/_drafts");
    mkdir_(DRAFTS);
    mkdir_("/var/tmp");
}

static void write_file(const char *path, const char *text, size_t n) {
    CHECK_EQ(fs_mem_put(path, text, n), FS_OK);
    own_mail(path);
}

static size_t read_file(const char *path, char *out, size_t cap) {
    size_t n = 0;
    if (fs_mem_get(path, out, cap, &n) != FS_OK)
        return 0;
    return n < cap ? n : cap;
}

static bool exists(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, path, &st) == FS_OK;
}

static unsigned files_in(const char *dir) {
    fs_dir_t d;
    fs_stat_t st;
    unsigned n = 0;
    if (fs_opendir(&d, &FS_SYSTEM, dir) != FS_OK)
        return 0;
    while (fs_readdir(&d, &st) == FS_OK && st.name[0])
        n++;
    fs_closedir(&d);
    return n;
}

static mail_msg_opts_t opts(void) {
    mail_msg_opts_t o = {.from = "me@example.com", .date = 1796013492};
    for (int i = 0; i < 16; i++)
        o.random[i] = (uint8_t)(0xa0 + i);
    return o;
}

// The files holds (tests/stub_sdcard_gen.c, #849): the open draft, stage and source count; all
// are given back by the end, once. card_gen: the mounted card's generation, for a swap.
extern int stub_holders, stub_bad_releases;
static uint32_t card_gen = 1;
uint32_t sdcard_generation(void) {
    return card_gen;
}

static void no_holds_left(void) {
    CHECK_EQ(stub_holders, 0);
    CHECK_EQ(stub_bad_releases, 0);
}

// Build DRAFT; the result and the steps it took.
static outbox_result_t build(unsigned *steps) {
    mail_msg_opts_t o = opts();
    free(b);
    b = malloc(outbox_build_size());
    if (!outbox_build_start(b, &FS_USER, DRAFT, OUT, &o, &env))
        return OUTBOX_FAILED;
    outbox_result_t r = OUTBOX_RUNNING;
    unsigned n = 0;
    while (r == OUTBOX_RUNNING && n < 100000) {
        r = outbox_build_step(b);
        n++;
    }
    if (steps)
        *steps = n;
    outbox_build_end(b);
    no_holds_left();
    return r;
}

static const char draft[] = "To: Ana <ana@example.com>, bo@example.org\nBcc: hid@example.net\n"
                            "Subject: Lunch\n\nHi Ana,\n.dot line\nsee you\n";

TEST(a_build) {
    fresh_card();
    write_file(DRAFT, draft, sizeof(draft) - 1);
    CHECK_EQ(build(NULL), OUTBOX_DONE);
    CHECK(!strcmp(env.eml, OUT "/a0a1a2a3a4a5a6a7a8a9aaabacadaeaf.eml"));
    CHECK(!strcmp(env.message_id, "<a0a1a2a3a4a5a6a7a8a9aaabacadaeaf@example.com>"));
    CHECK(env.in_reply_to[0] == '\0');                  // not a reply
    CHECK_EQ(env.nrcpt, 3);
    CHECK(!strcmp(env.rcpt[0], "ana@example.com") && env.kind[0] == DRAFT_TO);
    CHECK(!strcmp(env.rcpt[2], "hid@example.net") && env.kind[2] == DRAFT_BCC);
    CHECK(!strcmp(env.subject, "Lunch"));
    CHECK(!strcmp(env.from, "me@example.com"));
    CHECK(!strcmp(env.preview, "Hi Ana,\n.dot line\nsee you\n"));
    CHECK(!env.preview_cut);
    // The file is the message, its size and hash as kept.
    static char eml[8192];
    size_t n = read_file(env.eml, eml, sizeof(eml));
    CHECK_EQ(n, env.size);
    uint8_t h[32];
    wc_Sha256 s;
    wc_InitSha256(&s);
    wc_Sha256Update(&s, (const byte *)eml, (word32)n);
    wc_Sha256Final(&s, h);
    CHECK(!memcmp(h, env.hash, 32));
    CHECK(strstr(eml, "Subject: Lunch\r\n") && !strstr(eml, "hid@"));
    CHECK(strstr(eml, "\r\n\r\nHi Ana,\r\n.dot line\r\nsee you\r\n") != NULL);
    CHECK_EQ(files_in(STAGED), 0);                  // nothing left staged
    CHECK(exists(DRAFT));                               // the draft stays until it's sent
}

TEST(a_big_body_in_bounded_steps) {
    fresh_card();
    static char big[200 * 1024];
    size_t n = (size_t)snprintf(big, sizeof(big), "To: a@example.com\n\n");
    while (n + 80 < sizeof(big)) {
        memset(big + n, 'x', 79);
        big[n + 79] = '\n';
        n += 80;
    }
    write_file(DRAFT, big, n);
    unsigned steps = 0;
    CHECK_EQ(build(&steps), OUTBOX_DONE);
    CHECK(steps >= 2 * (n / OUTBOX_STEP_READ));        // each parse a bounded piece per step
    CHECK(env.preview_cut);
    CHECK(env.size > n);
}

TEST(drafts_it_refuses) {
    fresh_card();
    write_file(DRAFT, "To: a@example.com\nFrom: x@example.com\n\nbody\n", 44);
    CHECK_EQ(build(NULL), OUTBOX_FAILED);
    CHECK(strstr(outbox_build_error(b), "line 2:") != NULL);
    CHECK_EQ(files_in(STAGED), 0);
    CHECK(!exists(OUT) || files_in(OUT) == 0);
    fresh_card();
    mail_msg_opts_t o = opts();
    free(b);
    b = malloc(outbox_build_size());
    CHECK(!outbox_build_start(b, &FS_USER, DRAFTS "/none", OUT, &o, &env));
    CHECK(strstr(outbox_build_error(b), "no such draft") != NULL);
}

// The draft can't change between the two parses: the build holds it open, and the layer's table
// refuses anyone opening it for writing meanwhile (SFTP, an editor, Lua). The digest comparison
// stays behind that as a second line.
TEST(the_draft_is_held_during_the_build) {
    fresh_card();
    write_file(DRAFT, draft, sizeof(draft) - 1);
    mail_msg_opts_t o = opts();
    free(b);
    b = malloc(outbox_build_size());
    CHECK(outbox_build_start(b, &FS_USER, DRAFT, OUT, &o, &env));
    CHECK_EQ(outbox_build_step(b), OUTBOX_RUNNING);     // the first parse done, the second next
    CHECK_EQ(stub_holders, 2);                          // the draft read, the .eml staged
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, DRAFT, FS_O_WRITE), FS_BUSY);     // the same user's editor
    CHECK_EQ(fs_remove(&FS_USER, DRAFT), FS_BUSY);
    outbox_result_t r = OUTBOX_RUNNING;
    while (r == OUTBOX_RUNNING)
        r = outbox_build_step(b);
    CHECK_EQ(r, OUTBOX_DONE);
    CHECK(!strcmp(env.rcpt[1], "bo@example.org"));
    outbox_build_end(b);
    no_holds_left();
    // Root's change goes ahead (ext4.md §4.3): the build fails, never a message of two halves.
    free(b);
    b = malloc(outbox_build_size());
    CHECK(outbox_build_start(b, &FS_USER, DRAFT, OUT, &o, &env));
    CHECK_EQ(outbox_build_step(b), OUTBOX_RUNNING);
    CHECK_EQ(fs_open(&f, &FS_ROOT, DRAFT, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    while ((r = outbox_build_step(b)) == OUTBOX_RUNNING)
        ;
    CHECK_EQ(r, OUTBOX_FAILED);
    outbox_build_end(b);
    no_holds_left();
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, DRAFT, FS_O_WRITE), FS_OK);       // free again
    fs_close(&f);
}

TEST(stopped_mid_build) {
    fresh_card();
    static char big[64 * 1024];
    size_t n = (size_t)snprintf(big, sizeof(big), "To: a@example.com\n\n");
    memset(big + n, 'y', sizeof(big) - n - 1);
    for (size_t i = n + 70; i < sizeof(big) - 1; i += 71)
        big[i] = '\n';
    n = sizeof(big) - 1;
    write_file(DRAFT, big, n);
    mail_msg_opts_t o = opts();
    free(b);
    b = malloc(outbox_build_size());
    CHECK(outbox_build_start(b, &FS_USER, DRAFT, OUT, &o, &env));
    for (int i = 0; i < 40; i++)
        outbox_build_step(b);                           // well into the second parse
    outbox_build_end(b);                                // Ctrl-C
    no_holds_left();
    CHECK_EQ(files_in(STAGED), 0);
    CHECK(!exists(env.eml));
    CHECK(exists(DRAFT));
}

// The card changed during the build (taken out, it or another put in): the end gives back
// nothing the new card's count holds, and the count isn't left above 0 (#849).
TEST(a_card_change_mid_build_leaves_no_holds) {
    fresh_card();
    write_file(DRAFT, draft, sizeof(draft) - 1);
    mail_msg_opts_t o = opts();
    free(b);
    b = malloc(outbox_build_size());
    CHECK(outbox_build_start(b, &FS_USER, DRAFT, OUT, &o, &env));
    CHECK_EQ(outbox_build_step(b), OUTBOX_RUNNING);
    CHECK_EQ(stub_holders, 2);
    card_gen++;
    outbox_build_end(b);
    no_holds_left();
    card_gen--;
}

// --- the send ------------------------------------------------------------------------------------

static fake_smtp_t srv;
static smtp_t s;

static smtp_state_t send_built(void) {
    fake_smtp_init(&srv);
    mail_io_t io = fake_smtp_io(&srv);
    uint32_t now = 1000;
    CHECK(smtp_start(&s, &io, "me@example.com", "secret pw", 9, "example.com", now));
    for (int i = 0; i < 1000 && s.st != SMTP_S_READY && s.st != SMTP_S_FAILED; i++)
        smtp_step(&s, now += 10);
    CHECK_EQ(s.st, SMTP_S_READY);
    static outbox_source_t *src;
    free(src);
    src = malloc(outbox_source_size());
    CHECK(outbox_source_open(src, &FS_USER, &env));
    const char *rcpt[DRAFT_RCPT_MAX];
    for (unsigned i = 0; i < env.nrcpt; i++)
        rcpt[i] = env.rcpt[i];
    smtp_envelope_t e = {.from = env.from, .rcpt = rcpt, .nrcpt = env.nrcpt, .size = env.size};
    smtp_body_t body = outbox_source_body(src);
    CHECK_EQ(stub_holders, 1);                          // the .eml, read during the send
    CHECK(smtp_send(&s, &e, &body, now));
    for (int i = 0; i < 100000 && s.st != SMTP_S_READY && s.st != SMTP_S_FAILED; i++)
        smtp_step(&s, now += 10);
    outbox_source_close(src);
    no_holds_left();
    return s.st;
}

// mail send's Sent copy allocates its source zeroed and may fail before opening it (TLS, login,
// LIST, Ctrl-C); its cleanup still closes it (#481). A zeroed source, and a closed one, close as
// nothing: no fs_close() on a handle never opened, no wc_Sha256Free() on a hash never started.
TEST(a_source_never_opened_closes_as_nothing) {
    outbox_source_t *fresh = calloc(1, outbox_source_size());
    CHECK(fresh != NULL);
    outbox_source_close(fresh);
    outbox_source_close(fresh);
    no_holds_left();
    void *zero = calloc(1, outbox_source_size());
    CHECK(zero && !memcmp(fresh, zero, outbox_source_size()));  // nothing written into it either
    free(zero);
    free(fresh);
}

// A reply's In-Reply-To reaches the envelope: mail send matches the reply mark against it.
TEST(a_reply_keeps_in_reply_to) {
    static const char re[] = "To: ana@example.com\nSubject: Re: Lunch\n"
                             "In-Reply-To: <orig@example.com>\nReferences: <orig@example.com>\n\n"
                             "Yes.\n";
    fresh_card();
    write_file(DRAFT, re, sizeof(re) - 1);
    CHECK_EQ(build(NULL), OUTBOX_DONE);
    CHECK(!strcmp(env.in_reply_to, "<orig@example.com>"));
}

TEST(sent_and_settled) {
    fresh_card();
    write_file(DRAFT, draft, sizeof(draft) - 1);
    CHECK_EQ(build(NULL), OUTBOX_DONE);
    static char eml[8192];
    size_t n = read_file(env.eml, eml, sizeof(eml));
    CHECK_EQ(send_built(), SMTP_S_READY);
    CHECK_EQ(smtp_outcome(&s), SMTP_SENT);
    CHECK_EQ(srv.data_len, n);
    CHECK(!memcmp(srv.data, eml, n));                   // the server got the built bytes
    CHECK(strstr(srv.log, "RCPT TO:<hid@example.net>") != NULL);    // Bcc only in the envelope
    CHECK(outbox_settle(&FS_USER, &env, DRAFT, SMTP_SENT, false) == NULL);
    CHECK(!exists(DRAFT) && !exists(env.eml));

    fresh_card();                                       // sent=append keeps the copy
    write_file(DRAFT, draft, sizeof(draft) - 1);
    CHECK_EQ(build(NULL), OUTBOX_DONE);
    CHECK(outbox_settle(&FS_USER, &env, DRAFT, SMTP_SENT, true) == NULL);
    CHECK(!exists(DRAFT) && exists(env.eml));
}

// A source still open holds the .eml (the open-file table): settling says it's left, not silently.
TEST(an_open_copy_is_reported_left) {
    fresh_card();
    write_file(DRAFT, draft, sizeof(draft) - 1);
    CHECK_EQ(build(NULL), OUTBOX_DONE);
    static outbox_source_t *src;
    free(src);
    src = malloc(outbox_source_size());
    CHECK(outbox_source_open(src, &FS_USER, &env));
    CHECK_EQ(stub_holders, 1);
    const char *left = outbox_settle(&FS_USER, &env, DRAFT, SMTP_SENT, false);
    CHECK(left != NULL && strstr(left, "/var/mail/_out") != NULL);
    CHECK(!exists(DRAFT) && exists(env.eml));
    left = outbox_settle(&FS_USER, &env, DRAFT, SMTP_NOT_SENT, false);
    CHECK(left != NULL && exists(env.eml));
    outbox_source_close(src);
    outbox_source_close(src);                           // again: given back once
    no_holds_left();
    CHECK(outbox_settle(&FS_USER, &env, DRAFT, SMTP_NOT_SENT, false) == NULL);
    CHECK(!exists(env.eml));
    free(src);
    src = NULL;
}

// Read to its end, the source closes its file and gives the card back at once (#941): the
// check still works (from the hash), and reads after the end find nothing.
TEST(a_source_read_to_its_end_lets_go) {
    fresh_card();
    write_file(DRAFT, draft, sizeof(draft) - 1);
    CHECK_EQ(build(NULL), OUTBOX_DONE);
    outbox_source_t *src = calloc(1, outbox_source_size());
    CHECK(src && outbox_source_open(src, &FS_USER, &env));
    CHECK(outbox_source_reading(src));
    mail_source_t lit = outbox_source_literal(src);
    uint8_t buf[512];
    uint32_t got = 0;
    int r;
    while ((r = lit.read(lit.ctx, buf, sizeof(buf))) > 0) {
        got += (uint32_t)r;
        CHECK_EQ(stub_holders, 1);          // open until a read finds the end
    }
    CHECK_EQ(r, 0);
    CHECK_EQ(got, env.size);
    CHECK(!outbox_source_reading(src));
    CHECK_EQ(stub_holders, 0);
    CHECK(lit.check(lit.ctx) == NULL);
    CHECK_EQ(lit.read(lit.ctx, buf, sizeof(buf)), 0);
    // Nothing open: removed.
    CHECK(outbox_settle(&FS_USER, &env, DRAFT, SMTP_SENT, false) == NULL);
    CHECK(!exists(env.eml));
    outbox_source_close(src);
    no_holds_left();
    free(src);
}

// The .eml changed on the card after the build: never its dot, whatever changed.
TEST(a_changed_message_isnt_sent) {
    fresh_card();
    write_file(DRAFT, draft, sizeof(draft) - 1);
    CHECK_EQ(build(NULL), OUTBOX_DONE);
    static char eml[8192];
    size_t n = read_file(env.eml, eml, sizeof(eml));
    char *h = strstr(eml, "Hi Ana");
    h[0] = 'B';                                         // the same size, one byte different
    write_file(env.eml, eml, n);
    CHECK_EQ(send_built(), SMTP_S_FAILED);
    CHECK_EQ(smtp_outcome(&s), SMTP_NOT_SENT);
    CHECK(strstr(smtp_error(&s), "changed on the card") != NULL);
    CHECK_EQ(srv.messages, 0);
    CHECK(outbox_settle(&FS_USER, &env, DRAFT, SMTP_NOT_SENT, false) == NULL);
    CHECK(exists(DRAFT) && !exists(env.eml));

    fresh_card();                                       // grown: stopped at the extra bytes
    write_file(DRAFT, draft, sizeof(draft) - 1);
    CHECK_EQ(build(NULL), OUTBOX_DONE);
    n = read_file(env.eml, eml, sizeof(eml));
    memcpy(eml + n, "Bcc: eve@example.org\r\n", 22);
    write_file(env.eml, eml, n + 22);
    CHECK_EQ(send_built(), SMTP_S_FAILED);
    CHECK_EQ(smtp_outcome(&s), SMTP_NOT_SENT);
    CHECK_EQ(srv.messages, 0);

    fresh_card();                                       // shorter
    write_file(DRAFT, draft, sizeof(draft) - 1);
    CHECK_EQ(build(NULL), OUTBOX_DONE);
    n = read_file(env.eml, eml, sizeof(eml));
    write_file(env.eml, eml, n - 5);
    CHECK_EQ(send_built(), SMTP_S_FAILED);
    CHECK_EQ(smtp_outcome(&s), SMTP_NOT_SENT);
    CHECK_EQ(srv.messages, 0);
}

// #526: the "maybe sent" mark is made before the message goes out (a reset while the server's
// answer is awaited leaves the warning), and settled with the outcome.
TEST(the_mark_is_made_before_the_send) {
    fresh_card();
    write_file(DRAFT, draft, sizeof(draft) - 1);
    CHECK_EQ(build(NULL), OUTBOX_DONE);
    CHECK(!outbox_maybe_sent(&FS_USER, DRAFT));
    CHECK(outbox_mark_inflight(&FS_USER, &env, DRAFT));
    CHECK(outbox_maybe_sent(&FS_USER, DRAFT));                    // there before any answer (F038)
    CHECK(env.mark_made && !env.mark_before);
    CHECK_EQ(send_built(), SMTP_S_READY);
    CHECK_EQ(smtp_outcome(&s), SMTP_SENT);
    CHECK(outbox_settle(&FS_USER, &env, DRAFT, SMTP_SENT, false) == NULL);
    CHECK(!outbox_maybe_sent(&FS_USER, DRAFT) && !exists(DRAFT));

    fresh_card();                                       // edited since the build, within the same
    write_file(DRAFT, draft, sizeof(draft) - 1);        // second and to the same size: it stays
    CHECK_EQ(build(NULL), OUTBOX_DONE);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, DRAFT, &st), FS_OK);
    st.mtime.nsec += 1000;
    CHECK_EQ(fs_set_times(&FS_SYSTEM, DRAFT, st.mtime), FS_OK);
    outbox_settle(&FS_USER, &env, DRAFT, SMTP_SENT, false);
    CHECK(exists(DRAFT));

    fresh_card();                                       // not sent: this attempt's mark goes
    write_file(DRAFT, draft, sizeof(draft) - 1);
    CHECK_EQ(build(NULL), OUTBOX_DONE);
    CHECK(outbox_mark_inflight(&FS_USER, &env, DRAFT));
    CHECK(outbox_settle(&FS_USER, &env, DRAFT, SMTP_NOT_SENT, false) == NULL);
    CHECK(!outbox_maybe_sent(&FS_USER, DRAFT) && exists(DRAFT));

    fresh_card();                                       // ...but a mark from an earlier attempt
    write_file(DRAFT, draft, sizeof(draft) - 1);        // stays: that one may have gone out
    CHECK_EQ(build(NULL), OUTBOX_DONE);
    CHECK(outbox_settle(&FS_USER, &env, DRAFT, SMTP_MAYBE_SENT, false) == NULL);
    CHECK_EQ(build(NULL), OUTBOX_DONE);                 // sent again later
    CHECK(outbox_mark_inflight(&FS_USER, &env, DRAFT));
    CHECK(env.mark_before);
    CHECK(outbox_settle(&FS_USER, &env, DRAFT, SMTP_NOT_SENT, false) == NULL);
    CHECK(outbox_maybe_sent(&FS_USER, DRAFT));
}

// F039: a draft that can't be removed (open elsewhere: FS_BUSY) keeps its mark.
TEST(a_draft_held_open_keeps_its_mark) {
    fresh_card();
    write_file(DRAFT, draft, sizeof(draft) - 1);
    CHECK_EQ(build(NULL), OUTBOX_DONE);
    CHECK(outbox_mark_inflight(&FS_USER, &env, DRAFT));
    fs_file_t held;
    CHECK_EQ(fs_open(&held, &FS_SYSTEM, DRAFT, FS_O_READ), FS_OK);
    const char *left = outbox_settle(&FS_USER, &env, DRAFT, SMTP_SENT, false);
    CHECK(left && strstr(left, "the draft couldn't be removed"));
    CHECK(exists(DRAFT) && outbox_maybe_sent(&FS_USER, DRAFT));
    fs_close(&held);
}

// F046: a draft edited (another shell) between the build and the settle is kept, not deleted:
// what was sent is the version shown.
TEST(a_draft_edited_meanwhile_is_kept) {
    fresh_card();
    write_file(DRAFT, draft, sizeof(draft) - 1);
    CHECK_EQ(build(NULL), OUTBOX_DONE);
    CHECK(outbox_mark_inflight(&FS_USER, &env, DRAFT));
    static const char edited[] = "To: ana@example.com\nSubject: Lunch, later\n\nNew text\n";
    write_file(DRAFT, edited, sizeof(edited) - 1);     // another size
    const char *left = outbox_settle(&FS_USER, &env, DRAFT, SMTP_SENT, false);
    CHECK(left && strstr(left, "changed since it was built: kept"));
    CHECK(exists(DRAFT) && !outbox_maybe_sent(&FS_USER, DRAFT) && !exists(env.eml));
}

TEST(maybe_sent_marks_the_draft) {
    fresh_card();
    write_file(DRAFT, draft, sizeof(draft) - 1);
    CHECK_EQ(build(NULL), OUTBOX_DONE);
    CHECK(!outbox_maybe_sent(&FS_USER, DRAFT));
    CHECK(outbox_settle(&FS_USER, &env, DRAFT, SMTP_MAYBE_SENT, false) == NULL);
    CHECK(outbox_maybe_sent(&FS_USER, DRAFT));
    CHECK(exists(DRAFT) && exists(env.eml));            // both kept
    CHECK(outbox_settle(&FS_USER, &env, DRAFT, SMTP_SENT, false) == NULL);   // sent later: all gone
    CHECK(!outbox_maybe_sent(&FS_USER, DRAFT) && !exists(DRAFT));
}

// A write the card refuses, in the words of fs_strerror() (#1371).
TEST(a_refused_write_says_the_cards_reason) {
    static const struct {
        fs_err_t err;
        const char *words;
    } c[] = {
        {FS_ROFS, "the message can't be written: the card is read-only after an error: "
                  "sd unmount, then sd mount"},
        {FS_NOMEM, "the message can't be written: not enough memory for the file system"},
    };
    for (size_t i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
        fresh_card();
        write_file(DRAFT, draft, sizeof(draft) - 1);
        fs_mem_fail(FS_MEM_WRITE, 1, c[i].err);
        CHECK_EQ(build(NULL), OUTBOX_FAILED);
        CHECK(!strcmp(outbox_build_error(b), c[i].words));
        no_holds_left();
    }
}

// Every file call goes as the cred it is given (the shell's that started the send): a build into
// root's /var/conf, its mark and its settle are refused to an SSH shell (FS_USER) and
// change nothing; the console's (FS_ROOT) go through, the stage in /var/conf/tmp.
#define CONF_DRAFT "/var/conf/d/hello"
#define CONF_OUT   "/var/conf/out"
TEST(the_send_goes_as_its_cred) {
    fresh_card();
    mkdir_("/var/conf");
    mkdir_("/var/conf/d");
    write_file(CONF_DRAFT, draft, sizeof(draft) - 1);
    mail_msg_opts_t o = opts();
    free(b);
    b = malloc(outbox_build_size());
    CHECK(outbox_build_start(b, &FS_USER, CONF_DRAFT, CONF_OUT, &o, &env));  // the read: allowed
    outbox_result_t r = OUTBOX_RUNNING;
    while (r == OUTBOX_RUNNING)
        r = outbox_build_step(b);
    CHECK_EQ(r, OUTBOX_FAILED);
    CHECK(!strcmp(outbox_build_error(b),
                  "the message can't be written: permission denied"));
    outbox_build_end(b);
    no_holds_left();
    CHECK(!exists(CONF_OUT));
    CHECK(!outbox_mark_inflight(&FS_USER, &env, CONF_DRAFT));
    CHECK(!exists(CONF_DRAFT ".maybe"));

    CHECK(outbox_build_start(b, &FS_ROOT, CONF_DRAFT, CONF_OUT, &o, &env));
    r = OUTBOX_RUNNING;
    while (r == OUTBOX_RUNNING)
        r = outbox_build_step(b);
    CHECK_EQ(r, OUTBOX_DONE);
    outbox_build_end(b);
    no_holds_left();
    CHECK(exists(env.eml) && !strncmp(env.eml, CONF_OUT "/", strlen(CONF_OUT) + 1));
    CHECK_EQ(files_in("/var/conf/tmp"), 0);
    CHECK(outbox_mark_inflight(&FS_ROOT, &env, CONF_DRAFT));
    CHECK(outbox_maybe_sent(&FS_USER, CONF_DRAFT));     // a look, not a change

    const char *left = outbox_settle(&FS_USER, &env, CONF_DRAFT, SMTP_SENT, false);
    CHECK(left && !strcmp(left, "the draft couldn't be removed"));
    CHECK(exists(CONF_DRAFT) && exists(CONF_DRAFT ".maybe") && exists(env.eml));
    CHECK(outbox_settle(&FS_USER, &env, CONF_DRAFT, SMTP_NOT_SENT, false) != NULL);
    CHECK(exists(env.eml) && exists(CONF_DRAFT ".maybe"));
    CHECK(outbox_settle(&FS_ROOT, &env, CONF_DRAFT, SMTP_SENT, false) == NULL);
    CHECK(!exists(CONF_DRAFT) && !exists(CONF_DRAFT ".maybe") && !exists(env.eml));
}

#ifdef SOS_EXT4_TWIN_TEST
// The power goes while the server's answer is awaited, or just after "sent" is settled: the draft
// that comes back has its mark (#1578).
static void cut_after_a_send(bool settled) {
    fresh_card();
    write_file(DRAFT, draft, sizeof(draft) - 1);
    CHECK_EQ(build(NULL), OUTBOX_DONE);
    fs_mem_ext4_record();
    CHECK(outbox_mark_inflight(&FS_USER, &env, DRAFT));
    unsigned marked = fs_mem_ext4_recorded();
    CHECK(marked > 0);
    printf("  the mark: %u card writes before the message goes out\n", marked);
    CHECK_EQ(send_built(), SMTP_S_READY);
    CHECK_EQ(srv.messages, 1);
    if (settled) {
        CHECK_EQ(smtp_outcome(&s), SMTP_SENT);
        CHECK(outbox_settle(&FS_USER, &env, DRAFT, SMTP_SENT, false) == NULL);
        CHECK(!exists(DRAFT));
        CHECK_EQ(fs_sync_all(), FS_OK);
    }
    unsigned n = fs_mem_ext4_recorded();
    for (unsigned k = marked; k <= n; k++) {
        fs_mem_ext4_cut(k);
        CHECK(!exists(DRAFT) || outbox_maybe_sent(&FS_USER, DRAFT));
    }
    CHECK_EQ(exists(DRAFT), !settled);
}

TEST(a_cut_while_the_answer_is_awaited_leaves_the_mark) {
    cut_after_a_send(false);
}

TEST(a_cut_after_sent_leaves_no_unmarked_draft) {
    cut_after_a_send(true);
}
#else

// The mark can't reach the card: not sent. A heap too short for the commit is no reason not to.
TEST(a_mark_that_does_not_reach_the_card) {
    fresh_card();
    write_file(DRAFT, draft, sizeof(draft) - 1);
    CHECK_EQ(build(NULL), OUTBOX_DONE);
    fs_mem_fail(FS_MEM_SYNC, 1, FS_IO);
    CHECK(!outbox_mark_inflight(&FS_USER, &env, DRAFT));
    fs_mem_fail(FS_MEM_SYNC, 0, FS_OK);
    CHECK(outbox_settle(&FS_USER, &env, DRAFT, SMTP_NOT_SENT, false) == NULL);
    CHECK(exists(DRAFT) && !outbox_maybe_sent(&FS_USER, DRAFT));
    fs_mem_fail(FS_MEM_SYNC, 1, FS_NOMEM);
    CHECK(outbox_mark_inflight(&FS_USER, &env, DRAFT));
    fs_mem_fail(FS_MEM_SYNC, 0, FS_OK);
    CHECK(outbox_maybe_sent(&FS_USER, DRAFT));
    fs_mem_fail(FS_MEM_OPEN, 1, FS_ROFS);       // "maybe sent": the mark is there, nothing to write
    CHECK(outbox_settle(&FS_USER, &env, DRAFT, SMTP_MAYBE_SENT, false) == NULL);
    fs_mem_fail(FS_MEM_OPEN, 0, FS_OK);
    CHECK(outbox_maybe_sent(&FS_USER, DRAFT));
}
#endif

TEST_MAIN(
#ifdef SOS_EXT4_TWIN_TEST
    RUN(a_cut_while_the_answer_is_awaited_leaves_the_mark);
    RUN(a_cut_after_sent_leaves_no_unmarked_draft);
#else
    RUN(a_mark_that_does_not_reach_the_card);
#endif
    RUN(a_build);
    RUN(a_big_body_in_bounded_steps);
    RUN(drafts_it_refuses);
    RUN(the_draft_is_held_during_the_build);
    RUN(stopped_mid_build);
    RUN(a_card_change_mid_build_leaves_no_holds);
    RUN(a_source_never_opened_closes_as_nothing);
    RUN(a_reply_keeps_in_reply_to);
    RUN(sent_and_settled);
    RUN(an_open_copy_is_reported_left);
    RUN(a_source_read_to_its_end_lets_go);
    RUN(a_changed_message_isnt_sent);
    RUN(maybe_sent_marks_the_draft);
    RUN(the_mark_is_made_before_the_send);
    RUN(a_draft_held_open_keeps_its_mark);
    RUN(a_draft_edited_meanwhile_is_kept);
    RUN(a_refused_write_says_the_cards_reason);
    RUN(the_send_goes_as_its_cred);
)
