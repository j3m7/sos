// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/folderlist.c: the server's folders kept on the card (mail-reader-2.md §2).

#include <stdio.h>
#include <string.h>

#include "proto/folderlist.h"
#include "proto/imap.h"

#include "test.h"

static mail_flist_item_t items[MAIL_FLIST_MAX];
static char text[MAIL_FLIST_FILE_MAX + 600];
static size_t used;
static bool more;

static void begin(void) {
    used = strlen(MAIL_FLIST_HEADER);
    memcpy(text, MAIL_FLIST_HEADER, used);
}

static bool add(unsigned attrs, char delim, const char *name, size_t n) {
    char line[MAIL_FLIST_LINE_MAX];
    size_t k = mail_flist_line(line, attrs, delim, name, n);
    memcpy(text + used, line, k);
    used += k;
    return k != 0;
}

static int parse_text(const char *s) {
    return mail_flist_parse(s, strlen(s), items, &more);
}

TEST(what_is_written_parses_back) {
    begin();
    CHECK_EQ(mail_flist_parse(text, used, items, &more), 0);           // a server with no folders
    CHECK(add(IMAP_LIST_HASNOCHILDREN, '/', "INBOX", 5));
    CHECK(add(IMAP_LIST_TRASH | IMAP_LIST_NOSELECT, '.', "[Gmail]/Trash bin", 17));
    CHECK(add(0, '\0', "Archiv&AOQ-", 11));
    CHECK(add(0, '\xff', "\xc3\xa4", 2));                       // bytes over 0x7f stay as sent
    static const char want[] = "SOSFLD1\n0008 2f INBOX\n0801 2e [Gmail]/Trash bin\n";
    CHECK(!memcmp(text, want, sizeof(want) - 1));
    CHECK_EQ(mail_flist_parse(text, used, items, &more), 4);
    CHECK_EQ(items[1].attrs, IMAP_LIST_TRASH | IMAP_LIST_NOSELECT);
    CHECK_EQ(items[1].delim, '.');
    CHECK_EQ(items[1].len, 17);
    CHECK(!memcmp(text + items[1].off, "[Gmail]/Trash bin", 17));
    CHECK_EQ(items[2].delim, '\0');
    CHECK_EQ(items[3].delim, '\xff');
}

TEST(names_the_file_does_not_take_are_left_out) {
    char longest[IMAP_TOKEN_MAX + 1];
    memset(longest, 'x', sizeof(longest));
    begin();
    CHECK(!add(0, '/', "", 0));
    CHECK(!add(0, '/', "a\nb", 3));
    CHECK(!add(0, '/', "a\0b", 3));
    CHECK(!add(0, '/', "a\x7f", 2));
    CHECK(!add(0, '/', longest, sizeof(longest)));
    CHECK(add(0, '/', longest, IMAP_TOKEN_MAX));
    CHECK_EQ(mail_flist_parse(text, used, items, &more), 1);
    CHECK_EQ(items[0].len, IMAP_TOKEN_MAX);
}

TEST(the_most_a_sync_holds_fits) {
    begin();
    for (unsigned i = 0; i < MAIL_FLIST_MAX; i++) {             // 8,192 bytes of names
        char name[64];
        memset(name, 'a', sizeof(name));
        CHECK(add(0xfff, '/', name, i < 192 ? 41 : 40));
    }
    CHECK_EQ(mail_flist_parse(text, used, items, &more), MAIL_FLIST_MAX);
    CHECK(!more);
    memcpy(text + used, "+\n", 2);                              // and the server has others
    used += 2;
    CHECK_EQ(used, MAIL_FLIST_FILE_MAX);
    CHECK_EQ(mail_flist_parse(text, used, items, &more), MAIL_FLIST_MAX);
    CHECK(more);
    CHECK_EQ(items[MAIL_FLIST_MAX - 1].off + 41 + 2, MAIL_FLIST_FILE_MAX);
    begin();
    for (unsigned i = 0; i <= MAIL_FLIST_MAX; i++)
        CHECK(add(0, '/', "a", 1));
    CHECK_EQ(mail_flist_parse(text, used, items, &more), -1);          // a folder too many
}

TEST(a_file_that_breaks_a_rule_is_no_list) {
    static const char *const bad[] = {
        "", "SOSFLD1", "SOSFLD2\n0000 2f a\n",                  // the header
        "SOSFLD1\n0000 2f a",                                   // cut in its last line
        "SOSFLD1\n0000 2f a\n000",
        "SOSFLD1\n\n", "SOSFLD1\n0000 2f \n",                   // no name
        "SOSFLD1\n000A 2f a\n", "SOSFLD1\n0000 2F a\n",         // upper-case digits
        "SOSFLD1\n00002f  a\n", "SOSFLD1\n0000 2f\ta\n",
        "SOSFLD1\n+\n0000 2f a\n", "SOSFLD1\n+\n+\n", "SOSFLD1\n+",
        "SOSFLD1\n0000 2f a\r\n", "SOSFLD1\n0000 2f a\x7f\n",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK_EQ(parse_text(bad[i]), -1);
    CHECK_EQ(mail_flist_parse("SOSFLD1\n0000 2f a\0b\n", 20, items, &more), -1);
    begin();
    memcpy(text + used, "0000 2f ", 8);                         // a name of 256 bytes
    memset(text + used + 8, 'x', IMAP_TOKEN_MAX + 1);
    text[used + 8 + IMAP_TOKEN_MAX + 1] = '\n';
    CHECK_EQ(mail_flist_parse(text, used + 8 + IMAP_TOKEN_MAX + 2, items,
                              &more), -1);
}

int main(void) {
    RUN(what_is_written_parses_back);
    RUN(names_the_file_does_not_take_are_left_out);
    RUN(the_most_a_sync_holds_fits);
    RUN(a_file_that_breaks_a_rule_is_no_list);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
