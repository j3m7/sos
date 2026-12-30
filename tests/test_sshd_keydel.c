// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/ssh/sshd.c: `key del` ends the live sessions of that key (#497, audit F120). sshd.c runs
// behind fuzz_sshd_auth.c's stand-ins (included here, with its hooks: stub_log,
// stub_disconnected, stub_worth_keeping). A connected session whose key is no longer trusted is
// disconnected on the next sshd_poll(), shell or SFTP, and its shell is freed, not detached,
// even when it would be worth keeping; sessions of other keys go on.

#include "fuzz/fuzz_sshd_auth.c"

#include "test.h"

static const uint8_t key_a[] = "key-a-blob", key_b[] = "key-b-blob";

// Both keys are listed for root.
static void set_keys(bool with_a) {
    memset(&cfg, 0, sizeof(cfg));
    if (with_a) {
        config_key_t *k = &cfg.keys[cfg.key_count++];
        k->len = sizeof(key_a);
        memcpy(k->blob, key_a, sizeof(key_a));
        snprintf(k->comment, sizeof(k->comment), "laptop");
        k->uid_count = 1;
    }
    config_key_t *k = &cfg.keys[cfg.key_count++];
    k->len = sizeof(key_b);
    memcpy(k->blob, key_b, sizeof(key_b));
    snprintf(k->comment, sizeof(k->comment), "desktop");
    k->uid_count = 1;
}

static void login(unsigned slot, const uint8_t *key, size_t len, bool sftp, uint32_t id) {
    ssh_session_t *ss = &sessions[slot];
    ss->cstate = CS_CONNECT;
    ss->sftp = sftp;
    ss->session_id = id;
    snprintf(ss->login, sizeof(ss->login), "u%u", slot);
    memcpy(ss->auth_key, key, len);
    ss->auth_key_len = (uint16_t)len;
    ss->auth_user = 0;                          // root
}

static unsigned detached_count(void) {
    unsigned n = 0;
    for (unsigned k = 0; k < SOS_SSH_MAX_DETACHED; k++)
        n += detach_get(k) != NULL;
    return n;
}

static void reset(void) {
    sshd_stop();
    set_keys(true);
    static const uint8_t no_key[1];
    if (!sshd_start(no_key, sizeof(no_key)))
        abort();
    now = 1000000000;
    stub_disconnects = 0;
    memset(stub_disconnected, 0, sizeof(stub_disconnected));
    stub_log[0] = stub_printed[0] = stub_chat_name[0] = '\0';
    stub_worth_keeping = true;                  // a shell that would be detached on a drop
}

TEST(key_del_ends_its_shell) {
    reset();
    login(0, key_a, sizeof(key_a), false, 1);
    login(1, key_b, sizeof(key_b), false, 2);
    sshd_poll();
    CHECK(slot_shell[0] != NULL && slot_shell[1] != NULL);
    CHECK_EQ(stub_disconnects, 0);

    set_keys(false);                            // `key del` of key A
    sshd_poll();
    CHECK(stub_disconnected[0]);
    CHECK(!stub_disconnected[1]);               // the other key's session goes on
    CHECK(slot_shell[0] == NULL);               // freed...
    CHECK(slot_shell[1] != NULL);
    CHECK_EQ(detached_count(), 0);              // ...not detached
    CHECK(strstr(stub_log, "key no longer listed for its user, ending root/1 (session 1)") != NULL);

    // The connection then closes: nothing to detach, and the slot is free again.
    sessions[0].cstate = CS_CLOSING;
    sshd_poll();
    sessions[0].cstate = CS_NONE;
    sshd_poll();
    CHECK_EQ(detached_count(), 0);
    CHECK(slot_shell[0] == NULL);
}

TEST(key_del_ends_its_sftp) {
    reset();
    login(2, key_a, sizeof(key_a), true, 3);
    sshd_poll();
    CHECK(!stub_disconnected[2]);
    set_keys(false);
    sshd_poll();
    CHECK(stub_disconnected[2]);
    CHECK(strstr(stub_log, "key no longer listed for its user, ending SFTP session 3 (session 3)") != NULL);
}

TEST(a_session_with_no_valid_login_ends_where_it_starts) {
    reset();
    login(0, key_a, sizeof(key_a), false, 6);
    sessions[0].auth_key_len = 0;               // nothing recorded (the key was too long)
    login(1, key_a, sizeof(key_a), true, 7);
    sessions[1].auth_key_len = 0;               // the same for SFTP
    sshd_poll();
    CHECK(stub_disconnected[0] && stub_disconnected[1]);
    CHECK(slot_shell[0] == NULL);
    CHECK(strstr(stub_log, "no login that is still valid") != NULL);
    login(2, key_b, sizeof(key_b), false, 8);
    sessions[2].auth_user = 1000;               // a user the key isn't listed for
    sshd_poll();
    CHECK(stub_disconnected[2] && slot_shell[2] == NULL);
    CHECK(strstr(stub_log, "no longer listed for its user") != NULL);
}

// Two users on one key: the session says who it is by user and slot, and the key by its label.
static void login_as(unsigned slot, const uint8_t *key, size_t len, uint16_t uid, uint32_t id) {
    login(slot, key, len, false, id);
    sessions[slot].auth_user = uid;
}

TEST(a_session_knows_its_user_and_says_so) {
    reset();
    uint16_t alice = 0;
    CHECK(config_user_add(&cfg, "alice", &alice) == NULL);
    cfg.keys[0].uids[cfg.keys[0].uid_count++] = alice;      // key A: root and alice
    login_as(0, key_a, sizeof(key_a), alice, 11);
    login_as(1, key_a, sizeof(key_a), 0, 12);
    sshd_poll();
    CHECK(slot_shell[0] && slot_shell[1]);
    CHECK_EQ(slot_shell[0]->sh.login_uid, alice);
    CHECK(!strcmp(slot_shell[0]->sh.login_user, "alice"));
    CHECK_EQ(slot_shell[1]->sh.login_uid, 0);
    CHECK(!strcmp(slot_shell[1]->sh.login_user, "root"));
    CHECK(!strcmp(slot_shell[0]->who, "alice/1"));
    CHECK(!strcmp(slot_shell[1]->who, "root/2"));
    CHECK(strstr(stub_printed, "logged in as alice (key laptop)\n"));
    CHECK(strstr(stub_printed, "logged in as root (key laptop)\n"));
    CHECK_EQ(stub_chat_slot, 2);                            // chat adds the slot to the name
    CHECK(!strcmp(stub_chat_name, "root"));
    // Over SSH root is root (users.md §8.1) and alice is not; neither is the console.
    CHECK(!shell_is_root(&slot_shell[0]->sh) && shell_is_root(&slot_shell[1]->sh));
    CHECK(!shell_is_console(&slot_shell[0]->sh) && !shell_is_console(&slot_shell[1]->sh));
    // The record of changes names the login: its key (fingerprint, comment; never its number) and
    // where from (users.md §8.4).
    char who[160];
    slot_shell[1]->sh.io->identity(&slot_shell[1]->sh, who, sizeof(who));
    CHECK(!strncmp(who, "(SHA256:", 8));
    CHECK(strstr(who, " laptop) from ") != NULL);
    CHECK(!strstr(who, "key 1"));
}

// A key without a comment is named by its number, once: "(key 2)", not "(key key 2)".
TEST(a_key_without_a_comment_is_greeted_by_its_number) {
    reset();
    cfg.keys[1].comment[0] = '\0';
    login_as(0, key_b, sizeof(key_b), 0, 13);
    sshd_poll();
    CHECK(slot_shell[0] != NULL);
    CHECK(strstr(stub_printed, "logged in as root (key 2)\n"));
    CHECK(!strstr(stub_printed, "key key"));
}

// --- the four ways a login stops being valid (docs/design/users.md §5.3) -----------------------

enum { ALICE_A, BOB_A, THIRD, ALICE_B = THIRD, ROOT_A_SFTP = THIRD };   // the slots (3 at most)

// Users alice and bob. Key A is listed for root, alice and bob; key B for alice alone. Alice and
// bob are logged in on key A, and a third session is root's SFTP on key A, or (alice_on_b) alice
// again on key B.
static uint16_t alice_uid, bob_uid;
static void shared_key_setup(bool alice_on_b) {
    reset();
    memset(&cfg, 0, sizeof(cfg));
    CHECK(config_user_add(&cfg, "alice", &alice_uid) == NULL);
    CHECK(config_user_add(&cfg, "bob", &bob_uid) == NULL);
    config_key_t a = {.len = sizeof(key_a), .uid_count = 3};
    memcpy(a.blob, key_a, sizeof(key_a));
    snprintf(a.comment, sizeof(a.comment), "laptop");
    a.uids[0] = 0;
    a.uids[1] = alice_uid;
    a.uids[2] = bob_uid;
    CHECK(config_key_add(&cfg, &a) == NULL);
    config_key_t b = {.len = sizeof(key_b), .uid_count = 1};
    memcpy(b.blob, key_b, sizeof(key_b));
    snprintf(b.comment, sizeof(b.comment), "desktop");
    b.uids[0] = alice_uid;
    CHECK(config_key_add(&cfg, &b) == NULL);
    login_as(ALICE_A, key_a, sizeof(key_a), alice_uid, 21);
    // Only 2 sessions may be ordinary users' (permissions.md §11): with alice on both keys, the
    // other user on key A is root's.
    login_as(BOB_A, key_a, sizeof(key_a), alice_on_b ? 0 : bob_uid, 22);
    if (alice_on_b)
        login_as(ALICE_B, key_b, sizeof(key_b), alice_uid, 24);
    else
        login(ROOT_A_SFTP, key_a, sizeof(key_a), true, 23);
    sshd_poll();
    CHECK(slot_shell[ALICE_A] && slot_shell[BOB_A]);
    CHECK_EQ(stub_disconnects, 0);
}

static bool ended(unsigned slot) { return stub_disconnected[slot]; }

TEST(key_del_of_a_key_ends_every_users_sessions_on_it) {
    shared_key_setup(false);
    CHECK(config_key_remove(&cfg, 0));                      // `key del 1`
    sshd_poll();
    CHECK(ended(ALICE_A) && ended(BOB_A) && ended(ROOT_A_SFTP));
    CHECK(slot_shell[ALICE_A] == NULL && slot_shell[BOB_A] == NULL);   // freed...
    CHECK_EQ(detached_count(), 0);                          // ...not detached
}

TEST(key_del_of_a_key_leaves_the_same_users_other_key_alone) {
    shared_key_setup(true);
    CHECK(config_key_remove(&cfg, 0));                      // `key del 1`: key A
    sshd_poll();
    CHECK(ended(ALICE_A) && ended(BOB_A));
    CHECK(!ended(ALICE_B) && slot_shell[ALICE_B] != NULL);  // alice on key B goes on
}

TEST(key_del_of_one_user_ends_that_users_sessions_and_not_the_others_on_the_key) {
    shared_key_setup(false);
    CHECK(config_key_remove_user(&cfg, 0, bob_uid, NULL));  // `key del 1 bob`
    sshd_poll();
    CHECK(ended(BOB_A));
    CHECK(!ended(ALICE_A) && !ended(ROOT_A_SFTP));
    CHECK(slot_shell[BOB_A] == NULL && slot_shell[ALICE_A] != NULL);
    CHECK_EQ(detached_count(), 0);
    CHECK(config_key_remove_user(&cfg, 0, 0, NULL));        // `key del 1 root`: the SFTP one
    sshd_poll();
    CHECK(ended(ROOT_A_SFTP) && !ended(ALICE_A));
}

TEST(user_del_ends_that_users_sessions_on_every_key) {
    shared_key_setup(true);
    unsigned keys = 0;
    CHECK(config_user_remove(&cfg, "alice", &keys) == NULL);    // `user del alice`
    CHECK_EQ(keys, 1);                                      // key B was hers alone
    sshd_poll();
    CHECK(ended(ALICE_A) && ended(ALICE_B));
    CHECK(!ended(BOB_A));                                   // key A is still the other's (root's)
    CHECK(slot_shell[ALICE_A] == NULL && slot_shell[ALICE_B] == NULL);
    CHECK(slot_shell[BOB_A] != NULL);
}

TEST(user_del_of_another_user_on_the_key_ends_nothing_else) {
    shared_key_setup(false);
    CHECK(config_user_remove(&cfg, "bob", NULL) == NULL);
    sshd_poll();
    CHECK(ended(BOB_A));
    CHECK(!ended(ALICE_A) && !ended(ROOT_A_SFTP));
}

TEST(config_reset_ends_every_session) {
    shared_key_setup(false);
    config_defaults(&cfg);                                  // `config reset`: no users, no keys
    sshd_poll();
    CHECK(ended(ALICE_A) && ended(BOB_A) && ended(ROOT_A_SFTP));
    CHECK(slot_shell[ALICE_A] == NULL && slot_shell[BOB_A] == NULL);
    CHECK_EQ(detached_count(), 0);
}

// A detached shell goes the same way: freed when its key is no longer listed for its user, and
// left alone when another user is taken off the same key.
TEST(a_detached_shell_is_freed_when_its_key_is_no_longer_listed_for_its_user) {
    shared_key_setup(false);
    sessions[BOB_A].cstate = CS_CLOSING;                    // bob's connection drops: detached
    sessions[ALICE_A].cstate = CS_CLOSING;                  // so does alice's, on the same key
    sshd_poll();
    CHECK_EQ(detached_count(), 2);
    CHECK(config_key_remove_user(&cfg, 0, bob_uid, NULL));
    sshd_poll();
    CHECK_EQ(detached_count(), 1);                          // bob's went, alice's stays
    CHECK(!strcmp((detach_get(0) ? detach_get(0) : detach_get(1))->sh.login_user, "alice"));
    CHECK(config_key_remove(&cfg, 0));
    sshd_poll();
    CHECK_EQ(detached_count(), 0);
}

// `sudo` (docs/design/sudo.md §5.3): what ends with a dropped or ended session is logged with its
// key and address, so its shell can still be asked for them then.
static char left_by[160], end_by[160];
static unsigned left_calls;
static void say_left(shell_t *sh) {
    left_calls++;
    sh->io->identity(sh, left_by, sizeof(left_by));
}
static void say_end(shell_t *sh) { sh->io->identity(sh, end_by, sizeof(end_by)); }
static bool names_laptop(const char *by) {
    return !strncmp(by, "(SHA256:", 8) && strstr(by, " laptop) from ");
}

// Alice's key A is marked `+sudo`, and she runs something as root in both of her shells.
static void sudo_setup(void) {
    shared_key_setup(false);
    CHECK(config_key_remove_user(&cfg, 0, 0, NULL));        // not root's key: only the mark counts
    cfg.keys[0].uids[cfg.keys[0].uid_count++] = CONFIG_UID_SUDO;
    sshd_poll();
    sessions[ROOT_A_SFTP].cstate = CS_NONE;                 // root's own session has ended with that
    sshd_poll();
    stub_shell_left = say_left;
    stub_shell_end = say_end;
    left_by[0] = end_by[0] = '\0';
    left_calls = 0;
    CHECK(slot_shell[ALICE_A]->sh.io->may_sudo(&slot_shell[ALICE_A]->sh));
    slot_shell[ALICE_A]->sh.job.elevated = SHELL_ELEVATED;
    sshd_poll();
    CHECK(!ended(ALICE_A) && left_calls == 0);              // the key may: it goes on
}
static void sudo_teardown(void) {
    stub_shell_left = stub_shell_end = NULL;
    CHECK_EQ(detached_count(), 0);
}

TEST(a_key_without_its_mark_ends_the_session_that_runs_a_root_line) {
    sudo_setup();
    cfg.keys[0].uid_count--;                                // `key del 1 +sudo`
    CHECK(!slot_shell[BOB_A]->sh.io->may_sudo(&slot_shell[BOB_A]->sh));
    sshd_poll();
    CHECK(ended(ALICE_A) && !slot_shell[ALICE_A]);
    CHECK(!ended(BOB_A) && slot_shell[BOB_A]);              // the same key, nothing as root
    CHECK(strstr(stub_log, "key may no longer sudo, ending alice/1") != NULL);
    CHECK(names_laptop(end_by));
    sudo_teardown();
}

// A session that only remembers the password goes on without it, and doesn't get it back with the mark.
TEST(a_key_without_its_mark_forgets_the_password) {
    sudo_setup();
    slot_shell[ALICE_A]->sh.job.elevated = 0;
    slot_shell[ALICE_A]->sh.sudo_until_us = slot_shell[BOB_A]->sh.sudo_until_us = UINT64_MAX;
    sshd_poll();
    CHECK(slot_shell[ALICE_A]->sh.sudo_until_us);           // the key may
    cfg.keys[0].uid_count--;
    sshd_poll();
    cfg.keys[0].uid_count++;
    CHECK(!ended(ALICE_A) && slot_shell[ALICE_A] && !slot_shell[ALICE_A]->sh.sudo_until_us);
    CHECK(slot_shell[BOB_A] && !slot_shell[BOB_A]->sh.sudo_until_us);
    sudo_teardown();
}

TEST(a_dropped_session_with_a_root_line_is_told_with_its_key) {
    sudo_setup();
    sessions[ALICE_A].cstate = CS_CLOSING;
    sshd_poll();
    CHECK_EQ(left_calls, 1);
    CHECK(names_laptop(left_by));
    CHECK(!slot_shell[ALICE_A]);                            // and its slot is free
    CHECK_EQ(detached_count(), 1);                          // its line only runs: it goes on
    CHECK_EQ(end_by[0], '\0');
    sshd_poll();
    CHECK_EQ(detached_count(), 1);
    cfg.keys[0].uid_count--;                                // until the mark goes
    sshd_poll();
    CHECK_EQ(detached_count(), 0);
    CHECK(names_laptop(end_by));
    sudo_teardown();
}

TEST(trusted_sessions_untouched) {
    reset();
    login(0, key_a, sizeof(key_a), false, 4);
    login(1, key_b, sizeof(key_b), true, 5);
    for (int k = 0; k < 3; k++)
        sshd_poll();
    CHECK_EQ(stub_disconnects, 0);
    CHECK(slot_shell[0] != NULL);
}

// --- the session an SFTP step serves (docs/design/users.md §7) ---------------------------------

// pico-sshd calls the step hook with the session before each SFTP step and with NULL after it. It
// names the session's user to the file functions and says whether its login is valid then: the
// check is made at the start of the step, before any file call, where sshd_poll()'s check has not
// run yet (the pass in which the handshake finishes).
TEST(an_sftp_step_names_its_user_and_whether_the_login_is_valid) {
    reset();
    CHECK(server->sftp_step_cb != NULL);
    uint16_t alice = 0;
    CHECK(config_user_add(&cfg, "alice", &alice) == NULL);
    cfg.keys[0].uids[cfg.keys[0].uid_count++] = alice;      // key A: root and alice
    login(0, key_a, sizeof(key_a), true, 31);
    sessions[0].auth_user = alice;
    sshd_poll();                                             // the session is admitted (sftp_step_cb)
    server->sftp_step_cb(server->auth_cb_ctx, &sessions[0]);
    CHECK(stub_sftp_serving && stub_sftp_valid && stub_sftp_uid == alice);
    server->sftp_step_cb(server->auth_cb_ctx, NULL);
    CHECK(!stub_sftp_serving);

    sessions[0].auth_user = 0;                               // root: key A is listed for root
    server->sftp_step_cb(server->auth_cb_ctx, &sessions[0]);
    CHECK(stub_sftp_serving && stub_sftp_valid && stub_sftp_uid == 0);
    server->sftp_step_cb(server->auth_cb_ctx, NULL);

    // The key was removed from the configuration since the last pass: not valid, and not served.
    set_keys(false);
    sessions[0].auth_user = 0;
    server->sftp_step_cb(server->auth_cb_ctx, &sessions[0]);
    CHECK(stub_sftp_serving && !stub_sftp_valid);
    server->sftp_step_cb(server->auth_cb_ctx, NULL);

    // No key recorded (a login that never was one): not valid either.
    reset();
    login(1, key_b, sizeof(key_b), true, 32);
    sessions[1].auth_key_len = 0;
    server->sftp_step_cb(server->auth_cb_ctx, &sessions[1]);
    CHECK(stub_sftp_serving && !stub_sftp_valid);
    server->sftp_step_cb(server->auth_cb_ctx, NULL);
    // A user the key isn't listed for.
    login(2, key_b, sizeof(key_b), true, 33);
    sessions[2].auth_user = 1000;
    server->sftp_step_cb(server->auth_cb_ctx, &sessions[2]);
    CHECK(stub_sftp_serving && !stub_sftp_valid && stub_sftp_uid == 1000);
    server->sftp_step_cb(server->auth_cb_ctx, NULL);
}

// The server's own auth_verified_cb (what pico-sshd calls once the signature is verified), by name
// and key (users.md §5.1): the key must be listed for the name's own user. Key A is listed for
// root and for alice, key B for root only, key C for nobody's name here (bob has none). A
// refused login leaves the user it was given as the "none" value, so no session takes up a
// user's rights from a refusal.
TEST(the_verified_login_is_decided_by_name_and_key) {
    reset();
    uint16_t alice = 0, bob = 0;
    CHECK(config_user_add(&cfg, "alice", &alice) == NULL);
    CHECK(config_user_add(&cfg, "bob", &bob) == NULL);
    cfg.keys[0].uids[cfg.keys[0].uid_count++] = alice;      // key A: root and alice (laptop)
    // Key B: root only, key C: bob only.
    static const uint8_t key_c[] = "key-c-blob";
    config_key_t *kc = &cfg.keys[cfg.key_count++];
    kc->len = sizeof(key_c);
    memcpy(kc->blob, key_c, sizeof(key_c));
    kc->uid_count = 1;
    kc->uids[0] = bob;
    static const struct {
        const char *name;
        const uint8_t *key;
        size_t key_len;
        bool ok;
        int uid;                    // the user it is recorded as: -2 alice, -3 bob; -1 the none value
    } rows[] = {
        {"root", key_a, sizeof(key_a), true, 0},
        {"alice", key_a, sizeof(key_a), true, -2},
        {"root", key_b, sizeof(key_b), true, 0},
        {"alice", key_b, sizeof(key_b), false, -1},         // another user with root's key
        {"bob", key_a, sizeof(key_a), false, -1},           // a key listed only for others
        {"bob", key_b, sizeof(key_b), false, -1},
        {"root", key_c, sizeof(key_c), false, -1},          // root with a key listed for another
        {"alice", key_c, sizeof(key_c), false, -1},
        {"bob", key_c, sizeof(key_c), true, -3},
        {"carol", key_a, sizeof(key_a), false, -1},         // an unknown name
        {"Root", key_a, sizeof(key_a), false, -1},          // names are compared as typed
        {"roo", key_a, sizeof(key_a), false, -1},
        {"root ", key_a, sizeof(key_a), false, -1},
        {"", key_a, sizeof(key_a), false, -1},              // an empty name
        {"root", key_a, 0, false, -1},                      // no key
    };
    for (unsigned i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        uint16_t user = SHELL_UID_NOBODY;                   // the none value
        int want = rows[i].uid == -2 ? alice : rows[i].uid == -3 ? bob : rows[i].uid;
        bool ok = server->auth_verified_cb(server->auth_cb_ctx, (const byte *)rows[i].name,
                                           (word32)strlen(rows[i].name), rows[i].key,
                                           (word32)rows[i].key_len, &user);
        if (ok != rows[i].ok || (rows[i].ok ? (int)user != want : user != SHELL_UID_NOBODY))
            printf("row %u: %s with key %.5s: %d, user %u\n", i, rows[i].name, (const char *)rows[i].key,
                   ok, user);
        CHECK_EQ(ok, rows[i].ok);
        if (rows[i].ok)
            CHECK_EQ((int)user, want);
        else
            CHECK_EQ(user, SHELL_UID_NOBODY);
    }
    // A name with an embedded NUL is not root's ("root\0x"), and a name over the limit is nobody's.
    uint16_t user = SHELL_UID_NOBODY;
    CHECK(!server->auth_verified_cb(server->auth_cb_ctx, (const byte *)"root\0x", 6, key_a,
                                    sizeof(key_a), &user));
    CHECK(!server->auth_verified_cb(server->auth_cb_ctx, (const byte *)"root", 0, key_a,
                                    sizeof(key_a), &user));
    CHECK_EQ(user, SHELL_UID_NOBODY);
}

// Lines about connections without a login have a limit, the others none, and a login gives back
// what its connection took.
TEST(lines_without_a_login_have_a_limit) {
    reset();
    memset(&no_login_spare, 0, sizeof(no_login_spare));
    stub_server_lines = 0;
    for (unsigned i = 0; i < 3 * LOG_SPARE; i++)
        server->log_cb(LOG_AUTH | LOG_NOLOGIN | LOG_NOTICE, "x");
    CHECK_EQ(stub_server_lines, LOG_SPARE);
    CHECK(strstr(stub_log, "are left out from here") != NULL);
    stub_server_lines = 0;
    for (unsigned i = 0; i < 3 * LOG_SPARE; i++)
        server->log_cb(LOG_AUTH | LOG_NOTICE, "x");
    CHECK_EQ(stub_server_lines, 3 * LOG_SPARE);
    now += LOG_SPARE_US;
    server->log_cb(LOG_AUTH | LOG_NOLOGIN | LOG_NOTICE, "x");
    CHECK(strstr(stub_log, "200 messages about connections without a login") != NULL);
    // Logins one after the other, many more than the limit: none of their lines is left out.
    memset(&no_login_spare, 0, sizeof(no_login_spare));
    stub_server_lines = 0;
    for (unsigned i = 0; i < 3 * LOG_SPARE; i++) {
        uint16_t user = SHELL_UID_NOBODY;
        server->log_cb(LOG_AUTH | LOG_NOLOGIN | LOG_NOTICE, "x");
        CHECK(server->auth_verified_cb(server->auth_cb_ctx, (const byte *)"root", 4, key_a,
                                       sizeof(key_a), &user));
    }
    CHECK_EQ(stub_server_lines, 3 * LOG_SPARE);
}

// One session of `uid` as pico-sshd makes it: the verified login (auth_verified_cb, the session
// still in CS_ACCEPT, its own record empty), the key and user recorded, the handshake done
// (CS_CONNECT). The step hook then runs in the same pass, before sshd_poll() (server.c), as it
// does when the client's first request is already there.
static bool sftp_session_opens(unsigned slot, uint16_t uid, uint32_t id, bool *first_pass_valid) {
    ssh_session_t *ss = &sessions[slot];
    uint16_t user = SHELL_UID_NOBODY;
    if (!server->auth_verified_cb(server->auth_cb_ctx, (const byte *)"alice", 5, key_a,
                                  sizeof(key_a), &user))
        return false;
    CHECK_EQ(user, uid);
    ss->cstate = CS_ACCEPT;
    ss->auth_user = user;
    memcpy(ss->auth_key, key_a, sizeof(key_a));
    ss->auth_key_len = sizeof(key_a);
    ss->sftp = true;
    ss->cstate = CS_CONNECT;
    ss->session_id = id;
    server->sftp_step_cb(server->auth_cb_ctx, ss);
    *first_pass_valid = stub_sftp_valid;
    server->sftp_step_cb(server->auth_cb_ctx, NULL);
    sshd_poll();
    return true;
}

// The session ends the way a client's does: the server disconnects (CS_CLOSING), the client
// closes, the slot is free.
static void sftp_session_closes(unsigned slot) {
    ssh_session_t *ss = &sessions[slot];
    ss->cstate = CS_CLOSING;
    sshd_poll();
    ss->cstate = CS_NONE;
    ss->auth_key_len = 0;
    ss->auth_user = SHELL_UID_NOBODY;
    sshd_poll();
}

// #1458: one user's quick sequential SFTP sessions, each closed before the next opens, are all
// admitted and all served from their first pass on, whichever slot they get.
TEST(sequential_sftp_sessions_of_one_user_are_all_admitted_and_served) {
    reset();
    uint16_t alice = 0;
    CHECK(config_user_add(&cfg, "alice", &alice) == NULL);
    cfg.keys[0].uids[cfg.keys[0].uid_count++] = alice;
    for (unsigned n = 0; n < 12; n++) {
        unsigned slot = n % SOS_SSH_MAX_SESSIONS;
        bool first_pass_valid = false;
        stub_disconnects = 0;
        CHECK(sftp_session_opens(slot, alice, 100 + n, &first_pass_valid));
        CHECK(first_pass_valid);                // not refused in the pass the handshake ended in
        CHECK_EQ(stub_disconnects, 0);
        CHECK(stub_sftp_uid == alice);
        sftp_session_closes(slot);
    }
    CHECK(strstr(stub_log, "refused") == NULL);
}

// The limit stays: a user's third session at once is refused, the seat kept for root; the
// refusal frees nothing and a closed session gives its seat back.
TEST(a_users_limit_and_roots_seat_stay) {
    reset();
    uint16_t alice = 0;
    CHECK(config_user_add(&cfg, "alice", &alice) == NULL);
    cfg.keys[0].uids[cfg.keys[0].uid_count++] = alice;
    bool v;
    CHECK(sftp_session_opens(0, alice, 200, &v));
    CHECK(sftp_session_opens(1, alice, 201, &v));
    uint16_t user = SHELL_UID_NOBODY;
    stub_log[0] = '\0';
    server->auth_refused_why = NULL;
    CHECK(!server->auth_verified_cb(server->auth_cb_ctx, (const byte *)"alice", 5, key_a,
                                    sizeof(key_a), &user));
    CHECK(server->auth_refused_why != NULL &&
          !strcmp(server->auth_refused_why, "the last session is kept for root"));
    CHECK(strstr(stub_log, "refused") == NULL);         // pico-sshd's line says it, not a second one
    sftp_session_closes(1);
    CHECK(sftp_session_opens(1, alice, 202, &v));
    // root takes the third seat
    user = SHELL_UID_NOBODY;
    CHECK(server->auth_verified_cb(server->auth_cb_ctx, (const byte *)"root", 4, key_a,
                                   sizeof(key_a), &user));
    CHECK_EQ(user, 0);
}

// A session the limit would refuse (a third of one user's, past what verified_cb() let through)
// is not served in its first pass either, and sshd_poll() ends it.
TEST(the_first_pass_serves_nothing_past_the_limit) {
    reset();
    uint16_t alice = 0;
    CHECK(config_user_add(&cfg, "alice", &alice) == NULL);
    cfg.keys[0].uids[cfg.keys[0].uid_count++] = alice;
    bool v;
    CHECK(sftp_session_opens(0, alice, 300, &v));
    CHECK(sftp_session_opens(1, alice, 301, &v));
    login_as(2, key_a, sizeof(key_a), alice, 302);
    sessions[2].sftp = true;
    server->sftp_step_cb(server->auth_cb_ctx, &sessions[2]);
    CHECK(stub_sftp_serving && !stub_sftp_valid);
    server->sftp_step_cb(server->auth_cb_ctx, NULL);
    sshd_poll();
    CHECK(stub_disconnected[2]);
}

int main(void) {
    RUN(lines_without_a_login_have_a_limit);
    RUN(the_first_pass_serves_nothing_past_the_limit);
    RUN(sequential_sftp_sessions_of_one_user_are_all_admitted_and_served);
    RUN(a_users_limit_and_roots_seat_stay);
    RUN(an_sftp_step_names_its_user_and_whether_the_login_is_valid);
    RUN(key_del_ends_its_shell);
    RUN(key_del_ends_its_sftp);
    RUN(key_del_of_a_key_ends_every_users_sessions_on_it);
    RUN(key_del_of_one_user_ends_that_users_sessions_and_not_the_others_on_the_key);
    RUN(user_del_ends_that_users_sessions_on_every_key);
    RUN(key_del_of_a_key_leaves_the_same_users_other_key_alone);
    RUN(user_del_of_another_user_on_the_key_ends_nothing_else);
    RUN(config_reset_ends_every_session);
    RUN(a_detached_shell_is_freed_when_its_key_is_no_longer_listed_for_its_user);
    RUN(a_session_with_no_valid_login_ends_where_it_starts);
    RUN(a_session_knows_its_user_and_says_so);
    RUN(the_verified_login_is_decided_by_name_and_key);
    RUN(a_key_without_a_comment_is_greeted_by_its_number);
    RUN(trusted_sessions_untouched);
    RUN(a_key_without_its_mark_ends_the_session_that_runs_a_root_line);
    RUN(a_key_without_its_mark_forgets_the_password);
    RUN(a_dropped_session_with_a_root_line_is_told_with_its_key);
    sshd_stop();
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}
