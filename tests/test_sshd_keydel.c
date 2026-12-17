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
    stub_log[0] = '\0';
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
    CHECK(strstr(stub_log, "key removed, ending laptop (session 1)") != NULL);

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
    CHECK(strstr(stub_log, "key removed, ending SFTP session 3 (session 3)") != NULL);
}

TEST(a_session_with_no_valid_login_ends_where_it_starts) {
    reset();
    login(0, key_a, sizeof(key_a), false, 6);
    sessions[0].auth_key_len = 0;               // nothing recorded (the key was too long)
    login(1, key_a, sizeof(key_a), true, 7);
    sessions[1].auth_key_len = 0;               // the same for SFTP
    login(2, key_b, sizeof(key_b), false, 8);
    sessions[2].auth_user = 1000;               // a user the key isn't listed for
    sshd_poll();
    CHECK(stub_disconnected[0] && stub_disconnected[1] && stub_disconnected[2]);
    CHECK(slot_shell[0] == NULL && slot_shell[2] == NULL);
    CHECK(strstr(stub_log, "no login that is still valid") != NULL);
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

int main(void) {
    RUN(key_del_ends_its_shell);
    RUN(key_del_ends_its_sftp);
    RUN(a_session_with_no_valid_login_ends_where_it_starts);
    RUN(trusted_sessions_untouched);
    sshd_stop();
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}
