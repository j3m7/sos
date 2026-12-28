// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// pmail sync <account> [<folder>]
//
// Mail as a program (docs/design/mail-program.md). For now it syncs: INBOX and the folder the server marks as Sent, or the one
// that is named. The account's settings are the user's (settings.h); the password is their secret, which core 0 sends: the
// program never has it. Ctrl-C may end it anywhere.

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "files/openfiles_abi.h"
#include "mail/folder.h"
#include "mail/session.h"
#include "native/abi.h"
#include "net/progconn_abi.h"
#include "settings.h"
#include "shell/termtext.h"
#include "store.h"
#include "sync.h"

#define CONNECT_MS  30000
#define WAIT_MS     1000                // the session's own times are looked at this often
#define TIME_LIMIT  (15u * 60 * 1000)   // for all folders, as the firmware's
#define BYTES_LIMIT ((uint64_t)50 << 20)
#define FOLDERS     200                 // of the server's list
#define NAMES       8192

static int conn = -1;
static mail_session_t session;
static sos_secret_send_t login;
static char why[256];                   // the connection or the login failed for this
static uint32_t began;
static const char *account;

static struct {
    unsigned n, dropped;
    size_t used;
    const char *name[FOLDERS];
    unsigned attrs[FOLDERS];
    char delim[FOLDERS];
    char names[NAMES];
} list;

static int call(int number, int a, int b, int c) {
    register int r0 __asm__("r0") = a;
    register int r1 __asm__("r1") = b;
    register int r2 __asm__("r2") = c;
    register int r12 __asm__("r12") = number;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r12) : "memory");
    return r0;
}
static int ptr(const void *p) { return (int)(uintptr_t)p; }

static uint32_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)t.tv_sec * 1000u + (uint32_t)(t.tv_nsec / 1000000);
}

// Somebody else's text, without what a terminal would act on.
static const char *plain(const char *text) {
    static char out[3 * IMAP_TOKEN_MAX + 64];
    termtext_t t = { 0 };
    size_t n = strlen(text), most = sizeof out / 4;
    n = termtext_filter(&t, (const uint8_t *)text, n < most ? n : most, out);
    n += termtext_flush(&t, out + n);
    out[n] = '\0';
    for (char *p = out; *p; p++)
        if (*p == '\n' || *p == '\t')
            *p = ' ';
    return out;
}

static int failed(const char *what, const char *text) {         // what: ours, or shown()
    fprintf(stderr, "pmail: %s: ", what);
    fprintf(stderr, "%s\n", plain(text));
    return 1;
}

// --- the connection ------------------------------------------------------------------------------------

static int io_read(void *ctx, uint8_t *to, size_t cap) {
    (void)ctx;
    // The session takes 256 bytes at a time: each a question to core 0, if it weren't for this.
    static uint8_t ahead[4096];
    static size_t at, len;
    if (at == len) {
        int n = call(SOS_CALL_READ, conn, ptr(ahead), sizeof ahead);
        if (n <= 0)
            return n == -SOS_EAGAIN ? 0 : -1;
        at = 0;
        len = (size_t)n;
    }
    size_t n = len - at < cap ? len - at : cap;
    memcpy(to, ahead + at, n);
    at += n;
    return (int)n;
}

static int io_write(void *ctx, const uint8_t *from, size_t n) {
    (void)ctx;
    int r = call(SOS_CALL_WRITE, conn, ptr(from), (int)n);
    return r == -SOS_EAGAIN ? 0 : r;
}

static int io_login(void *ctx) {
    (void)ctx;
    int r = call(SOS_CALL_SECRET_SEND, ptr(&login), sizeof login, 0);
    if (r == -SOS_EAGAIN)
        return 0;
    if (r < 0)
        snprintf(why, sizeof why, "the secret \"%s\": %s", login.name,
                 r == -SOS_ENOENT   ? "there is none of that name: secret add"
                 : r == -SOS_EACCES ? "it isn't for this server"
                 : r == -SOS_EIO    ? "it doesn't open any more, or the connection was lost"
                                    : "it can't be sent");
    return r < 0 ? -1 : 1;
}

static void rest(void) {
    struct timespec t = { .tv_nsec = 200000000 };
    nanosleep(&t, NULL);
}

static void idle(void *arg) {
    (void)arg;
    sos_poll_t on = { .handle = conn, .want = SOS_POLL_READ };
    if (mail_session_sending(&session))
        on.want |= SOS_POLL_WRITE;
    if (call(SOS_CALL_POLL, ptr(&on), 1, WAIT_MS) < 0)
        rest();         // never a loop without a pause; the session's times end it
}

static uint32_t clock_ms(void *arg) { (void)arg; return now_ms(); }
static bool late(void *arg) { (void)arg; return now_ms() - began > TIME_LIMIT; }

// Until the session has done what it was told. False: it failed.
static bool until(mail_state_t wanted) {
    for (;;) {
        mail_state_t s = mail_session_step(&session, now_ms());
        if (s == wanted)
            return true;
        if (s == MAIL_S_FAILED || s == MAIL_S_DONE) {
            static sos_conn_info_t i;
            if (!why[0] && call(SOS_CALL_CONN_INFO, conn, ptr(&i), sizeof i) > 0 && i.state == SOS_CONN_FAILED && i.error[0])
                snprintf(why, sizeof why, "%s", i.error);
            else if (!why[0])
                snprintf(why, sizeof why, "%s", mail_session_error(&session));
            return false;
        }
        idle(NULL);
    }
}

static bool log_in(const settings_t *s) {
    static sos_connect_t to = { .bytes = sizeof to, .flags = SOS_CONN_TLS, .timeout_ms = CONNECT_MS };
    static sos_conn_info_t i;
    to.port = s->imap_port;
    strcpy(to.host, s->imap);
    conn = call(SOS_CALL_CONNECT, ptr(&to), sizeof to, 0);
    if (conn < 0) {
        snprintf(why, sizeof why, conn == -SOS_ENOSYS ? "this firmware has no calls for connections" : "no connection (%d)", conn);
        return false;
    }
    for (;;) {
        if (call(SOS_CALL_CONN_INFO, conn, ptr(&i), sizeof i) < 0 || i.state == SOS_CONN_FAILED || i.state == SOS_CONN_ENDED) {
            snprintf(why, sizeof why, "%s", i.error[0] ? i.error : "the connection was closed");
            return false;
        }
        if (i.state == SOS_CONN_READY)
            break;
        sos_poll_t on = { .handle = conn, .want = SOS_POLL_WRITE };
        if (call(SOS_CALL_POLL, ptr(&on), 1, WAIT_MS) < 0)
            rest();
    }
    size_t n = strlen(s->user);         // NUL, the name, NUL, and core 0 puts the password behind it
    login = (sos_secret_send_t){ .bytes = sizeof login, .handle = conn, .form = SOS_SECRET_BASE64, .before = (uint16_t)(n + 2) };
    strcpy(login.name, s->secret);
    memcpy(login.text + 1, s->user, n);
    mail_io_t io = { io_read, io_write, NULL };
    mail_session_start_login(&session, &io, io_login, now_ms());
    return until(MAIL_S_READY);
}

// --- the folders ---------------------------------------------------------------------------------------

static void on_list(void *ctx, unsigned attrs, char delim, const char *name, size_t n, bool cut) {
    (void)ctx;
    if (attrs & (IMAP_LIST_NOSELECT | IMAP_LIST_NONEXISTENT))
        return;
    if (cut || !n || memchr(name, '\0', n) || memchr(name, '\r', n) || memchr(name, '\n', n) || list.n == FOLDERS ||
        n >= sizeof list.names - list.used) {
        list.dropped++;
        return;
    }
    char *to = list.names + list.used;
    memcpy(to, name, n);
    to[n] = '\0';
    list.used += n + 1;
    list.name[list.n] = to;
    list.attrs[list.n] = attrs;
    list.delim[list.n++] = delim;
}

static bool list_folders(void) {
    static const imap_handler_t handler = { .list = on_list };
    mail_session_handler(&session, &handler, NULL);
    imap_cmd_t *c = mail_session_command(&session, "LIST");
    if (!c) {
        snprintf(why, sizeof why, "the session isn't ready");
        return false;
    }
    imap_cmd_string(c, "", 0);
    imap_cmd_string(c, "*", 1);
    bool ok = mail_session_send(&session, now_ms()) && until(MAIL_S_READY);
    mail_session_handler(&session, NULL, NULL);
    if (!ok && !why[0])
        snprintf(why, sizeof why, "%s", mail_session_error(&session));
    if (ok && mail_session_result(&session) != IMAP_OK) {
        snprintf(why, sizeof why, "the server doesn't list its folders: %s", mail_session_text(&session));
        ok = false;
    }
    return ok;
}

static const char *shown(unsigned i) {
    static char out[3 * IMAP_TOKEN_MAX + 64];
    mail_folder_display(list.name[i], strlen(list.name[i]), out, sizeof out);
    return strcpy(out, plain(out));     // its own: plain()'s is the next text's
}

static bool is_inbox(const char *name) { return !strcasecmp(name, "INBOX"); }

static void count(uint32_t n, const char *what) {
    if (n)
        printf(", %u %s", (unsigned)n, what);
}

static void report(unsigned i, const sync_stats_t *st, uint32_t ms) {
    printf("%s: %u on the server", shown(i), (unsigned)st->exists);
    count(st->downloaded, "new");
    count(st->headers, "new, header only");
    count(st->removed, "removed here");
    count(st->renamed, "with other flags now");
    count(st->flags_sent, "flags sent");
    count(st->deleted, "deleted there");
    count(st->purged, "deleted for good");
    count(st->moved, "moved");
    count(st->adopted, "files taken in");
    count(st->refetched, "fetched again");
    count(st->left, "left for the next sync");
    count(st->no_target, "not moved: the server has no such folder");
    count(st->unconfirmed, "in Trash to be deleted for good: not confirmed");
    count(st->dropped, "changes to messages that had gone");
    count(st->bad_requests, "requests that can't be read");
    count(st->twice, "messages with two files");
    printf(" (%u.%u s)\n", (unsigned)(ms / 1000), (unsigned)(ms / 100 % 10));
    if (st->reset)
        printf("  the server has numbered the folder anew: everything was fetched again\n");
    if (st->state_broken)
        printf("  what was known of the folder couldn't be read, and is made anew\n");
    if (st->uncertain)
        printf("  the server's list wasn't whole: nothing was removed\n");
    if (st->index_failed)
        printf("  the summaries couldn't be written\n");
    if (st->stopped)
        printf("  not all of it: the rest comes with the next sync\n");
}

static bool sync_one(sync_t *y, unsigned i, const char *home, const settings_t *s, uint64_t *bytes) {
    char mapped[MAIL_FOLDER_MAX + 1], maildir[STORE_PATH], state[STORE_PATH], requests[STORE_PATH];
    const char *bad = mail_folder_map(list.name[i], strlen(list.name[i]), list.delim[i], mapped, sizeof mapped);
    if (!bad && (snprintf(maildir, sizeof maildir, "%s/%s%s%s", home, account, mapped[0] ? "/" : "", mapped) >= (int)sizeof maildir - 64 ||
                 snprintf(state, sizeof state, "%s/_state/%s/%s.state", home, account, mapped[0] ? mapped : "INBOX") >= (int)sizeof state - 8 ||
                 snprintf(requests, sizeof requests, "%s/_state/%s/requests", home, account) >= (int)sizeof requests - 64))
        bad = "the name is too long for the card";
    if (bad)
        return failed(shown(i), bad), false;
    sync_opts_t o = { .folder = list.name[i], .maildir = maildir, .state = state, .requests = requests, .cap = s->cap,
                      .size_cap = SYNC_SIZE_CAP, .bytes_cap = BYTES_LIMIT - *bytes, .folders = list.name, .nfolders = list.n,
                      .in_trash = list.attrs[i] & IMAP_LIST_TRASH };
    for (unsigned k = 0; k < list.n && !o.trash; k++)
        if (list.attrs[k] & IMAP_LIST_TRASH)
            o.trash = list.name[k];
    for (unsigned k = 0; k < list.n && !o.trash; k++)
        if (!strcmp(list.name[k], "Trash") || !strcmp(list.name[k], "[Gmail]/Trash"))
            o.trash = list.name[k];
    static sync_stats_t st;
    uint32_t t = now_ms();
    bool ok = sync_folder(y, &o, &st);
    *bytes += st.bytes;
    report(i, &st, now_ms() - t);
    return ok || (failed(shown(i), sync_error(y)), false);
}

// --- the program ---------------------------------------------------------------------------------------

static int read_settings(const char *home, settings_t *s) {
    static char text[SETTINGS_FILE_MAX + 1];
    char path[STORE_PATH];
    unsigned line;
    snprintf(path, sizeof path, "%s/_accounts/%s", home, account);
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return failed(path, errno == ENOENT ? "there is no such account" : strerror(errno));
    size_t n = 0;
    ssize_t k = 0;
    while (n < sizeof text && (k = read(fd, text + n, sizeof text - n)) > 0)
        n += (size_t)k;
    int e = errno;
    close(fd);
    if (k < 0)
        return failed(path, strerror(e));
    if (n > SETTINGS_FILE_MAX)
        return failed(path, "it is too long");
    const char *bad = settings_parse(account, text, n, s, &line);
    if (bad && line)
        fprintf(stderr, "pmail: %s: line %u: %s\n", path, line, bad);
    else if (bad)
        failed(path, bad);
    return bad != NULL;
}

static int sync_account(const char *home, const char *only) {
    static settings_t s;
    char path[STORE_PATH];
    if (read_settings(home, &s))
        return 1;
    snprintf(path, sizeof path, "%s/_state/%s", home, account);
    if (!store_make_dirs(path))
        return failed(path, strerror(errno));
    // Open for as long as the program runs: another sync of the account can't open it then.
    snprintf(path, sizeof path, "%s/_state/%s/sync.lock", home, account);
    int lock = open(path, O_WRONLY | O_CREAT, 0600);
    if (lock < 0)
        return failed(account, errno == EBUSY ? "another sync of it is running" : strerror(errno));
    began = now_ms();
    if (!log_in(&s) || !list_folders())
        return failed(s.imap, why);
    sync_env_t env = { .now_ms = clock_ms, .idle = idle, .stop = late };
    sync_t *y = sync_new(&session, &env);
    if (!y)
        return failed(account, "not enough memory");
    if (list.dropped)
        printf("%u of the server's folders are left out: too many, or their names can't be used\n", list.dropped);
    unsigned done = 0;
    uint64_t bytes = 0;
    bool ok = true;
    // INBOX first, then Sent; or the one that is named, as the server has it or as it is shown.
    for (int round = 0; round < 2 && ok; round++)
        for (unsigned i = 0; i < list.n && ok; i++) {
            bool sent = (list.attrs[i] & IMAP_LIST_SENT) && !is_inbox(list.name[i]);
            bool wanted = only ? !round && (!strcmp(only, list.name[i]) || !strcmp(only, shown(i)) ||
                                            (is_inbox(only) && is_inbox(list.name[i])))
                               : round ? sent : is_inbox(list.name[i]);
            if (!wanted)
                continue;
            if (late(NULL) || bytes >= BYTES_LIMIT) {
                printf("%s: left for the next sync: this one has reached its limit\n", shown(i));
                done++;
                continue;
            }
            ok = sync_one(y, i, home, &s, &bytes);
            done++;
        }
    sync_free(y);
    if (ok && !done)
        ok = !failed(only ? only : account, only ? "the server has no such folder" : "the server lists no INBOX");
    if (mail_session_alert(&session)[0])
        printf("the server says: %s\n", plain(mail_session_alert(&session)));
    why[0] = '\0';
    if (mail_session_step(&session, now_ms()) == MAIL_S_READY) {
        mail_session_logout(&session, now_ms());
        until(MAIL_S_DONE);             // how it ends doesn't matter any more
    }
    call(SOS_CALL_CLOSE, conn, 0, 0);
    close(lock);
    return !ok;
}

int main(int argc, char **argv) {
    if (argc < 3 || argc > 4 || strcmp(argv[1], "sync")) {
        fprintf(stderr, "usage: pmail sync <account> [<folder>]\n");
        return 2;
    }
    account = argv[2];
    if (!settings_name_ok(account))
        return failed(account, "that isn't an account's name"), 2;
    // The user's mail is by number: the home directory's owner is this user.
    struct stat st;
    const char *home = getenv("HOME");
    if (!home || stat(home, &st) < 0)
        return failed("HOME", home ? strerror(errno) : "it isn't set");
    static char mail[64];
    snprintf(mail, sizeof mail, "/var/mail/%u", (unsigned)st.st_uid);
    return sync_account(mail, argc > 3 ? argv[3] : NULL);
}
