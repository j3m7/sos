// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/maildir.c: message file names (email-sync.md §4, P2).

#include <stdio.h>
#include <string.h>

#include "mail/imap.h"
#include "mail/maildir.h"

#include "test.h"

TEST(names) {
    char out[MAIL_FILE_NAME_MAX + 1];
    CHECK(mail_maildir_name(4392, 626565732, 0, out, sizeof(out)) > 0);
    CHECK(!strcmp(out, "4392.626565732.sos;2,"));
    mail_maildir_name(1, 2, IMAP_FLAG_SEEN | IMAP_FLAG_FLAGGED | IMAP_FLAG_ANSWERED, out,
                      sizeof(out));
    CHECK(!strcmp(out, "1.2.sos;2,FRS"));
    CHECK(mail_maildir_name(UINT32_MAX, UINT32_MAX, 0x1f, out, sizeof(out)) ==
          strlen("4294967295.4294967295.sos;2,DFRST"));
    CHECK(!strcmp(out, "4294967295.4294967295.sos;2,DFRST"));
    CHECK_EQ(mail_maildir_name(0, 2, 0, out, sizeof(out)), 0);
    CHECK_EQ(mail_maildir_name(1, 0, 0, out, sizeof(out)), 0);
    CHECK_EQ(mail_maildir_name(1, 2, 0, out, 5), 0);
    CHECK(mail_maildir_name(1, 2, IMAP_FLAG_RECENT, out, sizeof(out)) > 0);    // \Recent: none
    CHECK(!strcmp(out, "1.2.sos;2,"));
}

TEST(parse) {
    uint32_t uid, uv;
    CHECK(mail_maildir_parse("4392.626565732.sos;2,FS", &uid, &uv));
    CHECK_EQ(uid, 4392);
    CHECK_EQ(uv, 626565732);
    CHECK(mail_maildir_parse("4294967295.1.sos;2,", &uid, &uv));
    CHECK(!mail_maildir_parse("4294967296.1.sos;2,", &uid, &uv));       // over 32 bits
    CHECK(!mail_maildir_parse("0.1.sos;2,", &uid, &uv));
    CHECK(!mail_maildir_parse("01.1.sos;2,", &uid, &uv));
    CHECK(!mail_maildir_parse("1.1.sos:2,S", &uid, &uv));               // ':' isn't ours
    CHECK(!mail_maildir_parse("1.1.sos;2,SF", &uid, &uv));              // out of order
    CHECK(!mail_maildir_parse("1.1.sos;2,SS", &uid, &uv));
    CHECK(!mail_maildir_parse("1.1.sos;2,X", &uid, &uv));
    CHECK(!mail_maildir_parse("1.1.other;2,", &uid, &uv));
    CHECK(!mail_maildir_parse("1.sos;2,", &uid, &uv));
    char out[MAIL_FILE_NAME_MAX + 1];
    for (unsigned f = 0; f < 32; f++) {                                 // every name round-trips
        mail_maildir_name(77, 88, f, out, sizeof(out));
        CHECK(mail_maildir_parse(out, &uid, &uv) && uid == 77 && uv == 88);
        CHECK_EQ(mail_maildir_flags(out), f);
    }
    CHECK_EQ(mail_maildir_flags("1.1.sos;2,SF"), 0);                    // not a name of ours
    CHECK_EQ(mail_maildir_flags("notes.txt"), 0);
}

int main(void) {
    RUN(names);
    RUN(parse);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
