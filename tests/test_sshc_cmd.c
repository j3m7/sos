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

#include "core/keyprov.h"
#include "core/loopwake.h"
#include "core/random.h"
#include "core/settings.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "fs/fs_mem.h"
#include "pico/stdlib.h"
#include "mail/mailkey.h"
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
void shell_ewrite(shell_t *sh, const char *buf, size_t len) {
    (void)sh;
    if (len > sizeof(text) - text_len - 1)
        len = sizeof(text) - text_len - 1;
    memcpy(text + text_len, buf, len);
    text[text_len += len] = '\0';
}
void shell_ahead_drop(shell_t *sh) { memset(&sh->ahead, 0, sizeof(sh->ahead)); }
void shell_who(const shell_t *sh, char *o, size_t cap) { snprintf(o, cap, "%s/1", sh->user); }
void shell_job_failed(shell_t *sh) { (void)sh; failed = true; }
void shell_ask(shell_t *sh, const char *prompt, bool secret, shell_answer_fn answer, void *arg) {
    wiped = !sh->ahead.len && !sh->ahead.lost;
    shell_eprintf(sh, "%s", prompt);
    sh->ask.fn = answer;
    sh->ask.arg = arg;
    sh->ask.secret = secret;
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
bool shell_output_piped(const shell_t *sh) { (void)sh; return piped; }
int shell_write_space(shell_t *sh) { (void)sh; return space; }
void shell_job_ready(shell_t *sh) { (void)sh; }
void shell_job_wait_event(shell_t *sh, uint32_t classes, uint64_t until) {
    (void)sh;
    CHECK_EQ(classes, WAKE_NET);
    CHECK(until > time_us_64() - 1000000);
}
void shell_job_wait_room(shell_t *sh, uint64_t until) { (void)sh; (void)until; }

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
void log_msg(int pri, const char *fmt, ...) { (void)pri; (void)fmt; }

static const fs_cred_t cred_alice = {.uid = 1000, .gid = 1000}, cred_bob = {.uid = 1001, .gid = 1001};
const fs_cred_t *files_cred(const shell_t *sh) {
    return sh->uid == 0 ? &FS_ROOT : sh->uid == 1000 ? &cred_alice : &cred_bob;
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

static const shell_io_t ssh_io = {.name = "ssh0"}, console_io = {.name = "console", .console = true},
                        cron_io = {.name = "cron", .unattended = true};
static shell_t alice = {.io = &ssh_io, .uid = 1000, .user = "alice"};
static shell_t bob = {.io = &ssh_io, .uid = 1001, .user = "bob"};
static shell_t root = {.io = &console_io, .uid = 0, .user = "root"};
static shell_t cron = {.io = &cron_io, .uid = 1000, .user = "alice"};

// --- running it --------------------------------------------------------------------------------------

static void pump(shell_t *sh) {
    uint64_t end = time_us_64() + 30000000;
    while (job && time_us_64() < end) {
        shell_job_fn f = job;
        job = NULL;                         // the step may start another
        if (f(sh, job_arg, false))
            job = f;
        rig_server_step();
        if (job && !rig_port && strstr(record, "logged in")) {     // wolfSSH's server runs nothing
            CHECK(!job(sh, job_arg, true));
            job = NULL;
        }
        usleep(50);
    }
    CHECK(!job);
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
    const shell_cmd_t *c = sshc_commands;
    while (strcmp(c->name, argv[0]))
        c++;
    c->runv(sh, argc, argv);
    pump(sh);
}

static bool asked(shell_t *sh) {
    return sh->ask.fn != NULL;
}

static void answer(shell_t *sh, const char *a) {
    static char buf[200];
    shell_answer_fn f = sh->ask.fn;
    CHECK(f != NULL);
    if (!f)
        return;
    sh->ask.fn = NULL;
    text_len = 0;
    text[0] = '\0';
    if (a)
        snprintf(buf, sizeof(buf), "%s", a);
    f(sh, a ? buf : NULL, sh->ask.arg);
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
    SAYS("Wrong password.");
    answer(&alice, "sesame");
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

TEST(what_is_typed_wrong_is_said) {
    start();
    static const char *const bad[] = {
        "ssh -p 0 nas true", "ssh -p", "ssh -x nas true", "ssh nas", "ssh -l a\x01 nas true",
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
    type(&alice, "ssh");
    CHECK_EQ(statuses, 1);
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

TEST_MAIN(
    rig_heap_free = 400 * 1024;
    RUN(the_first_connection_asks_and_the_next_doesnt);
    RUN(a_changed_key_is_refused_whatever_is_typed);
    RUN(a_file_that_cant_be_trusted_refuses);
    RUN(a_key_that_cant_be_kept_isnt_trusted);
    RUN(nobody_to_ask_is_a_refusal);
    RUN(without_a_card_only_root_on_the_console_goes_on);
    RUN(one_connection_at_a_time);
    RUN(what_is_typed_wrong_is_said);
    RUN(a_key_is_made_once_and_only_shown_in_public);
    RUN(a_key_logs_in_and_one_that_doesnt_open_is_said);
    RUN(a_command_runs_on_a_real_server);
    rig_server_stop();
)
