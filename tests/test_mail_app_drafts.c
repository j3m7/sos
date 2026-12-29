// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/drafts.c: drafts made of other people's messages, the list of them, and the message that a sent one marks. Over files in
// a directory of its own. tests/write.sh there has the rest, with the screen.

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "drafts.h"
#include "test.h"

static char dir[40], cur[100], message[200], note[128], name[DRAFTS_NAME];
static const char *const self[2] = { "ann@example.com", "ann" };

static bool exists(const char *path) { return access(path, F_OK) == 0; }
static void put(const char *path, const char *text, size_t n) {
    FILE *f = fopen(path, "w");
    CHECK(f && fwrite(text, 1, n, f) == n);
    if (f)
        fclose(f);
}
static const char *draft(const char *which, const char *end) {
    static char path[4][200];
    static int i;
    i = (i + 1) % 4;
    snprintf(path[i], sizeof path[i], "%s/_drafts/work/%s%s", dir, which, end);
    return path[i];
}
// The draft's text, up to the next call.
static const char *text_of(const char *which) {
    static char all[200000];
    FILE *f = fopen(draft(which, ""), "r");
    size_t n = f ? fread(all, 1, sizeof all - 1, f) : 0;
    if (f)
        fclose(f);
    all[n] = '\0';
    return all;
}
static bool has(const char *what) { return strstr(text_of(name), what) != NULL; }
// Whether the program would send it but for its address.
static bool good(const char *which) {
    static draft_t d;
    static draft_rcpt_t to[DRAFT_RCPT_MAX];
    const char *text = text_of(which);
    draft_init(&d, to, DRAFT_RCPT_MAX, NULL, NULL);
    return draft_feed(&d, text, strlen(text)) && d.in_body && !d.error[0];
}

static void start(void) {
    char cmd[300];
    snprintf(cmd, sizeof cmd, "rm -rf '%s' && mkdir -p '%s/work/cur' '%s/work/.Sent/cur'", dir, dir, dir);
    CHECK(system(cmd) == 0);
    snprintf(cur, sizeof cur, "%s/work/cur", dir);
    snprintf(message, sizeof message, "%s/3.7.sos:2,S", cur);
}
static const char *make(draft_make_t what) { return drafts_make(dir, "work", what, message, false, self, name, note, sizeof note); }
static void write_message(const char *text) { put(message, text, strlen(text)); }

TEST(names) {
    CHECK(drafts_name_ok("draft-1") && drafts_name_ok("a_b"));
    CHECK(!drafts_name_ok("") && !drafts_name_ok("../a") && !drafts_name_ok("a.re") && !drafts_name_ok("A") && !drafts_name_ok("a b"));
    CHECK(drafts_name_ok("abcdefghijklmnopqrstuvwxyz012345") && !drafts_name_ok("abcdefghijklmnopqrstuvwxyz0123456"));
}

TEST(a_new_one) {
    start();
    CHECK(!drafts_make(dir, "work", DRAFT_NEW, "", false, self, name, note, sizeof note));
    CHECK(!strcmp(name, "draft-1") && !note[0]);
    CHECK(!strcmp(text_of(name), "To: \nCc: \nBcc: \nSubject: \n\n"));
    CHECK(!exists(draft(name, ".re")));
    // What an earlier one of that name left isn't this one's.
    put(draft("draft-2", ".re"), "x", 1);
    put(draft("draft-2", ".maybe"), "x", 1);
    CHECK(!drafts_make(dir, "work", DRAFT_NEW, "", false, self, name, note, sizeof note));
    CHECK(!strcmp(name, "draft-2") && !exists(draft(name, ".re")) && !exists(draft(name, ".maybe")));
    for (int i = 3; i <= DRAFTS_MAX; i++)
        CHECK(!drafts_make(dir, "work", DRAFT_NEW, "", false, self, name, note, sizeof note));
    CHECK(strstr(drafts_make(dir, "work", DRAFT_NEW, "", false, self, name, note, sizeof note), "99 drafts"));
    static drafts_row_t row[DRAFTS_MAX];
    CHECK(drafts_list(dir, "work", row, DRAFTS_MAX) == DRAFTS_MAX && !strcmp(row[9].name, "draft-10") && !strcmp(row[1].name, "draft-2"));
    CHECK(drafts_list(dir, "nobody", row, DRAFTS_MAX) == 0);
}

TEST(from_hostile_messages) {
    start();
    static char big[300000];
    // Nothing of a header, a header alone, a field that isn't the draft's, controls, a line of a field's that would be a new field.
    static const char *const bad[] = { "", "\n", "\n\n", "x", "From", "From:", "From: \r\n\r\n", "Subject: a\r\n b\rBcc: eve@example.org\r\n\r\nx",
                                       "From: =?utf-8?Q?a=0ABcc:_eve@example.org?= <b@example.org>\r\nSubject: =?utf-8?Q?a=0ABcc:_eve@example.org=1b[2J?=\r\n\r\n\x1b[2Jtext\x7f\r\n",
                                       "Content-Type: multipart/mixed; boundary=a\r\n\r\n--a\r\n\r\n--a--", "Content-Type: image/png\r\n\r\nx" };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++)
        for (draft_make_t what = DRAFT_REPLY; what <= DRAFT_FORWARD; what++) {
            write_message(bad[i]);
            CHECK(!make(what));
            CHECK(good(name));
            CHECK(!strstr(text_of(name), "\nBcc: eve") && !strchr(text_of(name), 0x1b) && !strchr(text_of(name), 0x7f));
            CHECK(drafts_remove(draft(name, "")) && !exists(draft(name, "")) && !exists(draft(name, ".re")));
        }
    // Fields and a text that are too large: cut, on a character.
    size_t n = (size_t)sprintf(big, "Message-ID: <a@b>\r\nContent-Type: text/plain; charset=utf-8\r\nFrom: b@example.org\r\nTo: ");
    for (int i = 0; i < 300; i++)
        n += (size_t)sprintf(big + n, "someone%d@example.org,\r\n ", i);
    n += (size_t)sprintf(big + n, "x@example.org\r\nSubject: ");
    for (int i = 0; i < 900; i++)
        n += (size_t)sprintf(big + n, "ü");
    n += (size_t)sprintf(big + n, "\r\n\r\ny");
    while (n < 260000)
        n += (size_t)sprintf(big + n, "üüüüüüüüüüüüüüüüüüüüüüüüüüüüüüüü\r\n");
    for (draft_make_t what = DRAFT_REPLY; what <= DRAFT_FORWARD; what++) {
        put(message, big, n);
        CHECK(!make(what) && good(name) && strstr(note, "not all of"));
        size_t len = strlen(text_of(name));
        CHECK(len > 90000 && len < 120000);
        CHECK(drafts_remove(draft(name, "")));
    }
    unlink(message);
    CHECK(strstr(make(DRAFT_REPLY), "another program") && !exists(draft("draft-1", "")));
}

TEST(replies_and_marks) {
    start();
    write_message("From: Bo <bo@example.org>\r\nTo: ann@example.com, eve@example.net\r\nSubject: Lunch\r\nMessage-ID: <l@example.org>\r\n\r\nAt twelve?\r\n");
    CHECK(!make(DRAFT_REPLY) && has("To: Bo <bo@example.org>\n") && has("Subject: Re: Lunch\n") && has("> At twelve?") && !has("eve@"));
    CHECK(exists(draft(name, ".re")));
    CHECK(!make(DRAFT_REPLY_ALL) && has("Cc: eve@example.net\n") && !has("ann@"));
    CHECK(!make(DRAFT_FORWARD) && has("Subject: Fwd: Lunch\n") && has("From: Bo <bo@example.org>\n") && has("\nAt twelve?") && !exists(draft(name, ".re")));
    static drafts_row_t row[DRAFTS_MAX];
    put(draft("draft-2", ".maybe"), "x", 1);
    CHECK(drafts_list(dir, "work", row, DRAFTS_MAX) == 3);
    CHECK(!strcmp(row[1].to, "bo@example.org") && row[1].more == 1 && !strcmp(row[1].subject, "Re: Lunch") && row[1].maybe && !row[0].maybe);
    CHECK(!row[2].to[0]);

    // Marked once, whatever other flags it has got; not again; nothing for a draft that is no reply or answers another one.
    char now[200];
    snprintf(now, sizeof now, "%s/3.7.sos:2,FS", cur);
    CHECK(!rename(message, now));
    CHECK(strstr(drafts_answered(dir, "work", draft("draft-1", ""), "<other@example.org>"), "another message") && exists(now));
    CHECK(!drafts_answered(dir, "work", draft("draft-3", ""), "") && exists(now));
    CHECK(!drafts_answered(dir, "work", draft("draft-1", ""), "<l@example.org>") && !exists(now));
    snprintf(now, sizeof now, "%s/3.7.sos:2,FRS", cur);
    CHECK(exists(now) && !drafts_answered(dir, "work", draft("draft-1", ""), "<l@example.org>") && exists(now));
    put(message, "x", 1);
    unlink(now);
    snprintf(now, sizeof now, "%s/3.7.sos:2,F", cur);
    put(now, "x", 1);
    CHECK(strstr(drafts_answered(dir, "work", draft("draft-1", ""), "<l@example.org>"), "two files") && exists(message) && exists(now));
    unlink(now);
    unlink(message);
    CHECK(!strcmp(drafts_answered(dir, "work", draft("draft-1", ""), "<l@example.org>"), "it has gone"));
    put(draft("draft-1", ".re"), "no mark", 7);
    CHECK(drafts_answered(dir, "work", draft("draft-1", ""), "<l@example.org>") != NULL);

    // One in another folder.
    snprintf(message, sizeof message, "%s/work/.Sent/cur/9.8.sos:2,", dir);
    write_message("From: ann@example.com\r\nTo: bo@example.org\r\nMessage-ID: <m@example.com>\r\n\r\nx\r\n");
    CHECK(!make(DRAFT_REPLY) && has("To: bo@example.org\n"));
    CHECK(!drafts_answered(dir, "work", draft(name, ""), "<m@example.com>"));
    snprintf(now, sizeof now, "%s/work/.Sent/cur/9.8.sos:2,R", dir);
    CHECK(exists(now));
}

static void set_up(void) { snprintf(dir, sizeof dir, "mail_app_drafts.%d", (int)getpid()); }
static void clear_up(void) {
    char cmd[100];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    CHECK(system(cmd) == 0);
}

TEST_MAIN(set_up(); RUN(names); RUN(a_new_one); RUN(from_hostile_messages); RUN(replies_and_marks); clear_up();)
