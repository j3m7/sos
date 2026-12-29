// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The SSH login decision (src/ssh/ssh_login.c; docs/design/users.md §5.1 to §5.3) over the real
// configuration code: the login name selects the user and the key must be listed for that user.
// A table of name against key (an unknown name, a name given with no terminator, a prefix or an
// extension of a user's name, root, a key listed for another user only, a key listed for both, an
// empty name, a name longer than any user's, an oversized key), the user it names, and the check
// that keeps a session alive: a key stops being listed for its user by `key del <n>`, `key del
// <n> <user>`, `user del` and `config reset`, and a user the key is also listed for doesn't
// change that.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/config.h"
#include "ssh/ssh_login.h"
#include "test.h"

#define LINE_A "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIDj0pL9cW2vAC8YN5tBpXkS1x0rG0jB1q6VZ8kq2m3Yd "
#define LINE_B "ecdsa-sha2-nistp256 AAAAE2VjZHNhLXNoYTItbmlzdHAyNTYAAAAIbmlzdHAyNTYAAABBBBJYwefdIfYjG5Vfsih2eq16zeCC4jakEGQKVYqHlpaPeH1gxQ8yWgi4r8BeoggJql5W6m/HevYH2MLYXoo94v8= "
#define LINE_C "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIDj0pL9cW2vAC8YN5tBpXkS1x0rG0jB1q6VZ8kq2m3Ye "

static sos_config_t cfg;
// The keys as blobs, to offer: a is for root and alice, b for bob only, c for alice only.
static config_key_t key_a, key_b, key_c;

static void add_key(config_key_t *out, const char *line, const char *users) {
    CHECK(!config_key_parse(line, out));
    unsigned n = 0;
    for (const char *p = users; *p;) {
        size_t len = strcspn(p, ",");
        char name[CONFIG_USER_NAME_MAX + 1];
        memcpy(name, p, len);
        name[len] = '\0';
        int uid = config_user_find(&cfg, name);
        CHECK(uid >= 0);
        out->uids[n++] = (uint16_t)uid;
        p += len + (p[len] ? 1 : 0);
    }
    out->uid_count = (uint8_t)n;
    CHECK(!config_key_add(&cfg, out));
}

static void setup(void) {
    config_defaults(&cfg);
    CHECK(!config_user_add(&cfg, "alice", NULL));
    CHECK(!config_user_add(&cfg, "bob", NULL));
    add_key(&key_a, LINE_A "laptop", "root,alice");
    add_key(&key_b, LINE_B "desk", "bob");
    add_key(&key_c, LINE_C "phone", "alice");
}

// A name as wolfSSH gives it: exactly `len` bytes, no terminator after them (a copy of exactly
// that size, so a read past it is a read past an allocation under ASan).
static ssh_login_result_t check(const char *name, size_t len, const config_key_t *key,
                                uint16_t *uid) {
    uint8_t *copy = len ? malloc(len) : NULL;
    if (len)
        memcpy(copy, name, len);
    ssh_login_result_t r = ssh_login_check(&cfg, copy, len, key->blob, key->len, uid);
    free(copy);
    return r;
}

static ssh_login_result_t named(const char *name, const config_key_t *key) {
    return check(name, strlen(name), key, NULL);
}

TEST(a_listed_key_logs_in_as_each_of_its_users) {
    setup();
    uint16_t uid = 99;
    CHECK_EQ(check("root", 4, &key_a, &uid), SSH_LOGIN_OK);
    CHECK_EQ(uid, 0);
    CHECK_EQ(check("alice", 5, &key_a, &uid), SSH_LOGIN_OK);
    CHECK_EQ(uid, config_user_find(&cfg, "alice"));
    CHECK_EQ(check("bob", 3, &key_b, &uid), SSH_LOGIN_OK);
    CHECK_EQ(uid, config_user_find(&cfg, "bob"));
}

TEST(a_key_listed_for_another_user_only_is_refused) {
    setup();
    CHECK_EQ(named("bob", &key_a), SSH_LOGIN_KEY_NOT_LISTED);
    CHECK_EQ(named("root", &key_b), SSH_LOGIN_KEY_NOT_LISTED);
    CHECK_EQ(named("alice", &key_b), SSH_LOGIN_KEY_NOT_LISTED);
    CHECK_EQ(named("root", &key_c), SSH_LOGIN_KEY_NOT_LISTED);     // alice's only
    CHECK_EQ(named("alice", &key_c), SSH_LOGIN_OK);
}

TEST(an_unknown_name_is_no_user_whatever_the_key) {
    setup();
    CHECK_EQ(named("carol", &key_a), SSH_LOGIN_NO_USER);
    CHECK_EQ(named("jmartinez", &key_a), SSH_LOGIN_NO_USER);
    CHECK_EQ(named("Root", &key_a), SSH_LOGIN_NO_USER);         // names are exact
    CHECK_EQ(named("ROOT", &key_a), SSH_LOGIN_NO_USER);
    CHECK_EQ(named("console", &key_a), SSH_LOGIN_NO_USER);      // not a user's name
}

TEST(a_prefix_or_an_extension_of_a_users_name_is_another_name) {
    setup();
    CHECK_EQ(named("ali", &key_a), SSH_LOGIN_NO_USER);
    CHECK_EQ(named("alic", &key_a), SSH_LOGIN_NO_USER);
    CHECK_EQ(named("alice2", &key_a), SSH_LOGIN_NO_USER);
    CHECK_EQ(named("alice ", &key_a), SSH_LOGIN_NO_USER);
    CHECK_EQ(named("roo", &key_a), SSH_LOGIN_NO_USER);
    CHECK_EQ(named("root1", &key_a), SSH_LOGIN_NO_USER);
    CHECK_EQ(named("b", &key_b), SSH_LOGIN_NO_USER);
}

TEST(the_name_is_taken_by_its_length_not_its_terminator) {
    setup();
    // "alicex" with a length of 5 is alice; the sixth byte is not part of the name.
    CHECK_EQ(check("alicex", 5, &key_a, NULL), SSH_LOGIN_OK);
    CHECK_EQ(check("alicex", 6, &key_a, NULL), SSH_LOGIN_NO_USER);
    CHECK_EQ(check("rootx", 4, &key_a, NULL), SSH_LOGIN_OK);
    // A NUL inside the name ends nothing: "root\0x" is not root, and "alice\0" is not alice.
    CHECK_EQ(check("root\0x", 6, &key_a, NULL), SSH_LOGIN_NO_USER);
    CHECK_EQ(check("alice\0", 6, &key_a, NULL), SSH_LOGIN_NO_USER);
    CHECK_EQ(check("\0lice", 5, &key_a, NULL), SSH_LOGIN_NO_USER);
}

TEST(an_empty_or_over_long_name_is_no_user) {
    setup();
    CHECK_EQ(check("", 0, &key_a, NULL), SSH_LOGIN_NO_USER);
    CHECK_EQ(ssh_login_check(&cfg, NULL, 0, key_a.blob, key_a.len, NULL), SSH_LOGIN_NO_USER);
    CHECK_EQ(ssh_login_check(&cfg, NULL, 4, key_a.blob, key_a.len, NULL), SSH_LOGIN_NO_USER);
    // The longest a user's name can be is 16: 17 characters or more are no one's, and a name
    // that long is never copied to a buffer that is too small for it.
    char long17[18], long200[200];
    memset(long17, 'a', 17);
    memset(long200, 'a', sizeof(long200));
    CHECK_EQ(check(long17, 17, &key_a, NULL), SSH_LOGIN_NO_USER);
    CHECK_EQ(check(long200, sizeof(long200), &key_a, NULL), SSH_LOGIN_NO_USER);
    // A user whose name is 16 characters long logs in.
    CHECK(!config_user_add(&cfg, "abcdefghijklmnop", NULL));
    config_key_t k;
    CHECK(!config_key_parse(LINE_C "long", &k));
    k.uids[0] = (uint16_t)config_user_find(&cfg, "abcdefghijklmnop");
    k.uid_count = 1;
    CHECK(!config_key_add(&cfg, &k));                           // key c exists: it gains the user
    CHECK_EQ(check("abcdefghijklmnop", 16, &key_c, NULL), SSH_LOGIN_OK);
    CHECK_EQ(check("abcdefghijklmnopq", 17, &key_c, NULL), SSH_LOGIN_NO_USER);
}

TEST(a_key_that_is_not_trusted_at_all_is_not_listed) {
    setup();
    config_key_t stranger;
    CHECK(!config_key_parse(LINE_A "x", &stranger));
    stranger.blob[stranger.len - 1] ^= 1;
    CHECK_EQ(named("root", &stranger), SSH_LOGIN_KEY_NOT_LISTED);
    CHECK_EQ(ssh_login_check(&cfg, (const uint8_t *)"root", 4, NULL, 0, NULL),
             SSH_LOGIN_KEY_NOT_LISTED);
    // A key cut short is another key.
    CHECK_EQ(ssh_login_check(&cfg, (const uint8_t *)"root", 4, key_a.blob, key_a.len - 1, NULL),
             SSH_LOGIN_KEY_NOT_LISTED);
}

TEST(a_key_too_long_for_the_sessions_record_is_refused) {
    setup();
    uint8_t big[SSH_LOGIN_KEY_MAX + 1];
    memcpy(big, key_a.blob, key_a.len);
    memset(big + key_a.len, 0, sizeof(big) - key_a.len);
    CHECK_EQ(ssh_login_check(&cfg, (const uint8_t *)"root", 4, big, sizeof(big), NULL),
             SSH_LOGIN_KEY_TOO_LONG);
    CHECK_EQ(ssh_login_check(&cfg, (const uint8_t *)"root", 4, big, 100000, NULL),
             SSH_LOGIN_KEY_TOO_LONG);
    // The check on the name comes first: an unknown name stays "no such user".
    CHECK_EQ(ssh_login_check(&cfg, (const uint8_t *)"carol", 5, big, sizeof(big), NULL),
             SSH_LOGIN_NO_USER);
    // The record's size is the configuration's: no key that can be trusted is refused for it.
    _Static_assert(SSH_LOGIN_KEY_MAX >= CONFIG_KEY_BLOB_MAX, "a trusted key fits the record");
}

TEST(a_user_that_was_removed_cannot_log_in_and_a_new_one_is_not_the_old) {
    setup();
    uint16_t alice = (uint16_t)config_user_find(&cfg, "alice");
    CHECK(!config_user_remove(&cfg, "alice", NULL));
    CHECK_EQ(named("alice", &key_a), SSH_LOGIN_NO_USER);
    CHECK_EQ(named("root", &key_a), SSH_LOGIN_OK);              // still listed for root
    CHECK(!config_user_add(&cfg, "alice", NULL));               // the name again: a new uid
    CHECK(config_user_find(&cfg, "alice") != alice);
    CHECK_EQ(named("alice", &key_a), SSH_LOGIN_KEY_NOT_LISTED);
}

TEST(the_log_says_which_it_was) {
    CHECK(!strcmp(ssh_login_why(SSH_LOGIN_NO_USER), "no such user"));
    CHECK(!strcmp(ssh_login_why(SSH_LOGIN_KEY_NOT_LISTED), "key not listed for that user"));
    CHECK(strlen(ssh_login_why(SSH_LOGIN_KEY_TOO_LONG)) > 0);
}

// --- a session stays only while its key is listed for its user (§5.3) ----------------------------

static bool alive(uint16_t uid, const config_key_t *key) {
    return ssh_login_valid(&cfg, uid, key->blob, key->len);
}

TEST(a_session_with_no_recorded_key_is_not_valid) {
    setup();
    CHECK(!ssh_login_valid(&cfg, 0, key_a.blob, 0));
    CHECK(!ssh_login_valid(&cfg, 0, NULL, 0));
    uint8_t big[SSH_LOGIN_KEY_MAX + 1] = {0};
    CHECK(!ssh_login_valid(&cfg, 0, big, sizeof(big)));
}

TEST(key_del_ends_the_sessions_of_that_key_only) {
    setup();
    uint16_t alice = (uint16_t)config_user_find(&cfg, "alice");
    CHECK(alive(0, &key_a) && alive(alice, &key_a) && alive(alice, &key_c));
    unsigned a = (unsigned)config_key_index(&cfg, key_a.blob, key_a.len);
    CHECK(config_key_remove(&cfg, a));                          // `key del <n>`
    CHECK(!alive(0, &key_a) && !alive(alice, &key_a));
    CHECK(alive(alice, &key_c));                                // other keys go on
    CHECK(alive((uint16_t)config_user_find(&cfg, "bob"), &key_b));
}

TEST(key_del_of_one_user_ends_only_that_users_sessions) {
    setup();
    uint16_t alice = (uint16_t)config_user_find(&cfg, "alice");
    unsigned a = (unsigned)config_key_index(&cfg, key_a.blob, key_a.len);
    bool gone = true;
    CHECK(config_key_remove_user(&cfg, a, alice, &gone));       // `key del <n> alice`
    CHECK(!gone);                                               // still listed for root
    CHECK(!alive(alice, &key_a));
    CHECK(alive(0, &key_a));                                    // root, same key, goes on
    CHECK(config_key_remove_user(&cfg, (unsigned)config_key_index(&cfg, key_a.blob, key_a.len),
                                 0, &gone));
    CHECK(gone);                                                // the last user took the key
    CHECK(!alive(0, &key_a));
}

TEST(user_del_ends_that_users_sessions_not_the_same_keys_other_user) {
    setup();
    uint16_t alice = (uint16_t)config_user_find(&cfg, "alice");
    unsigned keys = 99;
    CHECK(!config_user_remove(&cfg, "alice", &keys));           // `user del alice`
    CHECK_EQ(keys, 1);                                          // key c: alice's only
    CHECK(!alive(alice, &key_a));
    CHECK(!alive(alice, &key_c));
    CHECK(alive(0, &key_a));                                    // key a is root's too: it stays
    CHECK(!alive(0, &key_c));
}

TEST(removing_a_different_user_from_a_shared_key_ends_nothing_of_the_others) {
    setup();
    // key a is for root and alice; take bob into it, then remove bob: root's and alice's sessions
    // on that key are not affected.
    uint16_t alice = (uint16_t)config_user_find(&cfg, "alice");
    uint16_t bob = (uint16_t)config_user_find(&cfg, "bob");
    config_key_t more = key_a;
    more.uids[0] = bob;
    more.uid_count = 1;
    CHECK(!config_key_add(&cfg, &more));                        // key a gains bob
    CHECK(alive(bob, &key_a) && alive(0, &key_a) && alive(alice, &key_a));
    CHECK(!config_user_remove(&cfg, "bob", NULL));
    CHECK(!alive(bob, &key_a));
    CHECK(alive(0, &key_a) && alive(alice, &key_a));
    CHECK(alive(alice, &key_c));
}

TEST(config_reset_ends_every_session) {
    setup();
    uint16_t alice = (uint16_t)config_user_find(&cfg, "alice");
    config_defaults(&cfg);                                      // `config reset`
    CHECK(!alive(0, &key_a));
    CHECK(!alive(alice, &key_a));
    CHECK(!alive(alice, &key_c));
    CHECK_EQ(named("root", &key_a), SSH_LOGIN_KEY_NOT_LISTED);
    CHECK_EQ(named("alice", &key_a), SSH_LOGIN_NO_USER);
}

// --- who is admitted once the user is known (permissions.md §8, §11) ---------------------------

#define SLOTS 3                             // SOS_SSH_MAX_SESSIONS
#define NO_SLOT SLOTS                       // a login being verified has no slot yet

// ssh_login_admit_slots() is what sshd.c asks, with one entry per slot: true = an ordinary
// user's session. A login takes the first free slot (a full board is "busy" before any rule is
// asked); the admitted ones are marked as sshd.c marks them.
typedef struct {
    bool used[SLOTS];
    bool ordinary[SLOTS];
} board_t;

#define LOGIN_BUSY 100

static int login(board_t *b, bool root, bool has_cred) {
    int free_slot = -1;
    for (int i = 0; i < SLOTS && free_slot < 0; i++)
        if (!b->used[i])
            free_slot = i;
    if (free_slot < 0)
        return LOGIN_BUSY;
    ssh_admit_t r = ssh_login_admit_slots(b->ordinary, SLOTS, NO_SLOT, root, has_cred);
    if (r == SSH_ADMIT_OK) {
        b->used[free_slot] = true;
        b->ordinary[free_slot] = !root;
    }                                       // else the login failed: the slot stays free
    return (int)r;
}

TEST(two_users_then_a_third_is_refused_and_root_is_admitted) {
    board_t b = {{false}, {false}};
    CHECK_EQ(login(&b, false, true), SSH_ADMIT_OK);
    CHECK_EQ(login(&b, false, true), SSH_ADMIT_OK);
    CHECK_EQ(login(&b, false, true), SSH_ADMIT_LAST_FOR_ROOT);
    CHECK_EQ(login(&b, false, true), SSH_ADMIT_LAST_FOR_ROOT);      // and again: the slot is free
    CHECK_EQ(login(&b, true, true), SSH_ADMIT_OK);                  // root takes the last
    CHECK_EQ(login(&b, true, true), LOGIN_BUSY);                    // all three are held now
}

TEST(a_user_that_logs_out_makes_room_for_another_user) {
    board_t b = {{false}, {false}};
    login(&b, false, true);
    login(&b, false, true);
    b.used[0] = b.ordinary[0] = false;
    CHECK_EQ(login(&b, false, true), SSH_ADMIT_OK);
}

TEST(the_slot_being_admitted_is_not_counted_against_itself) {
    // The second check, once the session has started: its own slot is `self`.
    bool two[SLOTS] = { true, true, false };
    CHECK_EQ(ssh_login_admit_slots(two, SLOTS, 0, false, true), SSH_ADMIT_OK);
    CHECK_EQ(ssh_login_admit_slots(two, SLOTS, 2, false, true), SSH_ADMIT_LAST_FOR_ROOT);
    CHECK_EQ(ssh_login_admit_slots(two, SLOTS, 2, true, true), SSH_ADMIT_OK);
}

TEST(roots_sessions_do_not_lower_the_users_limit_beyond_the_rule) {
    // The limit counts the users' own sessions only: 2, whoever else is logged in.
    bool none[SLOTS] = { false, false, false };
    bool one[SLOTS] = { true, false, false };
    bool two[SLOTS] = { true, true, false };
    CHECK_EQ(ssh_login_admit_slots(none, SLOTS, NO_SLOT, false, true), SSH_ADMIT_OK);
    CHECK_EQ(ssh_login_admit_slots(one, SLOTS, NO_SLOT, false, true), SSH_ADMIT_OK);
    CHECK_EQ(ssh_login_admit_slots(two, SLOTS, NO_SLOT, false, true), SSH_ADMIT_LAST_FOR_ROOT);
    // Root holding sessions takes slots the board has, nothing more: a user is still admitted
    // beside two of root's, and turned away only for want of a free slot.
    board_t b = {{false}, {false}};
    CHECK_EQ(login(&b, true, true), SSH_ADMIT_OK);
    CHECK_EQ(login(&b, true, true), SSH_ADMIT_OK);
    CHECK_EQ(login(&b, false, true), SSH_ADMIT_OK);
    CHECK_EQ(login(&b, false, true), LOGIN_BUSY);
    // Three of root's are fine.
    board_t r = {{false}, {false}};
    for (int i = 0; i < SLOTS; i++)
        CHECK_EQ(login(&r, true, true), SSH_ADMIT_OK);
}

TEST(a_user_with_no_credential_record_is_refused_and_root_never_is) {
    board_t b = {{false}, {false}};
    CHECK_EQ(login(&b, false, false), SSH_ADMIT_NO_CRED);
    CHECK_EQ(login(&b, false, true), SSH_ADMIT_OK);                 // one with a record, still
    CHECK_EQ(login(&b, true, true), SSH_ADMIT_OK);
}

TEST(a_refusal_says_why_in_the_log_and_to_the_user) {
    CHECK(strstr(ssh_admit_why(SSH_ADMIT_LAST_FOR_ROOT), "kept for root"));
    CHECK(strstr(ssh_admit_tell(SSH_ADMIT_LAST_FOR_ROOT), "last session is kept for root"));
    CHECK(strstr(ssh_admit_why(SSH_ADMIT_NO_CRED), "credential"));
    CHECK(strstr(ssh_admit_tell(SSH_ADMIT_NO_CRED), "needs a restart"));
}

// Where either kind takes any place (the Pico 2 W's 3), the kinds' rule refuses nothing the login's
// let through: every filling of the other two slots, shells and SFTP, root's and users'.
TEST(with_shared_places_the_kind_refuses_nobody_who_was_admitted) {
    static const ssh_limits_t lim = { SLOTS, SLOTS, SLOTS };
    unsigned admitted = 0;
    for (unsigned c = 0; c < 36; c++) {         // each other slot: free/shell/SFTP, user's/root's
        ssh_slot_kind_t kind[SLOTS] = { (ssh_slot_kind_t)(c % 3), (ssh_slot_kind_t)(c / 3 % 3),
                                        SSH_SLOT_OTHER };
        bool ord[SLOTS] = { kind[0] && c / 9 % 2, kind[1] && c / 18 % 2, false };
        for (int root = 0; root < 2; root++) {
            if (ssh_login_admit_slots(ord, SLOTS, 2, root, true) != SSH_ADMIT_OK)
                continue;
            admitted++;
            CHECK_EQ(ssh_login_admit_kind(kind, ord, &lim, 2, root, false), SSH_ADMIT_OK);
            CHECK_EQ(ssh_login_admit_kind(kind, ord, &lim, 2, root, true), SSH_ADMIT_OK);
        }
    }
    CHECK(admitted > 36);
}

// `sudo` is for a key listed for root or marked so, whoever's session it is; the mark is no login.
TEST(which_keys_may_sudo) {
    sos_config_t c;
    memset(&c, 0, sizeof(c));
    c.key_count = 1;
    config_key_t *k = &c.keys[0];
    k->len = 40;
    memset(k->blob, 7, k->len);
    k->uid_count = 1;
    k->uids[0] = CONFIG_UID_ROOT;
    CHECK(ssh_login_may_sudo(&c, k->blob, k->len));
    k->uids[0] = 1000;
    CHECK(!ssh_login_may_sudo(&c, k->blob, k->len));
    k->uid_count = 2;
    k->uids[1] = CONFIG_UID_SUDO;
    CHECK(ssh_login_may_sudo(&c, k->blob, k->len));
    CHECK(!ssh_login_valid(&c, CONFIG_UID_ROOT, k->blob, k->len));
    CHECK(!ssh_login_valid(&c, CONFIG_UID_SUDO, k->blob, k->len));
    CHECK(!ssh_login_may_sudo(&c, k->blob, 39));
    CHECK(!ssh_login_may_sudo(&c, k->blob, 0));
    CHECK(!ssh_login_may_sudo(&c, NULL, k->len));
}

TEST_MAIN(
    RUN(which_keys_may_sudo);
    RUN(a_listed_key_logs_in_as_each_of_its_users);
    RUN(a_key_listed_for_another_user_only_is_refused);
    RUN(an_unknown_name_is_no_user_whatever_the_key);
    RUN(a_prefix_or_an_extension_of_a_users_name_is_another_name);
    RUN(the_name_is_taken_by_its_length_not_its_terminator);
    RUN(an_empty_or_over_long_name_is_no_user);
    RUN(a_key_that_is_not_trusted_at_all_is_not_listed);
    RUN(a_key_too_long_for_the_sessions_record_is_refused);
    RUN(a_user_that_was_removed_cannot_log_in_and_a_new_one_is_not_the_old);
    RUN(the_log_says_which_it_was);
    RUN(a_session_with_no_recorded_key_is_not_valid);
    RUN(key_del_ends_the_sessions_of_that_key_only);
    RUN(key_del_of_one_user_ends_only_that_users_sessions);
    RUN(user_del_ends_that_users_sessions_not_the_same_keys_other_user);
    RUN(removing_a_different_user_from_a_shared_key_ends_nothing_of_the_others);
    RUN(config_reset_ends_every_session);
    RUN(two_users_then_a_third_is_refused_and_root_is_admitted);
    RUN(a_user_that_logs_out_makes_room_for_another_user);
    RUN(the_slot_being_admitted_is_not_counted_against_itself);
    RUN(roots_sessions_do_not_lower_the_users_limit_beyond_the_rule);
    RUN(a_user_with_no_credential_record_is_refused_and_root_never_is);
    RUN(a_refusal_says_why_in_the_log_and_to_the_user);
    RUN(with_shared_places_the_kind_refuses_nobody_who_was_admitted);
)
