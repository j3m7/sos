// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/folder.c: server folder names as Maildir++ directory names (email-sync.md §4).

#include <stdio.h>
#include <string.h>

#include "mail/folder.h"
#include "mail/imap.h"

#include "test.h"

#include "fs_fold_fat.h"

static char out[MAIL_FOLDER_MAX + 1];

static const char *map(const char *name, char delim) {
    return mail_folder_map(name, strlen(name), delim, out, sizeof(out));
}

static bool maps_to(const char *name, char delim, const char *want) {
    const char *err = map(name, delim);
    if (err || strcmp(out, want) != 0) {
        printf("  %s -> %s (%s), want %s\n", name, out, err ? err : "ok", want);
        return false;
    }
    return true;
}

TEST(inbox_is_the_maildir) {
    CHECK(maps_to("INBOX", '/', ""));
    CHECK(maps_to("inbox", '/', ""));
    CHECK(maps_to("InBoX", 0, ""));
    CHECK(maps_to("INBOX/Sub", '/', ".INBOX.Sub"));
    CHECK(maps_to("INBOXES", '/', ".INBOXES"));
}

TEST(levels_and_delimiters) {
    CHECK(maps_to("Sent", '/', ".Sent"));
    CHECK(maps_to("Work/2024/Q1", '/', ".Work.2024.Q1"));
    CHECK(maps_to("Work.2024", '.', ".Work.2024"));          // '.' as the server's delimiter
    CHECK(maps_to("Work.2024", '/', ".Work%2E2024"));        // '.' inside a name
    CHECK(maps_to("a/b", 0, ".a%2Fb"));                      // NIL: one level, '/' escaped
    CHECK(maps_to("[Gmail]/Sent Mail", '/', ".[Gmail].Sent Mail"));
    CHECK(map("a//b", '/') != NULL);                         // an empty level
    CHECK(map("/a", '/') != NULL);
    CHECK(map("a/", '/') != NULL);
    CHECK(out[0] == '\0');
}

TEST(escapes_keep_names_apart) {
    CHECK(maps_to("50%", '/', ".50%25"));
    CHECK(maps_to("a%2Eb", '/', ".a%252Eb"));                // stays apart from "a.b"
    CHECK(maps_to("x:y*z?", '/', ".x%3Ay%2Az%3F"));
    CHECK(maps_to("q\"<>|\\", '/', ".q%22%3C%3E%7C%5C"));
    CHECK(maps_to(" lead and trail ", '/', ".%20lead and trail%20"));
    CHECK(maps_to("..", '/', ".%2E%2E"));
    CHECK(maps_to("../certs", '/', ".%2E%2E.certs"));        // never leaves the Maildir
    CHECK(map("a\x01" "b", '/') != NULL);                    // not modified UTF-7 at all
}

TEST(modified_utf7) {
    CHECK(maps_to("Archiv&AOQ-", '/', ".Archiv\xc3\xa4"));
    CHECK(maps_to("&BB4EQgQ,BEAEMAQyBDsENQQ9BD0ESwQ1-", '/',
                  ".\xd0\x9e\xd1\x82\xd0\xbf\xd1\x80\xd0\xb0\xd0\xb2\xd0\xbb\xd0\xb5\xd0\xbd\xd0\xbd"
                  "\xd1\x8b\xd0\xb5"));
    CHECK(maps_to("A&-B", '/', ".A&B"));
    CHECK(map("bad&AOQ", '/') != NULL);                      // unterminated shift
    CHECK(map("&AGE-", '/') != NULL);                        // ASCII inside a shift
    char shown[64];
    CHECK(mail_folder_display("Archiv&AOQ-", 11, shown, sizeof(shown)));
    CHECK(!strcmp(shown, "Archiv\xc3\xa4"));
    CHECK(!mail_folder_display("bad&AOQ", 7, shown, sizeof(shown)));
    CHECK(!strcmp(shown, "bad&AOQ"));
}

TEST(length) {
    char name[300];
    memset(name, 'a', 254);
    name[254] = '\0';
    CHECK(map(name, '/') == NULL);                           // '.' + 254 = 255
    CHECK_EQ(strlen(out), 255);
    name[254] = 'a';
    name[255] = '\0';
    CHECK(map(name, '/') != NULL);                           // 256
    memset(name, '%', 100);                                  // escapes triple it
    name[100] = '\0';
    CHECK(map(name, '/') != NULL);
}

TEST(case_collisions) {
    CHECK(mail_folder_same(".Work", ".work"));
    CHECK(mail_folder_same(".WORK.Q1", ".work.q1"));
    CHECK(!mail_folder_same(".Work", ".Works"));
    CHECK(mail_folder_same(".\xc3\x84rger", ".\xc3\xa4rger"));                    // Ä ä
    CHECK(mail_folder_same(".\xd0\x9e\xd1\x82", ".\xd0\xbe\xd1\x82"));            // О о
    CHECK(mail_folder_same(".\xce\xa3", ".\xcf\x83"));                            // Σ σ
    CHECK(mail_folder_same(".\xc5\x81", ".\xc5\x82"));                            // Ł ł (odd run)
    CHECK(mail_folder_same(".\xc4\x8c", ".\xc4\x8d"));                            // Č č
    CHECK(mail_folder_same(".\xc5\xb8", ".\xc3\xbf"));                            // Ÿ ÿ
    CHECK(!mail_folder_same(".\xc3\x97", ".\xc3\xb7"));                           // × ÷
    CHECK(!mail_folder_same(".a%2Eb", ".a.b"));
    // Scripts beyond the first tables (#419 review): FatFs folds them, so must this.
    CHECK(mail_folder_same(".\xd4\xb1", ".\xd5\xa1"));                       // Armenian Ա ա
    CHECK(mail_folder_same(".\xef\xbc\xa1", ".\xef\xbd\x81"));              // full-width Ａ ａ
    CHECK(mail_folder_same(".\xc6\x87", ".\xc6\x88"));                       // Latin Ext-B Ƈ ƈ
    CHECK(mail_folder_same(".\xe2\xb2\x80", ".\xe2\xb2\x81"));              // Coptic Ⲁ ⲁ
    CHECK(!mail_folder_same(".\xf0\x90\x90\x80", ".\xf0\x90\x90\xa8"));    // Deseret: not folded by FatFs
    CHECK(mail_folder_same("", ""));
}

// What a sync pushes to, from LIST's packed names (no NUL between them: the #441 board run's bug).
TEST(picking_trash_and_targets) {
    static const char packed[] = "TrashTrash2[Gmail]/TrashArchiveArch\r\nAll";
    mail_list_entry_t l[] = {
        {packed + 0, 5, 0},                             // "Trash", no mark
        {packed + 5, 6, 0},                             // "Trash2"
        {packed + 11, 13, IMAP_LIST_TRASH},             // "[Gmail]/Trash", marked
        {packed + 24, 7, 0},                            // "Archive"
        {packed + 31, 6, 0},                            // "Arch\r\n"
        {packed + 37, 3, IMAP_LIST_NOSELECT},           // "All", holds only folders
    };
    const char *wanted[] = {"Archive", "Arch", "Trash2", "All", "Missing", "Arch\r\n", NULL};
    int trash, idx[7];
    bool marked;
    mail_folder_pick(l, 6, wanted, 7, &trash, &marked, idx);
    CHECK_EQ(trash, 2);                                 // the marked one, over a name match
    CHECK(marked);
    CHECK_EQ(idx[0], 3);
    CHECK_EQ(idx[1], -1);                               // a prefix of "Archive": not it
    CHECK_EQ(idx[2], 1);
    CHECK_EQ(idx[3], -1);                               // holds only folders
    CHECK_EQ(idx[4], -1);
    CHECK_EQ(idx[5], -1);                               // CR/LF never chosen
    CHECK_EQ(idx[6], -1);
    l[2].attrs = 0;                                     // no mark: by name, "Trash" first
    mail_folder_pick(l, 6, wanted, 0, &trash, &marked, idx);
    CHECK_EQ(trash, 0);
    CHECK(!marked);
    l[0].len = 4;                                       // "Tras": no name match left but Gmail's
    mail_folder_pick(l, 6, wanted, 0, &trash, &marked, idx);
    CHECK_EQ(trash, 2);
    CHECK(!marked);
    mail_folder_pick(l, 0, wanted, 0, &trash, &marked, idx);
    CHECK_EQ(trash, -1);
}

int main(void) {
    fs_fold_fat_init();                         // mail_folder_same() folds as the board's FatFs
    RUN(inbox_is_the_maildir);
    RUN(levels_and_delimiters);
    RUN(escapes_keep_names_apart);
    RUN(modified_utf7);
    RUN(length);
    RUN(case_collisions);
    RUN(picking_trash_and_targets);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
