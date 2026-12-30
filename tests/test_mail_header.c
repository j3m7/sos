// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/header.c: header fields and dates for `mail list`.

#include <stdio.h>
#include <string.h>

#include "proto/header.h"

#include "test.h"

static const char hdr[] =
    "Return-Path: <a@example.com>\r\n"
    "Subject: a long subject\r\n"
    " that goes on\r\n"
    "\tand on\r\n"
    "from:   Ann <ann@example.com>  \r\n"
    "Date: Tue, 29 Nov 2026 12:34:56 -0800\r\n"
    "\r\n"
    "Subject: not a header field: the body\r\n";

TEST(fields) {
    char out[128];
    CHECK(mail_header_field(hdr, strlen(hdr), "Subject", out, sizeof(out)));
    CHECK(!strcmp(out, "a long subject that goes on\tand on"));
    CHECK(mail_header_field(hdr, strlen(hdr), "From", out, sizeof(out)));
    CHECK(!strcmp(out, "Ann <ann@example.com>"));
    CHECK(!mail_header_field(hdr, strlen(hdr), "To", out, sizeof(out)));
    CHECK(!mail_header_field(hdr, strlen(hdr), "Subj", out, sizeof(out)));
    char small[6];
    CHECK(mail_header_field(hdr, strlen(hdr), "Subject", small, sizeof(small)));
    CHECK(!strcmp(small, "a lon"));
    static const char lf[] = "Subject: plain\nFrom: x\n\nbody";        // LF only
    CHECK(mail_header_field(lf, strlen(lf), "From", out, sizeof(out)) && !strcmp(out, "x"));
    CHECK(mail_header_field("Subject:", 8, "Subject", out, sizeof(out)) && !out[0]);
    CHECK(!mail_header_field("Subject", 7, "Subject", out, sizeof(out)));
    CHECK(mail_header_field("Subject: a \0 \0b \0", 17, "Subject", out, sizeof(out)));
    CHECK(!strcmp(out, "a  b"));                                // NULs dropped, then trimmed
}

TEST(dates) {
    int64_t t;
    CHECK(mail_date_parse("Tue, 29 Nov 2026 12:34:56 -0800", &t));
    CHECK_EQ(t, 1795984496);                            // 2026-11-29 20:34:56 UTC
    CHECK(mail_date_parse("29 Nov 2026 20:34 +0000", &t));
    CHECK_EQ(t, 1795984440);
    CHECK(mail_date_parse("Sun, 1 Mar 2026 00:00:00 GMT", &t));
    CHECK_EQ(t, 1772323200);
    CHECK(mail_date_parse("1 Mar 2026 00:00:00 EST (Eastern)", &t));
    CHECK_EQ(t, 1772323200 + 5 * 3600);
    CHECK(mail_date_parse("1 Mar 26 00:00:00 +0000", &t));                     // 2-digit year
    CHECK_EQ(t, 1772323200);
    CHECK(mail_date_parse("31 Dec 2026 23:59:60 +0000", &t));                  // leap second
    CHECK(!mail_date_parse("31 Feb 2026 00:00:00 +0000", &t));
    CHECK(!mail_date_parse("29 Foo 2026 00:00:00 +0000", &t));
    CHECK(!mail_date_parse("29 Nov 2026 24:00:00 +0000", &t));
    CHECK(!mail_date_parse("29 Nov 2026 12:00:00 +0060", &t));
    CHECK(!mail_date_parse("29 Nov 2026 12:00:00 XYZ", &t));
    CHECK(!mail_date_parse("", &t));
    CHECK(!mail_date_parse("yesterday", &t));
}

int main(void) {
    RUN(fields);
    RUN(dates);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
