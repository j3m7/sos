// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See send.h.

#include "send.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "account.h"
#include "drafts.h"
#include "proto/message.h"
#include "proto/smtp.h"
#include "store.h"
#include "time/tzrule.h"

#define DRAFT_FILE_MAX (DRAFT_HEADER_MAX + 2 * (size_t)DRAFT_BODY_MAX)     // with CRLF
#define BODY_LIMIT_MS  (10u * 60 * 1000)        // for the message's bytes: a server may take each just in time
#define SHOWN_LINES    5
#define SHOWN_BYTES    400
#define YEAR_2025      1735689600

static struct {
    const char *home, *account;
    settings_t s;
    char draft[STORE_PATH];
    char *text;                         // the draft as it was read
    size_t text_n;
    draft_t d;
    draft_rcpt_t rcpt[DRAFT_RCPT_MAX];
    char *message;                      // as it goes out, but for the dots
    size_t size, room, at;
    char id[MAIL_MSG_ID_MAX + 1];
} job;
static smtp_t smtp;
static char why[256];

const char *send_error(void) { return why; }

static bool failed(const char *what, const char *text) {
    int n = snprintf(why, sizeof why, "%s", what);
    if (n >= 0 && n < (int)sizeof why)
        snprintf(why + n, sizeof why - (size_t)n, "%s", plain(text));
    return false;
}

static void say(const account_ui_t *ui, const char *format, ...) {
    static char line[3 * SHOWN_BYTES + 512];
    va_list a;
    va_start(a, format);
    vsnprintf(line, sizeof line, format, a);
    va_end(a);
    ui->say(ui->arg, line);
}

// --- the message ---------------------------------------------------------------------------------------

// The whole draft, malloc'd. NULL: errno, or 0 if it is too long.
static char *read_draft(const char *path, size_t *n) {
    struct stat st;
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return NULL;
    size_t room = fstat(fd, &st) < 0 || st.st_size < 0 || (size_t)st.st_size > DRAFT_FILE_MAX ? 0 : (size_t)st.st_size + 1;
    char *text = room ? malloc(room) : NULL;
    ssize_t k = 0;
    int e = room ? ENOMEM : 0;
    *n = 0;
    while (text && *n < room && (k = read(fd, text + *n, room - *n)) > 0)
        *n += (size_t)k;
    if (text && (k < 0 || *n == room)) {        // it grew just now, so somebody is writing it
        e = k < 0 ? errno : EBUSY;
        free(text);
        text = NULL;
    }
    close(fd);
    errno = e;
    return text;
}

// Is the draft's file still what was read? If not, errno, or 0 if it was changed. A block at a time: a second copy
// might not fit beside the message.
static bool same_draft(void) {
    static char block[4096];
    size_t at = 0;
    ssize_t k = -1;
    int fd = open(job.draft, O_RDONLY);
    if (fd < 0)
        return false;
    while ((k = read(fd, block, sizeof block)) > 0) {
        if ((size_t)k > job.text_n - at || memcmp(block, job.text + at, (size_t)k)) {
            k = 0;
            break;
        }
        at += (size_t)k;
    }
    int e = k < 0 ? errno : 0;
    bool same = !k && at == job.text_n;
    close(fd);
    errno = e;
    return same;
}

static bool parse(draft_t *d, draft_rcpt_t *rcpt, draft_body_fn body, void *ctx) {
    draft_init(d, rcpt, DRAFT_RCPT_MAX, body, ctx);
    return draft_feed(d, job.text, job.text_n) && draft_end(d);
}

static void put(void *ctx, const char *s, size_t n) {
    (void)ctx;
    if (job.message && n <= job.room - job.size)
        memcpy(job.message + job.size, s, n);
    job.size += n;
}

// The message into job.message, or only its size with none there.
static bool build(const mail_msg_opts_t *o) {
    static draft_t again;
    static draft_rcpt_t rcpt[DRAFT_RCPT_MAX];
    static mail_msg_t m;
    job.size = 0;
    if (!mail_msg_begin(&m, o, &job.d, put, NULL))
        return failed("", m.error);
    if (!parse(&again, rcpt, mail_msg_body, &m))
        return failed("the draft: ", again.error);
    mail_msg_end(&m);
    strcpy(job.id, m.message_id);
    return true;
}

static bool make(void) {
    mail_msg_opts_t o = { .from = job.s.from, .date = time(NULL) };
    const char *tz = getenv("TZ"), *bad;
    tzrule_t zone;
    if (!job.text) {
        char what[STORE_PATH + 2];
        int e = errno;
        snprintf(what, sizeof what, "%s: ", job.draft);
        return failed(what, !e ? "it is too long" : e == ENOENT ? "there is no such draft" : strerror(e));
    }
    if (!parse(&job.d, job.rcpt, NULL, NULL)) {
        char line[24] = "the draft: ";
        if (job.d.error_line)
            snprintf(line, sizeof line, "the draft: line %u: ", job.d.error_line);
        return failed(line, job.d.error);
    }
    if (o.date < YEAR_2025)
        return failed("the clock isn't set, and a message needs its date", "");
    if (tz && tzrule_parse(tz, &zone, &bad))
        o.utc_offset = tzrule_at(&zone, o.date).offset;
    if (!conn_random(o.random, sizeof o.random))
        return failed("this firmware gives programs no random numbers", "");
    if (!build(&o))
        return false;
    job.room = job.size;
    job.message = malloc(job.room);
    if (!job.message)
        return failed("not enough memory", "");
    return build(&o) && (job.size == job.room || failed("the message can't be made", ""));
}

void send_drop(void) {
    free(job.text);
    free(job.message);
    job.text = job.message = NULL;
}

bool send_make(const char *home, const char *account, const char *draft) {
    send_drop();
    job.home = home;
    job.account = account;
    why[0] = '\0';
    if (!account_settings(home, account, &job.s))
        return failed(account_error(), "");
    if (!job.s.smtp[0])
        return failed("the account's settings have no server to send with: a line \"smtp = name:port\"", "");
    drafts_path(home, account, draft, job.draft, sizeof job.draft);
    job.text = read_draft(job.draft, &job.text_n);
    if (make())
        return true;
    send_drop();
    return false;
}

static bool marked(char *path, size_t cap) {
    struct stat st;
    snprintf(path, cap, "%s.maybe", job.draft);
    return stat(path, &st) == 0;
}

bool send_maybe_sent(void) {
    char path[STORE_PATH + 8];
    return marked(path, sizeof path);
}

void send_to(char *out, size_t cap) {
    char more[16] = "";
    if (job.d.nrcpt > 1)
        snprintf(more, sizeof more, " +%u", job.d.nrcpt - 1);
    snprintf(out, cap, "%s%s: %s", job.rcpt[0].addr, more, job.d.subject[0] ? plain(job.d.subject) : "(no subject)");
}

// A line of the body: plain() takes some 200 bytes at a time, and nothing may be missing from what is shown.
static void say_body(const account_ui_t *ui, const char *at, size_t n) {
    static char all[3 * SHOWN_BYTES + 64];
    size_t to = 0;
    all[0] = '\0';
    while (n) {
        char piece[129];
        size_t k = n < sizeof piece ? n : sizeof piece - 1;
        while (k < n && k > 1 && ((unsigned char)at[k] & 0xC0) == 0x80)
            k--;                                // a character isn't cut
        memcpy(piece, at, k);
        piece[k] = '\0';
        to += (size_t)snprintf(all + to, sizeof all - to, "%s", plain(piece));
        if (to >= sizeof all)
            to = sizeof all - 1;
        at += k;
        n -= k;
    }
    say(ui, "%s", all);
}

void send_show(const account_ui_t *ui) {
    static const char *const names[] = { [DRAFT_TO] = "To:", [DRAFT_CC] = "Cc:", [DRAFT_BCC] = "Bcc:" };
    char path[STORE_PATH + 8];
    say(ui, "From:    %s", job.s.from);
    for (int k = DRAFT_TO; k <= DRAFT_BCC; k++)
        for (unsigned i = 0; i < job.d.nrcpt; i++)
            if (job.rcpt[i].kind == k)
                say(ui, "%-8s %s%s", names[k], job.rcpt[i].addr, k == DRAFT_BCC ? "  (not shown to the others)" : "");
    say(ui, "Subject: %s", job.d.subject[0] ? plain(job.d.subject) : "(none)");
    say(ui, "Size:    %u bytes, by %s:%u", (unsigned)job.size, job.s.smtp, (unsigned)job.s.smtp_port);
    say(ui, "-----");
    // The body begins behind the first empty line: the parser has seen it.
    const char *at = job.text, *end = job.text + job.text_n;
    bool body = false;
    for (unsigned n = 0, bytes = 0; at < end;) {
        const char *nl = memchr(at, '\n', (size_t)(end - at));
        size_t len = (size_t)((nl ? nl : end) - at);
        const char *next = nl ? nl + 1 : end;
        if (len && at[len - 1] == '\r')
            len--;
        if (body && (n++ == SHOWN_LINES || bytes >= SHOWN_BYTES)) {
            say(ui, "... (more)");
            break;
        }
        if (body) {
            if (len > SHOWN_BYTES - bytes) {
                len = SHOWN_BYTES - bytes;
                while (len && ((unsigned char)at[len] & 0xC0) == 0x80)
                    len--;                      // a character isn't cut
                next = at + len;
                bytes = SHOWN_BYTES;
            }
            say_body(ui, at, len);
            bytes += (unsigned)len;
        }
        body = body || !len;
        at = next;
    }
    say(ui, "-----");
    if (marked(path, sizeof path))
        say(ui, "This draft may have been sent already: look into Sent first.");
}

// --- the server ----------------------------------------------------------------------------------------

static int log_in(void *ctx, smtp_login_t what) {
    (void)ctx;
    return conn_secret(job.s.secret, what == SMTP_LOGIN_PLAIN ? job.s.user : NULL);
}

// Until the session has nothing under way. False: it failed, conn_why has it.
static bool until_ready(void) {
    uint32_t began = conn_now();
    for (;;) {
        smtp_state_t st = smtp_step(&smtp, conn_now());
        if (st == SMTP_S_READY || st == SMTP_S_DONE)
            return true;
        if (st != SMTP_S_FAILED && (conn_stopped || (st == SMTP_S_BODY && conn_now() - began > BODY_LIMIT_MS))) {
            snprintf(conn_why, sizeof conn_why, conn_stopped ? "stopped" : "the server takes the message too slowly");
            smtp_abort(&smtp);
            return false;
        }
        if (st == SMTP_S_FAILED) {
            conn_reason();
            if (!conn_why[0])
                snprintf(conn_why, sizeof conn_why, "%s", smtp_error(&smtp));
            return false;
        }
        conn_wait(smtp_sending(&smtp));
    }
}

static bool connect_and_log_in(void) {
    memset(&smtp, 0, sizeof smtp);
    return conn_open(job.s.smtp, job.s.smtp_port, job.s.starttls) &&
           smtp_start_login(&smtp, &conn_io, job.s.user, log_in, strchr(job.s.from, '@') + 1, job.s.starttls, conn_now()) &&
           until_ready();
}

static void log_out(void) {
    if (smtp.st == SMTP_S_READY) {
        smtp_quit(&smtp, conn_now());
        until_ready();                  // how it ends doesn't matter any more
    }
    conn_close();
}

bool send_check(const char *home, const char *account, const account_ui_t *ui) {
    if (!account_settings(home, account, &job.s))
        return failed(account_error(), "");
    conn_begin(ui);
    bool ok = connect_and_log_in();
    if (!ok) {
        char what[sizeof job.s.smtp + 2];
        snprintf(what, sizeof what, "%s: ", job.s.smtp);
        failed(what, conn_why);
    }
    log_out();
    return ok;
}

static int read_message(void *ctx, uint8_t *to, size_t cap) {
    (void)ctx;
    size_t n = job.size - job.at < cap ? job.size - job.at : cap;
    memcpy(to, job.message + job.at, n);
    job.at += n;
    return (int)n;
}

// On the card before this returns, or false: a cut while the server's answer is awaited must leave it.
static bool mark(const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT, 0600);
    if (fd < 0)
        return false;
    bool ok = fsync(fd) == 0;
    return close(fd) == 0 && ok;
}

// Why nobody got it.
static void refused(void) {
    smtp_state_t at = smtp_refused_at(&smtp);
    char what[DRAFT_ADDR_MAX + 64];
    if (at < SMTP_S_MAIL) {             // no message was put to the server
        failed("", conn_why[0] ? conn_why : smtp_error(&smtp));
        return;
    }
    int i = smtp_refused(&smtp);
    if (at == SMTP_S_RCPT && i >= 0)
        snprintf(what, sizeof what, "the server refused %s, so nobody got it: %u ", job.rcpt[i].addr, smtp_code(&smtp));
    else
        snprintf(what, sizeof what, "the server refused the %s: %u ", at == SMTP_S_MAIL ? "sender" : "message", smtp_code(&smtp));
    failed(what, smtp_text(&smtp));
}

// Sent, and Sent is to be told by us: the message stays on the card until it has been. False: `path` isn't there.
static bool keep(char *path, size_t cap) {
    char id[40];
    snprintf(id, sizeof id, "%.32s", job.id + 1);       // <32 hex digits@...
    snprintf(path, cap, "%s/_out/%s", job.home, job.account);
    if (!store_make_dirs(path))
        return false;
    snprintf(path, cap, "%s/_out/%s/%s.eml", job.home, job.account, id);
    return store_write(path, (const uint8_t *)job.message, job.size);
}

// The draft goes, with what is beside it, unless it isn't what was sent any more.
static void remove_draft(const account_ui_t *ui) {
    if (!same_draft() && errno != ENOENT)
        say(ui, "The draft was changed meanwhile, or can't be read: it stays, marked as sent maybe");
    else if (!drafts_remove(job.draft))
        say(ui, "The draft can't be removed: %s. It stays, marked as sent maybe", strerror(errno));
}

// The files, at once: Ctrl-\ (Ctrl-C without a screen) may end the program in any wait after this. True: the copy in Sent is still to be made.
static bool settle_sent(char *path, size_t cap, bool *kept, const account_ui_t *ui) {
    const char *not = drafts_answered(job.home, job.account, job.draft, job.d.in_reply_to);
    if (not)
        say(ui, "Not marked as answered: %s", not);
    *kept = job.s.append && keep(path, cap);
    if (job.s.append && !*kept)         // then the draft is all there is of it, until the server has the copy
        say(ui, "Its copy can't be kept here: %s", strerror(errno));
    else
        remove_draft(ui);
    return job.s.append;
}

static void copy_to_sent(const char *path, bool kept, const account_ui_t *ui) {
    account_copy_t copy = { .text = job.message, .n = job.size };
    if (account_keep_sent(job.home, job.account, &job.s, &copy, ui)) {
        if (kept)
            unlink(path);
        else
            remove_draft(ui);
        return;
    }
    say(ui, "Its copy isn't in the server's Sent: %s", account_error());
    if (kept)
        say(ui, "The copy is here: %s", path);
    else
        say(ui, "The draft stays, marked as sent maybe");
}

// Open until it is over: another program's send of the account can't open it then. Below 0: conn_why.
static int lock(void) {
    char path[STORE_PATH];
    snprintf(path, sizeof path, "%s/_out/%s", job.home, job.account);
    int fd = -1;
    if (store_make_dirs(path)) {
        snprintf(path, sizeof path, "%s/_out/%s/send.lock", job.home, job.account);
        fd = open(path, O_WRONLY | O_CREAT, 0600);
    }
    if (fd < 0)
        snprintf(conn_why, sizeof conn_why, "%s", errno == EBUSY ? "the account is sending already" : strerror(errno));
    return fd;
}

// Is the draft still what was shown? Another one may have sent it, or somebody written on.
static bool unchanged(void) {
    if (same_draft())
        return true;
    snprintf(conn_why, sizeof conn_why, "the draft isn't what was shown any more");
    return false;
}

send_result_t send_go(const account_ui_t *ui) {
    static const char *to[DRAFT_RCPT_MAX];
    char maybe[STORE_PATH + 8], path[STORE_PATH];
    bool kept = false, copy_due = false;
    bool before = marked(maybe, sizeof maybe);
    why[0] = '\0';
    conn_begin(ui);
    for (unsigned i = 0; i < job.d.nrcpt; i++)
        to[i] = job.rcpt[i].addr;
    smtp_envelope_t envelope = { .from = job.s.from, .rcpt = to, .nrcpt = job.d.nrcpt, .size = (uint32_t)job.size };
    smtp_body_t body = { .read = read_message };
    job.at = 0;
    memset(&smtp, 0, sizeof smtp);
    int locked = lock();
    bool ok = locked >= 0 && unchanged() && connect_and_log_in();
    if (ok && !before && !mark(maybe)) {
        snprintf(conn_why, sizeof conn_why, "the draft can't be marked: %s", strerror(errno));
        ok = false;
    }
    if (ok && smtp_send(&smtp, &envelope, &body, conn_now()))
        until_ready();
    smtp_outcome_t outcome = smtp_outcome(&smtp);
    if (outcome == SMTP_NOT_SENT) {
        refused();
        if (!before)
            unlink(maybe);
    } else if (outcome == SMTP_MAYBE_SENT) {
        failed("", conn_why);
    } else {
        say(ui, "Sent to %u. The server says: %s", job.d.nrcpt, plain(smtp_text(&smtp)));
        copy_due = settle_sent(path, sizeof path, &kept, ui);
    }
    log_out();
    if (copy_due)
        copy_to_sent(path, kept, ui);
    if (locked >= 0)
        close(locked);
    send_drop();
    return outcome == SMTP_SENT ? SEND_DONE : outcome == SMTP_MAYBE_SENT ? SEND_MAYBE : SEND_NOT;
}
