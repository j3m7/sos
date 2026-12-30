// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/maildir.c: message file names (email-sync.md §4, P2).

#include <stdio.h>
#include <string.h>

#include "proto/imap.h"
#include "proto/maildir.h"

#include "test.h"

TEST(names) {
    char out[MAIL_FILE_NAME_MAX + 1];
    CHECK(mail_maildir_name(4392, 626565732, 0, out, sizeof(out)) > 0);
    CHECK(!strcmp(out, "4392.626565732.sos:2,"));
    mail_maildir_name(1, 2, IMAP_FLAG_SEEN | IMAP_FLAG_FLAGGED | IMAP_FLAG_ANSWERED, out,
                      sizeof(out));
    CHECK(!strcmp(out, "1.2.sos:2,FRS"));
    CHECK(mail_maildir_name(UINT32_MAX, UINT32_MAX, 0x1f, out, sizeof(out)) ==
          strlen("4294967295.4294967295.sos:2,DFRST"));
    CHECK(!strcmp(out, "4294967295.4294967295.sos:2,DFRST"));
    CHECK_EQ(mail_maildir_name(0, 2, 0, out, sizeof(out)), 0);
    CHECK_EQ(mail_maildir_name(1, 0, 0, out, sizeof(out)), 0);
    CHECK_EQ(mail_maildir_name(1, 2, 0, out, 5), 0);
    CHECK(mail_maildir_name(1, 2, IMAP_FLAG_RECENT, out, sizeof(out)) > 0);    // \Recent: none
    CHECK(!strcmp(out, "1.2.sos:2,"));
}

TEST(parse) {
    uint32_t uid, uv;
    CHECK(mail_maildir_parse("4392.626565732.sos:2,FS", &uid, &uv));
    CHECK_EQ(uid, 4392);
    CHECK_EQ(uv, 626565732);
    CHECK(mail_maildir_parse("4294967295.1.sos:2,", &uid, &uv));
    CHECK(!mail_maildir_parse("4294967296.1.sos:2,", &uid, &uv));       // over 32 bits
    CHECK(!mail_maildir_parse("0.1.sos:2,", &uid, &uv));
    CHECK(!mail_maildir_parse("01.1.sos:2,", &uid, &uv));
    CHECK(!mail_maildir_parse("1.1.sos;2,S", &uid, &uv));               // ';' was FAT's
    CHECK(!mail_maildir_parse("1.1.sos:2,SF", &uid, &uv));              // out of order
    CHECK(!mail_maildir_parse("1.1.sos:2,SS", &uid, &uv));
    CHECK(!mail_maildir_parse("1.1.sos:2,X", &uid, &uv));
    CHECK(!mail_maildir_parse("1.1.other:2,", &uid, &uv));
    CHECK(!mail_maildir_parse("1.sos:2,", &uid, &uv));
    char out[MAIL_FILE_NAME_MAX + 1];
    for (unsigned f = 0; f < 32; f++) {                                 // every name round-trips
        mail_maildir_name(77, 88, f, out, sizeof(out));
        CHECK(mail_maildir_parse(out, &uid, &uv) && uid == 77 && uv == 88);
        CHECK(!mail_maildir_old(out));
    }
}

// The names an SOS from before #1230 gave its message files: known, so that they are refused and
// never taken for someone's own files or for this form's.
TEST(the_names_before) {
    CHECK(mail_maildir_old("4392.626565732.sos;2,FS"));
    CHECK(mail_maildir_old("1.1.sos;2,"));
    CHECK(mail_maildir_old("4294967295.4294967295.sos;2,DFRST"));
    CHECK(!mail_maildir_old("1.1.sos:2,S"));                            // this form's
    CHECK(!mail_maildir_old("1.1.sos;2,SF"));                           // not a name SOS made
    CHECK(!mail_maildir_old("0.1.sos;2,"));
    CHECK(!mail_maildir_old("1700000000.M12P0.host;2,S"));              // another program's
    CHECK(!mail_maildir_old("notes.txt") && !mail_maildir_old(""));
}

int main(void) {
    RUN(names);
    RUN(parse);
    RUN(the_names_before);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
