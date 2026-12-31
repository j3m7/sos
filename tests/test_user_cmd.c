// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The `user`, `key`, `group` and `id` commands (src/ssh/ssh_cmd.c, group_cmd.c; docs/design/
// users.md §9, groups.md §7) over the real
// configuration code (src/core/config.c) and a stand-in shell that records what is said: the
// forms and their output, the gate on every form that changes something (the real
// shell_require_root(), src/shell/rights.c): run as the console, as a root shell over SSH and as
// an ordinary user over SSH, the last two are refused alike (a root shell has no more rights over
// SSH than any shell), refused words and names, the old `key add <line>` form refused with how to write it now, a key
// trusted twice gaining users, the last user taking a key with it, a user removed with a key
// shared with another, and what is logged and saved.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/config.h"
#include "core/log.h"
#include "core/settings.h"
#include "cron/cron.h"
#include "shell/shell.h"
#include "ssh/ssh_cmd.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "script/script_host.h"
#include "fs/fs.h"
#include "ssh/sshd.h"
#include "fs/fs.h"
#include "test.h"
#include "shell_nth_stub.h"

#define KEY_A "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIDj0pL9cW2vAC8YN5tBpXkS1x0rG0jB1q6VZ8kq2m3Yd laptop"
#define KEY_B "ecdsa-sha2-nistp256 AAAAE2VjZHNhLXNoYTItbmlzdHAyNTYAAAAIbmlzdHAyNTYAAABBBBJYwefdIfYjG5Vfsih2eq16zeCC4jakEGQKVYqHlpaPeH1gxQ8yWgi4r8BeoggJql5W6m/HevYH2MLYXoo94v8= desk"

// --- the stand-in shell ----------------------------------------------------------------------------

static sos_config_t config;
static char out[8192];
static char errs[8192];
static char logged[4096];
static int failed;
static bool is_admin;               // run() as the console, else as an ordinary user over SSH
static shell_answer_fn pending_answer;
static char asked[128];

#include "settings_stub.h"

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
void shell_ask(shell_t *sh, const char *prompt, bool secret, shell_answer_fn answer, void *arg) {
    (void)secret; (void)arg;
    snprintf(asked, sizeof(asked), "%s", prompt);
    pending_answer = answer;
    sh->ask.fn = answer;                // what shell_question_pending() sees (question.c)
}
void sshd_fingerprint(const uint8_t *blob, uint32_t len, char *o, size_t o_len) {
    (void)blob;
    snprintf(o, o_len, "SHA256:fp%u", (unsigned)len);
}
void sshd_status(shell_t *sh) { (void)sh; }
void sshd_attach(shell_t *sh, const char *arg) { (void)sh; (void)arg; }
void sshd_attach_values(shell_t *sh, shell_value_fn fn, void *arg) { (void)sh; (void)fn; (void)arg; }

// --- the shells ---------------------------------------------------------------------------------------

static const shell_io_t console_io = {.name = "console", .console = true};
static void ssh_identity(const shell_t *sh, char *o, size_t len) {
    (void)sh;
    snprintf(o, len, "(SHA256:ident laptop) from 192.0.2.7");
}
static const shell_io_t ssh_io = {.name = "ssh", .console = false, .identity = ssh_identity};
// The console is root; over SSH a shell is whoever logged in: root, or an ordinary user.
// A second console is a second root shell (shell_is_root()): what one question at a time is about
// (with root over SSH, `root/2`, as the second one in the tests of question.c and mail).
static shell_t console_sh, console2_sh, ssh_root_sh, ssh_user_sh;

static void make_shells(void) {
    memset(&console_sh, 0, sizeof(console_sh));
    console_sh.io = &console_io;
    shell_set_user(&console_sh, SHELL_UID_ROOT, "root");
    console2_sh = ssh_root_sh = ssh_user_sh = console_sh;
    ssh_root_sh.io = ssh_user_sh.io = &ssh_io;
    shell_set_user(&ssh_user_sh, 1000, "alice");
    nth_clear();
    nth_bind(&console_sh);
    nth_bind(&console2_sh);
    nth_bind(&ssh_root_sh);
    nth_bind(&ssh_user_sh);
}

// The answer to the open question, as the shell gives it: the question is closed first.
static void answer_question(char *line) {
    shell_answer_fn fn = pending_answer;
    console_sh.ask.fn = console2_sh.ask.fn = NULL;
    pending_answer = NULL;
    fn(NULL, line, NULL);
}

// How many times a command was refused for want of rights.
#define REFUSAL "this needs root: log in as root (ssh root@<host>) or use the serial console\n"
static int refusals(void) {
    int n = 0;
    for (const char *p = errs; (p = strstr(p, REFUSAL)); p += sizeof(REFUSAL) - 1)
        n++;
    return n;
}
#define admin_refusals refusals()

void shell_set_user(shell_t *sh, uint16_t uid, const char *name) {
    sh->login_uid = uid;
    snprintf(sh->login_user, sizeof(sh->login_user), "%s", name);
}

// The card's part of `user add` (files/sdcard.h): the user it was asked for, and the answer.
static uint16_t home_uid;
static char home_name[24];
static fs_err_t home_answer = FS_OK;
fs_err_t sdcard_owners_user_added(uint16_t uid, const char *name) {
    home_uid = uid;
    snprintf(home_name, sizeof(home_name), "%s", name);
    return home_answer;
}

// What `user del` stops and hands to "nobody" (script_host.h, files.h): the running script's starter
// here, and the uids it was asked about.
static uint16_t lua_running_uid;
static int lua_stopped_uid = -1, cred_removed_uid = -1;
bool script_host_stop_user(uint16_t uid) {
    if (!lua_running_uid || uid != lua_running_uid)
        return false;
    lua_stopped_uid = uid;
    return true;
}
static uint16_t native_running_uid;
static int native_stopped_uid = -1;
bool native_stop_user(uint16_t uid);
bool native_stop_user(uint16_t uid) {
    if (!native_running_uid || uid != native_running_uid)
        return false;
    native_stopped_uid = uid;
    return true;
}
// `group leave`'s word about a script that runs on (script_host.h, groups.md §6).
bool script_host_user_running(uint16_t uid) {
    return lua_running_uid && uid == lua_running_uid;
}
// What `user del` asks cron to remove (cron.h): the uids asked about, and what is "removed".
static int cron_asked_uid = -1;
static unsigned cron_asked_n, cron_entries = 0;
static bool cron_task = false;
unsigned cron_user_removed(uint16_t uid, bool *stopped) {
    cron_asked_uid = uid;
    cron_asked_n++;
    *stopped = cron_task;
    return cron_entries;
}
static unsigned cred_removed_count;
void files_cred_removed(uint16_t uid) {
    cred_removed_uid = uid;
    cred_removed_count++;
}
// Every change of groups has the credentials read their groups again (groups.md §3.1).
static unsigned groups_changed_count;
void files_cred_groups_changed(void) {
    groups_changed_count++;
}
// Has `config reset` run in this run (core/settings.c): the ids start over until a restart.
static bool config_was_reset;
bool settings_was_reset(void) { return config_was_reset; }
// A uid with no record in this run (a uid a removed user had).
static int no_record_uid = -1;
// files_cred_own(): a record for every uid but the one that has none (a uid a removed user had).
const fs_cred_t *files_cred_own(uint16_t uid) {
    static const fs_cred_t record;
    return (int)uid == no_record_uid ? NULL : &record;
}

// --- helpers -----------------------------------------------------------------------------------------

static void fresh(bool admin) {
    make_shells();
    config_defaults(&config);
    out[0] = errs[0] = logged[0] = '\0';
    saves = failed = 0;
    is_admin = admin;
    pending_answer = NULL;
    asked[0] = '\0';
}

static void forget(void) {
    out[0] = errs[0] = logged[0] = '\0';
    saves = failed = 0;
}

// Run a command line as the shell would: `cmd` is "user", "key", "group" or "id", `args` the rest (copied; the
// handlers cut it into words).
static void run_as(shell_t *sh, const char *cmd, const char *args) {
    char buf[512];
    forget();
    snprintf(buf, sizeof(buf), "%s", args);
    if (!strcmp(cmd, "user"))
        user_command(sh, args[0] ? buf : NULL);
    else if (!strcmp(cmd, "group"))
        group_command(sh, args[0] ? buf : NULL);
    else if (!strcmp(cmd, "id"))
        id_command(sh, args[0] ? buf : NULL);
    else
        key_command(sh, args[0] ? buf : NULL);
}

// As the console when `is_admin`, else as an ordinary user over SSH.
static void run(const char *cmd, const char *args) {
    run_as(is_admin ? &console_sh : &ssh_user_sh, cmd, args);
}

static bool said(const char *s) { return strstr(out, s) || strstr(errs, s); }
#define CHECK_TEXT(got, want) CHECK(!strcmp((got), (want)))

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
    CHECK_EQ(saves, 0);
}

TEST(user_add_makes_a_user_from_1000) {
    fresh(true);
    run("user", "add alice");
    CHECK_EQ(failed, 0);
    CHECK_EQ(saves, 1);
    CHECK_EQ(config.user_count, 1);
    CHECK(!strcmp(config.users[0].name, "alice"));
    CHECK_EQ(config.users[0].uid, 1000);
    CHECK(said("added user alice (uid 1000)"));
    CHECK(strstr(logged, "user added (alice, uid 1000), by root on the console\n"));
    CHECK(home_uid == 1000 && !strcmp(home_name, "alice"));    // the home, on the card
    CHECK(said("home: /home/alice\n"));
    run("user", "add bob");
    CHECK_EQ(config.users[1].uid, 1001);
    run("user", "");
    CHECK(strstr(out, "alice") && strstr(out, "1000") && strstr(out, "bob") && strstr(out, "1001"));
    CHECK(strstr(out, "root") < strstr(out, "alice"));
    home_answer = FS_NOCARD;                                    // no adopted card mounted
    run("user", "add zed");
    home_answer = FS_OK;
    CHECK(said("home: /home/zed, made at the next mount of an adopted card\n"));
    run("user", "del zed");
}

TEST(user_add_and_del_are_console_only) {
    fresh(false);
    run("user", "add alice");
    CHECK_EQ(admin_refusals, 1);
    CHECK_EQ(config.user_count, 0);
    CHECK_EQ(saves, 0);
    fresh(true);
    run("user", "add alice");
    is_admin = false;
    run("user", "del alice");
    CHECK_EQ(admin_refusals, 1);
    CHECK_EQ(config.user_count, 1);
    CHECK_EQ(saves, 0);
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
        CHECK_EQ(saves, 0);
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
    CHECK_EQ(saves, 0);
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
    CHECK_EQ(saves, 1);
    CHECK(said("removed user alice"));
    CHECK(said("1 key"));
    CHECK(said("files kept: /home/alice and whatever alice owned, shown as uid 1000"));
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

// Nothing of hers runs on (permissions.md §8): her `lua -b` script is stopped and her credential
// record handed to "nobody"; bob's script is left alone, and a failed `user del` touches nothing.
TEST(user_del_stops_her_script_and_hands_her_record_to_nobody) {
    fresh(true);
    run("user", "add alice");
    run("user", "add bob");
    lua_running_uid = native_running_uid = 1001;    // bob's script and program run
    lua_stopped_uid = native_stopped_uid = cred_removed_uid = -1;
    run("user", "del alice");
    CHECK_EQ(lua_stopped_uid, -1);
    CHECK_EQ(native_stopped_uid, -1);
    CHECK_EQ(cred_removed_uid, 1000);
    CHECK(!said("Lua script"));
    run("user", "del nosuch");
    CHECK_EQ(cred_removed_uid, 1000);
    run("user", "del bob");
    CHECK_EQ(lua_stopped_uid, 1001);
    CHECK_EQ(native_stopped_uid, 1001);
    CHECK_EQ(cred_removed_uid, 1001);
    CHECK(said("stopping bob's Lua script"));
    lua_running_uid = native_running_uid = 0;
}

// `config reset` (permissions.md §8): before the users are erased every script of theirs is
// stopped and every record handed to "nobody", so that no uid runs on under a new user; and a
// `user add` that would take a uid with no record is refused (the board restarts first).
TEST(config_reset_stops_every_script_and_records_and_a_reused_uid_is_refused) {
    fresh(true);
    run("user", "add alice");
    run("user", "add bob");
    lua_running_uid = native_running_uid = 1001;    // bob's script and program run
    lua_stopped_uid = native_stopped_uid = cred_removed_uid = -1;
    cred_removed_count = 0;
    CHECK_EQ(user_reset_all(), 2);
    CHECK_EQ(lua_stopped_uid, 1001);
    CHECK_EQ(native_stopped_uid, 1001);
    CHECK_EQ(cred_removed_count, 2);                // alice's and bob's
    lua_running_uid = native_running_uid = 0;
    CHECK_EQ(user_reset_all(), 0);                  // no script now, the records go again
    // After the reset the uids start over; the first one has no record in this run.
    config_defaults(&config);
    no_record_uid = 1000;
    run("user", "add carol");
    CHECK_EQ(failed, 1);
    CHECK(said("restart the board first"));
    CHECK_EQ(config.user_count, 0);
    CHECK_EQ(saves, 0);
    no_record_uid = -1;
    run("user", "add carol");
    CHECK_EQ(failed, 0);
    CHECK_EQ(config.user_count, 1);
}

// `user del` removes the user's scheduled entries and stops the task running for them (§8.1), and
// says so; a user with none is not mentioned. `config reset` asks for every user's at once.
TEST(user_del_removes_her_scheduled_entries) {
    fresh(true);
    run("user", "add alice");
    run("user", "add bob");
    cron_asked_n = 0;
    cron_entries = 0;
    run("user", "del alice");
    CHECK_EQ(cron_asked_uid, 1000);
    CHECK(!said("scheduled"));
    cron_entries = 2;
    cron_task = true;
    run("user", "del bob");
    CHECK_EQ(cron_asked_uid, 1001);
    CHECK_EQ(cron_asked_n, 2);
    CHECK(said("removed 2 scheduled entries of bob and stopped its task"));
    run("user", "del nosuch");                      // nothing removed: cron isn't asked
    CHECK_EQ(cron_asked_n, 2);
    cron_entries = 0;
    cron_task = false;
    user_reset_all();
    CHECK_EQ(cron_asked_uid, 0xffff);               // every user's
}

// A change that can't be saved: nothing that would stay is done, or she would be back after a
// restart without her entries.
TEST(users_stay_as_they_are_on_trial) {
    fresh(true);
    run("user", "add alice");
    run("key", "add alice " KEY_A);
    cant_save = "on trial";             // with the shell's own refusal (SHELL_SAVES) not in the way
    static const struct { const char *cmd, *args, *says; } rows[] = {
        {"user", "del alice", "not removed: on trial"}, {"user", "add bob", "not added: on trial"},
        {"group", "add team", "not added: on trial"}, {"key", "add root " KEY_A, "not added: on trial"}};
    for (unsigned i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        failed = 0;
        logged[0] = '\0';
        run(rows[i].cmd, rows[i].args);
        CHECK_EQ(failed, 1);
        CHECK(said(rows[i].says));
        CHECK(!said("home") && !said("removed user") && !logged[0]);
    }
    CHECK_EQ(config.group_count, 0);
    CHECK_EQ(config.key_count, 1);
    CHECK_EQ(config.keys[0].uid_count, 1);
    // Taking a key away holds all the same, and says what a restart does.
    failed = 0;
    run("key", "del 1");
    CHECK(said("only until a restart") && said("removed key 1") && failed == 1);
    CHECK_EQ(config.key_count, 0);
    cant_save = NULL;
    run("key", "add alice " KEY_A);
    CHECK_EQ(config.user_count, 1);
    CHECK_EQ(config.key_count, 1);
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
    CHECK_EQ(saves, 0);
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
    CHECK_EQ(saves, 1);
    CHECK_EQ(config.key_count, 1);
    CHECK_EQ(config.keys[0].uid_count, 1);
    CHECK_EQ(config.keys[0].uids[0], 0);
    CHECK(said("trusted:"));
    CHECK(strstr(logged, "trusted key added for root (SHA256:fp"));
    CHECK(strstr(logged, " laptop), by root on the console\n"));
    run("user", "add alice");
    run("key", "add   root,alice  " KEY_B);         // extra spaces
    CHECK_EQ(config.key_count, 2);
    CHECK_EQ(config.keys[1].uid_count, 2);
    CHECK(strstr(logged, "trusted key added for root,alice (SHA256:fp"));
    CHECK(strstr(logged, " desk), by root on the console"));
}

// Every user may read the list: a key's comment is one line of text there.
TEST(key_list_shows_a_comment_as_text) {
    fresh(true);
    run("key", "add root " KEY_A);
    CHECK_EQ(config.key_count, 1);
    snprintf(config.keys[0].comment, sizeof(config.keys[0].comment), "lap\x1b[2J\nt\xe2\x80\xaeop \xc3\xa4");
    run("key", "");
    CHECK(strstr(out, "  lap.[2J t.op \xc3\xa4\n") && !strchr(out, '\x1b'));
}

TEST(key_add_is_console_only) {
    fresh(false);
    run("key", "add root " KEY_A);
    CHECK_EQ(admin_refusals, 1);
    CHECK_EQ(config.key_count, 0);
    CHECK_EQ(saves, 0);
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
    CHECK_EQ(saves, 0);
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
    CHECK_EQ(saves, 0);
    run("key", "add root,,root " KEY_A);
    CHECK(said("an empty name") && failed == 1);
    run("key", "add root, " KEY_A);                 // "root," then the key: an empty name
    CHECK(failed == 1 && config.key_count == 0);
    run("key", "add root ssh-ed25519 AAAA");        // not a key
    CHECK(said("not added") && failed == 1);
    CHECK_EQ(config.key_count, 0);
    CHECK_EQ(saves, 0);
}

TEST(key_add_without_a_line_asks_for_it) {
    fresh(true);
    run("user", "add alice");
    run("key", "add root,alice");
    CHECK(pending_answer != NULL);
    CHECK(strstr(asked, "Paste the public key"));
    CHECK_EQ(config.key_count, 0);
    char line[] = KEY_A;
    answer_question(line);
    CHECK_EQ(config.key_count, 1);
    CHECK_EQ(config.keys[0].uid_count, 2);
    CHECK_EQ(saves, 1);
    // An unknown user is found before the question.
    pending_answer = NULL;
    run("key", "add nobody");
    CHECK(!pending_answer && said("no user nobody") && failed == 1);
    // An empty answer adds nothing; Ctrl-C (NULL) says nothing.
    run("key", "add root");
    CHECK(pending_answer != NULL);
    char empty[] = "";
    forget();
    answer_question(empty);
    CHECK(said("nothing added"));
    CHECK_EQ(failed, 1);
    CHECK_EQ(config.key_count, 1);
    run("key", "add root");
    forget();
    answer_question(NULL);
    CHECK_EQ(out[0], 0);
    CHECK_EQ(errs[0], 0);
}

// One question at a time (users.md §8.1): `key add <users>` keeps the users for the pasted key, so
// while a root shell's question is open a second root shell's is refused, saying who has it, and
// the first's key goes to the first's users. Answered or dropped, nothing is held.
TEST(a_second_key_add_is_refused_while_the_first_is_asking) {
    fresh(true);
    run("user", "add alice");
    run("user", "add bob");
    run("key", "add alice");
    CHECK(console_sh.ask.fn != NULL);
    run_as(&console2_sh, "key", "add bob");
    CHECK(said("key add: busy: console has a question open: try again when it is answered"));
    CHECK_EQ(failed, 1);
    CHECK(console2_sh.ask.fn == NULL);
    CHECK_EQ(saves, 0);
    char line[] = KEY_A;
    answer_question(line);                          // the first's, to the first's user
    CHECK_EQ(config.key_count, 1);
    CHECK_EQ(config.keys[0].uid_count, 1);
    CHECK_EQ(config.keys[0].uids[0], 1000);
    run_as(&console2_sh, "key", "add bob");         // answered: held no more
    CHECK(console2_sh.ask.fn != NULL && !said("busy"));
    console2_sh.ask.fn = NULL;                      // dropped unanswered (Ctrl-C, session ended)
    run("key", "add alice");
    CHECK(console_sh.ask.fn != NULL && !said("busy"));
    // The shell that holds it is told the question is its own (the real shell tests cover the
    // stopped job's form: this stand-in has only the foreground's question).
    run("key", "add alice");
    CHECK(said("key add: busy: a question of this shell's is open: answer it first"));
    pending_answer = NULL;
}

// How the refusal names a shell (users.md §6.3): the console, a login's name and slot, a login
// not yet attached to a slot by its name, anything else a script.
TEST(a_shell_is_named_by_who_holds_it) {
    make_shells();
    char who[32];
    shell_who(&console_sh, who, sizeof(who));
    CHECK(!strcmp(who, "console"));
    ssh_user_sh.slot = 2;
    shell_who(&ssh_user_sh, who, sizeof(who));
    CHECK(!strcmp(who, "alice/2"));
    ssh_user_sh.slot = 0;
    shell_who(&ssh_user_sh, who, sizeof(who));
    CHECK(!strcmp(who, "alice"));
    ssh_user_sh.login_user[0] = '\0';
    shell_who(&ssh_user_sh, who, sizeof(who));
    CHECK(!strcmp(who, "a script"));
    char tiny[4];
    shell_who(&console_sh, tiny, sizeof(tiny));     // cut, terminated
    CHECK(!strcmp(tiny, "con"));
    // The holder is the shell with the question open, whichever; nobody when none is.
    shell_answer_fn fn = (shell_answer_fn)0x1;
    CHECK(shell_question_holder(&fn, 1) == NULL);
    ssh_root_sh.ask.fn = fn;
    CHECK(shell_question_holder(&fn, 1) == &ssh_root_sh);
    ssh_root_sh.slot = 3;
    shell_who(shell_question_holder(&fn, 1), who, sizeof(who));
    CHECK(!strcmp(who, "root/3"));
    ssh_root_sh.ask.fn = NULL;
}

// `+sudo` in the place of a user's name (docs/design/sudo.md §4.2).
TEST(key_may_sudo) {
    fresh(true);
    run("user", "add alice");
    run("key", "add root,+sudo " KEY_A);            // needs a user other than root
    CHECK_EQ(failed, 1);
    CHECK_EQ(config.key_count, 0);
    run("key", "add +sudo,alice " KEY_A);
    CHECK_EQ(failed, 0);
    CHECK(said("  alice,+sudo  laptop"));
    CHECK(strstr(logged, "trusted key added for alice,+sudo (SHA256:fp"));
    run("key", "del 1 +sudo");
    CHECK_EQ(failed, 0);
    CHECK(said("key 1 is no longer listed for +sudo\n"));
    CHECK_EQ(config.keys[0].uid_count, 1);
    run("key", "del 1 +sudo");
    CHECK_EQ(failed, 1);
    run("key", "add root,+sudo " KEY_A);            // alice is listed already: only what is new
    CHECK_EQ(failed, 0);
    CHECK(strstr(logged, "trusted key also listed for root,+sudo (SHA256:fp"));
    CHECK(said("  alice,root,+sudo  laptop"));
    run("key", "del 1 alice");                      // the last user other than root: the mark too
    CHECK(said("key 1 is no longer listed for alice,+sudo\n"));
    CHECK(strstr(logged, "trusted key not listed for alice,+sudo (SHA256:fp"));
    CHECK_EQ(config.keys[0].uid_count, 1);
    CHECK_EQ(config.keys[0].uids[0], 0);
    // Root, all seven users and the mark: one too many, refused and not cut.
    static const char *const more[] = {"add b", "add c", "add d", "add e", "add f", "add g"};
    for (unsigned i = 0; i < 6; i++)
        run("user", more[i]);
    run("key", "del 1");
    run("key", "add root,alice,b,c,d,e,f,g,+sudo " KEY_A);
    CHECK_EQ(failed, 1);
    CHECK(said("no room for +sudo"));
    CHECK_EQ(config.key_count, 0);
    // The same when the mark comes to a key that is listed for all of them already.
    run("key", "add root,alice,b,c,d,e,f,g " KEY_A);
    CHECK_EQ(failed, 0);
    CHECK_EQ(config.keys[0].uid_count, CONFIG_KEY_USERS_MAX);
    const sos_config_t before = config;
    run("key", "add alice,+sudo " KEY_A);
    CHECK_EQ(failed, 1);
    CHECK(said(CONFIG_KEY_USERS_FULL));
    CHECK_MEM(&config, &before, sizeof(config));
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
    CHECK(strstr(logged, " laptop), by root on the console\n"));
    CHECK(strstr(logged, "trusted key also listed for alice (SHA256:fp"));
    CHECK_EQ(saves, 1);
    run("key", "add root,alice " KEY_A);            // nothing new: still one key, both users
    CHECK_EQ(config.key_count, 1);
    CHECK_EQ(config.keys[0].uid_count, 2);
    CHECK(said("nothing changed"));
    CHECK_EQ(failed, 0);
    CHECK_EQ(saves, 0);                             // not saved, not logged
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
    CHECK_EQ(saves, 1);
    CHECK_EQ(config.key_count, 1);
    CHECK(!strcmp(config.keys[0].comment, "desk"));
    CHECK(said("removed key 1"));
    // The key is named by its fingerprint and comment, never its number (it changes).
    CHECK(strstr(logged, "trusted key removed, it was for root (SHA256:fp"));
    CHECK(strstr(logged, " laptop), by root on the console\n"));
    CHECK(!strstr(logged, "key 1"));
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
    CHECK_EQ(saves, 1);
    CHECK_EQ(config.key_count, 1);                  // root still has it
    CHECK_EQ(config.keys[0].uid_count, 1);
    CHECK_EQ(config.keys[0].uids[0], 0);
    CHECK(said("no longer listed for alice"));
    CHECK(!said("was removed"));
    CHECK(strstr(logged, "not listed for alice"));
    // It is not alice's now: refused, nothing saved.
    run("key", "del 1 alice");
    CHECK(said("not listed for alice") && failed == 1 && saves == 0);
    run("key", "del 1 nobody");
    CHECK(said("not listed for nobody") && failed == 1 && saves == 0);
    CHECK_EQ(config.key_count, 1);
    // Root's, the last user: the key goes, with a warning.
    run("key", "del 1 root");
    CHECK_EQ(config.key_count, 0);
    CHECK(said("was removed") && said("warning: no trusted keys left"));
    CHECK(strstr(logged, ", and removed ("));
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
        CHECK_EQ(saves, 0);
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

// --- the gates: console, root over SSH, an ordinary user (docs/design/users.md §6, §8) ------------------

// Every form of `user` and `key` that changes something, as typed, each with the state it needs
// (a user alice, key A for root and alice) and what shows that it ran.
static const struct {
    const char *cmd, *args;
} gated[] = {
    {"user", "add carol"},
    {"user", "del alice"},
    {"key", "add root " KEY_B},
    {"key", "add alice"},                   // asks for the key
    {"key", "del 1"},
    {"key", "del 1 alice"},
    {"key", "del 1 root"},
    {"group", "add web"},
    {"group", "del dev"},
    {"group", "join ops alice"},
    {"group", "leave dev alice"},
};

static void gate_state(void) {
    fresh(true);
    run("user", "add alice");
    run("key", "add root,alice " KEY_A);
    run("group", "add dev");
    run("group", "add ops");
    run("group", "join dev alice");
    forget();
    pending_answer = NULL;
}

// A fingerprint of everything a command could change.
static void snapshot(char *s, size_t n) {
    const config_key_t *k = &config.keys[0];
    unsigned members = 0;
    for (unsigned i = 0; i < config.group_count; i++)
        members += config.groups[i].member_count;
    snprintf(s, n, "users %u keys %u first key: %u users, first uid %u, groups %u with %u members",
             config.user_count, config.key_count, config.key_count ? k->uid_count : 0u,
             config.key_count ? k->uids[0] : 0u, config.group_count, members);
}

// The console and root over SSH do the same thing, to the same effect; an ordinary user is refused,
// nothing changed, and nothing asked.
TEST(root_over_ssh_runs_what_the_console_runs_and_a_user_is_refused) {
    for (unsigned i = 0; i < sizeof(gated) / sizeof(gated[0]); i++) {
        char before[200], after[200], console_after[200];
        gate_state();
        snapshot(before, sizeof(before));
        run_as(&console_sh, gated[i].cmd, gated[i].args);
        snapshot(console_after, sizeof(console_after));
        CHECK_EQ(refusals(), 0);
        CHECK(strcmp(before, console_after) != 0 || asked[0]);  // it changed something or asked
        bool console_asked = asked[0] != '\0';
        int console_saved = saves;
        // Root over SSH: the same, and no refusal.
        gate_state();
        asked[0] = '\0';
        run_as(&ssh_root_sh, gated[i].cmd, gated[i].args);
        snapshot(after, sizeof(after));
        CHECK_EQ(refusals(), 0);
        CHECK_EQ(failed, 0);
        CHECK(!strcmp(console_after, after));
        CHECK_EQ(saves, console_saved);
        CHECK_EQ(asked[0] != '\0', console_asked);
        // An ordinary user: refused, nothing changed, nothing asked.
        gate_state();
        snapshot(before, sizeof(before));
        run_as(&ssh_user_sh, gated[i].cmd, gated[i].args);
        CHECK_EQ(refusals(), 1);
        CHECK_EQ(failed, 1);
        CHECK_EQ(saves, 0);
        CHECK(pending_answer == NULL);
        snapshot(after, sizeof(after));
        CHECK(strcmp(before, after) == 0);
        // And an ordinary user on the console's channel is no better off.
        gate_state();
        console2_sh.login_uid = 1000;
        run_as(&console2_sh, gated[i].cmd, gated[i].args);
        CHECK_EQ(refusals(), 1);
        CHECK_EQ(saves, 0);
    }
}

TEST(reading_the_users_and_keys_is_open_to_every_shell) {
    shell_t *shells[] = {&console_sh, &ssh_root_sh, &ssh_user_sh};
    for (unsigned i = 0; i < 3; i++) {
        gate_state();
        run_as(shells[i], "user", "");
        CHECK(strstr(out, "alice"));
        run_as(shells[i], "key", "list");
        CHECK(strstr(out, "laptop"));
        run_as(shells[i], "group", "");
        CHECK(strstr(out, "dev") && strstr(out, "alice"));
        run_as(shells[i], "id", "alice");
        CHECK(strstr(out, "uid=1000(alice)"));
        CHECK_EQ(refusals(), 0);
        CHECK_EQ(failed, 0);
    }
}

// The record of changes (users.md §8.4): the same words from root over SSH as on the console, with
// the key and the address in place of "on the console".
TEST(root_over_ssh_leaves_its_key_and_address_in_the_record) {
    fresh(false);
    run_as(&ssh_root_sh, "user", "add carol");
    CHECK(strstr(logged, "config: user added (carol, uid 1000), by root (SHA256:ident laptop) "
                         "from 192.0.2.7\n"));
    forget();
    run_as(&ssh_root_sh, "key", "add carol " KEY_A);
    CHECK(strstr(logged, "trusted key added for carol (SHA256:fp"));
    CHECK(strstr(logged, " laptop), by root (SHA256:ident laptop) from 192.0.2.7\n"));
    forget();
    run_as(&ssh_root_sh, "key", "del 1 carol");
    CHECK(strstr(logged, "not listed for carol, and removed (SHA256:fp"));
    CHECK(strstr(logged, "), by root (SHA256:ident laptop) from"));
    forget();
    run_as(&ssh_root_sh, "user", "del carol");
    CHECK(strstr(logged, "user removed (carol), 0 keys with it, by root (SHA256:ident laptop) "));
    // Nothing is logged for a command that was refused or that read.
    forget();
    run_as(&ssh_user_sh, "user", "add dave");
    run_as(&ssh_user_sh, "user", "list");
    CHECK_EQ(logged[0], 0);
}

TEST(a_shell_is_root_by_its_user_and_the_console_by_its_channel) {
    make_shells();
    CHECK(shell_is_root(&console_sh) && shell_is_console(&console_sh));
    // A root shell over SSH: root by user, not the console by channel (users.md §8.1, §8.2).
    CHECK(shell_is_root(&ssh_root_sh) && !shell_is_console(&ssh_root_sh));
    CHECK(!shell_is_root(&ssh_user_sh) && !shell_is_console(&ssh_user_sh));
    CHECK_EQ(shell_rights(&console_sh), SHELL_ROOT | SHELL_CONSOLE);
    CHECK_EQ(shell_rights(&ssh_root_sh), SHELL_ROOT);
    CHECK_EQ(shell_rights(&ssh_user_sh), 0);
    CHECK(shell_require_root(&ssh_root_sh) && !shell_require_console(&ssh_root_sh));
    CHECK(strstr(errs, "this works only on the serial console (not over SSH, root or not)"));
    // A console shell that isn't root would not pass the root gate, but is on the console.
    console_sh.login_uid = 1000;
    CHECK(!shell_is_root(&console_sh) && shell_is_console(&console_sh));
    CHECK_EQ(shell_rights(&console_sh), SHELL_CONSOLE);
    CHECK(!shell_require_root(&console_sh) && shell_require_console(&console_sh));
    CHECK(!shell_is_root(NULL) && !shell_is_console(NULL) && shell_rights(NULL) == 0);
}

// --- group and id (docs/design/groups.md §7) ---------------------------------------------------------

// Users alice (1000) and bob (1001) with groups dev (1002) and ops (1003): alice in dev.
static void group_state(void) {
    fresh(true);
    run("user", "add alice");
    run("user", "add bob");
    run("group", "add dev");
    run("group", "add ops");
    run("group", "join dev alice");
    forget();
}

TEST(group_lists_the_groups_to_everyone) {
    fresh(false);
    run("group", "");
    CHECK(said("no groups"));
    CHECK_EQ(failed, 0);
    group_state();
    run("group", "join dev bob");
    shell_t *shells[] = {&console_sh, &ssh_root_sh, &ssh_user_sh};
    for (unsigned i = 0; i < 3; i++) {
        forget();
        run_as(shells[i], "group", i == 1 ? "list" : "");
        char want[64];
        snprintf(want, sizeof(want), "%-12s %5u  alice,bob\n", "dev", 1002u);
        CHECK(strstr(out, "group") && strstr(out, "gid") && strstr(out, "members"));
        CHECK(strstr(out, want));
        CHECK(strstr(out, "ops") && strstr(out, " 1003\n"));    // no members: nothing after it
        CHECK(strstr(out, "dev") < strstr(out, "ops"));        // in the order they were made
        CHECK_EQ(refusals(), 0);
        CHECK_EQ(failed, 0);
        CHECK_EQ(saves, 0);
    }
    run("group", "list now");
    CHECK(said("usage: group") && failed == 1);
}

TEST(group_add_makes_a_group_from_the_uid_counter) {
    fresh(true);
    run("user", "add alice");
    unsigned refreshed = groups_changed_count;
    run("group", "add dev");
    CHECK_EQ(failed, 0);
    CHECK_EQ(saves, 1);
    CHECK_EQ(groups_changed_count, refreshed + 1);
    CHECK_EQ(config.group_count, 1);
    CHECK(!strcmp(config.groups[0].name, "dev"));
    CHECK_EQ(config.groups[0].gid, 1001);
    CHECK_EQ(config.groups[0].member_count, 0);
    CHECK(said("added group dev (gid 1001)"));
    CHECK(strstr(logged, "config: group added (dev, gid 1001), by root on the console\n"));
    run("user", "add bob");
    CHECK_EQ(config.users[1].uid, 1002);                    // the next user takes the next id
}

// After `config reset` the ids start over, and until the board restarts `group add` gives none
// (an id that had an owner may be on the card's files), changing nothing. It looks at nothing
// else: a user add that failed leaves no mark on it. `group join` makes no id and needs no gate.
TEST(group_add_waits_for_a_restart_after_a_reset) {
    fresh(true);
    run("user", "add alice");
    CHECK_EQ(user_reset_all(), 0);
    config_defaults(&config);                               // the uids start over at 1000
    config_was_reset = true;
    unsigned refreshed = groups_changed_count;
    run("group", "add dev");
    CHECK_EQ(failed, 1);
    CHECK(said("not added: the configuration was reset in this run: restart the board first"));
    CHECK_EQ(config.group_count, 0);
    CHECK_EQ(config.next_uid, 0);                           // the counter didn't move
    CHECK_EQ(saves, 0);
    CHECK_EQ(logged[0], 0);
    CHECK_EQ(groups_changed_count, refreshed);
    config_was_reset = false;                               // after the restart
    run("group", "add dev");
    CHECK_EQ(failed, 0);
    CHECK_EQ(config.group_count, 1);
    CHECK_EQ(config.groups[0].gid, 1000);
    CHECK_EQ(saves, 1);
}

// A `user add` that fails (a bad name, a taken one) is no reset: `group add` still works.
TEST(a_failed_user_add_does_not_stop_group_add) {
    fresh(true);
    run("user", "add Bad_Name");
    CHECK_EQ(failed, 1);
    CHECK_EQ(config.user_count, 0);
    forget();
    run("group", "add dev");
    CHECK_EQ(failed, 0);
    CHECK_EQ(config.group_count, 1);
    CHECK_EQ(config.groups[0].gid, 1000);
}

TEST(group_add_refuses_what_the_rule_refuses) {
    static const char *const bad[] = {"root", "Dev", "1dev", "console", "cron", "lua", "ssh1",
                                      "ssh", "ssh-x", "ecdsa-sha2-x", "nobody", "a.b",
                                      "abcdefghijklm", "alice"};
    fresh(true);
    run("user", "add alice");
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        char args[64];
        snprintf(args, sizeof(args), "add %s", bad[i]);
        run("group", args);
        CHECK(said("not added"));
        CHECK_EQ(failed, 1);
        CHECK_EQ(saves, 0);
        CHECK_EQ(config.group_count, 0);
    }
    run("group", "add dev");
    run("group", "add dev");                                // twice
    CHECK(said("there is a group with that name") && failed == 1 && config.group_count == 1);
    for (int i = 0; i < 7; i++) {
        char args[16];
        snprintf(args, sizeof(args), "add g%d", i);
        run("group", args);
        CHECK_EQ(failed, 0);
    }
    CHECK_EQ(config.group_count, 8);
    run("group", "add ninth");
    CHECK(said("not added") && said("full") && failed == 1 && config.group_count == 8);
    // The names are one space: a user can't take a group's, or "nobody".
    run("user", "add dev");
    CHECK(said("not added: there is a group with that name") && failed == 1);
    run("user", "add nobody");
    CHECK(said("not added") && failed == 1);
    CHECK_EQ(config.user_count, 1);
}

TEST(group_usage) {
    static const char *const bad[] = {"add", "add a b", "del", "del a b", "join", "join dev",
                                      "leave", "leave dev", "frobnicate", "alice", "list x"};
    group_state();
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        run("group", bad[i]);
        CHECK(said("usage: group"));
        CHECK_EQ(failed, 1);
        CHECK_EQ(saves, 0);
        CHECK_EQ(refusals(), 0);
    }
    CHECK_EQ(config.group_count, 2);
    CHECK_EQ(config.groups[0].member_count, 1);
}

TEST(group_changes_are_root_only) {
    group_state();
    is_admin = false;
    static const char *const forms[] = {"add web", "del dev", "join dev bob", "leave dev alice"};
    for (size_t i = 0; i < sizeof(forms) / sizeof(forms[0]); i++) {
        run("group", forms[i]);
        CHECK_EQ(refusals(), 1);
        CHECK_EQ(failed, 1);
        CHECK_EQ(saves, 0);
    }
    CHECK_EQ(config.group_count, 2);
    CHECK_EQ(config.groups[0].member_count, 1);
    run("group", "");                                       // reading needs no gate
    CHECK_EQ(refusals(), 0);
    CHECK(strstr(out, "dev"));
}

// A change of groups counts at a runtime's next start; what runs keeps running (§6): `group leave`
// tells root when a user it takes out has a script running, and a join or another user's script
// says nothing.
TEST(group_leave_says_a_script_runs_on) {
    group_state();
    run("group", "join dev bob");
    forget();
    lua_running_uid = 1001;                                 // bob's script runs
    run("group", "leave dev alice");
    CHECK(said("alice left dev") && !said("still has a script running"));
    run("group", "leave dev bob");
    CHECK_EQ(failed, 0);
    CHECK(said("bob left dev"));
    CHECK(said("bob still has a script running (ps, kill)"));
    forget();
    run("group", "join dev bob");                           // a join: nothing to say
    CHECK(said("bob joined dev") && !said("still has a script running"));
    run("group", "join dev alice");
    forget();
    run("group", "leave dev alice bob");                    // several: the ones with a script
    CHECK(said("alice,bob left dev"));
    CHECK(said("bob still has a script running (ps, kill)"));
    CHECK(!said("alice still has"));
    forget();
    lua_running_uid = 0;                                    // none: nothing
    run("group", "join dev alice bob");
    run("group", "leave dev alice bob");
    CHECK(!said("still has a script running"));
}

TEST(group_join_and_leave) {
    group_state();
    run("user", "add carol");
    unsigned refreshed = groups_changed_count;
    run("group", "join dev bob carol");
    CHECK_EQ(failed, 0);
    CHECK_EQ(saves, 1);
    CHECK_EQ(groups_changed_count, refreshed + 1);
    CHECK_EQ(config.groups[0].member_count, 3);
    CHECK(said("bob,carol joined dev"));
    CHECK(strstr(logged, "config: group dev: joined by bob,carol, by root on the console\n"));
    run("group", "leave dev alice bob");
    CHECK_EQ(failed, 0);
    CHECK_EQ(saves, 1);
    CHECK_EQ(groups_changed_count, refreshed + 2);
    CHECK_EQ(config.groups[0].member_count, 1);
    CHECK_EQ(config.groups[0].members[0], 1004);            // carol
    CHECK(said("alice,bob left dev"));
    CHECK(strstr(logged, "config: group dev: left by alice,bob, by root on the console\n"));
    // Every refusal says why, changes nothing, saves nothing and logs nothing.
    static const struct { const char *args, *why; } bad[] = {
        {"join dev carol", "carol: already a member"},
        {"join dev alice carol", "carol: already a member"},    // alice isn't added either
        {"join nope alice", "no group nope (make one with 'group add')"},
        {"join dev zed", "no user zed (make one with 'user add')"},
        {"join dev alice zed", "no user zed"},
        {"join dev root", "root: root is in no group"},
        {"join dev alice alice", "alice: a user is named twice"},
        {"join dev alice alice alice alice alice alice alice alice", "too many users"},
        {"leave dev alice", "alice: not a member"},
        {"leave dev carol alice", "alice: not a member"},       // carol isn't taken out either
        {"leave nope alice", "no group nope"},
        {"leave dev zed", "no user zed"},
        {"leave dev root", "root: root is in no group"},
    };
    refreshed = groups_changed_count;
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        run("group", bad[i].args);
        CHECK(said("not changed: "));
        CHECK(said(bad[i].why));
        CHECK_EQ(failed, 1);
        CHECK_EQ(saves, 0);
        CHECK_EQ(logged[0], 0);
        CHECK_EQ(config.groups[0].member_count, 1);
        CHECK_EQ(config.groups[0].members[0], 1004);
        CHECK_EQ(groups_changed_count, refreshed);          // nothing changed, nothing refreshed
    }
    // A user in two groups: their own gid, then the groups in the order they were made.
    run("group", "join ops carol");
    run_as(&console_sh, "id", "carol");
    CHECK_TEXT(out, "uid=1004(carol) gid=1004(carol) groups=1004(carol),1002(dev),1003(ops)\n");
}

TEST(group_del_removes_the_group_and_keeps_the_files) {
    group_state();
    run("group", "join dev bob");
    unsigned refreshed = groups_changed_count;
    run("group", "del dev");
    CHECK_EQ(failed, 0);
    CHECK_EQ(saves, 1);
    CHECK_EQ(groups_changed_count, refreshed + 1);
    CHECK_EQ(config.group_count, 1);
    CHECK(!strcmp(config.groups[0].name, "ops"));
    CHECK(said("removed group dev"));
    CHECK(said("files kept: those with group dev are shown as gid 1002"));
    CHECK(strstr(logged, "config: group removed (dev, gid 1002), 2 members, by root on the console\n"));
    CHECK_EQ(config.user_count, 2);                         // the users stay
    run("group", "del dev");
    CHECK(said("not removed: there is no such group") && failed == 1 && saves == 0);
    run("group", "add dev");                                // a new group, a new gid
    CHECK_EQ(config.groups[1].gid, 1004);
}

TEST(user_del_takes_the_user_out_of_every_group) {
    group_state();
    run("group", "join dev bob");
    run("group", "join ops alice bob");
    unsigned refreshed = groups_changed_count;
    run("user", "del alice");
    CHECK_EQ(failed, 0);
    CHECK_EQ(groups_changed_count, refreshed + 1);          // the credentials lose the gid at once
    CHECK_EQ(config.groups[0].member_count, 1);
    CHECK_EQ(config.groups[0].members[0], 1001);
    CHECK_EQ(config.groups[1].member_count, 1);
    CHECK_EQ(config.groups[1].members[0], 1001);
    run("group", "");
    CHECK(!strstr(out, "alice"));
    run("user", "add alice");                               // a new user: a new uid, no groups
    CHECK_EQ(config.users[1].uid, 1004);
    CHECK_EQ(config.groups[0].member_count, 1);
}

TEST(user_shows_each_users_groups) {
    group_state();
    run("group", "join ops alice");
    run("user", "");
    CHECK(strstr(out, "groups"));
    CHECK(strstr(out, "  dev,ops\n"));                      // alice's
    CHECK(strstr(out, "bob") && strstr(strstr(out, "bob"), "  0\n"));   // bob's: none
    CHECK(strstr(out, "root") && strstr(strstr(out, "root"), "  0\n"));
}

// `id`: a user's uid, their own gid (which is their uid), and their groups; root has none.
TEST(id_shows_the_uid_the_gid_and_the_groups) {
    group_state();
    run_as(&ssh_user_sh, "id", "");                         // alice, who is logged in
    CHECK_TEXT(out, "uid=1000(alice) gid=1000(alice) groups=1000(alice),1002(dev)\n");
    run_as(&console_sh, "id", "");
    CHECK_TEXT(out, "uid=0(root) gid=0(root) groups=0(root)\n");
    run_as(&ssh_user_sh, "id", "bob");                      // anyone may ask about anyone
    CHECK_TEXT(out, "uid=1001(bob) gid=1001(bob) groups=1001(bob)\n");
    run_as(&ssh_user_sh, "id", "root");
    CHECK_TEXT(out, "uid=0(root) gid=0(root) groups=0(root)\n");
    run("group", "join ops alice");
    run_as(&ssh_user_sh, "id", "alice");
    CHECK_TEXT(out, "uid=1000(alice) gid=1000(alice) groups=1000(alice),1002(dev),1003(ops)\n");
    CHECK_EQ(failed, 0);
    CHECK_EQ(refusals(), 0);
    // A shell with no user is "nobody", with no groups; one whose user is gone shows the numbers.
    ssh_user_sh.login_uid = SHELL_UID_NOBODY;
    run_as(&ssh_user_sh, "id", "");
    CHECK_TEXT(out, "uid=65534(nobody) gid=65534(nobody) groups=65534(nobody)\n");
    ssh_user_sh.login_uid = 1234;
    run_as(&ssh_user_sh, "id", "");
    CHECK_TEXT(out, "uid=1234 gid=1234 groups=1234\n");
    run_as(&ssh_user_sh, "id", "nobody");
    CHECK(said("id: nobody: no such user") && failed == 1);
    run_as(&ssh_user_sh, "id", "zed");
    CHECK(said("id: zed: no such user") && failed == 1);
    run_as(&ssh_user_sh, "id", "alice bob");
    CHECK(said("usage: id [<user>]") && failed == 1);
}

// `whoami` and `groups`: the names alone.
TEST(whoami_and_groups_print_names) {
    group_state();
    char w[] = "whoami", g[] = "groups", alice[] = "alice", zed[] = "zed", root[] = "root", x[] = "-x";
#define NAMES(who, fn, n, ...) do { \
        out[0] = errs[0] = '\0'; \
        failed = 0; \
        (who)->job.misused = false; \
        fn(who, n, (char *[]){__VA_ARGS__, NULL}); \
    } while (0)
    NAMES(&ssh_user_sh, whoami_command, 1, w);
    CHECK_TEXT(out, "alice\n");
    NAMES(&console_sh, whoami_command, 1, w);
    CHECK_TEXT(out, "root\n");
    NAMES(&ssh_user_sh, groups_command, 1, g);
    CHECK_TEXT(out, "alice dev\n");
    NAMES(&console_sh, groups_command, 4, g, alice, zed, root);
    CHECK_TEXT(out, "alice : alice dev\nroot : root\n");
    CHECK(said("groups: zed: no such user") && failed == 1 && !console_sh.job.misused);
    NAMES(&console_sh, groups_command, 2, g, x);
    CHECK(said("groups: -x: unknown option") && console_sh.job.misused && !out[0]);
    NAMES(&console_sh, whoami_command, 2, w, x);
    CHECK(said("usage: whoami") && console_sh.job.misused && !out[0]);
    ssh_user_sh.login_uid = SHELL_UID_NOBODY;
    NAMES(&ssh_user_sh, whoami_command, 1, w);
    CHECK_TEXT(out, "nobody\n");
    NAMES(&ssh_user_sh, groups_command, 1, g);
    CHECK_TEXT(out, "nobody\n");
    ssh_user_sh.login_uid = 1234;
    NAMES(&ssh_user_sh, whoami_command, 1, w);
    CHECK(!out[0] && said("no user has the uid 1234") && failed == 1);
    NAMES(&ssh_user_sh, groups_command, 1, g);
    CHECK_TEXT(out, "1234\n");
}

TEST_MAIN(
    RUN(root_over_ssh_runs_what_the_console_runs_and_a_user_is_refused);
    RUN(reading_the_users_and_keys_is_open_to_every_shell);
    RUN(a_shell_is_root_by_its_user_and_the_console_by_its_channel);
    RUN(root_over_ssh_leaves_its_key_and_address_in_the_record);
    RUN(user_lists_root_first);
    RUN(user_add_makes_a_user_from_1000);
    RUN(user_add_and_del_are_console_only);
    RUN(user_add_refuses_what_the_rule_refuses);
    RUN(user_usage);
    RUN(user_del_removes_a_user_and_the_keys_only_it_had);
    RUN(user_del_removes_her_scheduled_entries);
    RUN(users_stay_as_they_are_on_trial); RUN(user_del_the_last_key_warns);
    RUN(user_del_stops_her_script_and_hands_her_record_to_nobody);
    RUN(user_del_refuses_root_and_strangers);
    RUN(key_list_shows_users);
    RUN(key_add_with_a_line);
    RUN(key_list_shows_a_comment_as_text);
    RUN(key_add_is_console_only);
    RUN(key_add_the_old_form_says_how_to_write_it);
    RUN(key_add_for_a_user_named_like_a_key_type);
    RUN(key_add_refuses_unknown_users_and_bad_lines);
    RUN(key_add_without_a_line_asks_for_it);
    RUN(a_second_key_add_is_refused_while_the_first_is_asking);
    RUN(a_shell_is_named_by_who_holds_it);
    RUN(key_may_sudo);
    RUN(key_trusted_twice_gains_the_users);
    RUN(key_limits);
    RUN(key_del_removes_a_key);
    RUN(key_del_of_one_user);
    RUN(key_del_usage);
    RUN(group_lists_the_groups_to_everyone);
    RUN(group_add_makes_a_group_from_the_uid_counter);
    RUN(group_add_refuses_what_the_rule_refuses);
    RUN(group_add_waits_for_a_restart_after_a_reset);
    RUN(a_failed_user_add_does_not_stop_group_add);
    RUN(group_usage);
    RUN(group_changes_are_root_only);
    RUN(group_join_and_leave);
    RUN(group_leave_says_a_script_runs_on);
    RUN(group_del_removes_the_group_and_keeps_the_files);
    RUN(user_del_takes_the_user_out_of_every_group);
    RUN(user_shows_each_users_groups);
    RUN(id_shows_the_uid_the_gid_and_the_groups);
    RUN(whoami_and_groups_print_names);
    RUN(user_del_with_a_shared_key);
    RUN(config_reset_stops_every_script_and_records_and_a_reused_uid_is_refused);
)
