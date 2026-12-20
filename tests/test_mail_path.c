// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/mailpath.c: whose an account is and where its files are (permissions.md §9).

#include <stdio.h>
#include <string.h>

#include "files/files.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "mail/mailpath.h"

#include "test.h"

// The users of this configuration: root, alice 1000, bob 1001. Carol (1002) has a record in the
// layer but no name: a user who is gone.
static const fs_cred_t alice_cred = {.uid = 1000, .gid = 1000};
static const fs_cred_t bob_cred = {.uid = 1001, .gid = 1001};

const fs_cred_t *files_cred_own(uint16_t uid) {
    return uid == 1000 ? &alice_cred : uid == 1001 ? &bob_cred : NULL;
}
const char *files_user_name(uint16_t uid) {
    return uid == 0 ? "root" : uid == 1000 ? "alice" : uid == 1001 ? "bob" : NULL;
}
int files_user_uid(const char *name) {
    return !strcmp(name, "root") ? 0 : !strcmp(name, "alice") ? 1000 : !strcmp(name, "bob") ? 1001 : -1;
}

static mail_ref_t ref;

TEST(a_user_names_its_own_account_by_its_name) {
    CHECK(mail_ref_parse(1000, "work", &ref) == NULL);
    CHECK_EQ(ref.uid, 1000);
    CHECK(!strcmp(ref.name, "work"));
    CHECK(ref.who == &alice_cred);                      // every file call as the owner
    CHECK(mail_ref_parse(1001, "work", &ref) == NULL);
    CHECK_EQ(ref.uid, 1001);                            // the same name is bob's own
    CHECK(ref.who == &bob_cred);
    CHECK(mail_ref_parse(0, "work", &ref) == NULL);
    CHECK_EQ(ref.uid, 0);
    CHECK(ref.who == &FS_ROOT);
}

TEST(a_user_cannot_name_another_users_account) {
    const char *specs[] = {"bob/work", "1001/work", "root/work", "0/work", "alice/work", "/work",
                           "../work", "bob/../work"};
    for (size_t i = 0; i < sizeof(specs) / sizeof(specs[0]); i++) {
        const char *why = mail_ref_parse(1000, specs[i], &ref);
        CHECK(why != NULL);
        // The words are the same whichever user it is: alice isn't told whether bob has one.
        CHECK(why && !strcmp(why, mail_ref_parse(1000, "bob/work", &ref)));
    }
}

TEST(root_names_any_account_by_user_or_uid) {
    CHECK(mail_ref_parse(0, "alice/work", &ref) == NULL);
    CHECK_EQ(ref.uid, 1000);
    CHECK(ref.who == &alice_cred);
    CHECK(mail_ref_parse(0, "bob/home", &ref) == NULL);
    CHECK_EQ(ref.uid, 1001);
    CHECK(!strcmp(ref.name, "home"));
    CHECK(mail_ref_parse(0, "root/work", &ref) == NULL && ref.uid == 0 && ref.who == &FS_ROOT);
    CHECK(mail_ref_parse(0, "0/work", &ref) == NULL && ref.uid == 0);
    CHECK(mail_ref_parse(0, "1000/work", &ref) == NULL && ref.uid == 1000);
    // A user who is gone: by uid, and there is no credential for them.
    CHECK(mail_ref_parse(0, "1002/work", &ref) == NULL);
    CHECK_EQ(ref.uid, 1002);
    CHECK(ref.who == NULL);
    // Not a user, not a uid.
    CHECK(mail_ref_parse(0, "carol/work", &ref) != NULL);
    CHECK(mail_ref_parse(0, "070/work", &ref) != NULL);          // not the digits of a uid
    CHECK(mail_ref_parse(0, "65536/work", &ref) != NULL);
    CHECK(mail_ref_parse(0, "65534/work", &ref) != NULL);       // nobody has no accounts
    CHECK(mail_ref_parse(65534, "work", &ref) != NULL);
    CHECK(mail_ref_parse(0, "/work", &ref) != NULL);
    CHECK(mail_ref_parse(0, "alice/", &ref) != NULL);
}

TEST(a_name_never_chooses_a_directory) {
    const char *bad[] = {"", ".", "..", "a/b/c", "alice/../x", "Work", "w k", "work.", "a_b",
                         "abcdefghijklmnopq", "alice/.", "alice/..", "alice/a/b", "alice/Work"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(mail_ref_parse(0, bad[i], &ref) != NULL);
        CHECK(mail_ref_parse(1000, bad[i], &ref) != NULL);
    }
    CHECK(mail_ref_make(1000, "a-b-1", &ref) == NULL);
    CHECK(mail_ref_make(1000, "../etc", &ref) != NULL);
    CHECK(mail_ref_make(1000, "", &ref) != NULL);
}

TEST(every_path_is_built_from_the_uid_and_the_name) {
    char p[128];
    CHECK(mail_ref_make(1000, "work", &ref) == NULL);
    CHECK(mail_path(MAIL_P_ACCOUNT, &ref, NULL, p, sizeof(p)) && !strcmp(p, "/var/conf/mail/1000/work"));
    CHECK(mail_path(MAIL_P_MAILDIR, &ref, NULL, p, sizeof(p)) && !strcmp(p, "/var/mail/1000/work"));
    CHECK(mail_path(MAIL_P_MAILDIR, &ref, "cur", p, sizeof(p)) && !strcmp(p, "/var/mail/1000/work/cur"));
    CHECK(mail_path(MAIL_P_STATE, &ref, NULL, p, sizeof(p)) && !strcmp(p, "/var/mail/1000/_state/work"));
    CHECK(mail_path(MAIL_P_DRAFTS, &ref, "d1", p, sizeof(p)) && !strcmp(p, "/var/mail/1000/_drafts/work/d1"));
    CHECK(mail_path(MAIL_P_OUT, &ref, NULL, p, sizeof(p)) && !strcmp(p, "/var/mail/1000/_out/work"));
    CHECK(mail_path(MAIL_P_SAVED, &ref, "", p, sizeof(p)) && !strcmp(p, "/var/mail/1000/_saved/work"));
    CHECK(!mail_path(MAIL_P_SAVED, &ref, NULL, p, 10));          // doesn't fit
    CHECK(mail_ref_make(0, "work", &ref) == NULL);
    CHECK(mail_path(MAIL_P_MAILDIR, &ref, NULL, p, sizeof(p)) && !strcmp(p, "/var/mail/0/work"));
    CHECK(mail_dir_conf(1001, p, sizeof(p)) && !strcmp(p, "/var/conf/mail/1001"));
    CHECK(mail_dir_data(1001, p, sizeof(p)) && !strcmp(p, "/var/mail/1001"));

    char maildir[96], state[96];
    CHECK(mail_ref_make(1000, "work", &ref) == NULL);
    CHECK(mail_path_folder(&ref, "", maildir, sizeof(maildir), state, sizeof(state)));
    CHECK(!strcmp(maildir, "/var/mail/1000/work") && !strcmp(state, "/var/mail/1000/_state/work/INBOX.state"));
    CHECK(mail_path_folder(&ref, "Sent", maildir, sizeof(maildir), state, sizeof(state)));
    CHECK(!strcmp(maildir, "/var/mail/1000/work/Sent") &&
          !strcmp(state, "/var/mail/1000/_state/work/Sent.state"));
    CHECK(mail_path_folder(&ref, "Sent", NULL, 0, state, sizeof(state)));
    CHECK(mail_path_folder(&ref, "Sent", maildir, sizeof(maildir), NULL, 0));
}

TEST(a_label_can_be_typed_again) {
    char out[64];
    mail_ref_make(1000, "work", &ref);
    mail_ref_label(&ref, 1000, out, sizeof(out));
    CHECK(!strcmp(out, "work"));
    mail_ref_label(&ref, 0, out, sizeof(out));
    CHECK(!strcmp(out, "alice/work"));
    mail_ref_label(&ref, 1001, out, sizeof(out));
    CHECK(!strcmp(out, "alice/work"));
    mail_ref_make(1002, "work", &ref);
    mail_ref_label(&ref, 0, out, sizeof(out));
    CHECK(!strcmp(out, "1002/work"));                    // a user who is gone
    mail_ref_make(0, "work", &ref);
    mail_ref_label(&ref, 0, out, sizeof(out));
    CHECK(!strcmp(out, "work"));
    mail_ref_label(&ref, 1000, out, sizeof(out));
    CHECK(!strcmp(out, "root/work"));
    // What is shown parses to the same account.
    mail_ref_t again;
    mail_ref_label(&ref, 1000, out, sizeof(out));
    CHECK(mail_ref_parse(0, out, &again) == NULL && again.uid == 0 && !strcmp(again.name, "work"));
}

TEST(uids_are_directory_names_only_in_one_spelling) {
    uint16_t u;
    CHECK(mail_uid_name("0", &u) && u == 0);
    CHECK(mail_uid_name("1000", &u) && u == 1000);
    CHECK(mail_uid_name("65535", &u) && u == 65535);
    CHECK(!mail_uid_name("", &u));
    CHECK(!mail_uid_name("01", &u));
    CHECK(!mail_uid_name("65536", &u));
    CHECK(!mail_uid_name("-1", &u));
    CHECK(!mail_uid_name("+1", &u));
    CHECK(!mail_uid_name("1a", &u));
    CHECK(!mail_uid_name("_state", &u));
    CHECK(!mail_uid_name("123456789012", &u));
}

TEST(directories_are_made_down_a_path_as_the_cred_given) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/mail"), FS_OK);
    CHECK_EQ(mail_make_dirs(&FS_SYSTEM, "/var/mail/1000/_state/work"), FS_OK);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/var/mail/1000/_state/work", &st), FS_OK);
    CHECK(st.kind == FS_KIND_DIR);
    CHECK_EQ(mail_make_dirs(&FS_SYSTEM, "/var/mail/1000/_state/work"), FS_OK);   // again
}

// A user's own /var/mail/<uid> is private and theirs, whoever makes it; the levels below it are
// the layer's default.
TEST(a_users_mail_directory_is_private_and_theirs) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/mail"), FS_OK);
    fs_stat_t st;
    CHECK_EQ(mail_make_dirs(&FS_ROOT, "/var/mail/1002/_state/work"), FS_OK);   // root, for a user gone
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/var/mail/1002", &st), FS_OK);
    CHECK(st.uid == 1002 && st.gid == 1002 && (st.mode & 07777u) == 0700);
    CHECK_EQ(mail_make_dirs(&alice_cred, "/var/mail/1000/work"), FS_OK);        // the owner's own
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/var/mail/1000", &st), FS_OK);
    CHECK(st.uid == 1000 && (st.mode & 07777u) == 0700);
    CHECK_EQ(mail_make_dirs(&FS_ROOT, "/var/mail/0/work"), FS_OK);
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/var/mail/0", &st), FS_OK);
    CHECK(st.uid == 0 && (st.mode & 07777u) == 0700);
    // One that is there already is left as it is.
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/mail/1000", 0755), FS_OK);
    CHECK_EQ(mail_make_dirs(&alice_cred, "/var/mail/1000/other"), FS_OK);
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/var/mail/1000", &st), FS_OK);
    CHECK_EQ(st.mode & 07777u, 0755u);
}

int main(void) {
    RUN(a_user_names_its_own_account_by_its_name);
    RUN(a_user_cannot_name_another_users_account);
    RUN(root_names_any_account_by_user_or_uid);
    RUN(a_name_never_chooses_a_directory);
    RUN(every_path_is_built_from_the_uid_and_the_name);
    RUN(a_label_can_be_typed_again);
    RUN(uids_are_directory_names_only_in_one_spelling);
    RUN(directories_are_made_down_a_path_as_the_cred_given);
    RUN(a_users_mail_directory_is_private_and_theirs);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
