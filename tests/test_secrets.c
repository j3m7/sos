// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/secrets.c: `secret`, and what a program's connection gets of it (docs/design/program-net.md §3). The
// file layer is the real one over its backend in memory; the seal and the keys are real, from a made-up root secret.

#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "core/config.h"
#include "core/heaptag.h"
#include "core/keyprov.h"
#include "core/log.h"
#include "core/random.h"
#include "core/secrets.h"
#include "core/settings.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "mail/mailkey.h"

#include "test.h"

#define ALICE "/var/conf/secrets/1000/"
#define BOB   "/var/conf/secrets/1001/"

// --- the board -----------------------------------------------------------------------------------------

static char out[8192];
static bool cmd_failed;

static void say(const char *fmt, va_list ap) {
    size_t n = strlen(out);
    vsnprintf(out + n, sizeof(out) - n, fmt, ap);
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
    CHECK(secret);
    sh->ask.fn = answer;
    sh->ask.arg = arg;
}
void log_msg(int priority, const char *fmt, ...) { (void)priority; (void)fmt; }

static sos_config_t conf;
static uint8_t owner_secret[CONFIG_OWNER_SECRET_LEN];
static bool have_owner;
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

static void reset(void) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/conf"), FS_OK);
    memset(owner_secret, 3, sizeof(owner_secret));
    have_owner = true;
}

// A command line, its answer if it asks (NULL: Ctrl-C). What was printed.
static const char *run(shell_t *sh, const char *line, const char *answer) {
    static char words[512], typed[400];
    char *argv[12];
    int argc = 0;
    snprintf(words, sizeof words, "%s", line);
    for (char *w = strtok(words, " "); w; w = strtok(NULL, " "))
        argv[argc++] = w;
    out[0] = '\0';
    cmd_failed = false;
    sh->ask.fn = NULL;
    secret_commands[0].runv(sh, argc, argv);
    if (sh->ask.fn) {
        shell_answer_fn fn = sh->ask.fn;
        sh->ask.fn = NULL;
        out[0] = '\0';
        if (answer)
            snprintf(typed, sizeof typed, "%s", answer);
        fn(sh, answer ? typed : NULL, sh->ask.arg);
        if (answer)
            CHECK_EQ(typed[0], '\0');           // wiped
    }
    CHECK_EQ(heap_tag_used(HEAP_SHELL), 0);
    return out;
}
static bool says(shell_t *sh, const char *line, const char *answer, const char *want) {
    return strstr(run(sh, line, answer), want) != NULL;
}

static char got[SECRET_LEN_MAX + 1];
static secret_result_t opens(uint16_t uid, const char *name, const char *host, uint16_t port) {
    memset(got, 'x', sizeof got);
    secret_result_t r = secrets_open(uid, name, host, port, got);
    if (r != SECRET_OK)
        for (size_t i = 0; i < sizeof got; i++)
            CHECK_EQ(got[i], 0);
    CHECK_EQ(heap_tag_used(HEAP_SHELL), 0);
    return r;
}

static size_t file(const char *path, char *to, size_t cap) {
    fs_file_t f;
    size_t n = 0;
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, path, FS_O_READ), FS_OK);
    CHECK_EQ(fs_read(&f, to, cap - 1, &n), FS_OK);
    fs_close(&f);
    to[n] = '\0';
    return n;
}
static void put(const char *path, const char *text, size_t n) {
    fs_file_t f;
    size_t did;
    fs_remove(&FS_SYSTEM, path);
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, path, FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_write(&f, text, n, &did), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
}

// --- the tests -----------------------------------------------------------------------------------------

TEST(kept_and_opened) {
    reset();
    CHECK(says(&alice, "secret list", NULL, "no secrets"));
    CHECK(says(&alice, "secret add mail IMAP.example.org:993 smtp.example.org:465", "s3 cret\xc3\xa9", "saved 'mail'"));
    CHECK(!cmd_failed);
    CHECK_EQ(opens(1000, "mail", "imap.example.org", 993), SECRET_OK);
    CHECK(!strcmp(got, "s3 cret\xc3\xa9"));
    CHECK_EQ(opens(1000, "mail", "SMTP.Example.org", 465), SECRET_OK);
    CHECK_EQ(opens(1000, "mail", "imap.example.org", 465), SECRET_OTHER_SERVER);
    CHECK_EQ(opens(1000, "mail", "imap.example.org.", 993), SECRET_OTHER_SERVER);
    CHECK_EQ(opens(1000, "mail", "imap.example.or", 993), SECRET_OTHER_SERVER);
    CHECK_EQ(opens(1000, "other", "imap.example.org", 993), SECRET_NONE);
    CHECK_EQ(opens(1001, "mail", "imap.example.org", 993), SECRET_NONE);
    CHECK_EQ(opens(65534, "mail", "imap.example.org", 993), SECRET_NONE);
    CHECK_EQ(opens(1000, "../1000/mail", "imap.example.org", 993), SECRET_NONE);
    CHECK_EQ(opens(1000, "", "imap.example.org", 993), SECRET_NONE);
    CHECK(!strcmp(run(&alice, "secret list", NULL), "mail imap.example.org:993 smtp.example.org:465\n"));
    CHECK(says(&bob, "secret list", NULL, "no secrets"));
    char text[2048];
    file(ALICE "mail", text, sizeof text);
    CHECK(!strstr(text, "s3 cret") && !strstr(text, "7333206372"));
    fs_stat_t st;                               // nobody but the firmware gets near them
    static const char *const paths[] = { "/var/conf/secrets", "/var/conf/secrets/1000", ALICE "mail" };
    for (size_t i = 0; i < 3; i++) {
        CHECK_EQ(fs_stat(&FS_SYSTEM, paths[i], &st), FS_OK);
        CHECK_EQ(st.uid, 0);
        CHECK_EQ(st.mode & 0777, i < 2 ? 0700 : 0600);
    }
    CHECK(says(&bob, "secret remove mail", NULL, "no such secret"));
    CHECK(cmd_failed);
    CHECK_EQ(run(&alice, "secret remove mail", NULL)[0], '\0');
    CHECK_EQ(opens(1000, "mail", "imap.example.org", 993), SECRET_NONE);
}

TEST(what_ends_one) {
    static char text[2048], changed[2048];
    reset();
    run(&alice, "secret add mail a.example:993", "pw");
    size_t n = file(ALICE "mail", text, sizeof text);
    // Any byte of it: it doesn't open, or it is no such file; never something else.
    for (size_t i = 0; i < n; i++) {
        memcpy(changed, text, n);
        changed[i] ^= 1;
        put(ALICE "mail", changed, n);
        CHECK(opens(1000, "mail", "a.example", 993) != SECRET_OK);
    }
    for (size_t i = 0; i < n; i++) {            // cut anywhere
        put(ALICE "mail", text, i);
        CHECK_EQ(opens(1000, "mail", "a.example", 993), SECRET_FAILED);
    }
    char *at = strstr(text, "\nsealed ") + 1;       // another server, or one more
    snprintf(changed, sizeof changed, "SOS sealed secret 1\nserver evil.example:993\n%s", at);
    put(ALICE "mail", changed, strlen(changed));
    CHECK_EQ(opens(1000, "mail", "evil.example", 993), SECRET_SHUT);
    snprintf(changed, sizeof changed, "SOS sealed secret 1\nserver a.example:993\nserver evil.example:993\n%s", at);
    put(ALICE "mail", changed, strlen(changed));
    CHECK_EQ(opens(1000, "mail", "evil.example", 993), SECRET_SHUT);
    CHECK_EQ(opens(1000, "mail", "a.example", 993), SECRET_SHUT);
    CHECK(says(&alice, "secret list", NULL, "doesn't open any more"));
    put(ALICE "mail", "hello\n", 6);
    CHECK(says(&alice, "secret list", NULL, "mail  (not a secret's file)"));

    put(ALICE "mail", text, n);                 // as it was
    CHECK_EQ(opens(1000, "mail", "a.example", 993), SECRET_OK);
    put(ALICE "other", text, n);                // another name
    CHECK_EQ(opens(1000, "other", "a.example", 993), SECRET_SHUT);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/conf/secrets/1001"), FS_OK);
    put(BOB "mail", text, n);                   // another user
    CHECK_EQ(opens(1001, "mail", "a.example", 993), SECRET_SHUT);
    memset(owner_secret, 4, sizeof owner_secret);       // `config reset`, then a new setup
    CHECK_EQ(opens(1000, "mail", "a.example", 993), SECRET_SHUT);
    have_owner = false;
    CHECK_EQ(opens(1000, "mail", "a.example", 993), SECRET_SHUT);
}

TEST(refused) {
    static const char *const bad[][2] = {
        { "secret", "usage" }, { "secret add", "usage" }, { "secret add mail", "usage" },
        { "secret show mail", "usage" }, { "secret list mail", "usage" }, { "secret remove", "usage" },
        { "secret add Mail a:1", "a name is" }, { "secret add ../x a:1", "a name is" }, { "secret add .new a:1", "a name is" },
        { "secret add aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa a:1", "a name is" },
        { "secret add m a", "<host>:<port>" }, { "secret add m a:", "<host>:<port>" }, { "secret add m :1", "<host>:<port>" },
        { "secret add m a:0", "<host>:<port>" }, { "secret add m a:01", "<host>:<port>" },
        { "secret add m a:65536", "<host>:<port>" }, { "secret add m a:99999", "<host>:<port>" },
        { "secret add m a:1x", "<host>:<port>" }, { "secret add m a:1:2", "<host>:<port>" }, { "secret add m a/b:1", "<host>:<port>" },
        { "secret add m a:1 b", "<host>:<port>" }, { "secret add m a:1 b:1 c:1 d:1 e:1", "four servers" },
        { "secret remove ../1001/mail", "no such secret" },
    };
    reset();
    run(&bob, "secret add mail a:1", "pw");
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        CHECK(says(&alice, bad[i][0], "pw", bad[i][1]));
        CHECK(cmd_failed);
    }
    CHECK_EQ(opens(1001, "mail", "a", 1), SECRET_OK);
    char host[80], line[120];
    for (int n = 63; n <= 64; n++) {
        snprintf(line, sizeof line, "secret add m%d %.*s:65535", n, n, (char *)memset(host, 'h', sizeof host));
        run(&alice, line, "pw");
        CHECK_EQ(cmd_failed, n == 64);
    }
    static const char *const answers[][2] = {
        { NULL, "cancelled" }, { "", "nothing was typed" }, { "a\x01" "b", "control character" }, { "a\x7f", "control character" },
    };
    for (size_t i = 0; i < sizeof answers / sizeof *answers; i++) {
        CHECK(says(&alice, "secret add m a:1", answers[i][0], answers[i][1]));
        CHECK(cmd_failed);
        CHECK_EQ(opens(1000, "m", "a", 1), SECRET_NONE);
    }
    char longest[258];
    memset(longest, 'p', sizeof longest);
    longest[256] = '\0';
    CHECK(says(&alice, "secret add m a:1", longest, "too long"));
    longest[255] = '\0';
    CHECK(says(&alice, "secret add m a:1 b:2 c:3 d:4", longest, "saved"));
    CHECK_EQ(opens(1000, "m", "d", 4), SECRET_OK);
    CHECK(!strcmp(got, longest));
    CHECK(says(&alice, "secret add m a:1", "new", "one of that name"));
    CHECK_EQ(opens(1000, "m", "a", 1), SECRET_OK);
    CHECK(!strcmp(got, longest));
    CHECK(says(&root, "secret add m a:1", "pw", "root has none"));
    have_owner = false;
    CHECK(says(&alice, "secret add n a:1", "pw", "owner secret"));
    CHECK(cmd_failed);
}

TEST(how_many) {
    reset();
    for (int i = 0; i < SECRET_COUNT_MAX; i++) {
        char line[60];
        snprintf(line, sizeof line, "secret add s%d a:1", i);
        CHECK(says(&alice, line, "pw", "saved"));
    }
    CHECK(says(&alice, "secret add more a:1", "pw", "32 secrets"));
    // Two sessions asked at the same time, for the last place and for one name.
    static shell_t twice = {.login_uid = 1000, .login_user = "alice"};
    for (int same = 0; same < 2; same++) {
        run(&alice, "secret remove s31", NULL);
        char cmd[] = "secret", sub[] = "add", s31[] = "s31", x[] = "x", at[] = "a:1";
        char *first[] = { cmd, sub, s31, at }, *second[] = { cmd, sub, same ? s31 : x, at };
        char pw1[] = "one", pw2[] = "two";
        secret_commands[0].runv(&alice, 4, first);
        secret_commands[0].runv(&twice, 4, second);
        CHECK(alice.ask.fn && twice.ask.fn);
        cmd_failed = false;
        alice.ask.fn(&alice, pw1, alice.ask.arg);
        CHECK(!cmd_failed);
        twice.ask.fn(&twice, pw2, twice.ask.arg);
        CHECK(cmd_failed);
        CHECK_EQ(opens(1000, "s31", "a", 1), SECRET_OK);
        CHECK(!strcmp(got, "one"));
        CHECK_EQ(opens(1000, "x", "a", 1), SECRET_NONE);
    }
    put(ALICE "cut.new", "x", 1);               // a save that was cut off is none
    unsigned lines = 0;
    for (const char *p = run(&alice, "secret list", NULL); (p = strchr(p, '\n')); p++)
        lines++;
    CHECK_EQ(lines, SECRET_COUNT_MAX);
}

static const keyprov_backend_t backend = {root_secret, NULL, NULL};

TEST_MAIN(
    keyprov_init(&backend);
    mailkey_init();
    RUN(kept_and_opened);
    RUN(what_ends_one);
    RUN(refused);
    RUN(how_many);
)
