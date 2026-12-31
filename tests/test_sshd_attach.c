// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/ssh/sshd.c: who may attach to, list and see the command of a detached shell or another
// session (docs/design/users.md §5.4). Every one of those was "the same key" and is now "the same
// user with the same key": one key listed for alice and bob must not let either at the other's
// shells. sshd.c runs behind fuzz_sshd_auth.c's stand-ins (as test_sshd_keydel.c does), with the
// real detach.c. Each test names the sites it covers.

#include "fuzz/fuzz_sshd_auth.c"

#include "test.h"

static const uint8_t key_a[] = "key-a-blob", key_b[] = "key-b-blob";
static uint16_t alice_uid, bob_uid;

// Key A is listed for alice, bob and root, key B for bob alone.
static void reset(void) {
    sshd_stop();
    memset(&cfg, 0, sizeof(cfg));
    CHECK(config_user_add(&cfg, "alice", &alice_uid) == NULL);
    CHECK(config_user_add(&cfg, "bob", &bob_uid) == NULL);
    config_key_t a = {.len = sizeof(key_a), .uid_count = 3};
    memcpy(a.blob, key_a, sizeof(key_a));
    snprintf(a.comment, sizeof(a.comment), "laptop");
    a.uids[0] = alice_uid;
    a.uids[1] = bob_uid;
    a.uids[2] = SHELL_UID_ROOT;
    CHECK(config_key_add(&cfg, &a) == NULL);
    config_key_t b = {.len = sizeof(key_b), .uid_count = 1};
    memcpy(b.blob, key_b, sizeof(key_b));
    snprintf(b.comment, sizeof(b.comment), "desktop");
    b.uids[0] = bob_uid;
    CHECK(config_key_add(&cfg, &b) == NULL);
    static const uint8_t no_key[1];
    if (!sshd_start(no_key, sizeof(no_key)))
        abort();
    now = 1000000000;
    stub_disconnects = 0;
    memset(stub_disconnected, 0, sizeof(stub_disconnected));
    memset(attach_request, 0, sizeof(attach_request));
    stub_log[0] = stub_printed[0] = stub_eprinted[0] = '\0';
    stub_last_command = "";
    stub_worth_keeping = true;                  // every shell is worth keeping
}

static uint32_t next_id = 100;
static bool with_pty;                           // the next login asks for a terminal
static bool with_exec;                          // the next login gives a command
static ssh_shell_t *login(unsigned slot, const uint8_t *key, size_t len, uint16_t uid) {
    ssh_session_t *ss = &sessions[slot];
    memset(ss, 0, sizeof(*ss));
    ss->index = slot;
    ss->cstate = CS_CONNECT;
    ss->session_id = next_id++;
    snprintf(ss->login, sizeof(ss->login), "u%u", slot);
    memcpy(ss->auth_key, key, len);
    ss->auth_key_len = (uint16_t)len;
    ss->auth_user = uid;
    ss->pty = with_pty;
    ss->exec = ss->busy = with_exec;            // as channel_req_exec_cb()
    ss->exit_status = with_exec;
    sshd_poll();
    CHECK(slot_shell[slot] != NULL);
    CHECK_EQ(sshd_detached_number(&slot_shell[slot]->sh), 0);
    return slot_shell[slot];
}

// The connection of `slot` drops: its shell is detached.
static void drop(unsigned slot) {
    sessions[slot].cstate = CS_CLOSING;
    sshd_poll();
    sessions[slot].cstate = CS_NONE;
    sshd_poll();
}

static void forget_output(void) { stub_printed[0] = stub_eprinted[0] = '\0'; }

// Bob's shell on key A is detached (d1) running "make all".
static void bob_detached(void) {
    reset();
    login(0, key_a, sizeof(key_a), bob_uid);
    drop(0);
    CHECK_EQ(detach_count(), 1);
    CHECK_EQ(detach_get(0)->uid, bob_uid);
    CHECK_EQ(sshd_detached_number(&detach_get(0)->sh), 1);
    CHECK_EQ(sshd_detached_number(NULL), 0);
    stub_last_command = "make all";
}

// Site: the login greeting's list (list_detached() from session_start()).
TEST(the_greeting_lists_only_the_same_users_detached_shells) {
    bob_detached();
    forget_output();
    login(1, key_a, sizeof(key_a), alice_uid);      // alice, the same key
    CHECK(strstr(stub_printed, "logged in as alice (key laptop)"));
    CHECK(!strstr(stub_printed, "make all"));
    CHECK(!strstr(stub_printed, "attach with"));
    forget_output();
    login(2, key_a, sizeof(key_a), bob_uid);        // bob, the same key
    CHECK(strstr(stub_printed, "detached: d1  make all"));
    CHECK(strstr(stub_printed, "attach with 'attach d<n>'"));
}

TEST(the_greeting_lists_nothing_for_the_same_user_on_another_key) {
    bob_detached();
    forget_output();
    login(1, key_b, sizeof(key_b), bob_uid);        // bob, but key B
    CHECK(strstr(stub_printed, "logged in as bob (key desktop)"));
    CHECK(!strstr(stub_printed, "make all"));
}

// The message of the day is for people: after the greeting on a terminal, never in the output of a
// piped `ssh -T`. And no banner before the login, which scp and sftp would show.
TEST(the_motd_is_shown_on_a_terminal_only) {
    reset();
    CHECK(server->banner == NULL);
    forget_output();
    login(0, key_a, sizeof(key_a), alice_uid);
    CHECK(strstr(stub_printed, "logged in as alice"));
    CHECK(!strstr(stub_printed, "(motd)"));
    forget_output();
    with_pty = true;
    login(1, key_a, sizeof(key_a), alice_uid);
    with_pty = false;
    const char *who = strstr(stub_printed, "logged in as alice");
    CHECK(who && strstr(who, "(motd)"));
}

static ssh_shell_t *login_exec(unsigned slot, const char *command) {
    stub_command = command;
    stub_exec_line[0] = stub_exec_refused[0] = '\0';
    stub_exec_over = false;
    stub_exec_status = 0;
    with_exec = true;
    ssh_shell_t *s = login(slot, key_a, sizeof(key_a), alice_uid);
    with_exec = false;
    return s;
}

// `ssh board <command>` (docs/design/ssh-exec.md): its output is the command's alone.
TEST(a_command_is_run_without_a_greeting) {
    bob_detached();
    forget_output();
    login_exec(1, "cat notes.txt");
    CHECK(!strcmp(stub_exec_line, "cat notes.txt"));
    CHECK(!strcmp(stub_exec_refused, ""));
    CHECK(!strcmp(stub_printed, ""));
    CHECK(!strcmp(stub_eprinted, ""));
    for (unsigned i = 0; i < sizeof(stub_chat_on) / sizeof(stub_chat_on[0]); i++)
        CHECK(stub_chat_on[i] != &slot_shell[1]->sh);   // nor others' messages
}

TEST(a_command_ends_its_session_with_its_status) {
    reset();
    login_exec(0, "nosuch");
    sshd_poll();
    CHECK_EQ(stub_disconnects, 0);
    CHECK(sessions[0].busy);                    // the client's EOF doesn't end it
    CHECK_EQ(sessions[0].exit_status, 1);       // ended before the command: failed
    stub_exec_over = true;
    stub_exec_status = 127;
    sshd_poll();
    CHECK_EQ(stub_disconnects, 1);
    CHECK_EQ(sessions[0].exit_status, 127);
    CHECK(sessions[0].wait_reader);             // ended by itself: its reader gets all of it
    CHECK(!sessions[0].busy);
    ssh_shell_t *s = login_exec(1, "exit");
    s->sh.io->logout(s->sh.ctx);
    CHECK_EQ(stub_disconnects, 2);
    CHECK_EQ(sessions[1].exit_status, 0);
    s->sh.job.before = SHELL_FAILED;            // `false ; exit`
    s->sh.io->logout(s->sh.ctx);
    CHECK_EQ(sessions[1].exit_status, SHELL_FAILED);
}

// `false ; exit`: exit runs in the shell's poll, and the line is over in the same pass.
static void exits(shell_t *sh) {
    sh->job.before = SHELL_FAILED;
    sh->io->logout(sh->ctx);
    sessions[0].cstate = CS_CLOSING;            // as ssh_session_disconnect()
    stub_exec_over = true;
}

TEST(exit_keeps_the_status_before_it) {
    reset();
    login_exec(0, "false ; exit");
    stub_shell_poll = exits;
    sshd_poll();
    stub_shell_poll = NULL;
    CHECK_EQ(stub_disconnects, 1);
    CHECK_EQ(sessions[0].exit_status, SHELL_FAILED);
}

TEST(a_command_whose_output_was_cut_fails) {
    reset();
    ssh_shell_t *s = login_exec(0, "cat big");
    s->sh.io->write(s->sh.ctx, "whole", 5);
    CHECK(!sessions[0].output_lost);
    sessions[0].output_lost = true;
    stub_exec_over = true;
    sshd_poll();
    CHECK_EQ(sessions[0].exit_status, SHELL_FAILED);
}

TEST(a_commands_messages_go_apart) {
    reset();
    ssh_shell_t *s = login_exec(0, "cat big");
    stub_err_written = 0;
    s->sh.io->write(s->sh.ctx, "whole", 5);
    CHECK_EQ(stub_err_written, 0);
    s->sh.io->write_err(s->sh.ctx, "no", 2);
    CHECK_EQ(stub_err_written, 2);
    CHECK_EQ(session_poll_output[0], 7u);       // both of the pass's budget
    CHECK(!sessions[0].output_lost);
    stub_err_full = true;
    s->sh.io->write_err(s->sh.ctx, "no", 2);
    stub_err_full = false;
    CHECK(sessions[0].output_lost);
    CHECK(!session_io.write_err);               // a login has one stream
}

// A command has ended, and its client still passes the output on: who else ends that wait.
static void waiting(unsigned slot) {
    login_exec(slot, "cat big");
    stub_exec_over = true;
    sshd_poll();
    sessions[slot].cstate = CS_CLOSING;
    sshd_poll();
    CHECK(sessions[slot].wait_reader);
    stub_given_up = 0;
}

TEST(the_wait_for_a_reader_is_ended_by_others) {
    reset();
    ssh_shell_t *root = login(0, key_a, sizeof(key_a), SHELL_UID_ROOT);
    waiting(1);
    forget_output();
    sshd_logout(&root->sh, "2");
    CHECK(strstr(stub_printed, "ending alice's session 2"));
    sshd_poll();
    CHECK_EQ(stub_given_up, 1);

    waiting(2);
    sshd_end_all("the board is restarting");
    CHECK_EQ(stub_given_up, 1);

    reset();
    waiting(1);
    CHECK(config_key_remove(&cfg, 0));           // `key del 1`: her key
    sshd_poll();
    CHECK_EQ(stub_given_up, 1);
}

TEST(a_logout_waits_for_the_reader_of_piped_lines_only) {
    reset();
    for (int pty = 0; pty < 2; pty++) {
        with_pty = pty;
        ssh_shell_t *s = login((unsigned)pty, key_a, sizeof(key_a), alice_uid);
        with_pty = false;
        s->sh.io->logout(s->sh.ctx);
        CHECK_EQ(sessions[pty].wait_reader, !pty);
    }
}

// 255: ssh's own status for a connection that breaks. No note in the output.
TEST(a_restart_ends_a_command_without_a_note) {
    reset();
    login_exec(0, "reboot");
    sshd_end_all("the board is restarting");
    CHECK_EQ(sessions[0].exit_status, 255);
    CHECK(!sessions[0].wait_reader);
    CHECK(!sessions[0].busy);
    CHECK_EQ(stub_disconnects, 1);
}

// `ssh -t board edit a`: a login's terminal, one line, and the end.
TEST(a_command_at_a_terminal_runs_one_line) {
    reset();
    forget_output();
    with_pty = true;
    ssh_shell_t *s = login_exec(0, "edit a");
    with_pty = false;
    CHECK(!strcmp(stub_exec_line, "edit a"));
    CHECK(!strcmp(stub_printed, ""));
    CHECK(s->sh.one_line);
    CHECK(s->sh.io == &session_io);
    bool on = false;
    for (unsigned i = 0; i < sizeof(stub_chat_on) / sizeof(stub_chat_on[0]); i++)
        on = on || stub_chat_on[i] == &s->sh;
    CHECK(on);                                  // `ssh -t board chat`
    s->sh.job.before = SHELL_FAILED;
    s->sh.io->logout(s->sh.ctx);                // `false ; exit`
    CHECK_EQ(sessions[0].exit_status, SHELL_FAILED);
    stub_exec_over = true;
    stub_exec_status = 2;
    sshd_poll();
    CHECK_EQ(sessions[0].exit_status, 2);
    drop(0);
    CHECK_EQ(detach_count(), 0);                // not kept either

    CHECK(!login(1, key_a, sizeof(key_a), alice_uid)->sh.one_line);
}

TEST(a_command_that_cannot_run_is_refused) {
    reset();
    login_exec(1, NULL);
    CHECK(!strcmp(stub_exec_line, ""));
    CHECK(strstr(stub_exec_refused, "control character"));
}

// The user's decision: a command ends with its connection; a login that drops is kept as before.
TEST(a_command_is_not_kept_and_a_login_still_is) {
    reset();
    login_exec(0, "make all");
    forget_output();
    login(1, key_a, sizeof(key_a), alice_uid);
    sshd_attach(&slot_shell[1]->sh, "1");       // nor taken over while it runs
    CHECK(strstr(stub_eprinted, "nothing to keep"));
    drop(0);
    CHECK_EQ(detach_count(), 0);
    CHECK(slot_shell[0] == NULL);
    drop(1);
    CHECK_EQ(detach_count(), 1);
    CHECK(!detach_get(0)->exec);
}

// Sites: `attach` (the list), `attach d<n>`, and the completion words (sshd_attach_values()).
TEST(attach_and_its_words_know_only_the_same_users_detached_shells) {
    bob_detached();
    ssh_shell_t *alice = login(1, key_a, sizeof(key_a), alice_uid);
    ssh_shell_t *bob = login(2, key_a, sizeof(key_a), bob_uid);
    forget_output();
    sshd_attach(&alice->sh, NULL);
    CHECK(strstr(stub_eprinted, "attach: no detached shells of yours"));
    CHECK(!strstr(stub_printed, "make all"));
    forget_output();
    sshd_attach(&alice->sh, "d1");
    CHECK(strstr(stub_eprinted, "no detached shell d1 of yours"));
    CHECK_EQ(attach_request[1], 0);
    forget_output();
    sshd_attach(&bob->sh, NULL);
    CHECK(strstr(stub_printed, "d1  make all"));
    CHECK(!strstr(stub_eprinted, "attach:"));
    stub_piped = true;                          // in a pipe: refused, nothing asked for
    forget_output();
    sshd_attach(&bob->sh, "d1");
    CHECK(strstr(stub_eprinted, "not in a pipe or a script"));
    CHECK_EQ(attach_request[2], 0);
    stub_piped = false;
    sshd_attach(&bob->sh, "d1");
    CHECK_EQ(attach_request[2], 1);
}

static unsigned words_seen;
static char words[64];
static void word(const char *label, const char *text, void *arg) {
    (void)arg; (void)text;
    words_seen++;
    snprintf(words + strlen(words), sizeof(words) - strlen(words), "%s;", label);
}

TEST(the_words_of_attach_are_the_same_users) {
    bob_detached();
    ssh_shell_t *alice = login(1, key_a, sizeof(key_a), alice_uid);
    ssh_shell_t *bob = login(2, key_a, sizeof(key_a), bob_uid);
    words_seen = 0;
    words[0] = '\0';
    sshd_attach_values(&alice->sh, word, NULL);
    CHECK_EQ(words_seen, 0);
    sshd_attach_values(&bob->sh, word, NULL);
    CHECK_EQ(words_seen, 1);
    CHECK(!strcmp(words, "d1;"));
}

// Sites: `attach <n>` (the list of other live sessions, the refusal, the request) and the words.
TEST(attach_takes_over_only_the_same_users_live_session) {
    // Three live sessions at once: only 2 may be ordinary users' (permissions.md §11), so the
    // other user whose session bob can't take over is root, on the same key.
    reset();
    ssh_shell_t *bob1 = login(0, key_a, sizeof(key_a), bob_uid);
    ssh_shell_t *root = login(1, key_a, sizeof(key_a), SHELL_UID_ROOT);
    ssh_shell_t *bob2 = login(2, key_a, sizeof(key_a), bob_uid);
    stub_last_command = "make all";
    forget_output();
    sshd_attach(&root->sh, NULL);                  // root sees neither of bob's
    CHECK(strstr(stub_eprinted, "no detached shells of yours"));
    CHECK(!strstr(stub_printed, "make all"));
    forget_output();
    sshd_attach(&root->sh, "1");
    sshd_attach(&root->sh, "3");
    CHECK(strstr(stub_eprinted, "'1' is neither d<n> nor a session of yours"));
    CHECK(strstr(stub_eprinted, "'3' is neither d<n> nor a session of yours"));
    CHECK_EQ(attach_request[1], 0);
    words_seen = 0;
    words[0] = '\0';
    sshd_attach_values(&root->sh, word, NULL);
    CHECK_EQ(words_seen, 0);
    forget_output();
    sshd_attach(&bob2->sh, NULL);                   // bob's other session is listed
    CHECK(strstr(stub_printed, "on session 1"));
    sshd_attach_values(&bob2->sh, word, NULL);
    CHECK(!strcmp(words, "1;"));
    sshd_attach(&bob2->sh, "1");
    CHECK_EQ(attach_request[2], -1);
    // And the takeover happens: session 1's client is told, its slot is free of the shell, and
    // the shell is bob's, on slot 3.
    sshd_poll();
    CHECK(stub_disconnected[0]);
    CHECK(slot_shell[0] == NULL && slot_shell[2] == bob1);
    CHECK(!strcmp(bob1->sh.login_user, "bob"));
    CHECK(!strcmp(bob1->who, "bob/3"));
    CHECK(slot_shell[1] == root);
}

// Site: the re-check in session_attach(), a pass after the request.
TEST(a_request_for_a_shell_that_is_not_the_users_is_refused_when_it_runs) {
    bob_detached();
    ssh_shell_t *alice = login(1, key_a, sizeof(key_a), alice_uid);
    forget_output();
    attach_request[1] = 1;                          // as if d1 had been alice's when she asked
    sshd_poll();
    CHECK(strstr(stub_printed, "attach: it has gone in the meantime"));
    CHECK_EQ(detach_count(), 1);
    CHECK(slot_shell[1] == alice);
    // The same request from bob is carried out: the detached shell takes his slot.
    ssh_shell_t *bob = login(2, key_a, sizeof(key_a), bob_uid);
    ssh_shell_t *d1 = detach_get(0);
    attach_request[2] = 1;
    sshd_poll();
    CHECK_EQ(detach_count(), 0);
    CHECK(slot_shell[2] == d1 && d1 != bob);
    CHECK(!strcmp(d1->who, "bob/3"));
}

// Site: what `ssh` shows of a detached shell's command line (sshd_status()).
static shell_t console_shell;
static const shell_io_t console_io = {.name = "console", .console = true};

TEST(ssh_shows_a_detached_commands_to_its_user_and_the_console_only) {
    bob_detached();
    ssh_shell_t *alice = login(1, key_a, sizeof(key_a), alice_uid);
    ssh_shell_t *bob = login(2, key_a, sizeof(key_a), bob_uid);
    forget_output();
    sshd_status(&alice->sh);
    CHECK(strstr(stub_printed, "d1 bob (laptop)"));         // it is listed (the state, not the command)
    CHECK(!strstr(stub_printed, "make all"));
    forget_output();
    sshd_status(&bob->sh);
    CHECK(strstr(stub_printed, "d1 bob (laptop)"));
    CHECK(strstr(stub_printed, "make all"));
    memset(&console_shell, 0, sizeof(console_shell));
    console_shell.io = &console_io;
    shell_set_user(&console_shell, SHELL_UID_ROOT, "root");
    forget_output();
    sshd_status(&console_shell);
    CHECK(strstr(stub_printed, "make all"));
    // bob on his other key: the same user, the key is not the shell's. Alice has left first: a
    // third ordinary session is refused (permissions.md §11).
    stub_worth_keeping = false;
    drop(1);
    forget_output();
    ssh_shell_t *bob_b = login(0, key_b, sizeof(key_b), bob_uid);
    forget_output();
    sshd_status(&bob_b->sh);
    CHECK(!strstr(stub_printed, "make all"));
}

// Everybody reads the key's label there, and root the command: both are text.
TEST(ssh_shows_a_label_and_a_command_as_text) {
    char was[sizeof(cfg.keys[0].comment)];
    bob_detached();
    memcpy(was, cfg.keys[0].comment, sizeof(was));
    snprintf(cfg.keys[0].comment, sizeof(was), "lap\x1b[2Jt\xe2\x80\xaeop");
    stub_last_command = "echo \xc3\xa4\xc2\x9b" "2J\xe2\x80\xae and a long tail, so that the text needs a second piece: \xc3\xa4 end";
    memset(&console_shell, 0, sizeof(console_shell));
    console_shell.io = &console_io;
    shell_set_user(&console_shell, SHELL_UID_ROOT, "root");
    forget_output();
    sshd_status(&console_shell);
    CHECK(strstr(stub_printed, "d1 bob (lap.[2Jt.op)"));
    CHECK(strstr(stub_printed, "  echo \xc3\xa4.2J. and a long tail, so that the text needs a second piece: \xc3\xa4 end\n"));
    forget_output();
    ssh_shell_t *alice = login(1, key_a, sizeof(key_a), alice_uid);
    CHECK(strstr(stub_printed, "logged in as alice (key lap.[2Jt.op)"));
    forget_output();
    sshd_status(&alice->sh);
    CHECK(strstr(stub_printed, "d1 bob (lap.[2Jt.op)") && !strstr(stub_printed, "echo"));
    memcpy(cfg.keys[0].comment, was, sizeof(was));
}

// Site: the freeing of a detached shell once its key is no longer listed for its user is in
// test_sshd_keydel.c and test_ssh_detach.c; here, the other half: a shell attached by its own
// user goes on, with the user it has.
TEST(an_attached_shell_keeps_its_user) {
    bob_detached();
    ssh_shell_t *bob = login(1, key_a, sizeof(key_a), bob_uid);
    ssh_shell_t *d1 = detach_get(0);
    sshd_attach(&bob->sh, "d1");
    sshd_poll();
    CHECK(slot_shell[1] == d1);
    CHECK(!strcmp(d1->sh.login_user, "bob") && d1->uid == bob_uid);
    CHECK_EQ(detach_count(), 0);
}

// logout <n> and d<n>: root's, by the numbers `ssh` lists.
TEST(root_ends_a_session_and_nobody_else_does) {
    reset();
    ssh_shell_t *root = login(0, key_a, sizeof(key_a), SHELL_UID_ROOT);
    const ssh_shell_t *bob = login(1, key_a, sizeof(key_a), bob_uid);
    ssh_shell_t *al = login(2, key_a, sizeof(key_a), alice_uid);
    forget_output();
    sshd_logout(&al->sh, "2");
    sshd_poll();
    CHECK(slot_shell[1] == bob && stub_disconnects == 0);           // not alice's to end
    sshd_logout(&root->sh, "2");
    CHECK(slot_shell[1] == bob);                                    // not inside root's own step
    CHECK(strstr(stub_printed, "ending bob's session 2") != NULL);
    CHECK(strstr(stub_log, "session 2 of bob ended by root") != NULL);
    sshd_poll();
    CHECK(slot_shell[1] == NULL && stub_disconnected[1]);
    CHECK_EQ(stub_disconnects, 1);
    CHECK_EQ(detach_count(), 0);                                    // though worth keeping
    CHECK(slot_shell[0] == root && slot_shell[2] == al);
    // SFTP has no shell: its connection ends.
    sessions[1].cstate = CS_CONNECT;
    sessions[1].session_id = next_id++;
    sessions[1].sftp = true;
    stub_disconnected[1] = false;
    sshd_poll();
    CHECK(!stub_disconnected[1]);
    sshd_logout(&root->sh, "2");
    CHECK(strstr(stub_printed, "bob's SFTP session 2") != NULL);
    sshd_poll();
    CHECK(stub_disconnected[1]);
}

TEST(root_ends_a_detached_session) {
    reset();
    bob_detached();
    ssh_shell_t *root = login(0, key_a, sizeof(key_a), SHELL_UID_ROOT);
    forget_output();
    CHECK_EQ(detach_count(), 1);
    sshd_logout(&root->sh, "d1");
    CHECK(strstr(stub_printed, "bob's detached session d1") != NULL);
    sshd_poll();
    CHECK_EQ(detach_count(), 0);
}

// The connection drops, or its user attaches to the shell, before it is ended: it ends all the
// same. A login that has the slot by then isn't touched.
TEST(a_session_ended_by_root_is_not_kept_or_taken_over) {
    reset();
    ssh_shell_t *root = login(0, key_a, sizeof(key_a), SHELL_UID_ROOT);
    login(1, key_a, sizeof(key_a), bob_uid);
    sshd_logout(&root->sh, "2");
    drop(1);
    CHECK_EQ(detach_count(), 0);

    login(1, key_a, sizeof(key_a), bob_uid);
    sshd_logout(&root->sh, "2");
    const ssh_shell_t *next = login(1, key_a, sizeof(key_a), alice_uid);
    CHECK(next == slot_shell[1] && next->uid == alice_uid);
    sshd_poll();
    CHECK(slot_shell[1] == next && !stub_disconnected[1]);

    reset();
    bob_detached();
    root = login(0, key_a, sizeof(key_a), SHELL_UID_ROOT);
    ssh_shell_t *bob = login(2, key_a, sizeof(key_a), bob_uid);
    sshd_attach(&bob->sh, "d1");
    sshd_logout(&root->sh, "d1");
    sshd_poll();
    CHECK(slot_shell[2] == bob);                // not the one that ended
    CHECK_EQ(detach_count(), 0);

    reset();                                    // bob's own session is ended as he attaches to d1:
    bob_detached();                             // d1 isn't what root named, and stays
    bob = login(2, key_a, sizeof(key_a), bob_uid);
    attach_request[2] = 1;
    bob->ended = true;
    session_attach(2, &sessions[2]);
    CHECK(slot_shell[2] == bob);
    CHECK_EQ(detach_count(), 1);
}

TEST(what_logout_cannot_end_it_says) {
    reset();
    ssh_shell_t *root = login(0, key_a, sizeof(key_a), SHELL_UID_ROOT);
    static const struct { const char *arg, *says; } cases[] = {
        {"1", "that is this session"}, {"3", "no session 3"}, {"9", "no session 9"},
        {"d1", "no detached session d1"}, {"d9", "no detached session d9"},
        {"0", "a session's number"}, {"2x", "a session's number"}, {"-1", "a session's number"},
        {"d", "a session's number"}, {" 1", "a session's number"}, {"bob", "a session's number"},
        {"99999999999999999999", "no session"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        forget_output();
        sshd_logout(&root->sh, cases[i].arg);
        CHECK(strstr(stub_eprinted, cases[i].says) != NULL);
        CHECK(stub_printed[0] == '\0');
    }
    sessions[1].cstate = CS_ACCEPT;
    forget_output();
    sshd_logout(&root->sh, "2");
    CHECK(strstr(stub_eprinted, "hasn't logged in yet") != NULL);
    sessions[1].cstate = CS_CLOSING;
    forget_output();
    sshd_logout(&root->sh, "2");
    CHECK(strstr(stub_eprinted, "is ending already") != NULL);
    sessions[1].cstate = CS_NONE;
    sshd_poll();
    CHECK(slot_shell[0] == root && stub_disconnects == 0);
}

int main(void) {
    RUN(the_greeting_lists_only_the_same_users_detached_shells);
    RUN(the_greeting_lists_nothing_for_the_same_user_on_another_key);
    RUN(the_motd_is_shown_on_a_terminal_only);
    RUN(a_command_is_run_without_a_greeting);
    RUN(a_command_ends_its_session_with_its_status);
    RUN(exit_keeps_the_status_before_it);
    RUN(a_command_whose_output_was_cut_fails);
    RUN(a_commands_messages_go_apart);
    RUN(the_wait_for_a_reader_is_ended_by_others);
    RUN(a_logout_waits_for_the_reader_of_piped_lines_only);
    RUN(a_restart_ends_a_command_without_a_note);
    RUN(a_command_at_a_terminal_runs_one_line);
    RUN(a_command_that_cannot_run_is_refused);
    RUN(a_command_is_not_kept_and_a_login_still_is);
    RUN(attach_and_its_words_know_only_the_same_users_detached_shells);
    RUN(the_words_of_attach_are_the_same_users);
    RUN(attach_takes_over_only_the_same_users_live_session);
    RUN(a_request_for_a_shell_that_is_not_the_users_is_refused_when_it_runs);
    RUN(ssh_shows_a_detached_commands_to_its_user_and_the_console_only);
    RUN(ssh_shows_a_label_and_a_command_as_text);
    RUN(an_attached_shell_keeps_its_user);
    RUN(root_ends_a_session_and_nobody_else_does);
    RUN(root_ends_a_detached_session);
    RUN(a_session_ended_by_root_is_not_kept_or_taken_over);
    RUN(what_logout_cannot_end_it_says);
    sshd_stop();
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}
