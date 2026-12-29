// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `irc setup`, `show` and `forget` (src/irc/irc_setup.c) over the settings file (irc_store.c)
// and its sealed password (irc_secret.c, mail/mailkey.c): the questions, whose file it is, that
// the password isn't in it, and what makes it stop opening. The file layer is the real one over
// its backend in memory; the seal and the keys are real, from a made-up root secret.

#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "core/config.h"
#include "core/heaptag.h"
#include "core/keyprov.h"
#include "core/log.h"
#include "core/random.h"
#include "core/settings.h"
#include "files/files.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "irc/irc_secret.h"
#include "irc/irc_setup.h"
#include "irc/irc_store.h"
#include "mail/mailkey.h"

#include "test.h"

#define PW "secret pw"

// --- the board -----------------------------------------------------------------------------------------

static char out[4096];
static bool cmd_failed;

static void say(const char *fmt, va_list ap) {
    size_t n = strlen(out);
    CHECK(vsnprintf(out + n, sizeof(out) - n, fmt, ap) < 256);
}
void shell_printf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    say(fmt, ap);
    va_end(ap);
}
void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    say(fmt, ap);
    va_end(ap);
}
void shell_job_failed(shell_t *sh) { (void)sh; cmd_failed = true; }
void shell_ask(shell_t *sh, const char *prompt, bool secret, shell_answer_fn answer, void *arg) {
    strcat(out, prompt);
    sh->ask.fn = answer;
    sh->ask.arg = arg;
    sh->ask.secret = secret;
}
void log_msg(int priority, const char *fmt, ...) { (void)priority; (void)fmt; }

static sos_config_t conf;
static uint8_t owner_secret[CONFIG_OWNER_SECRET_LEN];
static bool have_owner = true;
const sos_config_t *settings(void) { return &conf; }
bool settings_has_owner_secret(void) { return have_owner; }
const uint8_t *settings_owner_secret(void) { return owner_secret; }
bool random_bytes(void *ctx, uint8_t *o, size_t len) {
    static uint8_t n;
    (void)ctx;
    memset(o, ++n, len);
    return true;
}
static bool root_secret(void *ctx, uint8_t o[KEYPROV_ROOT_LEN]) {
    (void)ctx;
    memset(o, 7, KEYPROV_ROOT_LEN);
    return true;
}

static shell_t alice = {.login_uid = 1000, .login_user = "alice"};
static shell_t bob = {.login_uid = 1001, .login_user = "bob"};
static shell_t root = {.login_uid = 0, .login_user = "root"};
static const fs_cred_t alice_cred = {.uid = 1000, .gid = 1000};
static const fs_cred_t bob_cred = {.uid = 1001, .gid = 1001};

const fs_cred_t *files_cred(const shell_t *sh) {
    return sh->login_uid == 1000 ? &alice_cred : sh->login_uid == 1001 ? &bob_cred : &FS_ROOT;
}
static bool no_home;
void files_home_dir(uint16_t uid, const char *name, char *o, size_t cap) {
    if (!uid || no_home)
        snprintf(o, cap, "/");
    else
        snprintf(o, cap, "/home/%s", name);
}

static void reset(void) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/home"), FS_OK);
    CHECK_EQ(fs_mkdir_flags(&FS_SYSTEM, "/home/alice", FS_O_PRIVATE), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/home/alice", 1000, 1000), FS_OK);
    CHECK_EQ(fs_mkdir_flags(&FS_SYSTEM, "/home/bob", FS_O_PRIVATE), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/home/bob", 1001, 1001), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var"), FS_OK);
    CHECK_EQ(fs_mkdir_flags(&FS_SYSTEM, "/var/conf", FS_O_PRIVATE), FS_OK);
    memset(owner_secret, 3, sizeof(owner_secret));
    have_owner = true;
    no_home = false;
    alice.ask.fn = NULL;
}

// Answer the open question; NULL is Ctrl-C. What was printed for it.
static const char *answer(shell_t *sh, const char *text) {
    static char b[300];
    shell_answer_fn fn = sh->ask.fn;
    CHECK(fn != NULL);
    if (!fn)
        return "";
    bool secret = sh->ask.secret;
    sh->ask.fn = NULL;
    out[0] = '\0';
    if (!text) {
        fn(sh, NULL, sh->ask.arg);
        return out;
    }
    snprintf(b, sizeof(b), "%s", text);
    fn(sh, b, sh->ask.arg);
    if (secret)
        CHECK_EQ(b[0], 0);
    return out;
}
static void setup(shell_t *sh) {
    out[0] = '\0';
    cmd_failed = false;
    irc_setup(sh);
}
static const char *show(shell_t *sh) {
    out[0] = '\0';
    cmd_failed = false;
    irc_show(sh);
    return out;
}
static void set_up_alice(void) {
    setup(&alice);
    answer(&alice, "irc.example.org");
    answer(&alice, "yes");
    answer(&alice, "boardy");
    answer(&alice, "alice");
    CHECK(alice.ask.secret);
    CHECK(!strcmp(answer(&alice, PW), "Saved. 'irc' connects to irc.example.org as boardy.\n"));
    CHECK_EQ(heap_tag_used(HEAP_IRC), 0);
}
static const char *file(const char *path) {
    static char text[1024];
    size_t n = 0;
    if (fs_mem_get(path, text, sizeof(text) - 1, &n) != FS_OK)
        return "";
    text[n] = '\0';
    return text;
}

TEST(set_up_and_used) {
    reset();
    show(&alice);
    CHECK(cmd_failed && strstr(out, "not set up"));
    set_up_alice();
    CHECK(!strcmp(show(&alice), "server:   irc.example.org:6697\nnickname: boardy\n"
                                "account:  alice, password saved\n"));
    irc_conf_t c;
    bool found;
    char pw[IRC_PASS_MAX + 1];
    CHECK(!irc_store_load(&alice, &c, &found) && found);
    CHECK(irc_store_open(&c, pw));
    CHECK(!strcmp(pw, PW));
    // Private, and the password isn't in it.
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_ROOT, "/home/alice/irc.conf", &st), FS_OK);
    CHECK_EQ(st.mode & 0777, 0600);
    CHECK_EQ(st.uid, 1000);
    const char *text = file("/home/alice/irc.conf");
    CHECK(!strncmp(text, "v=1\nhost=irc.example.org\n", 25));
    CHECK(!strstr(text, "secret pw") && !strstr(text, "736563726574207077"));
    // Each user their own; root's are in /var/conf.
    show(&bob);
    CHECK(strstr(out, "not set up") != NULL);
    setup(&root);
    answer(&root, "b:7000");
    answer(&root, "yes");
    answer(&root, "rooty");
    answer(&root, "");
    CHECK(!strcmp(show(&root), "server:   b:7000\nnickname: rooty\naccount:  none\n"));
    CHECK(file("/var/conf/irc.conf")[0] != '\0');
    out[0] = '\0';
    irc_forget(&alice);
    CHECK(strstr(out, "removed") != NULL);
    irc_forget(&alice);
    CHECK(strstr(out, "there were no settings") != NULL);
    show(&alice);
    CHECK(cmd_failed);
}

TEST(set_up_again) {
    reset();
    set_up_alice();
    setup(&alice);
    CHECK(!strcmp(out, "Server (name, or name:port) [irc.example.org]: "));
    CHECK(strstr(answer(&alice, "a b"), "letters, digits"));
    CHECK(strstr(answer(&alice, ""), "(yes or no) [yes]: "));
    CHECK(strstr(answer(&alice, "perhaps"), "(yes or no)"));
    CHECK(strstr(answer(&alice, "yes"), "Nickname [boardy]: "));
    CHECK(strstr(answer(&alice, "1x"), "a nickname is"));
    CHECK(strstr(answer(&alice, ""), "Account to log in to ('-': none) [alice]: "));
    CHECK(strstr(answer(&alice, "a b"), "plain ASCII"));
    CHECK(strstr(answer(&alice, NULL), "cancelled, nothing changed"));
    CHECK_EQ(heap_tag_used(HEAP_IRC), 0);
    CHECK(strstr(show(&alice), "password saved") != NULL);
    // No password now: asked for each time. Enter drops the one there was, as the question says.
    setup(&alice);
    answer(&alice, "");
    answer(&alice, "");
    answer(&alice, "");
    CHECK(!strcmp(answer(&alice, ""), "Password for alice on irc.example.org:6697 "
                                      "(empty: drops the saved one): "));
    answer(&alice, "");
    CHECK(strstr(show(&alice), "account:  alice, password asked for each time") != NULL);
    setup(&alice);
    setup(&bob);                                    // two at a time, each their own answers
    answer(&bob, "b.example");
    answer(&alice, "");
    answer(&alice, "");
    answer(&bob, "");
    answer(&alice, "");
    CHECK(!strcmp(answer(&alice, ""), "Password for alice on irc.example.org:6697 "
                                      "(empty: asked for each time): "));
    answer(&alice, NULL);
    CHECK(strstr(answer(&bob, "bobby"), "Account to log in to"));
    CHECK(strstr(answer(&bob, ""), "connects to b.example as bobby"));
    CHECK_EQ(heap_tag_used(HEAP_IRC), 0);
    // Without TLS there is no account.
    setup(&alice);
    answer(&alice, "10.0.0.5");
    CHECK(strstr(answer(&alice, "no"), "can read along"));
    answer(&alice, "");
    CHECK(!strcmp(show(&alice), "server:   10.0.0.5:6667 (no TLS)\nnickname: boardy\n"
                                "account:  none\n"));
    // Back to TLS, and to its usual port with it.
    setup(&alice);
    CHECK(strstr(out, "[10.0.0.5]: ") != NULL);
    answer(&alice, "");
    answer(&alice, "yes");
    answer(&alice, "");
    answer(&alice, "");
    CHECK(strstr(show(&alice), "10.0.0.5:6697\n") != NULL);
    // An account taken away.
    set_up_alice();
    setup(&alice);
    answer(&alice, "");
    answer(&alice, "");
    answer(&alice, "");
    answer(&alice, "-");
    CHECK(strstr(show(&alice), "account:  none") != NULL);
    // Too long a password: nothing changes.
    setup(&alice);
    answer(&alice, "");
    answer(&alice, "");
    answer(&alice, "");
    answer(&alice, "alice");
    char big[IRC_PASS_MAX + 2];
    memset(big, 'x', sizeof(big));
    big[IRC_PASS_MAX + 1] = '\0';
    CHECK(strstr(answer(&alice, big), "nothing saved"));
    CHECK(strstr(show(&alice), "account:  none") != NULL);
}

TEST(what_ends_a_saved_password) {
    char pw[IRC_PASS_MAX + 1];
    irc_conf_t c, d;
    bool found;
    reset();
    set_up_alice();
    CHECK(!irc_store_load(&alice, &c, &found));
    CHECK(irc_store_open(&c, pw));
    // Settings it wasn't sealed for.
    d = c;
    strcpy(d.host, "evil.example.org");
    CHECK(!irc_store_open(&d, pw));
    CHECK_EQ(pw[0], 0);
    d = c;
    d.port++;
    CHECK(!irc_store_open(&d, pw));
    d = c;
    d.plain = true;
    CHECK(!irc_store_open(&d, pw));
    d = c;
    strcpy(d.user, "bob");
    CHECK(!irc_store_open(&d, pw));
    d = c;
    d.owner = 1001;
    CHECK(!irc_store_open(&d, pw));
    d = c;
    d.sealed[20] ^= 1;
    CHECK(!irc_store_open(&d, pw));
    d = c;
    strcpy(d.nick, "other");                        // the nickname can change alone
    CHECK(irc_store_open(&d, pw));
    // Another owner secret, or none.
    owner_secret[0] ^= 1;
    CHECK(!irc_store_open(&c, pw));
    owner_secret[0] ^= 1;
    CHECK(irc_store_open(&c, pw));
    have_owner = false;
    CHECK(!irc_store_open(&c, pw));
    setup(&alice);
    answer(&alice, "");
    answer(&alice, "");
    answer(&alice, "");
    CHECK(strstr(answer(&alice, ""), "The password can't be kept, so 'irc' asks for it"));
    CHECK(!alice.ask.fn);
    CHECK(strstr(show(&alice), "asked for each time") != NULL);
    have_owner = true;
}

// Each use's key is its own, and none is the one mail seals its accounts' passwords with.
TEST(no_two_uses_share_a_key) {
    reset();
    uint8_t base[KEYPROV_KEY_LEN], key[MAILKEY_USES + 1][MAIL_KEY_LEN];
    CHECK(keyprov_derive(KEYPROV_MAIL_SEAL_BASE, base));
    CHECK(mailseal_account_key(base, owner_secret, sizeof(owner_secret),
                               key[MAILKEY_USES]));
    // (That is mail's: an account sealed by mailkey_seal() opens with it.)
    mail_account_t a = {.owner = 1000, .name = "work", .host = "imap.example.org", .port = 993,
                        .user = "me@example.org", .from = "me@example.org",
                        .smtp = "smtp.example.org", .smtp_port = 465, .cap = MAIL_CAP_DEFAULT};
    char pw[MAIL_PASSWORD_MAX + 1];
    CHECK(!mailkey_seal(&a, PW, strlen(PW)));
    CHECK(!mailseal_open(key[MAILKEY_USES], &a, pw, sizeof(pw)) && !strcmp(pw, PW));
    for (unsigned i = 0; i < MAILKEY_USES; i++)
        CHECK(mailkey_derive((mailkey_use_t)i, key[i]));
    for (unsigned i = 0; i <= MAILKEY_USES; i++)
        for (unsigned k = 0; k < i; k++)
            CHECK(memcmp(key[i], key[k], MAIL_KEY_LEN) != 0);
    static const uint8_t none[MAIL_KEY_LEN];
    CHECK(!mailkey_derive(MAILKEY_USES, key[0]));
    CHECK(!memcmp(key[0], none, sizeof(none)));
    have_owner = false;
    memset(key[0], 1, sizeof(key[0]));
    CHECK(!mailkey_derive(MAILKEY_IRC, key[0]));
    CHECK(!memcmp(key[0], none, sizeof(none)));
}

TEST(when_it_cant_be_kept) {
    reset();
    no_home = true;
    setup(&alice);
    answer(&alice, "a");
    answer(&alice, "");
    answer(&alice, "me");
    CHECK(strstr(answer(&alice, ""), "not saved: you have no home directory"));
    CHECK(cmd_failed);
    no_home = false;
    // A failing card leaves the old settings, and that is said; a call the save doesn't make, or
    // can do without, fails nothing.
    static const fs_mem_op_t needed[] = {FS_MEM_OPEN, FS_MEM_WRITE, FS_MEM_SYNC, FS_MEM_CLOSE,
                                         FS_MEM_RENAME};
    set_up_alice();
    for (unsigned op = FS_MEM_OPEN; op <= FS_MEM_RENAME; op++) {
        setup(&alice);
        answer(&alice, "other");
        answer(&alice, "");
        answer(&alice, "");
        cmd_failed = false;
        fs_mem_fail(op, 1, FS_IO);
        const char *said = answer(&alice, "-");
        fs_mem_fail(op, 0, FS_OK);
        bool failed = cmd_failed;
        CHECK_EQ(strstr(said, "irc setup: not saved: ") != NULL, failed);
        CHECK_EQ(strstr(said, "Saved.") != NULL, !failed);
        for (size_t i = 0; i < sizeof(needed) / sizeof(needed[0]); i++)
            CHECK(failed || needed[i] != op);
        CHECK(strstr(show(&alice), failed ? "irc.example.org:6697" : "other:6697") != NULL);
        CHECK_EQ(heap_tag_used(HEAP_IRC), 0);
        set_up_alice();
        CHECK(file("/home/alice/irc.conf.new")[0] == '\0');
    }
    // A file that isn't one.
    CHECK_EQ(fs_mem_put("/home/bob/irc.conf", "hello", 5), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/home/bob/irc.conf", 1001, 1001), FS_OK);
    show(&bob);
    CHECK(cmd_failed && strstr(out, "not a version 1 settings file"));
    setup(&bob);
    CHECK(strstr(out, "can't be read") != NULL);
    CHECK(bob.ask.fn != NULL);
    answer(&bob, NULL);
    CHECK_EQ(heap_tag_used(HEAP_IRC), 0);
}

static const keyprov_backend_t backend = {root_secret, NULL, NULL};

TEST_MAIN(
    keyprov_init(&backend);
    mailkey_init();
    RUN(set_up_and_used);
    RUN(set_up_again);
    RUN(what_ends_a_saved_password);
    RUN(no_two_uses_share_a_key);
    RUN(when_it_cant_be_kept);
)
