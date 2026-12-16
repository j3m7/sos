// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The `user` and `key` commands (src/ssh/ssh_cmd.c; docs/design/users.md §9) over the real
// configuration code (src/core/config.c) and a stand-in shell that records what is said: the
// forms and their output, the console-only gate on every form that changes something, refused
// words and names, the old `key add <line>` form refused with how to write it now, a key
// trusted twice gaining users, the last user taking a key with it, a user removed with a key
// shared with another, and what is logged and saved.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/config.h"
#include "core/log.h"
#include "core/settings.h"
#include "shell/shell.h"
#include "ssh/ssh_cmd.h"
#include "ssh/sshd.h"
#include "test.h"

#define KEY_A "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIDj0pL9cW2vAC8YN5tBpXkS1x0rG0jB1q6VZ8kq2m3Yd laptop"
#define KEY_B "ecdsa-sha2-nistp256 AAAAE2VjZHNhLXNoYTItbmlzdHAyNTYAAAAIbmlzdHAyNTYAAABBBBJYwefdIfYjG5Vfsih2eq16zeCC4jakEGQKVYqHlpaPeH1gxQ8yWgi4r8BeoggJql5W6m/HevYH2MLYXoo94v8= desk"

// --- the stand-in shell ----------------------------------------------------------------------------

static sos_config_t config;
static char out[8192];
static char errs[8192];
static char logged[4096];
static int saved, failed, admin_refusals;
static bool is_admin;
static shell_answer_fn pending_answer;
static char asked[128];

sos_config_t *settings(void) { return &config; }

static void add(char *dst, size_t size, const char *fmt, va_list ap) {
    size_t n = strlen(dst);
    vsnprintf(dst + n, size - n, fmt, ap);
}
void shell_printf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    add(out, sizeof(out), fmt, ap);
    va_end(ap);
}
void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    add(errs, sizeof(errs), fmt, ap);
    va_end(ap);
}
void log_msg(int priority, const char *fmt, ...) {
    CHECK_EQ(priority, SOS_LOG_AUTH | SOS_LOG_NOTICE);
    va_list ap;
    va_start(ap, fmt);
    add(logged, sizeof(logged), fmt, ap);
    va_end(ap);
    strncat(logged, "\n", sizeof(logged) - strlen(logged) - 1);
}
void shell_job_failed(shell_t *sh) { (void)sh; failed++; }
bool shell_require_admin(shell_t *sh) {
    (void)sh;
    if (!is_admin) {
        admin_refusals++;
        shell_eprintf(sh, "console only\n");
    }
    return is_admin;
}
void shell_save_settings(shell_t *sh) { (void)sh; saved++; }
void shell_ask(shell_t *sh, const char *prompt, bool secret, shell_answer_fn answer, void *arg) {
    (void)sh; (void)secret; (void)arg;
    snprintf(asked, sizeof(asked), "%s", prompt);
    pending_answer = answer;
}
void sshd_fingerprint(const uint8_t *blob, uint32_t len, char *o, size_t o_len) {
    (void)blob;
    snprintf(o, o_len, "SHA256:fp%u", (unsigned)len);
}
void sshd_status(shell_t *sh) { (void)sh; }
void sshd_attach(shell_t *sh, const char *arg) { (void)sh; (void)arg; }
void sshd_attach_values(shell_t *sh, shell_value_fn fn, void *arg) { (void)sh; (void)fn; (void)arg; }

// --- helpers -----------------------------------------------------------------------------------------

static void fresh(bool admin) {
    config_defaults(&config);
    out[0] = errs[0] = logged[0] = '\0';
    saved = failed = admin_refusals = 0;
    is_admin = admin;
    pending_answer = NULL;
    asked[0] = '\0';
}

static void forget(void) {
    out[0] = errs[0] = logged[0] = '\0';
    saved = failed = admin_refusals = 0;
}

// Run a command line as the shell would: `cmd` is "user" or "key", `args` the rest (copied; the
// handlers cut it into words).
static void run(const char *cmd, const char *args) {
    char buf[512];
    forget();
    snprintf(buf, sizeof(buf), "%s", args);
    if (!strcmp(cmd, "user"))
        user_command(NULL, args[0] ? buf : NULL);
    else
        key_command(NULL, args[0] ? buf : NULL);
}

static bool said(const char *s) { return strstr(out, s) || strstr(errs, s); }

// --- user ---------------------------------------------------------------------------------------------

TEST(user_lists_root_first) {
    fresh(false);
    run("user", "");
    CHECK(strstr(out, "user") && strstr(out, "uid") && strstr(out, "keys"));
    CHECK(strstr(out, "root") && strstr(out, "   0  0"));
    CHECK_EQ(config.user_count, 0);
    run("user", "list");
    CHECK(strstr(out, "root"));
    CHECK_EQ(failed, 0);
    CHECK_EQ(saved, 0);
}

TEST(user_add_makes_a_user_from_1000) {
    fresh(true);
    run("user", "add alice");
    CHECK_EQ(failed, 0);
    CHECK_EQ(saved, 1);
    CHECK_EQ(config.user_count, 1);
    CHECK(!strcmp(config.users[0].name, "alice"));
    CHECK_EQ(config.users[0].uid, 1000);
    CHECK(said("added user alice (uid 1000)"));
    CHECK(strstr(logged, "user added (alice, uid 1000)"));
    run("user", "add bob");
    CHECK_EQ(config.users[1].uid, 1001);
    run("user", "");
    CHECK(strstr(out, "alice") && strstr(out, "1000") && strstr(out, "bob") && strstr(out, "1001"));
    CHECK(strstr(out, "root") < strstr(out, "alice"));
}

TEST(user_add_and_del_are_console_only) {
    fresh(false);
    run("user", "add alice");
    CHECK_EQ(admin_refusals, 1);
    CHECK_EQ(config.user_count, 0);
    CHECK_EQ(saved, 0);
    fresh(true);
    run("user", "add alice");
    is_admin = false;
    run("user", "del alice");
    CHECK_EQ(admin_refusals, 1);
    CHECK_EQ(config.user_count, 1);
    CHECK_EQ(saved, 0);
    // Listing needs no gate.
    run("user", "");
    CHECK_EQ(admin_refusals, 0);
    CHECK(strstr(out, "alice"));
}

TEST(user_add_refuses_what_the_rule_refuses) {
    static const char *const bad[] = {"root", "Alice", "1abc", "console", "cron", "lua", "ssh1",
                                      "ssh", "ssh-x", "ecdsa-sha2-x", "sk-ssh-x", "sk-ecdsa-x",
                                      "a.b", "abcdefghijklmnopq"};
    fresh(true);
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        char args[64];
        snprintf(args, sizeof(args), "add %s", bad[i]);
        run("user", args);
        CHECK(said("not added"));
        CHECK_EQ(failed, 1);
        CHECK_EQ(saved, 0);
        CHECK_EQ(config.user_count, 0);
    }
    run("user", "add alice");
    run("user", "add alice");                       // twice
    CHECK(said("not added") && failed == 1 && config.user_count == 1);
    for (int i = 0; i < 6; i++) {
        char args[16];
        snprintf(args, sizeof(args), "add u%d", i);
        run("user", args);
    }
    CHECK_EQ(config.user_count, 7);
    run("user", "add u7");                          // an eighth besides root
    CHECK(said("not added") && failed == 1 && config.user_count == 7);
}

TEST(user_usage) {
    fresh(true);
    run("user", "add");
    CHECK(said("usage: user") && failed == 1);
    run("user", "del");
    CHECK(said("usage: user") && failed == 1);
    run("user", "add a b");
    CHECK(said("usage: user") && failed == 1);
    run("user", "frobnicate");
    CHECK(said("usage: user") && failed == 1);
    run("user", "alice");
    CHECK(said("usage: user") && failed == 1);
    CHECK_EQ(saved, 0);
    CHECK_EQ(config.user_count, 0);
}

TEST(user_del_removes_a_user_and_the_keys_only_it_had) {
    fresh(true);
    run("user", "add alice");
    run("user", "add bob");
    run("key", "add alice " KEY_A);
    run("key", "add alice,bob " KEY_B);
    CHECK_EQ(config.key_count, 2);
    run("user", "del alice");
    CHECK_EQ(failed, 0);
    CHECK_EQ(saved, 1);
    CHECK(said("removed user alice"));
    CHECK(said("1 key"));
    CHECK(strstr(logged, "user removed (alice)"));
    CHECK_EQ(config.user_count, 1);
    CHECK_EQ(config.key_count, 1);                  // KEY_A, alice's alone, went with her
    CHECK_EQ(config.keys[0].uid_count, 1);          // KEY_B stays, for bob
    CHECK_EQ(config.keys[0].uids[0], config.users[0].uid);
    CHECK(!strcmp(config.users[0].name, "bob"));
    CHECK(!said("warning"));
    // Her uid is not given again.
    run("user", "add carol");
    CHECK_EQ(config.users[1].uid, 1002);
}

TEST(user_del_the_last_key_warns) {
    fresh(true);
    run("user", "add alice");
    run("key", "add alice " KEY_A);
    run("user", "del alice");
    CHECK(said("warning: no trusted keys left"));
}

TEST(user_del_refuses_root_and_strangers) {
    fresh(true);
    run("user", "add alice");
    run("user", "del root");
    CHECK(said("not removed") && failed == 1);
    run("user", "del nobody");
    CHECK(said("not removed") && failed == 1);
    CHECK_EQ(saved, 0);
    CHECK_EQ(config.user_count, 1);
}

// --- key ----------------------------------------------------------------------------------------------

TEST(key_list_shows_users) {
    fresh(false);
    run("key", "");
    CHECK(said("no trusted keys"));
    fresh(true);
    run("user", "add alice");
    run("key", "add root,alice " KEY_A);
    run("key", "add alice " KEY_B);
    run("key", "list");
    CHECK(strstr(out, " 1  ssh-ed25519") && strstr(out, "root,alice") && strstr(out, "laptop"));
    CHECK(strstr(out, " 2  ecdsa-sha2-nistp256") && strstr(out, "desk"));
    CHECK(strstr(out, "SHA256:fp"));
    run("key", "");
    CHECK(strstr(out, "laptop") && strstr(out, "desk"));
    is_admin = false;                               // reading is open
    run("key", "list");
    CHECK(strstr(out, "laptop"));
    CHECK_EQ(admin_refusals, 0);
}

TEST(key_add_with_a_line) {
    fresh(true);
    run("key", "add root " KEY_A);
    CHECK_EQ(failed, 0);
    CHECK_EQ(saved, 1);
    CHECK_EQ(config.key_count, 1);
    CHECK_EQ(config.keys[0].uid_count, 1);
    CHECK_EQ(config.keys[0].uids[0], 0);
    CHECK(said("trusted:"));
    CHECK(strstr(logged, "trusted key added (laptop) for root"));
    run("user", "add alice");
    run("key", "add   root,alice  " KEY_B);         // extra spaces
    CHECK_EQ(config.key_count, 2);
    CHECK_EQ(config.keys[1].uid_count, 2);
    CHECK(strstr(logged, "for root,alice"));
}

TEST(key_add_is_console_only) {
    fresh(false);
    run("key", "add root " KEY_A);
    CHECK_EQ(admin_refusals, 1);
    CHECK_EQ(config.key_count, 0);
    CHECK_EQ(saved, 0);
    run("key", "del 1");
    CHECK_EQ(admin_refusals, 1);
    run("key", "del 1 root");
    CHECK_EQ(admin_refusals, 1);
}

TEST(key_add_the_old_form_says_how_to_write_it) {
    fresh(true);
    run("key", "add " KEY_A);
    CHECK(said("usage: key add <users>"));
    CHECK(said("key add root,alice ssh-ed25519"));
    CHECK_EQ(failed, 1);
    CHECK_EQ(config.key_count, 0);
    CHECK_EQ(saved, 0);
    run("key", "add");                              // nothing at all
    CHECK(said("usage: key add <users>") && failed == 1);
    run("key", "add ecdsa-sha2-nistp256 AAAA");
    CHECK(said("usage: key add <users>") && failed == 1);
    CHECK(!pending_answer);                         // no question was asked either
}

// A name is never taken for a key's type: none may start as one does, and "sk-bob" doesn't.
TEST(key_add_for_a_user_named_like_a_key_type) {
    fresh(true);
    run("user", "add sk-bob");
    CHECK_EQ(failed, 0);
    run("key", "add sk-bob " KEY_A);
    CHECK_EQ(failed, 0);
    CHECK_EQ(config.key_count, 1);
    run("key", "add ecdsa-sha2-nistp256 AAAA");
    CHECK(said("usage: key add <users>") && failed == 1);
    run("key", "add sk-ssh-ed25519@openssh.com AAAA");
    CHECK(said("usage: key add <users>") && failed == 1);
    run("key", "add sk-ecdsa-x " KEY_A);            // short enough for a name, and still a type
    CHECK(said("usage: key add <users>") && failed == 1);
    CHECK_EQ(config.key_count, 1);
}

TEST(key_add_refuses_unknown_users_and_bad_lines) {
    fresh(true);
    run("key", "add alice " KEY_A);
    CHECK(said("no user alice") && said("user add") && failed == 1);
    CHECK_EQ(config.key_count, 0);
    run("key", "add root,alice " KEY_A);            // root is fine, alice is not: nothing happens
    CHECK(said("no user alice") && failed == 1);
    CHECK_EQ(config.key_count, 0);
    CHECK_EQ(saved, 0);
    run("key", "add root,,root " KEY_A);
    CHECK(said("an empty name") && failed == 1);
    run("key", "add root, " KEY_A);                 // "root," then the key: an empty name
    CHECK(failed == 1 && config.key_count == 0);
    run("key", "add root ssh-ed25519 AAAA");        // not a key
    CHECK(said("not added") && failed == 1);
    CHECK_EQ(config.key_count, 0);
    CHECK_EQ(saved, 0);
}

TEST(key_add_without_a_line_asks_for_it) {
    fresh(true);
    run("user", "add alice");
    run("key", "add root,alice");
    CHECK(pending_answer != NULL);
    CHECK(strstr(asked, "Paste the public key"));
    CHECK_EQ(config.key_count, 0);
    char line[] = KEY_A;
    pending_answer(NULL, line, NULL);
    CHECK_EQ(config.key_count, 1);
    CHECK_EQ(config.keys[0].uid_count, 2);
    CHECK_EQ(saved, 1);
    // An unknown user is found before the question.
    pending_answer = NULL;
    run("key", "add nobody");
    CHECK(!pending_answer && said("no user nobody") && failed == 1);
    // An empty answer adds nothing; Ctrl-C (NULL) says nothing.
    run("key", "add root");
    CHECK(pending_answer != NULL);
    char empty[] = "";
    forget();
    pending_answer(NULL, empty, NULL);
    CHECK(said("nothing added"));
    CHECK_EQ(config.key_count, 1);
    run("key", "add root");
    forget();
    pending_answer(NULL, NULL, NULL);
    CHECK_EQ(out[0], 0);
    CHECK_EQ(errs[0], 0);
}

TEST(key_trusted_twice_gains_the_users) {
    fresh(true);
    run("user", "add alice");
    run("key", "add root " KEY_A);
    CHECK_EQ(config.key_count, 1);
    run("key", "add alice " KEY_A);
    CHECK_EQ(failed, 0);
    CHECK_EQ(config.key_count, 1);                  // no second blob
    CHECK_EQ(config.keys[0].uid_count, 2);
    CHECK_EQ(config.keys[0].uids[0], 0);
    CHECK_EQ(config.keys[0].uids[1], 1000);
    CHECK(said("already trusted"));
    // The log names the user the key gained, not the one it had.
    CHECK(strstr(logged, "trusted key also listed (laptop) for alice\n"));
    CHECK_EQ(saved, 1);
    run("key", "add root,alice " KEY_A);            // nothing new: still one key, both users
    CHECK_EQ(config.key_count, 1);
    CHECK_EQ(config.keys[0].uid_count, 2);
    CHECK(said("nothing changed"));
    CHECK_EQ(failed, 0);
    CHECK_EQ(saved, 0);                             // not saved, not logged
    CHECK_EQ(logged[0], 0);
}

TEST(key_limits) {
    fresh(true);
    char args[600];
    for (int i = 0; i < 8; i++) {
        char line[200];
        snprintf(line, sizeof(line), "%s", KEY_A);
        line[40 + i] = 'A' + (char)i;               // eight different keys
        snprintf(args, sizeof(args), "add root %s", line);
        run("key", args);
        CHECK_EQ(failed, 0);
    }
    CHECK_EQ(config.key_count, 8);
    run("key", "add root " KEY_B);
    CHECK(said("not added") && said("full") && failed == 1);
    CHECK_EQ(config.key_count, 8);
}

TEST(key_del_removes_a_key) {
    fresh(true);
    run("key", "add root " KEY_A);
    run("key", "add root " KEY_B);
    run("key", "del 1");
    CHECK_EQ(failed, 0);
    CHECK_EQ(saved, 1);
    CHECK_EQ(config.key_count, 1);
    CHECK(!strcmp(config.keys[0].comment, "desk"));
    CHECK(said("removed key 1"));
    CHECK(strstr(logged, "trusted key 1 (laptop) removed (it was for root)"));
    CHECK(!said("warning"));
    run("key", "del 1");
    CHECK_EQ(config.key_count, 0);
    CHECK(said("warning: no trusted keys left"));
    run("key", "del 1");
    CHECK(said("usage: key del") && failed == 1);
}

TEST(key_del_of_one_user) {
    fresh(true);
    run("user", "add alice");
    run("key", "add root,alice " KEY_A);
    run("key", "del 1 alice");
    CHECK_EQ(failed, 0);
    CHECK_EQ(saved, 1);
    CHECK_EQ(config.key_count, 1);                  // root still has it
    CHECK_EQ(config.keys[0].uid_count, 1);
    CHECK_EQ(config.keys[0].uids[0], 0);
    CHECK(said("no longer listed for alice"));
    CHECK(!said("was removed"));
    CHECK(strstr(logged, "not listed for alice"));
    // It is not alice's now: refused, nothing saved.
    run("key", "del 1 alice");
    CHECK(said("not listed for alice") && failed == 1 && saved == 0);
    run("key", "del 1 nobody");
    CHECK(said("not listed for nobody") && failed == 1 && saved == 0);
    CHECK_EQ(config.key_count, 1);
    // Root's, the last user: the key goes, with a warning.
    run("key", "del 1 root");
    CHECK_EQ(config.key_count, 0);
    CHECK(said("was removed") && said("warning: no trusted keys left"));
    CHECK(strstr(logged, ", removed"));
}

TEST(key_del_usage) {
    fresh(true);
    run("key", "add root " KEY_A);
    static const char *const bad[] = {"", "0", "2", "x", "-1", "1x", "1 root extra", "99999999999"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        char args[64];
        snprintf(args, sizeof(args), "del %s", bad[i]);
        run("key", args);
        CHECK(said("usage: key del") && failed == 1);
        CHECK_EQ(saved, 0);
    }
    CHECK_EQ(config.key_count, 1);
    run("key", "frobnicate");
    CHECK(said("usage: key") && failed == 1);
}

// A user removed while another still shares its key: the key stays for the other; the user's
// own keys go; every uid on a key is still a user that exists.
TEST(user_del_with_a_shared_key) {
    fresh(true);
    run("user", "add alice");
    run("key", "add root,alice " KEY_A);
    run("user", "del alice");
    CHECK_EQ(config.key_count, 1);
    CHECK_EQ(config.keys[0].uid_count, 1);
    CHECK_EQ(config.keys[0].uids[0], 0);
    CHECK(said("removed user alice"));
    CHECK(!said("listed for no one else"));
    CHECK(config_key_listed(&config, config.keys[0].blob, config.keys[0].len, 0));
    CHECK_EQ(config_user_find(&config, "alice"), -1);
}

TEST_MAIN(
    RUN(user_lists_root_first);
    RUN(user_add_makes_a_user_from_1000);
    RUN(user_add_and_del_are_console_only);
    RUN(user_add_refuses_what_the_rule_refuses);
    RUN(user_usage);
    RUN(user_del_removes_a_user_and_the_keys_only_it_had);
    RUN(user_del_the_last_key_warns);
    RUN(user_del_refuses_root_and_strangers);
    RUN(key_list_shows_users);
    RUN(key_add_with_a_line);
    RUN(key_add_is_console_only);
    RUN(key_add_the_old_form_says_how_to_write_it);
    RUN(key_add_for_a_user_named_like_a_key_type);
    RUN(key_add_refuses_unknown_users_and_bad_lines);
    RUN(key_add_without_a_line_asks_for_it);
    RUN(key_trusted_twice_gains_the_users);
    RUN(key_limits);
    RUN(key_del_removes_a_key);
    RUN(key_del_of_one_user);
    RUN(key_del_usage);
    RUN(user_del_with_a_shared_key);
)
