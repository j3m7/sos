// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/settings.c: an account's settings as somebody may have typed them.

#include <stdio.h>
#include <string.h>

#include "settings.h"
#include "test.h"

static settings_t s;
static unsigned line;
static const char *parse(const char *text) { return settings_parse("work", text, strlen(text), &s, &line); }

static void wrong(const char *text, unsigned at) {
    const char *why = parse(text);
    CHECK(why != NULL);
    if (line != at)
        printf("  \"%s\": line %u, not %u (%s)\n", text, line, at, why ? why : "right");
    CHECK_EQ(line, at);
}

TEST(what_is_right) {
    CHECK(!parse("imap = IMAP.example.com\nuser = me@example.com\n"));
    CHECK(!strcmp(s.imap, "imap.example.com") && s.imap_port == 993 && s.cap == 500);
    CHECK(!strcmp(s.user, "me@example.com") && !strcmp(s.secret, "work"));
    CHECK(!parse("# mine\r\n\r\n  cap=2000 \r\nuser=a=b\r\n\tsecret = other\r\nimap = h:1993"));
    CHECK(!strcmp(s.imap, "h") && s.imap_port == 1993 && s.cap == 2000);
    CHECK(!strcmp(s.user, "a=b") && !strcmp(s.secret, "other"));
}

TEST(what_sends) {
    CHECK(!parse("imap = a\nuser = b\n") && !s.smtp[0] && !s.from[0] && s.append);
    CHECK(!parse("imap = a\nuser = me@example.com\nsmtp = Smtp.example.com\n"));
    CHECK(!strcmp(s.smtp, "smtp.example.com") && s.smtp_port == 465 && !s.starttls && s.append);
    CHECK(!strcmp(s.from, "me@example.com"));
    CHECK(!parse("imap = a\nuser = me@example.com\nsmtp = b:587\n") && s.smtp_port == 587 && s.starttls);
    CHECK(!parse("smtp-security = tls\nimap = a\nuser = me@example.com\nsmtp = b:587\n") && !s.starttls);
    CHECK(!parse("imap = a\nuser = me@example.com\nsmtp = b\nsmtp-security = starttls\n") && s.smtp_port == 587 && s.starttls);
    CHECK(!parse("smtp-security = starttls\nimap = a\nuser = me@example.com\nsmtp = b:465\n") && s.smtp_port == 465 && s.starttls);
    CHECK(!parse("smtp-security = tls\nimap = a\nuser = me@example.com\nsmtp = b\n") && s.smtp_port == 465 && !s.starttls);
    CHECK(!parse("imap = imap.gmail.com\nuser = me@example.com\nsmtp = b\n") && !s.append);
    CHECK(!parse("sent = append\nimap = imap.gmail.com\nuser = me@example.com\nsmtp = b\n") && s.append);
    CHECK(!parse("sent = server\nimap = a\nuser = b\nsmtp = b\nfrom = you@example.org\n") && !s.append);
    CHECK(!strcmp(s.from, "you@example.org"));
    wrong("imap = a\nuser = b\nsmtp = b\n", 0);      // whose mail would it be?
    wrong("smtp = a b\n", 1);
    wrong("smtp-security = none\n", 1);
    wrong("sent = \n", 1);
    wrong("from = me\n", 1);
    wrong("from = Me <me@example.com>\n", 1);
}

TEST(what_is_wrong) {
    wrong("", 0);
    wrong("user = a\n", 0);
    wrong("imap = a\n", 0);
    wrong("imap = a\nuser = b\nimap = a\n", 3);
    wrong("imap = a\nport = 5\n", 2);
    wrong("imap\n", 1);
    wrong("imap = \n", 1);
    wrong("imap = a b\n", 1);
    wrong("imap = a:0\n", 1);
    wrong("imap = a:65536\n", 1);
    wrong("imap = a:99999999999999\n", 1);
    wrong("imap = a:\n", 1);
    wrong("\ncap = 0\n", 2);
    wrong("cap = 2001\n", 1);
    wrong("cap = -1\n", 1);
    wrong("user = a b\n", 1);
    wrong("user = \x1b[31m\n", 1);
    wrong("secret = a-name-that-is-far-too-long-for-it\n", 1);
    char text[400];
    memset(text, 'x', sizeof text);
    text[sizeof text - 1] = '\0';
    wrong(text, 1);
    memcpy(text, "imap = ", 7);
    text[7 + 64] = '\0';
    wrong(text, 1);
    text[7 + 63] = '\0';
    CHECK(parse(text) && line == 0);            // only the user is missing
    memcpy(text, "user = ", 7);
    memset(text + 7, 'x', 129);
    text[7 + 129] = '\0';
    wrong(text, 1);
    CHECK(settings_parse("work", "imap = a\0\nuser = b\n", 19, &s, &line) != NULL);
}

TEST(names) {
    CHECK(settings_name_ok("work-2") && settings_name_ok("abcdefghijklmnop"));
    CHECK(!settings_name_ok("") && !settings_name_ok("abcdefghijklmnopq") && !settings_name_ok("_state"));
    CHECK(!settings_name_ok("..") && !settings_name_ok("a/b") && !settings_name_ok("Work"));
}

TEST_MAIN(RUN(what_is_right); RUN(what_sends); RUN(what_is_wrong); RUN(names);)
