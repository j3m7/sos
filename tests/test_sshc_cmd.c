// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The SSH client's commands (src/ssh/sshc_cmd.c, sshc_run.c) and their files (sshc_files.c): the
// questions, the known hosts, the key, who gets what. The shell is stood in for, the card is in
// memory, the servers are sshc_rig.h's; where there is no sshd, running a command isn't tested.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/coding.h>
#include <wolfssl/wolfcrypt/hash.h>
#include <wolfssh/ssh.h>

#include "core/health.h"
#include "core/keyprov.h"
#include "core/loopwake.h"
#include "core/random.h"
#include "core/settings.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "fs/fs_mem.h"
#include "pico/stdlib.h"
#include "core/mailkey.h"
#include "ssh/sftpc_cmd.h"
#include "shell/console_hold.h"
#include "shell/keys.h"
#include "ssh/ssh_cmd.h"
#include "ssh/sshc_cmd.h"
#include "ssh/sshc_files.h"
#include "ssh/sshc_keybase.h"
#include "ssh/sshc_run.h"
#include "ssh/sshd.h"
#include "sshc_rig.h"
#include "test.h"

// --- the shell -------------------------------------------------------------------------------------

static char text[200000];                   // messages and prompts
static size_t text_len;
static char out[600000];                    // output
static size_t out_len;
static char record[2000];                   // the log
static bool failed, piped, terminal = true, taken;
static int space = 4096;
static shell_job_fn job;
static void *job_arg;
static bool wiped;                          // the typed-ahead input was clear when a question was asked

static void say(const char *fmt, va_list ap) {
    int n = vsnprintf(text + text_len, sizeof(text) - text_len, fmt, ap);
    text_len += (size_t)n;
}
void shell_printf(shell_t *sh, const char *fmt, ...) {
    va_list ap;
    (void)sh;
    va_start(ap, fmt);
    say(fmt, ap);
    va_end(ap);
}
void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    va_list ap;
    (void)sh;
    va_start(ap, fmt);
    say(fmt, ap);
    va_end(ap);
}
static uint16_t record_as;                  // whose the last record from outside a line was
void shell_log_change_as(const shell_t *sh, uint16_t uid, const char *fmt, ...) {
    va_list ap;
    size_t n = strlen(record);
    (void)sh;
    record_as = uid;
    va_start(ap, fmt);
    vsnprintf(record + n, sizeof(record) - n, fmt, ap);
    va_end(ap);
    strncat(record, "\n", sizeof(record) - strlen(record) - 1);
}
void shell_log_change(const shell_t *sh, const char *fmt, ...) {
    va_list ap;
    size_t n = strlen(record);
    (void)sh;
    va_start(ap, fmt);
    vsnprintf(record + n, sizeof(record) - n, fmt, ap);
    va_end(ap);
    strncat(record, "\n", sizeof(record) - strlen(record) - 1);
}
void shell_write(shell_t *sh, const char *buf, size_t len) {
    (void)sh;
    CHECK(len <= (size_t)space);
    if (len > sizeof(out) - out_len - 1)
        len = sizeof(out) - out_len - 1;
    memcpy(out + out_len, buf, len);
    out[out_len += len] = '\0';
}
static size_t error_most;                   // the largest single write of error output
void shell_ewrite(shell_t *sh, const char *buf, size_t len) {
    (void)sh;
    if (len > error_most)
        error_most = len;
    if (len > sizeof(text) - text_len - 1)
        len = sizeof(text) - text_len - 1;
    memcpy(text + text_len, buf, len);
    text[text_len += len] = '\0';
}
void shell_ahead_drop(shell_t *sh) { memset(&sh->ahead, 0, sizeof(sh->ahead)); }
void shell_who(const shell_t *sh, char *o, size_t cap) { snprintf(o, cap, "%s/1", sh->login_user); }
void shell_job_failed(shell_t *sh) { (void)sh; failed = true; }
void shell_ask(shell_t *sh, const char *prompt, bool secret, shell_answer_fn answer, void *arg) {
    wiped = !sh->ahead.len && !sh->ahead.lost;
    shell_eprintf(sh, "%s", prompt);
    sh->ask.fn = answer;
    sh->ask.arg = arg;
    sh->ask.secret = secret;
    sh->ask.started_us = shell_now_us();
}
uint64_t shell_now_us(void) { return time_us_64(); }
uint64_t shell_question_started_us(const shell_t *sh, shell_answer_fn fn) {
    return sh->ask.fn == fn ? sh->ask.started_us : shell_now_us();
}
static shell_question_t aside;               // alice's, in a job stopped by Ctrl-Z
bool shell_question_cancel(shell_t *sh, shell_answer_fn fn, const char *note) {
    if (aside.fn == fn) {
        shell_question_t q = aside;
        aside.fn = NULL;
        shell_eprintf(sh, "%s\n", note);
        fn(sh, NULL, q.arg);
        return true;
    }
    if (sh->ask.fn != fn)
        return false;
    shell_eprintf(sh, "%s\n", note);
    sh->ask.fn = NULL;
    fn(sh, NULL, sh->ask.arg);
    return true;
}
bool shell_question_taken(shell_t *sh, const char *cmd, const shell_answer_fn *fns, unsigned n) {
    (void)fns;
    (void)n;
    if (taken) {
        shell_eprintf(sh, "%s: busy: a question\n", cmd);
        failed = true;
    }
    return taken;
}
void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    (void)sh;
    CHECK(!job);
    job = step;
    job_arg = arg;
}
bool shell_has_terminal(shell_t *sh) { (void)sh; return terminal; }
bool shell_errors_kept(shell_t *sh) { (void)sh; return false; }
bool shell_output_piped(const shell_t *sh) { (void)sh; return piped; }
int shell_write_space(shell_t *sh) { (void)sh; return space; }
void shell_job_ready(shell_t *sh) { (void)sh; }
void shell_job_wait_event(shell_t *sh, uint32_t classes, uint64_t until) {
    (void)sh;
    CHECK_EQ(classes, WAKE_NET);
    CHECK(until > time_us_64() - 1000000);
}
bool console_held(void) { return false; }
void shell_job_wait_until(shell_t *sh, uint64_t at) { (void)sh; (void)at; }
void shell_job_wait_room(shell_t *sh, uint64_t until) { (void)sh; (void)until; }

void shell_ask_eof(shell_t *sh, const char *prompt, shell_answer_fn answer, void *arg) {
    shell_ask(sh, prompt, false, answer, arg);
}
char shell_eof[1];
bool shell_job_room(shell_t *sh, int need) { (void)sh; return space >= need; }
void shell_term_ctl(shell_t *sh, const char *seq) { (void)sh; (void)seq; }
unsigned shell_width(shell_t *sh) { (void)sh; return 80; }

// The terminal of an interactive session: what is typed when, and what arrives there.
static shell_key_fn job_key;
static char screen[20000];
static size_t screen_len;
static const char *typing;
static int term_cols, term_rows;
static void screen_write(void *ctx, const char *s, int n) {
    (void)ctx;
    CHECK(screen_len + (size_t)n < sizeof(screen));
    memcpy(screen + screen_len, s, (size_t)n);
    screen_len += (size_t)n;
    screen[screen_len] = '\0';
}
static int screen_cols(void *ctx) { (void)ctx; return term_cols; }
static int screen_rows(void *ctx) { (void)ctx; return term_rows; }
void shell_term_flush(shell_t *sh) { (void)sh; }
void shell_run_bytes(shell_t *sh, shell_job_fn step, shell_key_fn key, void *arg) {
    shell_run_job(sh, step, arg);
    job_key = key;
}
int shell_read_bytes(shell_t *sh, void *buf, size_t len) {
    (void)sh;
    size_t n = typing ? strlen(typing) : 0;
    n = n < len ? n : len;
    if (n)
        memcpy(buf, typing, n);
    typing = typing ? typing + n : NULL;
    return (int)n;
}

static int statuses;
void ssh_command(shell_t *sh, char *args) { (void)sh; (void)args; statuses++; }

void sshd_fingerprint(const uint8_t *blob, uint32_t len, char *o, size_t cap) {
    uint8_t d[32], b64[64];
    word32 n = sizeof(b64);
    wc_Sha256Hash(blob, len, d);
    Base64_Encode_NoNl(d, sizeof(d), b64, &n);
    snprintf(o, cap, "SHA256:%.43s", b64);
}

// --- the board -------------------------------------------------------------------------------------

static bool have_card = true, have_home = true;
static bool root_read(void *ctx, uint8_t secret[KEYPROV_ROOT_LEN]) {
    (void)ctx;
    memset(secret, 9, KEYPROV_ROOT_LEN);
    return true;
}
static const keyprov_backend_t root_backend = {.root = root_read};
static sos_config_t config = {.hostname = "sos"};
const sos_config_t *settings(void) { return &config; }
static bool have_owner = true;
bool settings_has_owner_secret(void) { return have_owner; }
static uint8_t owner[CONFIG_OWNER_SECRET_LEN];
const uint8_t *settings_owner_secret(void) { return owner; }
bool random_bytes(void *ctx, uint8_t *o, size_t len) {
    static uint8_t n;
    (void)ctx;
    while (len--)
        *o++ = (uint8_t)(n += 37);
    return true;
}
static const char *check_failed;        // the self-check that allows no new keys
const char *health_keys_ready(uint32_t gates) { return gates & HEALTH_GATE_KEYS ? check_failed : NULL; }
void log_msg(int pri, const char *fmt, ...) { (void)pri; (void)fmt; }

static const fs_cred_t cred_alice = {.uid = 1000, .gid = 1000}, cred_bob = {.uid = 1001, .gid = 1001};
const fs_cred_t *files_cred(const shell_t *sh) {
    return sh->login_uid == 0 ? &FS_ROOT : sh->login_uid == 1000 ? &cred_alice : &cred_bob;
}
void files_home_dir(uint16_t uid, const char *name, char *o, size_t cap) {
    snprintf(o, cap, uid && have_home ? "/home/%s" : "/", name);
}
bool sdcard_mount(shell_t *sh) {
    if (!have_card)
        shell_eprintf(sh, "no card\n");
    return have_card;
}
void files_note_change(shell_t *sh, const char *path) { (void)sh; CHECK(path[0] == '/'); }
void files_put_name(shell_t *sh, int err, const char *name) {
    (err ? shell_ewrite : shell_write)(sh, name, strlen(name));
}
void files_say(shell_t *sh, int err, ...) {
    va_list ap;
    va_start(ap, err);
    for (const char *p; (p = va_arg(ap, const char *));)
        files_put_name(sh, err, p);
    va_end(ap);
    (err ? shell_ewrite : shell_write)(sh, "\n", 1);   // the real one ends its line
}
void files_part_exists(shell_t *sh, const char *cmd, const char *part) {
    shell_eprintf(sh, "%s: %s: exists (move or remove it)\n", cmd, part);
}
fs_err_t files_sync_if_due(fs_file_t *f, uint64_t *synced_at) {
    (void)f;
    (void)synced_at;
    return FS_OK;
}
// The mode and the rename, and the real one's words. `install_keeps`: an old file that can't be replaced, as
// the real one answers it (the two lines, "not replaced", the .part to stay).
static bool install_keeps;
fs_err_t files_open_new(fs_file_t *f, const fs_cred_t *who, const char *path, fs_id_t *made) {
    fs_err_t err = fs_open(f, who, path, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE);
    return err == FS_OK ? fs_file_id(f, made) : err;
}
static bool is_made(const fs_cred_t *who, const char *path, const fs_id_t *made) {
    fs_stat_t st;
    return fs_stat(who, path, &st) == FS_OK && st.id.ino == made->ino && st.id.gen == made->gen;
}
bool files_remove_made(shell_t *sh, const char *cmd, const fs_cred_t *who, const char *path,
                       const fs_id_t *made) {
    if (is_made(who, path, made)) {
        fs_remove(who, path);
        return true;
    }
    fs_stat_t st;
    if (fs_stat(who, path, &st) == FS_NOENT)
        files_say(sh, true, cmd, ": ", path, ": the temporary file is gone", NULL);
    else
        files_say(sh, true, cmd, ": ", path,
                  " is left: another file is in the temporary file's place", NULL);
    return false;
}
files_install_t files_install_part(shell_t *sh, const char *cmd, const char *what, const char *part,
                                   const fs_id_t *made, const char *dest, bool replace,
                                   unsigned fresh, const char **why) {
    if (!is_made(files_cred(sh), part, made)) {
        *why = "another file is in the temporary file's place";
        return FILES_NOT_INSTALLED;
    }
    if (install_keeps && replace) {
        files_say(sh, true, cmd, ": ", dest, ": ", fs_strerror(FS_BUSY), NULL);
        files_say(sh, true, cmd, ": the ", what, " is in ", part, NULL);
        *why = "not replaced";
        return FILES_KEPT;
    }
    fs_err_t err = fs_take_mode(files_cred(sh), part, dest, fresh);
    if (err == FS_OK)
        err = fs_rename(files_cred(sh), part, dest, replace ? FS_RENAME_REPLACE : 0);
    *why = err == FS_EXIST && !replace ? "exists (-f replaces it)" : fs_strerror(err);
    return err == FS_OK ? FILES_INSTALLED : FILES_NOT_INSTALLED;
}
static int holds;
static bool card_changed;
files_hold_t files_hold(void) { holds++; return (files_hold_t){0}; }
void files_release(files_hold_t hold) { (void)hold; holds--; }
bool files_card_changed(files_hold_t hold) { (void)hold; return card_changed; }

static const shell_io_t ssh_io = {.name = "ssh0", .write = screen_write, .columns = screen_cols,
                                  .rows = screen_rows},
                        console_io = {.name = "console", .console = true, .write = screen_write},
                        cron_io = {.name = "cron", .unattended = true};
static shell_t alice = {.io = &ssh_io, .login_uid = 1000, .login_user = "alice"};
static shell_t bob = {.io = &ssh_io, .login_uid = 1001, .login_user = "bob"};
static shell_t root = {.io = &console_io, .login_uid = 0, .login_user = "root"};
static shell_t cron = {.io = &cron_io, .login_uid = 1000, .login_user = "alice"};

static void (*each_step)(void);             // the test's own, between the steps

// --- running it --------------------------------------------------------------------------------------

static void pump(shell_t *sh) {
    uint64_t end = time_us_64() - rig_skip_us + 30000000;
    while (job && time_us_64() - rig_skip_us < end) {
        shell_job_fn f = job;
        job = NULL;                         // the step may start another
        if (f(sh, job_arg, false))
            job = f;
        rig_server_step();
        if (each_step)
            each_step();
        if (job && !rig_port && !each_step && strstr(record, "logged in")) {     // wolfSSH's server runs nothing
            CHECK(!job(sh, job_arg, true));
            job = NULL;
        }
        usleep(50);
    }
    CHECK(!job);
}

static void clear_screen(void) {
    screen_len = 0;
    screen[0] = '\0';
}

// Steps the job until the screen shows `what`.
static void until(shell_t *sh, const char *what) {
    uint64_t end = time_us_64() - rig_skip_us + 10000000;
    while (job && !strstr(screen, what) && time_us_64() - rig_skip_us < end) {
        shell_job_fn f = job;
        job = NULL;
        if (f(sh, job_arg, false))
            job = f;
        usleep(50);
    }
    CHECK(strstr(screen, what) != NULL);
    if (!strstr(screen, what))
        fprintf(stderr, "    waited for %s; the screen: %.900s\n", what, screen);
}

// Runs a line (split at spaces) until it ends or asks.
static void type(shell_t *sh, const char *line) {
    static char buf[1024];
    char *argv[40];
    int argc = 0;
    snprintf(buf, sizeof(buf), "%s", line);
    for (char *w = strtok(buf, " "); w; w = strtok(NULL, " "))
        argv[argc++] = w;
    argv[argc] = NULL;
    text_len = out_len = 0;
    text[0] = out[0] = record[0] = '\0';
    failed = false;
    sh->ahead.len = sh->ahead.lost_at = 3;
    sh->ahead.lost = true;
    const shell_cmd_t *c = strcmp(argv[0], "scp") && strcmp(argv[0], "sftp") ? sshc_commands
                                                                             : sftpc_commands;
    while (strcmp(c->name, argv[0]))
        c++;
    c->runv(sh, argc, argv);
    pump(sh);
}

static bool asked(shell_t *sh) {
    return sh->ask.fn != NULL;
}

// Without the steps that follow.
static void answer_only(shell_t *sh, const char *a) {
    char buf[40];
    snprintf(buf, sizeof(buf), "%s", a);
    shell_answer_fn f = sh->ask.fn;
    CHECK(f != NULL);
    sh->ask.fn = NULL;
    if (f)
        f(sh, buf, sh->ask.arg);
}

static bool kept;                           // the last answer was still in the shell's line afterwards
static void answer(shell_t *sh, const char *a) {
    static char buf[200];
    shell_answer_fn f = sh->ask.fn;
    CHECK(f != NULL);
    if (!f)
        return;
    sh->ask.fn = NULL;
    text_len = out_len = 0;
    text[0] = out[0] = '\0';
    if (a)
        snprintf(buf, sizeof(buf), "%s", a);
    f(sh, a ? buf : NULL, sh->ask.arg);
    kept = a && strstr(buf, a) != NULL;
    pump(sh);
}

#define LOGGED(why) CHECK(strstr(record, "ssh: to alice@nas.example.org: " why) != NULL)
#define SAYS(s) do {                                                                        \
        CHECK(strstr(text, s) != NULL);                                                     \
        if (!strstr(text, s))                                                               \
            fprintf(stderr, "    it said: %.600s\n", text);                                 \
    } while (0)

static const char *file(const char *path) {
    static char buf[4096];
    size_t n = 0;
    buf[0] = '\0';
    if (fs_mem_get(path, buf, sizeof(buf) - 1, &n) == FS_OK)
        buf[n < sizeof(buf) ? n : sizeof(buf) - 1] = '\0';
    return buf;
}

static unsigned mode(const char *path, unsigned uid) {
    fs_stat_t st;
    if (fs_stat(&FS_ROOT, path, &st) != FS_OK)
        return 0;
    CHECK_EQ(st.uid, uid);
    return st.mode & 07777;
}

static void start(void) {
    static bool once;
    if (!once) {
        wolfSSH_Init();
        keyprov_init(&root_backend);
        mailkey_init();
        keyprov_lock();
        once = true;
    }
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    static const char *const dirs[] = {"/home", "/home/alice", "/home/bob", "/var", "/var/conf"};
    for (unsigned i = 0; i < 5; i++)
        CHECK_EQ(fs_mkdir(&FS_ROOT, dirs[i]), FS_OK);
    fs_set_owner(&FS_ROOT, "/home/alice", 1000, 1000);
    fs_set_owner(&FS_ROOT, "/home/bob", 1001, 1001);
    piped = taken = false;
    terminal = have_card = have_home = true;
    space = 4096;
    rig_server_stop();
}

#define KNOWN "/home/alice/.ssh/known_hosts"
#define SERVER() rig_server_start(&(rig_login_t){.password = "sesame"})

TEST(the_first_connection_asks_and_the_next_doesnt) {
    start();
    SERVER();
    type(&alice, "ssh nas.example.org true");
    CHECK(asked(&alice) && !alice.ask.secret && wiped);
    SAYS("this is the first connection");
    char print[64];
    sshd_fingerprint(rig_server_blob, SSHC_BLOB_LEN, print, sizeof(print));
    SAYS(print);
    SAYS("ssh-ed25519");
    CHECK(!rig_server_user[0]);
    CHECK(!file(KNOWN)[0]);
    answer(&alice, "yes");
    CHECK(asked(&alice) && alice.ask.secret);
    SAYS("alice@nas.example.org's password: ");
    CHECK(!strncmp(file(KNOWN), "nas.example.org ssh-ed25519 AAAA", 32));
    CHECK_EQ(mode(KNOWN, 1000), 0600);
    CHECK_EQ(mode("/home/alice/.ssh", 1000), 0700);
    answer(&alice, "wrong");
    CHECK(!kept);
    SAYS("Wrong password.");
    answer(&alice, "sesame");
    CHECK(!kept);
    CHECK_EQ(rig_logins, 1);
    CHECK(strstr(record, "ssh: to alice@nas.example.org: logged in (password)"));
    CHECK(!strstr(record, "sesame"));
    CHECK_EQ(rig_open, 0);

    SERVER();
    rig_server_user[0] = '\0';
    type(&alice, "ssh -l carol NAS.example.org true");
    CHECK(asked(&alice) && alice.ask.secret);
    SAYS("carol@nas.example.org's password: ");
    answer(&alice, NULL);                   // Ctrl-C
    CHECK(failed);
    CHECK_EQ(rig_open, 0);

    SERVER();                               // another port is another host; another user knows none
    type(&alice, "ssh -p 2222 nas.example.org true");
    SAYS("The authenticity of [nas.example.org]:2222");
    answer(&alice, "y");
    SAYS("Not trusted");
    CHECK(failed && !strstr(file(KNOWN), "2222"));
    CHECK_EQ(rig_open, 0);
    SERVER();
    type(&bob, "ssh nas.example.org true");
    SAYS("this is the first connection");
    answer(&bob, NULL);
    CHECK_EQ(rig_open, 0);
}

static void put_known(const char *line, unsigned m) {
    fs_mkdir_flags(&cred_alice, "/home/alice/.ssh", FS_O_PRIVATE);
    fs_mem_put(KNOWN, line, strlen(line));
    fs_set_owner(&FS_ROOT, KNOWN, 1000, 1000);
    fs_set_mode(&FS_ROOT, KNOWN, m);
}

#define OTHER "nas.example.org ssh-ed25519 " \
              "AAAAC3NzaC1lZDI1NTE5AAAAIAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\n"

#define REVOKED "@revoked nas.example.org ssh-ed25519 " \
                "AAAAC3NzaC1lZDI1NTE5AAAAIAEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEB\n"

TEST(a_changed_key_is_refused_whatever_is_typed) {
    start();
    put_known("# mine\n" OTHER REVOKED, 0600);
    SERVER();
    type(&alice, "ssh nas.example.org true");
    CHECK(failed && !asked(&alice));
    SAYS("HAS CHANGED");
    SAYS(KNOWN ", line 2");
    SAYS("ssh-keygen -R nas.example.org");
    CHECK(strstr(record, "its key has changed"));
    CHECK(!rig_server_user[0]);
    CHECK_EQ(rig_open, 0);

    type(&alice, "ssh-keygen -F nas.example.org");
    CHECK(!strcmp(out, OTHER REVOKED));
    type(&alice, "ssh-keygen -R nas.example.org:2222");
    CHECK(failed);
    type(&alice, "ssh-keygen -R nas.example.org");
    CHECK(!failed);
    CHECK(!strcmp(file(KNOWN), "# mine\n" REVOKED));    // a revoked key stays revoked
    CHECK_EQ(mode(KNOWN, 1000), 0600);
    CHECK(!file(KNOWN ".part")[0]);
    SERVER();
    type(&alice, "ssh nas.example.org true");
    CHECK(asked(&alice) && !strstr(text, "compared"));
    answer(&alice, NULL);
    // Lines that can't be compared are said: the host may be known by one.
    put_known("|2|x|y ssh-ed25519 AAAA\n@cert-authority *.example.org ssh-rsa AAAA\n", 0600);
    SERVER();
    type(&alice, "ssh nas.example.org true");
    SAYS("(2 lines of the known hosts couldn't be compared.)");
    answer(&alice, NULL);
}

TEST(a_file_that_cant_be_trusted_refuses) {
    start();
    put_known(OTHER, 0666);
    type(&alice, "ssh nas.example.org true");
    CHECK(failed && !asked(&alice));
    SAYS("isn't yours alone to write");
    char big[1300];
    snprintf(big, sizeof(big), "nas.example.org %01200d\n", 0);
    put_known(big, 0600);
    type(&alice, "ssh nas.example.org true");
    CHECK(failed && !asked(&alice));
    SAYS("line 1 can't be read");
    LOGGED("refused: its key can't be checked");
    put_known(OTHER, 0600);
    fs_set_owner(&FS_ROOT, KNOWN, 1001, 1001);
    type(&alice, "ssh nas.example.org true");
    CHECK(failed && !asked(&alice));
    put_known("nas.example.org ssh-rsa AAAAB3NzaC1yc2EAAAADAQABAAAAgQ==\n", 0600);
    type(&alice, "ssh nas.example.org true");
    CHECK(failed && !asked(&alice));
    SAYS("a type this board can't check");
    LOGGED("refused: it is known only by a key of a type");
    put_known("", 0600);
    fs_mem_fail(FS_MEM_READ, 1, FS_IO);
    type(&alice, "ssh nas.example.org true");
    CHECK(failed && !asked(&alice));
    SAYS("refused: its key can't be checked");
    LOGGED("refused: its key can't be checked");
    CHECK_EQ(rig_open, 0);
}

// The known hosts are read whole: a file of 128 KB is, a larger one isn't used, and none grows over it.
TEST(a_file_too_large_refuses) {
    start();
    static char big[SSHC_KNOWN_FILE_MAX + 2];
    memset(big, '\n', sizeof(big) - 1);
    memcpy(big, OTHER, sizeof(OTHER) - 1);
    put_known(big, 0600);
    type(&alice, "ssh nas.example.org true");
    CHECK(failed && !asked(&alice));
    SAYS("it is larger than 128 KB");
    LOGGED("refused: its key can't be checked");
    type(&alice, "ssh-keygen -F nas.example.org");
    CHECK(failed && !out[0]);
    SAYS("it is larger than 128 KB");
    type(&alice, "ssh-keygen -R nas.example.org");
    CHECK(failed);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_ROOT, KNOWN, &st), FS_OK);
    CHECK_EQ(st.size, sizeof(big) - 1);
    CHECK(!file(KNOWN ".part")[0]);
    CHECK_EQ(fs_mem_open_files(), 0);

    big[SSHC_KNOWN_FILE_MAX] = '\0';
    put_known(big, 0600);
    type(&alice, "ssh-keygen -F nas.example.org");
    CHECK(!failed && !strcmp(out, OTHER));
    SERVER();
    type(&alice, "ssh b.example.org true");         // not known, and there is no room for it
    answer(&alice, "yes");
    CHECK(failed && !asked(&alice));
    SAYS("it is larger than 128 KB");
    // The rest is kept as it is, and written in chunks of 512 bytes.
    unsigned long writes = fs_mem_calls(FS_MEM_WRITE);
    type(&alice, "ssh-keygen -R nas.example.org");
    CHECK(!failed);
    CHECK(fs_mem_calls(FS_MEM_WRITE) - writes <= SSHC_KNOWN_FILE_MAX / 512);
    static char left[sizeof(big)];
    size_t n = 0;
    CHECK_EQ(fs_mem_get(KNOWN, left, sizeof(left), &n), FS_OK);
    CHECK_EQ(n, SSHC_KNOWN_FILE_MAX - (sizeof(OTHER) - 1));
    CHECK(!memcmp(left, big + sizeof(OTHER) - 1, n));
    CHECK_EQ(fs_mem_open_files(), 0);
    CHECK_EQ(rig_open, 0);
}

TEST(a_key_that_cant_be_kept_isnt_trusted) {
    static const fs_mem_op_t ops[] = {FS_MEM_WRITE, FS_MEM_SYNC, FS_MEM_CLOSE};
    for (int i = 0; i < 3; i++) {
        start();
        SERVER();
        type(&alice, "ssh nas.example.org true");
        fs_mem_fail(ops[i], 1, FS_IO);
        answer(&alice, "yes");
        CHECK(failed && !asked(&alice));
        SAYS("refused: its key can't be checked");
        CHECK(!rig_server_user[0]);
        CHECK_EQ(rig_open, 0);
        CHECK_EQ(fs_mem_open_files(), 0);
    }
    // A last line without its end isn't run into.
    start();
    put_known("b.example.org ssh-ed25519 AAAA", 0600);
    SERVER();
    type(&alice, "ssh nas.example.org true");
    answer(&alice, "yes");
    CHECK(strstr(file(KNOWN), "AAAA\nnas.example.org ssh-ed25519 AAAA"));
    answer(&alice, NULL);
}

TEST(nobody_to_ask_is_a_refusal) {
    start();
    for (int i = 0; i < 3; i++) {
        SERVER();
        piped = i == 1;
        terminal = i != 2;
        type(i ? &alice : &cron, "ssh nas.example.org true");
        CHECK(failed && !asked(&alice) && !asked(&cron));
        SAYS("nobody to ask here");
        CHECK(strstr(record, "ssh: to alice@nas.example.org: refused: its key isn't known"));
        CHECK(!rig_server_user[0]);
        CHECK_EQ(rig_open, 0);
    }
    piped = false;
    terminal = true;
    SERVER();                               // known, but it wants a password
    type(&alice, "ssh nas.example.org true");
    answer(&alice, "yes");
    answer(&alice, NULL);
    SERVER();
    type(&cron, "ssh nas.example.org true");
    CHECK(failed && !asked(&cron));
    SAYS("nobody to ask for a password");
}

TEST(without_a_card_only_root_on_the_console_goes_on) {
    start();
    have_card = false;
    type(&alice, "ssh nas.example.org true");
    CHECK(failed && !asked(&alice));
    type(&alice, "ssh-keygen");
    CHECK(failed);
    SERVER();
    type(&root, "ssh nas.example.org true");
    CHECK(asked(&root));
    SAYS("there is no card");
    answer(&root, "yes");
    SAYS("root@nas.example.org's password: ");
    answer(&root, NULL);
    rig_heap_free = 60000;                  // it can't start: root hears why
    type(&root, "ssh nas.example.org true");
    CHECK(failed && !asked(&root));
    SAYS("not enough free memory");
    rig_heap_free = 400 * 1024;
    alice.io = &console_io;                 // logged in there as herself
    type(&alice, "ssh nas.example.org true");
    CHECK(failed && !asked(&alice));
    alice.io = &ssh_io;
    have_card = true;
    have_home = false;
    type(&alice, "ssh nas.example.org true");
    CHECK(failed && !asked(&alice));
    SAYS("no home directory");
    LOGGED("you have no home directory");
    SERVER();                               // root's files are the board's
    type(&root, "ssh nas.example.org true");
    answer(&root, "yes");
    answer(&root, NULL);
    CHECK_EQ(mode("/var/conf/ssh", 0), 0700);
    CHECK_EQ(mode("/var/conf/ssh/known_hosts", 0), 0600);
}

TEST(one_connection_at_a_time) {
    start();
    SERVER();
    type(&alice, "ssh nas.example.org true");
    CHECK(asked(&alice));
    type(&bob, "ssh other.example.org true");
    CHECK(failed);
    SAYS("one SSH connection at a time, and alice/1 has it ('ssh')");
    CHECK(!strstr(text, "nas"));            // where to is theirs to know
    CHECK(asked(&alice));
    answer(&alice, NULL);
    SERVER();
    type(&alice, "ssh nas.example.org true");
    taken = true;                           // by the time it asks, another question is open
    CHECK(asked(&alice));
    answer(&alice, "yes");
    CHECK(failed && !asked(&alice));
    CHECK_EQ(rig_open, 0);
    taken = false;
    rig_heap_free = 60000;
    type(&alice, "ssh nas.example.org true");
    CHECK(failed);
    SAYS("not enough free memory");
    LOGGED("not enough free memory");
    rig_heap_free = 400 * 1024;
    // Stopped by Ctrl-C while it works.
    SERVER();
    char line[] = "nas.example.org", cmd[] = "true", name[] = "ssh";
    char *argv[] = {name, line, cmd, NULL};
    sshc_commands[0].runv(&alice, 3, argv);
    CHECK(job != NULL);
    CHECK(!job(&alice, job_arg, true));
    job = NULL;
    CHECK_EQ(rig_open, 0);
}

// The command line of one shell while another's connection is open: nothing is stepped.
static void other(shell_t *sh, const char *a, const char *b) {
    char name[] = "ssh", x[16] = "", y[16] = "";
    char *argv[] = {name, x, y, NULL};
    if (a)
        snprintf(x, sizeof(x), "%s", a);
    else
        argv[1] = NULL;
    if (b)
        snprintf(y, sizeof(y), "%s", b);
    else
        argv[2] = NULL;
    text_len = out_len = 0;
    text[0] = out[0] = record[0] = '\0';
    failed = false;
    sshc_commands[0].runv(sh, a ? b ? 3 : 2 : 1, argv);
}

static void start_only(shell_t *sh) {           // `ssh nas.example.org true`, its first step to come
    char name[] = "ssh", host[] = "nas.example.org", cmd[] = "true";
    char *argv[] = {name, host, cmd, NULL};
    sshc_commands[0].runv(sh, 3, argv);
    CHECK(job && rig_open == 1);
}

TEST(its_user_and_root_can_end_it) {
    start();
    other(&root, "-O", "exit");
    CHECK(failed);
    SAYS("ssh: no outgoing connection\n");
    other(&root, NULL, NULL);
    CHECK(!strstr(text, "outgoing"));

    // At a question. Others see that there is one, not where to, and can't end it.
    SERVER();
    alice.slot = 2;
    type(&alice, "ssh nas.example.org true");
    CHECK(asked(&alice));
    other(&bob, NULL, NULL);
    SAYS("outgoing:  ssh by alice, on session 2, for 0m0");
    CHECK(!strstr(text, "nas") && !strstr(text, "-O"));
    other(&bob, "-O", "exit");
    CHECK(failed && !strstr(text, "nas"));
    SAYS("ssh: only alice or root can end this connection\n");
    sshc_run_poll();
    CHECK(asked(&alice) && rig_open == 1);
    other(&bob, "x.example.org", "true");
    CHECK(failed && !strstr(text, "-O"));
    SAYS("alice/1 has it ('ssh')\n");
    other(&root, "x.example.org", "true");
    SAYS("alice/1 has it ('ssh'); 'ssh -O exit' ends it\n");
    other(&root, NULL, NULL);
    SAYS(", to alice@nas.example.org\n");
    SAYS("'ssh -O exit' ends it");
    other(&root, "-O", "exit");
    CHECK(!failed);
    SAYS("ssh: ended alice's ssh (session 2)\n");
    sshc_run_poll();
    CHECK(!asked(&alice) && failed);
    CHECK_EQ(rig_open, 0);
    SAYS("ssh: closed: root ended this connection\n");
    LOGGED("closed: ended by root (console)\n");
    other(&root, "-O", "exit");
    SAYS("no outgoing connection");

    // Its question waits in a stopped job: what its shell runs meanwhile hasn't failed.
    SERVER();
    type(&alice, "ssh nas.example.org true");
    CHECK(asked(&alice));
    aside = alice.ask;
    alice.ask.fn = NULL;
    other(&root, "-O", "exit");
    sshc_run_poll();
    CHECK(!failed && !aside.fn);
    CHECK_EQ(rig_open, 0);
    SAYS("ssh: closed: root ended this connection\n");

    // While its job runs, before the login. By its user, from another shell.
    shell_t alice2 = alice;
    alice2.slot = 1;
    alice.term.at_line_start = true;
    SERVER();
    start_only(&alice);
    other(&alice2, "-O", "exit");
    SAYS("ssh: ended your ssh (session 2)\n");
    sshc_run_poll();
    CHECK_EQ(rig_open, 0);                  // at once, not with its job's next step
    LOGGED("closed: ended by alice (session 1)\n");
    CHECK(!strstr(text, "closed"));
    CHECK(!job(&alice, job_arg, false));
    job = NULL;
    CHECK(failed);
    SAYS("ssh: closed: you ended this connection from another shell\n");

    // Its job takes no step (Ctrl-Z, a pager that waits for a key, a client that doesn't read): the
    // connection goes all the same, and bob has the next while alice's job still stands there. The
    // first who ended it counts.
    SERVER();
    start_only(&alice);
    other(&root, "-O", "exit");
    other(&alice2, "-O", "exit");
    CHECK(!failed);
    sshc_run_poll();
    sshc_run_poll();
    CHECK_EQ(rig_open, 0);
    LOGGED("closed: ended by root (console)\n");
    other(&root, NULL, NULL);
    CHECK(!strstr(text, "outgoing"));
    shell_job_fn dead = job;
    void *dead_arg = job_arg;
    job = NULL;
    SERVER();
    start_only(&bob);
    alice.term.at_line_start = false;
    CHECK(!dead(&alice, dead_arg, true));   // killed at last: it says who it was, and touches nobody's
    SAYS("\nssh: closed: root ended this connection\n");
    CHECK_EQ(rig_open, 1);
    CHECK(!job(&bob, job_arg, true));
    job = NULL;
    CHECK_EQ(rig_open, 0);
    alice.slot = 0;

    // Root's own is named as root's alone; a shell without a user ends nobody's.
    shell_t nobody = {.io = &cron_io, .login_uid = SHELL_UID_NOBODY};
    SERVER();
    start_only(&root);
    other(&nobody, "-O", "exit");
    CHECK(failed);
    SAYS("ssh: only root can end this connection\n");
    CHECK(!job(&root, job_arg, true));
    job = NULL;
    SAYS("ssh: stopped: ");
    CHECK_EQ(rig_open, 0);
}

// Asleep for so many minutes, with the main loop's look at the connection after it.
static void minutes(unsigned n) {
    rig_skip_us += n * 60000000ull;
    sshc_run_poll();
}

TEST(a_question_nobody_answers_ends_it) {
    start();
    sshc_run_poll();                        // none is open
    SERVER();
    type(&alice, "ssh nas.example.org true");
    CHECK(asked(&alice));
    minutes(SSHC_IDLE_MIN - 1);
    CHECK(asked(&alice));
    alice.last_input_us = time_us_64();     // someone types at it
    minutes(SSHC_IDLE_MIN - 1);
    CHECK(asked(&alice) && rig_open == 1);
    minutes(2);
    CHECK(!asked(&alice) && failed);
    CHECK_EQ(rig_open, 0);
    SAYS("ssh: closed: nothing typed here for 30 minutes");
    LOGGED("closed: its question was idle for 30 minutes");
    CHECK_EQ(record_as, 1000);
    alice.last_input_us = 0;
    // One a root line of hers opened is recorded as root's, though her shell isn't any more.
    SERVER();
    alice.job.elevated = true;
    type(&alice, "ssh nas.example.org true");
    alice.job.elevated = false;
    CHECK(asked(&alice));
    minutes(SSHC_IDLE_MIN + 1);
    CHECK(!asked(&alice));
    CHECK_EQ(record_as, SHELL_UID_ROOT);
    // `attach` gives it the time anew.
    static const shell_io_t detached_io = {.name = "ssh (detached)", .detached = true};
    SERVER();
    type(&alice, "ssh nas.example.org true");
    alice.io = &detached_io;
    minutes(SSHC_IDLE_MIN - 1);
    alice.io = &ssh_io;
    minutes(0);
    minutes(SSHC_IDLE_MIN - 1);
    CHECK(asked(&alice));
    minutes(2);
    CHECK(!asked(&alice));
    // The connection is free again. While it works, no question is open: it has all the time.
    SERVER();
    char line[] = "nas.example.org", cmd[] = "true", name[] = "ssh";
    char *argv[] = {name, line, cmd, NULL};
    sshc_commands[0].runv(&bob, 3, argv);
    CHECK(job != NULL);
    minutes(3 * SSHC_IDLE_MIN);
    CHECK(job && rig_open == 1);
    CHECK(!job(&bob, job_arg, true));
    job = NULL;
}

TEST(what_is_typed_wrong_is_said) {
    start();
    static const char *const bad[] = {
        "ssh -p 0 nas true", "ssh -p", "ssh -x nas true", "ssh -O", "ssh -O stop", "ssh -Oexit",
        "ssh -O exit nas", "ssh -l a\x01 nas true",
        "ssh a@b@/c true", "ssh -p 70000 nas true", "ssh-keygen -x", "ssh-keygen -F",
        "ssh-keygen -F nas:0", "ssh-keygen -F me@nas", "ssh-keygen -y", "ssh-keygen -l",
    };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        type(&alice, bad[i]);
        CHECK(failed && text[0] && !asked(&alice));
        if (asked(&alice)) {
            fprintf(stderr, "    %s\n", bad[i]);
            answer(&alice, NULL);
        }
    }
    int before = statuses;
    type(&alice, "ssh");
    CHECK_EQ(statuses, before + 1);
    CHECK(!failed);
}

#define KEY "/home/alice/.ssh/id_ed25519.sos"

TEST(a_key_is_made_once_and_only_shown_in_public) {
    start();
    type(&alice, "ssh-keygen");
    CHECK(!failed);
    SAYS("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAA");
    SAYS("alice@sos");
    CHECK_EQ(mode(KEY, 1000), 0600);
    CHECK(!strncmp(file(KEY), "SOS sealed SSH key 1\npublic ssh-ed25519 ", 40));
    char first[600];
    snprintf(first, sizeof(first), "%s", file(KEY));
    type(&alice, "ssh-keygen");
    CHECK(failed && !strcmp(first, file(KEY)));
    type(&alice, "ssh-keygen -y");
    SAYS("ssh-ed25519 AAAA");
    type(&alice, "ssh-keygen -l");
    SAYS("SHA256:");
    fs_mem_fail(FS_MEM_WRITE, 1, FS_IO);
    type(&alice, "ssh-keygen -f");
    CHECK(failed && !strcmp(first, file(KEY)) && !file(KEY ".part")[0]);
    type(&alice, "ssh-keygen -f");
    CHECK(!failed && strcmp(first, file(KEY)));
    have_owner = false;
    type(&alice, "ssh-keygen -f");
    CHECK(failed);
    SAYS("no owner secret");
    have_owner = true;
}

TEST(no_key_is_made_while_a_self_check_fails) {
    start();
    check_failed = "trng";
    type(&alice, "ssh-keygen");
    CHECK(failed && !file(KEY)[0]);
    SAYS("health check trng failed: no key is made");
    check_failed = NULL;
    type(&alice, "ssh-keygen");
    CHECK(!failed);
    char first[600];
    snprintf(first, sizeof(first), "%s", file(KEY));
    check_failed = "trng";
    type(&alice, "ssh-keygen -f");
    CHECK(failed && !strcmp(first, file(KEY)));
    type(&alice, "ssh-keygen -y");      // showing it needs no random numbers
    CHECK(!failed);
    check_failed = NULL;
}

TEST(a_key_logs_in_and_one_that_doesnt_open_is_said) {
    start();
    type(&alice, "ssh-keygen");
    sshc_place_t p;
    sshc_key_t k;
    bool said, there;
    CHECK(!sshc_place(&alice, &p, &said) && !sshc_key_load(&p, &k, &there) && there);
    uint8_t blob[SSHC_BLOB_LEN];
    sshc_key_blob(k.pub, blob);
    rig_server_start(&(rig_login_t){.password = "sesame", .key = blob});
    type(&alice, "ssh nas.example.org true");
    answer(&alice, "yes");
    CHECK(!asked(&alice));
    CHECK(strstr(record, "logged in (key)"));
    rig_server_start(&(rig_login_t){.password = "sesame", .key = blob});
    type(&cron, "ssh nas.example.org true");       // nothing to ask
    CHECK(strstr(record, "logged in (key, unattended)"));

    owner[0] ^= 1;            // as after `config reset`
    rig_server_start(&(rig_login_t){.password = "sesame", .key = blob});
    type(&alice, "ssh nas.example.org true");
    SAYS("going on without the key");
    CHECK(asked(&alice) && alice.ask.secret);
    answer(&alice, NULL);
    owner[0] ^= 1;
}

TEST(a_command_runs_on_a_real_server) {
    if (!rig_sshd_start(NULL)) {
        printf("no sshd: running a command isn't tested\n");
        return;
    }
    start();
    type(&alice, "ssh-keygen");
    sshc_place_t p;
    sshc_key_t k;
    bool said, there;
    CHECK(!sshc_place(&alice, &p, &said) && !sshc_key_load(&p, &k, &there) && there);
    rig_authorize(k.pub);
    char line[300];
    snprintf(line, sizeof(line), "ssh -p %u %s@127.0.0.1 echo hi;echo no >&2;exit 4", rig_port,
             rig_user());
    type(&alice, line);
    answer(&alice, "yes");
    CHECK(!strcmp(out, "hi\n"));
    SAYS("no\n");
    SAYS("status is 4");
    CHECK(failed);
    space = 100;                            // a slow reader
    piped = true;
    snprintf(line, sizeof(line), "ssh -p %u %s@127.0.0.1 head -c 300000 /dev/zero", rig_port,
             rig_user());
    type(&alice, line);
    CHECK_EQ(out_len, 300000);
    CHECK(!failed);
    CHECK_EQ(rig_open, 0);
    rig_sshd_stop();
}

// --- scp and sftp ------------------------------------------------------------------------------------

// Logged in to the real server from now on, without a question. False: there is none.
static bool with_sshd(void) {
    if (!rig_sshd_start(NULL)) {
        printf("no sshd: copying isn't tested\n");
        return false;
    }
    start();
    type(&alice, "ssh-keygen");
    sshc_place_t p;
    sshc_key_t k;
    bool said, there;
    CHECK(!sshc_place(&alice, &p, &said) && !sshc_key_load(&p, &k, &there) && there);
    rig_authorize(k.pub);
    char line[300];
    snprintf(line, sizeof(line), "ssh -p %u %s@127.0.0.1 true", rig_port, rig_user());
    type(&alice, line);
    answer(&alice, "yes");
    snprintf(alice.cwd, sizeof(alice.cwd), "/home/alice");
    holds = 0;
    return true;
}

// `scp <a> <b>` with "@" for the host in either and "%" for the server's directory.
static void scp(const char *args) {
    char line[900];
    size_t n = (size_t)snprintf(line, sizeof(line), "scp -P %u ", rig_port);
    for (const char *p = args; *p; p++)
        n += (size_t)(*p == '@' ? snprintf(line + n, sizeof(line) - n, "%s@127.0.0.1", rig_user())
                      : *p == '%' ? snprintf(line + n, sizeof(line) - n, "%s", rig_dir)
                                  : snprintf(line + n, sizeof(line) - n, "%c", *p));
    type(&alice, line);
    CHECK(!asked(&alice));
    CHECK_EQ(rig_open, 0);
    CHECK_EQ(holds, 0);
    CHECK_EQ(fs_mem_open_files(), 0);
}

static uint8_t big[300001], back[300001];

static bool same_there(const char *name, const void *data, size_t len) {
    char path[400];
    snprintf(path, sizeof(path), "%s/%s", rig_dir, name);
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(back, 1, sizeof(back), f) : 0;
    if (f)
        fclose(f);
    return f && n == len && !memcmp(back, data, len);
}
static bool same_here(const char *path, const void *data, size_t len) {
    size_t n = 0;
    return fs_mem_get(path, back, sizeof(back), &n) == FS_OK && n == len && !memcmp(back, data, len);
}
static void put_here(const char *path, const void *data, size_t len) {
    CHECK_EQ(fs_mem_put(path, data, len), FS_OK);
    fs_set_owner(&FS_ROOT, path, 1000, 1000);
}

TEST(files_are_copied_both_ways) {
    if (!with_sshd())
        return;
    for (size_t i = 0; i < sizeof(big); i++)
        big[i] = (uint8_t)(i * 13 + (i >> 8));
    put_here("/home/alice/big", big, sizeof(big));
    put_here("/home/alice/small", "hello", 5);
    scp("big small @:%");                       // two, into a directory
    CHECK(!failed);
    SAYS("sent /home/alice/big: 300001 bytes");
    CHECK(same_there("big", big, sizeof(big)) && same_there("small", "hello", 5));
    scp("small @:%/other");
    CHECK(!failed && same_there("other", "hello", 5));
    scp("big small @:%/other");                 // two into a file
    CHECK(failed && same_there("other", "hello", 5));
    SAYS("not a directory");

    scp("@:%/big copy");
    CHECK(!failed && same_here("/home/alice/copy", big, sizeof(big)));
    SAYS("saved /home/alice/copy: 300001 bytes");
    CHECK_EQ(mode("/home/alice/copy", 1000), 0644);
    scp("@:%/other copy");                      // one is there
    CHECK(failed && same_here("/home/alice/copy", big, sizeof(big)));
    SAYS("exists (-f replaces it)");
    scp("-f @:%/other copy");
    CHECK(!failed && same_here("/home/alice/copy", "hello", 5));
    install_keeps = true;                       // an old file that can't be replaced stays, and
    scp("-f @:%/big copy");                     // the download stays in its .part: said, and failed
    install_keeps = false;
    CHECK(failed && same_here("/home/alice/copy", "hello", 5));
    CHECK(same_here("/home/alice/copy.part", big, sizeof(big)));
    SAYS("scp: the download is in /home/alice/copy.part\n");
    SAYS("copy: not replaced\n");
    CHECK(!strstr(text, "saved"));
    CHECK_EQ(fs_remove(&FS_ROOT, "/home/alice/copy.part"), FS_OK);
    scp("@:%/none @:%/other /home/alice");      // the first fails, the second is copied
    CHECK(failed && same_here("/home/alice/other", "hello", 5));
    SAYS("no such file");
    scp("@:% dir");
    CHECK(failed);
    SAYS("is a directory");
    scp("none @:%");
    CHECK(failed);
}

TEST(a_download_that_fails_leaves_nothing) {
    if (!with_sshd())
        return;
    put_here("/home/alice/big", big, sizeof(big));
    scp("big @:%");
    fs_mem_fail(FS_MEM_WRITE, 20, FS_IO);
    scp("@:%/big new");
    CHECK(failed && !file("/home/alice/new")[0] && !file("/home/alice/new.part")[0]);
    fs_mem_set_capacity(400000);                // full
    scp("@:%/big new");
    CHECK(failed && !file("/home/alice/new.part")[0]);
    SAYS(fs_strerror(FS_NOSPC));
    fs_mem_set_capacity(1000000);
    put_here("/home/alice/new.part", "mine", 4);        // someone's: not written over
    scp("@:%/big new");
    CHECK(failed && same_here("/home/alice/new.part", "mine", 4));
    scp("@:%/big /home/bob/x");                 // not theirs to write
    CHECK(failed);
}

static char cut_path[400];
static bool cut_seen;
static const char *cut_part = "/home/alice/new.part";
static void cut_it(void) {
    size_t n = 0;
    uint8_t some[1];
    bool begun = fs_mem_get(cut_part, some, 1, &n) == FS_OK;
    if (begun && !cut_seen)
        rig_skip_us += 600000;                  // the progress line is due at once
    if (strstr(text, "of 293 KB"))
        cut_seen = true;
    if (cut_path[0] && cut_seen && begun && n) {
        CHECK_EQ(truncate(cut_path, 100000), 0);
        cut_path[0] = '\0';
    }
}

static bool ended_it;
static void end_it(void) {                      // root, in the middle of the download
    size_t n = 0;
    uint8_t some[1];
    if (ended_it || fs_mem_get("/home/alice/new.part", some, 1, &n) != FS_OK || !n)
        return;
    other(&root, "-O", "exit");
    CHECK(!failed && rig_open == 1);
    SAYS("ssh: ended alice's scp\n");
    sshc_run_poll();
    CHECK_EQ(rig_open, 0);
    ended_it = true;
}

// The directory of a download's temporary gets another directory in its place, with a file of
// that name: the file stays, and nothing is installed.
static const char *moving_part;
static bool dirs_moved;
static void move_dirs(void) {
    size_t n = 0;
    uint8_t some[1];
    if (dirs_moved || fs_mem_get(moving_part, some, 1, &n) != FS_OK)
        return;
    dirs_moved = true;
    CHECK_EQ(fs_rename(&FS_ROOT, "/home/alice/in", "/home/alice/old", 0), FS_OK);
    CHECK_EQ(fs_rename(&FS_ROOT, "/home/alice/stash", "/home/alice/in", 0), FS_OK);
}

static void dirs_to_move(void) {
    CHECK_EQ(fs_mkdir(&cred_alice, "/home/alice/in"), FS_OK);
    CHECK_EQ(fs_mkdir(&cred_alice, "/home/alice/stash"), FS_OK);
    put_here("/home/alice/stash/big.part", "theirs", 6);
    moving_part = "/home/alice/in/big.part";
    dirs_moved = false;
}

TEST(a_download_leaves_another_file_in_the_temporarys_place) {
    if (!with_sshd())
        return;
    put_here("/home/alice/big", big, sizeof(big));
    scp("big @:%");
    for (int sftp = 0; sftp < 2; sftp++) {
        dirs_to_move();
        if (sftp) {
            char line[500];
            snprintf(line, sizeof(line), "sftp -P %u %s@127.0.0.1:%s", rig_port, rig_user(),
                     rig_dir);
            type(&alice, line);
            each_step = move_dirs;
            answer(&alice, "get big /home/alice/in/big");
        } else {
            each_step = move_dirs;
            scp("@:%/big /home/alice/in/big");
        }
        each_step = NULL;
        CHECK(dirs_moved);
        CHECK(same_here("/home/alice/in/big.part", "theirs", 6));
        CHECK(!file("/home/alice/in/big")[0]);
        SAYS("/home/alice/in/big.part is left: another file is in");
        if (sftp)
            answer(&alice, "quit");
        CHECK_EQ(fs_remove(&FS_ROOT, "/home/alice/in/big.part"), FS_OK);
        CHECK_EQ(fs_remove(&FS_ROOT, "/home/alice/in"), FS_OK);
        fs_remove(&FS_ROOT, "/home/alice/old/big.part");      // the one the download made
        CHECK_EQ(fs_remove(&FS_ROOT, "/home/alice/old"), FS_OK);
    }
}

TEST(a_download_ended_by_root_leaves_nothing) {
    if (!with_sshd())
        return;
    put_here("/home/alice/big", big, sizeof(big));
    scp("big @:%");
    ended_it = false;
    each_step = end_it;
    scp("@:%/big new");
    each_step = NULL;
    CHECK(ended_it && failed && !job);
    SAYS("scp: closed: root ended this connection\n");
    CHECK(strstr(record, ": closed: ended by root (console)\n") != NULL);
    CHECK(!file("/home/alice/new")[0] && !file("/home/alice/new.part")[0]);
    CHECK_EQ(holds, 0);
    scp("@:%/big new");                         // and the next one works
    CHECK(!failed && same_here("/home/alice/new", big, sizeof(big)));
}

TEST(a_download_cut_short_is_said) {
    if (!with_sshd())
        return;
    put_here("/home/alice/big", big, sizeof(big));
    scp("big @:%");
    cut_seen = false;
    snprintf(cut_path, sizeof(cut_path), "%s/big", rig_dir);
    each_step = cut_it;
    scp("@:%/big new");
    each_step = NULL;
    CHECK(cut_seen && !cut_path[0]);            // the total was shown
    // At least what is left of it; the server may have read further before the cut.
    size_t got = 0;
    CHECK_EQ(fs_mem_get("/home/alice/new", back, sizeof(back), &got), FS_OK);
    CHECK(failed && got >= 100000 && got < sizeof(big) && !memcmp(back, big, got));
    SAYS("that isn't all of it: the server said 300001 bytes");
    // With -f, but a file is there: the good one stays, and nothing else.
    put_here("/home/alice/kept", "the good one", 12);
    put_here("/home/alice/big", big, sizeof(big));
    scp("big @:%");
    cut_seen = false;
    snprintf(cut_path, sizeof(cut_path), "%s/big", rig_dir);
    each_step = cut_it;
    cut_part = "/home/alice/kept.part";
    scp("-f @:%/big kept");
    each_step = NULL;
    cut_part = "/home/alice/new.part";
    CHECK(cut_seen && !cut_path[0]);
    CHECK(failed && same_here("/home/alice/kept", "the good one", 12));
    CHECK(!file("/home/alice/kept.part")[0]);
    SAYS("kept: left as it was: only ");
    SAYS(" of 300001 bytes came, and they are deleted");
    CHECK(!strstr(text, "saved"));
    if (!access("/proc/version", R_OK)) {       // a size of 0 says nothing
        scp("@:/proc/version version");
        CHECK(!failed && file("/home/alice/version")[0] && !strstr(text, "all of it"));
    }
}

static void then_silence(void) {
    if (strstr(text, "eeeee") && error_most)
        rig_skip_us += 1000000;
}

TEST(a_servers_complaints_wait_for_nothing) {
    start();
    SERVER();
    rig_server_errors = 3000;
    type(&alice, "scp nas.example.org:x y");
    answer(&alice, "yes");
    space = 100;                                // room for 50 of them, as "\r\n"
    error_most = 0;
    each_step = then_silence;
    answer(&alice, "sesame");
    each_step = NULL;
    space = 4096;
    CHECK_EQ(rig_server_errors, 0);
    CHECK(strstr(text, "eeeee") && error_most < 200);
    CHECK(failed);
    SAYS("nothing has come for 60 s");
}

TEST(what_scp_doesnt_do_is_said) {
    start();
    static const char *const bad[] = {
        "scp", "scp a", "scp a b", "scp h:a i:b", "scp h:a i:b c", "scp -r h:a b", "scp h:a b h:c",
        "scp -P 0 h:a b", "scp a@:b c", "sftp", "sftp a b", "sftp -x h",
    };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        type(&alice, bad[i]);
        CHECK(failed && strstr(text, "usage: "));
        if (!failed)
            fprintf(stderr, "    %s\n", bad[i]);
    }
    piped = true;
    type(&alice, "sftp h");
    CHECK(failed);
    SAYS("use scp");
    piped = false;
}

// More than one file needs a directory: refused before the other machine is even called.
TEST(scp_of_several_files_needs_a_directory) {
    start();
    put_here("/home/alice/kept", "old", 3);
    snprintf(alice.cwd, sizeof(alice.cwd), "/home/alice");
    static const char *const bad[] = {
        "scp h:a h:b kept", "scp -f h:a h:b kept", "scp h:a h:b nothing", "scp h:a h:b h:c kept",
        "scp h:a h:b kept/",
    };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        type(&alice, bad[i]);
        CHECK(failed && !asked(&alice));
        SAYS("not a directory");
        CHECK(same_here("/home/alice/kept", "old", 3));
        CHECK_EQ(rig_open, 0);
    }
    have_card = false;
    type(&alice, "scp h:a h:b kept");
    CHECK(failed && !asked(&alice));
    have_card = true;
}

TEST(sftp_has_a_prompt) {
    if (!with_sshd())
        return;
    char line[500];
    snprintf(line, sizeof(line), "sftp -P %u %s@127.0.0.1:%s", rig_port, rig_user(), rig_dir);
    type(&alice, line);
    CHECK(asked(&alice));
    SAYS("sftp> ");
    answer(&alice, "pwd");
    snprintf(line, sizeof(line), "%s\n", rig_dir);
    CHECK(!strcmp(out, line));
    put_here("/home/alice/a b", "two words", 9);
    answer(&alice, "put 'a b'");
    CHECK(same_there("a b", "two words", 9));
    answer(&alice, "mkdir sub");
    answer(&alice, "rename 'a b' sub/c");
    CHECK(same_there("sub/c", "two words", 9));
    answer(&alice, "ls");
    CHECK(strstr(out, "sub/\n") && !strstr(out, ".\n"));
    for (int i = 0; i < 2050; i++) {            // hidden ones count
        snprintf(line, sizeof(line), "%s/sub/.%d", rig_dir, i);
        fclose(fopen(line, "w"));
    }
    answer(&alice, "ls sub");
    SAYS("more than 2000 entries");
    for (int i = 0; i < 2050; i++) {
        snprintf(line, sizeof(line), "%s/sub/.%d", rig_dir, i);
        unlink(line);
    }
    answer(&alice, "ls none");
    answer(&alice, "mkdir gone");
    answer(&alice, "cd gone");
    snprintf(line, sizeof(line), "%s/gone", rig_dir);
    CHECK_EQ(rmdir(line), 0);
    answer(&alice, "rm other");
    answer(&alice, "ls");
    SAYS("/gone: no such file");
    snprintf(line, sizeof(line), "cd %s", rig_dir);
    answer(&alice, line);
    answer(&alice, "ls -l sub");
    CHECK(strstr(out, "-rw") && strstr(out, " c\n"));
    answer(&alice, "cd sub");
    answer(&alice, "cd c");
    SAYS("not a directory");
    answer(&alice, "get c");
    CHECK(same_here("/home/alice/c", "two words", 9));
    answer(&alice, "get c");
    SAYS("exists");
    answer(&alice, "get -f c");
    SAYS("saved");
    answer(&alice, "lcd /home");
    answer(&alice, "lpwd");
    CHECK(!strcmp(out, "/home\n"));
    answer(&alice, "rm c");
    answer(&alice, "rm c");
    SAYS("no such file");
    answer(&alice, "cd ..");
    answer(&alice, "rmdir sub");
    static const char *const wrong[] = {"what", "ls a b", "get", "get -x y", "put", "cd", "rm 'a",
                                        "lcd /none", "rename a"};
    for (unsigned i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
        answer(&alice, wrong[i]);
        SAYS("sftp: ");
        CHECK(asked(&alice));
    }
    answer(&alice, "");
    answer(&alice, "help");
    CHECK(strstr(out, "rename <old> <new>"));
    answer(&alice, "bye");
    CHECK(!asked(&alice) && !failed);
    CHECK_EQ(rig_open, 0);
    CHECK_EQ(holds, 0);
    // The end of input, and Ctrl-C.
    snprintf(line, sizeof(line), "sftp -P %u %s@127.0.0.1", rig_port, rig_user());
    type(&alice, line);
    shell_answer_fn f = alice.ask.fn;
    alice.ask.fn = NULL;
    f(&alice, SHELL_EOF, alice.ask.arg);
    CHECK(!job);
    CHECK_EQ(rig_open, 0);
    type(&alice, line);
    answer(&alice, NULL);
    CHECK_EQ(rig_open, 0);
    // Nobody types at the prompt.
    type(&alice, line);
    minutes(SSHC_IDLE_MIN - 1);
    answer(&alice, "pwd");                      // the next prompt has its own time
    minutes(SSHC_IDLE_MIN - 1);
    CHECK(asked(&alice));
    minutes(2);
    CHECK(!asked(&alice) && failed);
    SAYS("sftp: closed: nothing typed here for 30 minutes");
    CHECK_EQ(rig_open, 0);
    rig_sshd_stop();
}

// --- a session ---------------------------------------------------------------------------------------

static void session(shell_t *sh) {
    static char line[300];
    snprintf(line, sizeof(line), "ssh -p %u %s@127.0.0.1", rig_port, rig_user());
    static char ssh[] = "ssh", port[] = "-p";
    char *argv[] = {ssh, port, line + 7, strrchr(line, ' ') + 1, NULL};
    line[6] = *strrchr(line, ' ') = '\0';
    screen_len = text_len = 0;
    screen[0] = text[0] = '\0';
    failed = false;
    job_key = NULL;
    typing = NULL;
    sshc_commands[0].runv(sh, 4, argv);
}

TEST(a_session_has_a_terminal) {
    if (!rig_sshd_start("ForceCommand PS1='$ ' exec /bin/sh -i\nClientAliveInterval 1\n")) {
        printf("no sshd: a session isn't tested\n");
        return;
    }
    start();
    type(&alice, "ssh-keygen");
    sshc_place_t p;
    sshc_key_t k;
    bool said, there;
    CHECK(!sshc_place(&alice, &p, &said) && !sshc_key_load(&p, &k, &there) && there);
    rig_authorize(k.pub);
    term_cols = 101;
    term_rows = 33;
    session(&alice);
    pump(&alice);
    answer_only(&alice, "yes");
    until(&alice, "$ ");
    typing = "stty size; echo $TERM\r";
    until(&alice, "33 101");
    until(&alice, "xterm-256color");
    term_cols = 77;
    job_key(&alice, KEY_RESIZED, job_arg);
    typing = "stty size\r";
    until(&alice, "33 77");
    typing = "printf '\\033]0;title\\007\\033[31mred\\033[6n\\n'; echo do''ne\r";
    until(&alice, "done");
    CHECK(strstr(screen, "\x1b[31mred\r\n") && !strstr(screen, "\x1b]"));
    typing = "printf '\\033[?1049hfull\\n'\r";
    until(&alice, "\x1b[?1049hfull");
    clear_screen();                                     // `attach` from another terminal
    job_key(&alice, KEY_ATTACHED, job_arg);
    until(&alice, "\x1b[?1049h");
    typing = "sh -c \"echo g''o; exec cat\"\r";
    until(&alice, "go\r\n");
    clear_screen();
    typing = "\x03";                                     // to the other machine
    until(&alice, "$ ");
    typing = "seq 1 3000; echo al''l\r";
    clear_screen();
    uint64_t t = time_us_64();
    while (job && !strstr(screen, "all\r\n") && time_us_64() - t < 10000000) {
        if (screen_len > 10000) {                       // the end is what counts
            memmove(screen, screen + screen_len - 100, 101);
            screen_len = 100;
        }
        CHECK(job(&alice, job_arg, false));
    }
    CHECK(strstr(screen, "3000\r\nall\r\n") != NULL);
    t = time_us_64();
    while (time_us_64() - t < 1300000 && job) {         // the server asks if it is still there
        CHECK(job(&alice, job_arg, false));
        usleep(1000);
    }
    clear_screen();
    typing = "exit 3\r";
    pump(&alice);
    CHECK(!failed && strstr(screen, "\x1b[?25h"));
    SAYS("ended");
    CHECK_EQ(rig_open, 0);

    // Left with "~.", and stopped from outside.
    session(&alice);
    until(&alice, "$ ");
    typing = "~?~.";
    pump(&alice);
    CHECK(strstr(screen, "leave this session") && !failed);
    CHECK_EQ(rig_open, 0);
    session(&alice);
    until(&alice, "$ ");
    CHECK(!job(&alice, job_arg, true));
    job = NULL;
    CHECK(failed);
    CHECK_EQ(rig_open, 0);

    // In a shell that is detached.
    static const shell_io_t detached_io = {.name = "ssh (detached)", .detached = true};
    session(&alice);
    until(&alice, "$ ");
    alice.io = &detached_io;
    space = 0;
    record[0] = '\0';
    for (int i = 0; i < 5; i++)
        CHECK(job(&alice, job_arg, false));
    rig_skip_us += SSHC_IDLE_US;
    CHECK(!job(&alice, job_arg, false));
    job = NULL;
    alice.io = &ssh_io;
    space = 4096;
    CHECK(failed);
    SAYS("ssh: closed: this shell was detached, and nothing came or went for 30 minutes");
    CHECK(strstr(record, "@[127.0.0.1]:") && strstr(record, ": closed: detached, and idle for 30 minutes\n"));
    CHECK_EQ(rig_open, 0);

    // Ended by root: the terminal is put back, and what was typed for the other machine is dropped.
    session(&alice);
    until(&alice, "$ ");
    other(&root, "-O", "exit");
    sshc_run_poll();
    CHECK_EQ(rig_open, 0);
    clear_screen();
    typing = "rm -r x\r";
    CHECK(!job(&alice, job_arg, false));
    job = NULL;
    CHECK(failed && (!typing || !*typing));
    CHECK(strstr(screen, "\x1b[?25h") != NULL);
    SAYS("ssh: closed: root ended this connection\n");
    CHECK_EQ(rig_open, 0);

    // The console: its terminal is asked for the size, and is put back when it is stopped.
    snprintf(root.login_user, sizeof(root.login_user), "%s", rig_user());
    type(&root, "ssh-keygen");
    CHECK(!sshc_place(&root, &p, &said) && !sshc_key_load(&p, &k, &there) && there);
    rig_authorize(k.pub);
    session(&root);
    pump(&root);
    answer_only(&root, "yes");
    until(&root, "\x1b[6n");
    typing = "\x1b[50;132Rstty size; echo $TERM\r";
    until(&root, "50 132");
    until(&root, "vt100");
    CHECK(!job(&root, job_arg, true));
    job = NULL;
    CHECK(strstr(screen, "\x1b[?25h") != NULL);
    snprintf(root.login_user, sizeof(root.login_user), "root");
    CHECK_EQ(rig_open, 0);
    rig_sshd_stop();
}

TEST(a_session_without_a_terminal_there) {
    if (!rig_sshd_start("PermitTTY no\nForceCommand echo no terminal\n"))
        return;
    start();
    type(&alice, "ssh-keygen");
    sshc_place_t p;
    sshc_key_t k;
    bool said, there;
    CHECK(!sshc_place(&alice, &p, &said) && !sshc_key_load(&p, &k, &there) && there);
    rig_authorize(k.pub);
    session(&alice);
    pump(&alice);
    answer(&alice, "yes");
    CHECK_EQ(rig_open, 0);
    CHECK(failed);
    SAYS("refused to open a session");
    // Nor here: not in a pipeline, nor for cron.
    piped = true;
    session(&alice);
    CHECK(!job && failed);
    SAYS("give a command");
    piped = false;
    rig_sshd_stop();
}

TEST_MAIN(
    rig_heap_free = 400 * 1024;
    RUN(the_first_connection_asks_and_the_next_doesnt);
    RUN(a_changed_key_is_refused_whatever_is_typed);
    RUN(a_file_that_cant_be_trusted_refuses);
    RUN(a_file_too_large_refuses);
    RUN(a_key_that_cant_be_kept_isnt_trusted);
    RUN(nobody_to_ask_is_a_refusal);
    RUN(without_a_card_only_root_on_the_console_goes_on);
    RUN(one_connection_at_a_time);
    RUN(its_user_and_root_can_end_it);
    RUN(a_question_nobody_answers_ends_it);
    RUN(what_is_typed_wrong_is_said);
    RUN(a_key_is_made_once_and_only_shown_in_public);
    RUN(no_key_is_made_while_a_self_check_fails);
    RUN(a_key_logs_in_and_one_that_doesnt_open_is_said);
    RUN(what_scp_doesnt_do_is_said);
    RUN(a_command_runs_on_a_real_server);
    RUN(files_are_copied_both_ways);
    RUN(a_download_that_fails_leaves_nothing);
    RUN(a_download_ended_by_root_leaves_nothing);
    RUN(a_download_leaves_another_file_in_the_temporarys_place);
    RUN(a_download_cut_short_is_said);
    RUN(a_servers_complaints_wait_for_nothing);
    RUN(scp_of_several_files_needs_a_directory);
    RUN(sftp_has_a_prompt);
    RUN(a_session_has_a_terminal);
    RUN(a_session_without_a_terminal_there);
    rig_server_stop();
)
