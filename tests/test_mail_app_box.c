// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/box.c: a folder as the reader shows it, and its changes, over files in a directory of its own. Another program's
// change comes right before a rename.

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "box.h"
#include "proto/imap.h"
#include "test.h"

#define UV 7
static char dir[64], maildir[100], state[100], requests[100];
static box_place_t inbox, trash;
static box_t b;

static char meanwhile[2][200];          // renamed from, to, before the next rename; to "": removed
static int broken;                      // the next rename's error
int __real_rename(const char *from, const char *to);
int __wrap_rename(const char *from, const char *to);
int __wrap_rename(const char *from, const char *to) {
    if (meanwhile[0][0]) {
        CHECK((meanwhile[1][0] ? __real_rename(meanwhile[0], meanwhile[1]) : unlink(meanwhile[0])) == 0);
        meanwhile[0][0] = '\0';
    }
    if (broken) {
        errno = broken;
        broken = 0;
        return -1;
    }
    return __real_rename(from, to);
}

static const char *file(const char *name) {
    static char path[4][200];
    static int i;
    i = (i + 1) % 4;
    snprintf(path[i], sizeof path[i], "%s/cur/%s", maildir, name);
    return path[i];
}
static void put(const char *name) {
    FILE *f = fopen(file(name), "w");
    CHECK(f != NULL);
    if (f)
        fclose(f);
}
static bool there(const char *name) { return access(file(name), F_OK) == 0; }

static void remove_all(void) {
    char cmd[100];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    CHECK(system(cmd) == 0);
}

static void fresh(void) {
    static store_state_t st;
    static uint8_t buf[STATE_FILE_MAX];
    if (dir[0])
        remove_all();
    strcpy(dir, "/tmp/sos-box-XXXXXX");
    CHECK(mkdtemp(dir) != NULL);
    snprintf(maildir, sizeof maildir, "%s/mail", dir);
    snprintf(state, sizeof state, "%s/INBOX.state", dir);
    snprintf(requests, sizeof requests, "%s/requests", dir);
    char cur[120];
    snprintf(cur, sizeof cur, "%s/cur", maildir);
    CHECK(store_make_dirs(cur));
    st.uidvalidity = UV;
    st.uidnext = 100;
    CHECK(store_state_save(state, &st, buf));
    inbox = trash = (box_place_t){ .folder = "INBOX", .maildir = maildir, .state = state, .requests = requests };
    trash.trash = true;
    meanwhile[0][0] = '\0';
    broken = 0;
}
static void four(void) {
    fresh();
    put("1.7.sos:2,");
    put("3.7.sos:2,S");
    put("5.7.sos:2,FT");
    put("9.7.sos:2,");
}

TEST(what_is_shown) {
    four();
    put("4.8.sos:2,");                  // another uidvalidity's, and no message at all
    put("notes");
    CHECK_EQ(box_load(&b, &inbox), BOX_OK);
    CHECK_EQ(b.n, 4);
    CHECK_EQ(b.row[0].uid, 9);
    CHECK_EQ(b.row[1].uid, 5);
    CHECK_EQ(b.row[1].flags, IMAP_FLAG_FLAGGED | IMAP_FLAG_DELETED);
    CHECK_EQ(b.row[2].flags, IMAP_FLAG_SEEN);
    CHECK_EQ(b.row[3].uid, 1);
    CHECK_EQ(box_unread(&b), 2);
    CHECK_EQ(box_find(&b, 5), 1);
    CHECK_EQ(box_find(&b, 4), 4);
    CHECK_EQ(box_near(&b, 4), 2);       // the next older one
    CHECK_EQ(box_near(&b, 100), 0);
    CHECK_EQ(box_near(&b, 0), 3);       // none is older: the last
    char path[300];
    CHECK(box_path(&b, 1, path, sizeof path) && !strcmp(path, file("5.7.sos:2,FT")));
    CHECK(!box_path(&b, 4, path, sizeof path));
}

TEST(nothing_to_show) {
    fresh();
    CHECK_EQ(box_load(&b, &inbox), BOX_OK);
    CHECK_EQ(b.n, 0);
    CHECK_EQ(box_near(&b, 3), 0);
    CHECK(box_flag(&b, 3, IMAP_FLAG_SEEN, 0) != NULL);
    put("1.7.sos;2,");                  // an older SOS's
    CHECK_EQ(box_load(&b, &inbox), BOX_OTHER);
    CHECK_EQ(b.n, 0);
    FILE *f = fopen(state, "w");
    CHECK(f && fputs("SOSMST2\n", f) >= 0 && !fclose(f));
    CHECK_EQ(box_load(&b, &inbox), BOX_OTHER);
    CHECK(unlink(state) == 0);
    CHECK_EQ(box_load(&b, &inbox), BOX_NOT_SYNCED);
    CHECK(mkdir(state, 0700) == 0);
    CHECK_EQ(box_load(&b, &inbox), BOX_ERROR);
}

TEST(flags) {
    four();
    CHECK_EQ(box_load(&b, &inbox), BOX_OK);
    CHECK(!box_flag(&b, 9, IMAP_FLAG_SEEN, 0));
    CHECK(there("9.7.sos:2,S") && !there("9.7.sos:2,"));
    CHECK_EQ(b.row[0].flags, IMAP_FLAG_SEEN);
    CHECK(!box_flag(&b, 9, IMAP_FLAG_FLAGGED, IMAP_FLAG_SEEN));
    CHECK(there("9.7.sos:2,F"));
    CHECK(!box_flag(&b, 9, IMAP_FLAG_FLAGGED, 0));      // as it is
    CHECK(there("9.7.sos:2,F"));
    broken = EROFS;
    CHECK(box_flag(&b, 9, 0, IMAP_FLAG_FLAGGED) != NULL);
    CHECK_EQ(b.row[0].flags, IMAP_FLAG_FLAGGED);
}

TEST(another_program_was_there_first) {
    four();
    CHECK_EQ(box_load(&b, &inbox), BOX_OK);
    strcpy(meanwhile[0], file("9.7.sos:2,"));
    strcpy(meanwhile[1], file("9.7.sos:2,F"));
    CHECK(!box_flag(&b, 9, IMAP_FLAG_SEEN, 0));         // both changes stay
    CHECK(there("9.7.sos:2,FS"));
    CHECK_EQ(b.row[0].flags, IMAP_FLAG_SEEN | IMAP_FLAG_FLAGGED);
    strcpy(meanwhile[0], file("1.7.sos:2,"));
    meanwhile[1][0] = '\0';
    CHECK(box_flag(&b, 1, IMAP_FLAG_SEEN, 0) != NULL);
    CHECK_EQ(b.n, 3);                   // read again
    // One more file of the same message: nothing is changed.
    put("3.7.sos:2,FS");
    CHECK_EQ(box_load(&b, &inbox), BOX_OK);
    CHECK_EQ(b.n, 3);
    CHECK_EQ(b.row[2].is, BOX_TWICE);
    CHECK(box_flag(&b, 3, 0, IMAP_FLAG_SEEN) != NULL);
    CHECK(there("3.7.sos:2,FS") && there("3.7.sos:2,S"));
}

TEST(a_folder_that_cant_be_read_again_isnt_empty) {
    four();
    CHECK_EQ(box_load(&b, &inbox), BOX_OK);
    strcpy(meanwhile[0], file("1.7.sos:2,"));
    strcpy(meanwhile[1], requests);     // a file where the requests' directory should be
    CHECK(box_flag(&b, 1, IMAP_FLAG_SEEN, 0) != NULL);
    CHECK_EQ(b.status, BOX_ERROR);
    CHECK_EQ(b.n, 0);
    CHECK_EQ(unlink(requests), 0);
    CHECK_EQ(box_load(&b, &inbox), BOX_OK);
}

TEST(deletes) {
    four();
    CHECK_EQ(box_load(&b, &inbox), BOX_OK);
    CHECK(!box_delete(&b, 9));
    CHECK(there("9.7.sos:2,T"));
    CHECK(!store_asked(requests, "INBOX", UV, 9, NULL));        // for Trash on the server, not for good
    CHECK_EQ(box_unread(&b), 1);
    CHECK(!box_undelete(&b, 9));
    CHECK(there("9.7.sos:2,"));
    CHECK(box_delete(&b, 4) != NULL);
    CHECK(!store_asked(requests, "INBOX", UV, 4, NULL));

    CHECK_EQ(box_load(&b, &trash), BOX_OK);
    CHECK(!box_delete(&b, 9));
    CHECK(there("9.7.sos:2,T") && store_asked(requests, "INBOX", UV, 9, NULL));
    CHECK(!box_undelete(&b, 9));
    CHECK(there("9.7.sos:2,") && !store_asked(requests, "INBOX", UV, 9, NULL));
    put("3.7.sos:2,FS");
    CHECK_EQ(box_load(&b, &trash), BOX_OK);
    CHECK(box_delete(&b, 3) != NULL);
    CHECK(!store_asked(requests, "INBOX", UV, 3, NULL));
}

TEST(moves) {
    four();
    CHECK_EQ(box_load(&b, &inbox), BOX_OK);
    CHECK(!box_move(&b, 9, "Work"));
    CHECK_EQ(b.row[0].is, BOX_MOVED);
    CHECK(there("9.7.sos:2,") && store_asked(requests, "INBOX", UV, 9, "Work"));
    CHECK(store_ask(requests, "INBOX", 6, 9, "Work"));        // one for the folder as it was numbered before
    CHECK_EQ(box_load(&b, &inbox), BOX_OK);
    CHECK_EQ(b.row[0].is, BOX_MOVED);
    CHECK_EQ(box_unread(&b), 1);
    CHECK(store_asked(requests, "INBOX", 6, 9, "Work"));                // looking removes nothing
    CHECK(store_copied(requests, "INBOX", UV, 9, "Work"));              // a sync is at it, or was cut there
    CHECK(store_copied(requests, "INBOX", UV, 3, "Work"));
    CHECK_EQ(box_load(&b, &inbox), BOX_OK);
    CHECK_EQ(b.row[0].is, BOX_MOVED);
    CHECK_EQ(b.row[2].is, 0);
    CHECK(store_is_copied(requests, "INBOX", UV, 3, "Work"));
    CHECK(!box_undelete(&b, 9));
    CHECK_EQ(b.row[0].is, 0);
    CHECK(!store_asked(requests, "INBOX", UV, 9, "Work"));
    CHECK(box_move(&b, 4, "Work") != NULL);
    CHECK(!store_asked(requests, "INBOX", UV, 4, "Work"));
}

TEST_MAIN(RUN(what_is_shown); RUN(nothing_to_show); RUN(flags); RUN(another_program_was_there_first); RUN(a_folder_that_cant_be_read_again_isnt_empty);
          RUN(deletes); RUN(moves);
          remove_all();)
