// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/ssh/sshd.c with a Pico Plus 2 W's six sessions (ssh/ssh_limits.h): 4 places for shells and 2
// for SFTP, the last shell's for root. Behind fuzz_sshd_auth.c's stand-ins, as test_sshd_keydel.c.

#include "fuzz/fuzz_sshd_auth.c"

#include "test.h"

_Static_assert(SOS_SSH_MAX_SESSIONS == 6 && SOS_SSH_MAX_SHELLS == 4 && SOS_SSH_MAX_SFTP == 2,
               "the Plus 2 W's places");

static const uint8_t key_a[] = "key-a-blob";
static uint16_t alice;
static uint32_t next_session = 100;

static void reset(void) {
    sshd_stop();
    memset(&cfg, 0, sizeof(cfg));
    CHECK(config_user_add(&cfg, "alice", &alice) == NULL);
    config_key_t *k = &cfg.keys[cfg.key_count++];
    k->len = sizeof(key_a);
    memcpy(k->blob, key_a, sizeof(key_a));
    snprintf(k->comment, sizeof(k->comment), "laptop");
    k->uids[0] = 0;
    k->uids[1] = alice;
    k->uid_count = 2;
    static const uint8_t no_key[1];
    if (!sshd_start(no_key, sizeof(no_key)))
        abort();
    now += 1000000000;                          // the refusals' lines have their room again
    memset(stub_disconnected, 0, sizeof(stub_disconnected));
    stub_log[0] = stub_printed[0] = '\0';
    stub_worth_keeping = false;
}

// A login as pico-sshd makes it, up to the client's request for a shell or SFTP. The slot, or -1
// where the login itself is refused.
static int begins(const char *name) {
    int slot = 0;
    while (slot < SOS_SSH_MAX_SESSIONS && sessions[slot].cstate != CS_NONE)
        slot++;
    uint16_t user = SHELL_UID_NOBODY;
    if (slot == SOS_SSH_MAX_SESSIONS ||
        !server->auth_verified_cb(server->auth_cb_ctx, (const byte *)name, (word32)strlen(name),
                                  key_a, sizeof(key_a), &user))
        return -1;
    ssh_session_t *ss = &sessions[slot];
    ss->cstate = CS_ACCEPT;
    ss->sftp = false;
    ss->session_id = next_session++;
    ss->auth_user = user;
    memcpy(ss->auth_key, key_a, sizeof(key_a));
    ss->auth_key_len = sizeof(key_a);
    stub_disconnected[slot] = false;
    return slot;
}
static bool asks_sftp(int slot) {
    ssh_session_t *ss = &sessions[slot];
    if (!server->sftp_admit_cb(server->auth_cb_ctx, ss))
        return false;
    ss->sftp = true;
    return true;
}
static void closes(int slot) {
    sessions[slot].cstate = CS_CLOSING;
    sshd_poll();
    sessions[slot].cstate = CS_NONE;
    sessions[slot].auth_key_len = 0;
    sessions[slot].auth_user = SHELL_UID_NOBODY;
    sshd_poll();
}

// The whole of a login; the slot while it goes on, -1 if it was refused (its slot is free again).
static int opens(const char *name, bool sftp) {
    int slot = begins(name);
    if (slot < 0)
        return -1;
    bool ok = !sftp || asks_sftp(slot);
    if (ok) {
        sessions[slot].cstate = CS_CONNECT;
        sshd_poll();
        ok = !stub_disconnected[slot];
        CHECK(sftp || (slot_shell[slot] != NULL) == ok);
    }
    if (!ok)
        closes(slot);
    return ok ? slot : -1;
}

TEST(four_shells_and_two_sftp_at_once) {
    reset();
    for (int i = 0; i < 3; i++)
        CHECK(opens("alice", false) >= 0);
    CHECK(opens("alice", true) >= 0);
    CHECK(opens("alice", true) >= 0);
    CHECK(opens("root", false) >= 0);
    CHECK_EQ(opens("root", false), -1);         // all six are held
}

TEST(the_last_shell_is_roots) {
    reset();
    for (int i = 0; i < 3; i++)
        CHECK(opens("alice", false) >= 0);
    CHECK_EQ(opens("alice", false), -1);
    CHECK(strstr(stub_log, "the last shell session is kept for root"));
    CHECK(opens("alice", true) >= 0);           // SFTP has places of its own
    CHECK(opens("root", false) >= 0);
}

TEST(a_third_sftp_is_refused_at_its_request_roots_too) {
    reset();
    CHECK(opens("alice", true) >= 0);
    int second = opens("alice", true);
    CHECK(second >= 0);
    CHECK_EQ(opens("alice", true), -1);
    CHECK(strstr(stub_log, "SFTP for alice refused: all SFTP sessions are in use"));
    CHECK_EQ(opens("root", true), -1);
    CHECK(opens("root", false) >= 0);           // root's way in is a shell
    closes(second);
    CHECK(opens("alice", true) >= 0);           // its place is free again
}

TEST(a_fifth_shell_is_refused_even_roots) {
    reset();
    for (int i = 0; i < 4; i++)
        CHECK(opens("root", false) >= 0);
    CHECK_EQ(opens("root", false), -1);
    CHECK(strstr(stub_log, "all shell sessions are in use"));
    CHECK(opens("alice", true) >= 0);
}

// Logins that get as far as their request together: one place left goes to one of them, and never
// to none.
TEST(two_that_start_together_do_not_refuse_each_other) {
    reset();
    CHECK(opens("alice", true) >= 0);
    int a = begins("alice"), b = begins("alice");
    CHECK(a >= 0 && b >= 0);
    CHECK(asks_sftp(a));
    CHECK(!asks_sftp(b));

    reset();
    for (int i = 0; i < 2; i++)
        CHECK(opens("alice", false) >= 0);
    a = begins("alice");
    b = begins("alice");
    CHECK(a >= 0 && b >= 0);
    sessions[a].cstate = sessions[b].cstate = CS_CONNECT;
    sshd_poll();                                // both in one pass
    CHECK_EQ(!stub_disconnected[a] + !stub_disconnected[b], 1);
}

TEST(a_shell_that_ends_gives_its_place_back) {
    reset();
    int s[3];
    for (int i = 0; i < 3; i++)
        s[i] = opens("alice", false);
    CHECK_EQ(opens("alice", false), -1);
    closes(s[1]);
    CHECK(opens("alice", false) >= 0);
}

// A shell that ends in the pass a new one starts in, whichever slot is looked at first: the new one
// has the place, and there is never a shell more than places (chat's table, the shells').
TEST(a_place_left_and_taken_in_one_pass_is_one_shell) {
    reset();
    stub_chat_most = 0;
    int s[4];
    for (int i = 0; i < 4; i++)
        s[i] = opens("root", false);
    CHECK_EQ(stub_chat_most, 4);
    closes(s[0]);                               // slot 0 is free, and a shell too
    CHECK_EQ(opens("root", true), s[0]);        // (SFTP, so that the next shell's slot is above)
    int last = opens("root", false);
    CHECK(last > s[3]);
    closes(s[0]);
    int a = begins("root");                     // in slot 0, below the one that ends
    CHECK_EQ(a, s[0]);
    sessions[a].cstate = CS_CONNECT;
    sessions[last].cstate = CS_CLOSING;
    sshd_poll();
    CHECK(!stub_disconnected[a] && slot_shell[a] != NULL && slot_shell[last] == NULL);
    CHECK_EQ(stub_chat_most, 4);
}

// The same with a shell that ends itself (`logout`) in the pass, before the new one's slot is
// looked at.
static const shell_t *logs_out;
static void logout_poll(shell_t *sh) {
    if (sh == logs_out)
        sessions[0].cstate = CS_CLOSING;        // as ssh_session_disconnect() leaves it
}

TEST(a_logout_and_a_login_in_one_pass_are_one_shell) {
    reset();
    stub_chat_most = 0;
    for (int i = 0; i < 4; i++)
        CHECK_EQ(opens("root", false), i);
    int a = begins("root");
    CHECK_EQ(a, 4);
    sessions[a].cstate = CS_CONNECT;
    logs_out = &slot_shell[0]->sh;
    stub_shell_poll = logout_poll;
    sshd_poll();
    stub_shell_poll = NULL;
    CHECK(slot_shell[0] == NULL && slot_shell[a] != NULL && !stub_disconnected[a]);
    CHECK_EQ(stub_chat_most, 4);
}

// A restart (core/restart.h): every session is closed, a shell's and SFTP's, and it is waited for only
// as long as one is closing. A login still under way has nothing to be told.
TEST(a_restart_ends_every_session) {
    static const char why[] = "the board is restarting";
    reset();
    CHECK(!sshd_end_all(why));
    int shell = opens("alice", false), sftp = opens("alice", true), coming = begins("root");
    CHECK(shell >= 0 && sftp >= 0 && coming >= 0);
    sessions[shell].busy = true;                // a command still running doesn't hold it up
    CHECK(sshd_end_all(why));
    CHECK(stub_disconnected[shell] && stub_disconnected[sftp] && !stub_disconnected[coming]);
    CHECK(!sessions[shell].busy);
    CHECK(slot_shell[shell] != NULL);           // its shell is in the middle of the command
    sessions[shell].cstate = sessions[sftp].cstate = CS_CLOSING;    // as pico-sshd leaves them
    CHECK(sshd_end_all(why));
    sessions[shell].cstate = CS_NONE;
    CHECK(sshd_end_all(why));
    sessions[sftp].cstate = CS_NONE;
    CHECK(!sshd_end_all(why));                  // a login under way isn't waited for
    sessions[coming].cstate = CS_CONNECT;       // but closed if it finishes meanwhile
    CHECK(sshd_end_all(why));
    CHECK(stub_disconnected[coming]);
    sshd_stop();
    CHECK(!sshd_end_all(why));
}

// A session that is over and still sends its last output holds its slot, so it counts among its
// user's until that is out. Its shell is freed: another one may start.
TEST(a_closing_session_counts_until_its_output_is_out) {
    reset();
    int s[SOS_SSH_MAX_SESSIONS - 1];
    for (int i = 0; i < SOS_SSH_MAX_SESSIONS - 1; i++) {
        s[i] = opens("alice", false);
        CHECK(s[i] >= 0);
        sessions[s[i]].exit_sent = false;
        sessions[s[i]].cstate = CS_CLOSING;     // as ssh_session_disconnect() leaves it
        sshd_poll();
    }
    CHECK_EQ(opens("alice", false), -1);
    CHECK_EQ(opens("alice", true), -1);
    int root = opens("root", false);
    CHECK(root >= 0);
    closes(root);
    sessions[s[1]].exit_sent = true;            // a new connection may have this slot now
    CHECK(opens("alice", false) >= 0);
    reset();
}

TEST_MAIN(
    RUN(a_closing_session_counts_until_its_output_is_out);
    RUN(four_shells_and_two_sftp_at_once);
    RUN(the_last_shell_is_roots);
    RUN(a_third_sftp_is_refused_at_its_request_roots_too);
    RUN(a_fifth_shell_is_refused_even_roots);
    RUN(two_that_start_together_do_not_refuse_each_other);
    RUN(a_shell_that_ends_gives_its_place_back);
    RUN(a_place_left_and_taken_in_one_pass_is_one_shell);
    RUN(a_logout_and_a_login_in_one_pass_are_one_shell);
    RUN(a_restart_ends_every_session);
)
