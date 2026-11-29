// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The `mail` command (see mail_cmd.h).

#include "mail/mail_cmd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "pico/time.h"

#include "core/heaptag.h"
#include "core/keyprov.h"
#include "core/log.h"
#include "ff.h"
#include "files/sdcard.h"
#include "mail/account.h"
#include "mail/folder.h"
#include "mail/mailkey.h"
#include "mail/session.h"
#include "mail/store.h"
#include "shell/termtext.h"
#include "tls/tls.h"

#define CONNECT_TIMEOUT_MS 20000

static uint32_t now_ms(void) {
    return (uint32_t)to_ms_since_boot(get_absolute_time());
}

// "<cmd>: <what>: <why>", or "<cmd>: <why>" without `what`; the command has failed.
static void fail(shell_t *sh, const char *cmd, const char *what, const char *why) {
    if (what)
        shell_eprintf(sh, "%s: %s: %s\n", cmd, what, why);
    else
        shell_eprintf(sh, "%s: %s\n", cmd, why);
    shell_job_failed(sh);
}

// Someone else's text (a server's), filtered for the terminal.
static void put_text(shell_t *sh, const char *s) {
    termtext_t t = TERMTEXT_INIT;
    char out[128 + 3];
    size_t len = strlen(s);
    while (len) {
        size_t n = len < 128 ? len : 128;
        shell_ewrite(sh, out, termtext_filter(&t, (const uint8_t *)s, n, out));
        s += n;
        len -= n;
    }
    shell_ewrite(sh, out, termtext_flush(&t, out));
}

// Someone else's text to the command's output, filtered.
static void put_out(shell_t *sh, const char *s) {
    termtext_t t = TERMTEXT_INIT;
    char out[128 + 3];
    size_t len = strlen(s);
    while (len) {
        size_t n = len < 128 ? len : 128;
        shell_write(sh, out, termtext_filter(&t, (const uint8_t *)s, n, out));
        s += n;
        len -= n;
    }
    shell_write(sh, out, termtext_flush(&t, out));
}

// One mail session at a time on the board: a session holds a TLS connection and its heap.
static bool busy;

// --- the login job: connect, log in, log out -----------------------------------------------------

typedef struct login_job login_job_t;

// Work done once logged in (mail folders, ...): called while the session is READY; true when
// finished (the job then logs out). NULL: log in and out only.
typedef bool (*work_fn)(shell_t *sh, login_job_t *j);

struct login_job {
    mail_account_t a;
    bool adding;                        // save the account once the login works
    work_fn work;
    void *work_state;                   // the work's own, freed with the job (HEAP_MAIL)
    char pw[MAIL_PASSWORD_MAX + 1];     // until the session has encoded it
    size_t pw_len;
    tls_conn_t *tls;
    bool started;                       // the session has begun (the connection is ready)
    uint32_t t0;
    mail_session_t s;
};

static int io_read(void *ctx, uint8_t *buf, size_t cap) {
    return tls_read(ctx, buf, cap);
}

static int io_write(void *ctx, const uint8_t *buf, size_t n) {
    return tls_write(ctx, buf, n);
}

static void job_free(login_job_t *j) {
    heap_release(HEAP_MAIL, j->work_state);
    tls_close(j->tls);
    mail_session_wipe(&j->s);
    keyprov_wipe(j, sizeof(*j));
    heap_release(HEAP_MAIL, j);
    busy = false;
}

static void tls_failed(shell_t *sh, login_job_t *j) {
    shell_eprintf(sh, "mail: %s:%u: ", j->a.host, (unsigned)j->a.port);
    put_text(sh, tls_error(j->tls));
    shell_ewrite(sh, "\n", 1);
    const tls_stats_t *ts = tls_stats(j->tls);
    if (ts && ts->untrusted) {
        if (ts->untrusted_issuer[0]) {
            shell_eprintf(sh, "mail: no trusted root for ");
            put_text(sh, ts->untrusted_issuer);
            shell_ewrite(sh, "\n", 1);
        }
        char port[8] = "";                      // tls roots add checks port 443 unless told
        if (j->a.port != 443)
            snprintf(port, sizeof(port), ":%u", (unsigned)j->a.port);
        shell_eprintf(sh, "mail: to trust its root, run 'tls roots add %s%s' on the console "
                          "(man tls)\n", j->a.host, port);
    }
    shell_job_failed(sh);
}

static void logged_in(shell_t *sh, login_job_t *j) {
    uint32_t ms = now_ms() - j->t0;
    if (j->work)
        return;                         // the work said what it found
    if (!j->adding) {
        shell_printf(sh, "mail: %s: logged in to %s as %s and out again (%u ms)\n", j->a.name,
                     j->a.host, j->a.user, (unsigned)ms);
        return;
    }
    const char *err = mail_store_add(&j->a);
    if (err) {
        fail(sh, "mail add", j->a.name, err);
        shell_eprintf(sh, "mail add: the account isn't saved\n");
        return;
    }
    shell_printf(sh, "mail: account '%s' added: logged in to %s as %s (%u ms)\n", j->a.name,
                 j->a.host, j->a.user, (unsigned)ms);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "mail: account %s added (%s, user %s)", j->a.name,
            j->a.host, j->a.user);
}

static bool login_step(shell_t *sh, void *arg, bool cancel) {
    login_job_t *j = arg;
    if (cancel) {
        shell_eprintf(sh, "mail: stopped%s\n", j->adding ? "; the account isn't saved" : "");
        job_free(j);
        return false;
    }
    if (!j->started) {
        tls_state_t st = tls_poll(j->tls);
        if (st == TLS_FAILED || st == TLS_CLOSED) {
            tls_failed(sh, j);
            job_free(j);
            return false;
        }
        if (st != TLS_READY)
            return true;
        // With the clock unset, tls/ accepts a certificate without checking its dates (an
        // expired one too). Good enough for a page, not for sending an app password.
        const tls_stats_t *ts = tls_stats(j->tls);
        if (ts && ts->dates_unchecked) {
            fail(sh, "mail", j->a.name, "the clock isn't set yet, so the server's certificate "
                 "can't be checked; try again once the time is synced (time)");
            job_free(j);
            return false;
        }
        mail_io_t io = {io_read, io_write, j->tls};
        bool ok = mail_session_start(&j->s, &io, j->a.user, j->pw, j->pw_len, now_ms());
        keyprov_wipe(j->pw, sizeof(j->pw));
        j->started = true;
        if (!ok) {
            fail(sh, "mail", j->a.name, mail_session_error(&j->s));
            job_free(j);
            return false;
        }
    }
    if (tls_poll(j->tls) == TLS_FAILED) {
        tls_failed(sh, j);
        job_free(j);
        return false;
    }
    mail_state_t st = mail_session_step(&j->s, now_ms());
    if (st == MAIL_S_READY && (!j->work || j->work(sh, j))) {
        mail_session_logout(&j->s, now_ms());
        st = mail_session_step(&j->s, now_ms());
    }
    if (st != MAIL_S_DONE && st != MAIL_S_FAILED)
        return true;
    if (mail_session_alert(&j->s)[0]) {
        shell_eprintf(sh, "mail: the server says: ");
        put_text(sh, mail_session_alert(&j->s));
        shell_ewrite(sh, "\n", 1);
    }
    if (st == MAIL_S_DONE)
        logged_in(sh, j);
    else
        fail(sh, "mail", j->a.name, mail_session_error(&j->s));
    job_free(j);
    return false;
}

// Start the login job for j (its account and password filled in). Takes j.
static void start_login(shell_t *sh, login_job_t *j) {
    j->t0 = now_ms();
    j->tls = tls_open(j->a.host, j->a.port, NULL, CONNECT_TIMEOUT_MS, TLS_USER);
    if (!j->tls) {
        fail(sh, "mail", j->a.name, "out of memory");
        job_free(j);
        return;
    }
    shell_eprintf(sh, "mail: logging in to %s:%u as %s...\n", j->a.host, (unsigned)j->a.port,
                  j->a.user);
    shell_run_job(sh, login_step, j);
}

static login_job_t *new_job(shell_t *sh, const char *cmd) {
    if (busy) {
        fail(sh, cmd, NULL, "busy: a mail command is running in another shell");
        return NULL;
    }
    login_job_t *j = heap_zalloc(HEAP_MAIL, sizeof(*j));
    if (!j) {
        fail(sh, cmd, NULL, "out of memory");
        return NULL;
    }
    busy = true;
    return j;
}

// --- mail add: the questions ---------------------------------------------------------------------
//
// The answers wait in `form`, not on the heap: a question can be dropped without its answer ever
// coming (the session ends, the console locks), and nothing must be left held then. Only the
// console adds, so one form is enough; a new `mail add` starts it again. The password isn't
// kept here: its answer is sealed into a job at once.

static mail_account_t form;
static char from_prompt[MAIL_USER_MAX + 32];

static char *trim(char *s) {
    while (*s == ' ' || *s == '\t')
        s++;
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = '\0';
    return s;
}

static bool cancelled(shell_t *sh, char *answer) {
    if (answer)
        return false;
    shell_printf(sh, "mail add: cancelled\n");
    memset(&form, 0, sizeof(form));
    return true;
}

static void got_password(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (cancelled(sh, answer))
        return;
    size_t n = strlen(answer);
    login_job_t *j = new_job(sh, "mail add");
    const char *err = NULL;
    if (j) {
        j->a = form;
        err = mailkey_seal(&j->a, answer, n);           // checks it, and seals it for the file
        if (!err) {
            memcpy(j->pw, answer, n);
            j->pw_len = n;
        }
    }
    keyprov_wipe(answer, n);
    memset(&form, 0, sizeof(form));
    if (!j)
        return;
    if (err) {
        fail(sh, "mail add", j->a.name, err);
        job_free(j);
        return;
    }
    j->adding = true;
    start_login(sh, j);
}

static void got_from(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (cancelled(sh, answer))
        return;
    char *v = trim(answer);
    if (strlen(v) > MAIL_FROM_MAX) {
        shell_eprintf(sh, "mail add: at most %d characters\n", MAIL_FROM_MAX);
        shell_ask(sh, from_prompt, false, got_from, NULL);
        return;
    }
    strcpy(form.from, *v ? v : form.user);
    const char *err = mail_account_check(&form);
    if (err) {
        shell_eprintf(sh, "mail add: %s\n", err);
        shell_ask(sh, from_prompt, false, got_from, NULL);
        return;
    }
    shell_printf(sh, "The app password is sealed for this board and kept on the card.\n");
    shell_ask(sh, "App password: ", true, got_password, NULL);
}

static void got_user(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (cancelled(sh, answer))
        return;
    char *v = trim(answer);
    bool ok = *v && strlen(v) <= MAIL_USER_MAX;
    for (const char *p = v; ok && *p; p++)
        ok = *p > ' ' && *p <= '~';
    if (!ok) {
        shell_eprintf(sh, "mail add: a user name is 1-%d printable characters without spaces\n",
                      MAIL_USER_MAX);
        shell_ask(sh, "User name: ", false, got_user, NULL);
        return;
    }
    strcpy(form.user, v);
    snprintf(from_prompt, sizeof(from_prompt), "From address [%s]: ", form.user);
    shell_ask(sh, from_prompt, false, got_from, NULL);
}

static void got_port(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (cancelled(sh, answer))
        return;
    char *v = trim(answer);
    unsigned port = 993;
    if (*v) {
        char *end;
        unsigned long p = strtoul(v, &end, 10);
        if (*end || p == 0 || p > 65535 || *v < '1' || *v > '9') {
            shell_eprintf(sh, "mail add: a port is 1-65535\n");
            shell_ask(sh, "Port [993]: ", false, got_port, NULL);
            return;
        }
        port = (unsigned)p;
    }
    form.port = (uint16_t)port;
    shell_ask(sh, "User name: ", false, got_user, NULL);
}

static void got_host(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (cancelled(sh, answer))
        return;
    char *v = trim(answer);
    for (char *p = v; *p; p++)
        if (*p >= 'A' && *p <= 'Z')
            *p = (char)(*p - 'A' + 'a');
    if (!mail_host_ok(v)) {
        shell_eprintf(sh, "mail add: a host name is letters, digits, '-' and '.', 1-%d "
                          "(imap.gmail.com)\n", MAIL_HOST_MAX);
        shell_ask(sh, "IMAP server: ", false, got_host, NULL);
        return;
    }
    strcpy(form.host, v);
    shell_ask(sh, "Port [993]: ", false, got_port, NULL);
}

static void mail_add(shell_t *sh, const char *name) {
    if (!sh->io->admin) {
        fail(sh, "mail add", NULL, "only on the serial console (the password is typed there)");
        return;
    }
    if (!mail_name_ok(name)) {
        fail(sh, "mail add", name, "an account name is 1-16 of a-z, 0-9 and '-'");
        return;
    }
    const char *why = mailkey_unavailable();
    if (why) {
        fail(sh, "mail add", NULL, why);
        return;
    }
    if (mail_store_exists(name)) {
        fail(sh, "mail add", name, "the account exists (mail remove it first)");
        return;
    }
    if (busy) {                                 // checked again when the password is in
        fail(sh, "mail add", NULL, "busy: a mail command is running in another shell");
        return;
    }
    memset(&form, 0, sizeof(form));
    strcpy(form.name, name);
    form.cap = MAIL_CAP_DEFAULT;
    shell_ask(sh, "IMAP server: ", false, got_host, NULL);
}

// --- mail folders: LIST, then STATUS for each folder that holds mail -------------------------------
//
// Only the network: nothing is written to the card. The names are mapped as sync will keep them
// (mail/folder.h), so a folder that can't be kept is named now, with why.

#define FOLDERS_MAX      200
#define FOLDER_NAMES_MAX 8192

typedef struct {
    uint16_t off, len;                  // its name (as sent) in names[]
    unsigned attrs;                     // IMAP_LIST_*
    char delim;
    bool cut;                           // the server's name was longer than the parser keeps
    bool has_status;
    uint32_t messages, unseen;
    const char *why;                    // why it can't be kept on the card, or NULL
    char mapped[MAIL_FOLDER_MAX + 1];
} folder_t;

typedef struct {
    unsigned phase;                     // 0: LIST to send, 1: LIST out, 2: STATUSes, 3: done
    unsigned n, next, cur;
    unsigned dropped;                   // more than FOLDERS_MAX, or names past the buffer
    folder_t f[FOLDERS_MAX];
    char names[FOLDER_NAMES_MAX];
    size_t used;
} folders_t;

static const char same_case[] = "the same name as another folder apart from case (FAT can't keep "
                                "both)";

static void folders_list(void *ctx, unsigned attrs, char delim, const char *name, size_t n,
                         bool cut) {
    folders_t *fs = ctx;
    if (fs->phase != 1)
        return;                         // only LIST's answer
    if (fs->n >= FOLDERS_MAX || n > sizeof(fs->names) - fs->used) {
        fs->dropped++;
        return;
    }
    folder_t *f = &fs->f[fs->n++];
    memset(f, 0, sizeof(*f));
    f->off = (uint16_t)fs->used;
    f->len = (uint16_t)n;
    f->attrs = attrs;
    f->delim = delim;
    f->cut = cut;
    memcpy(fs->names + fs->used, name, n);
    fs->used += n;
}

static void folders_item(void *ctx, const char *mailbox, const char *item, uint64_t value) {
    folders_t *fs = ctx;
    if (fs->phase != 2 || fs->cur >= fs->n)
        return;
    // One STATUS is out at a time (the session takes no command while BUSY), about fs->cur; an
    // answer naming another mailbox isn't counted.
    folder_t *f = &fs->f[fs->cur];
    bool inbox = f->len == 5 && !strncasecmp(fs->names + f->off, "INBOX", 5) &&
                 !strcasecmp(mailbox, "INBOX");     // INBOX has no case (RFC 3501 §5.1)
    if (!inbox && (strlen(mailbox) != f->len || memcmp(mailbox, fs->names + f->off, f->len) != 0))
        return;
    uint32_t v = value > UINT32_MAX ? UINT32_MAX : (uint32_t)value;
    if (!strcmp(item, "MESSAGES"))
        f->messages = v, f->has_status = true;
    else if (!strcmp(item, "UNSEEN"))
        f->unseen = v;
}

static const imap_handler_t folders_handler = {.list = folders_list, .status_item = folders_item};

static bool holds_mail(const folder_t *f) {
    return !(f->attrs & (IMAP_LIST_NOSELECT | IMAP_LIST_NONEXISTENT));
}

// Map every name; mark both of any pair FAT would take for one.
static void folders_map(folders_t *fs) {
    for (unsigned i = 0; i < fs->n; i++) {
        folder_t *f = &fs->f[i];
        f->why = f->cut ? "the server's name is too long"
                        : mail_folder_map(fs->names + f->off, f->len, f->delim, f->mapped,
                                          sizeof(f->mapped));
    }
    for (unsigned i = 0; i < fs->n; i++)
        for (unsigned k = i + 1; k < fs->n; k++)
            if (!fs->f[i].why && !fs->f[k].why &&
                mail_folder_same(fs->f[i].mapped, fs->f[k].mapped))
                fs->f[i].why = fs->f[k].why = same_case;
}

static const char *special(unsigned attrs) {
    return attrs & IMAP_LIST_SENT ? "sent" : attrs & IMAP_LIST_DRAFTS ? "drafts"
         : attrs & IMAP_LIST_TRASH ? "trash" : attrs & IMAP_LIST_JUNK ? "junk"
         : attrs & IMAP_LIST_ARCHIVE ? "archive" : attrs & IMAP_LIST_ALL ? "all mail"
         : attrs & IMAP_LIST_FLAGGED ? "flagged" : NULL;
}

static void folders_print(shell_t *sh, login_job_t *j, folders_t *fs) {
    shell_printf(sh, "%s (%s): %u folder(s)\n", j->a.name, j->a.host, fs->n);
    shell_printf(sh, "messages  unseen  folder\n");
    for (unsigned i = 0; i < fs->n; i++) {
        folder_t *f = &fs->f[i];
        char num[2][12] = {"-", "-"};
        if (f->has_status) {
            snprintf(num[0], sizeof(num[0]), "%u", (unsigned)f->messages);
            snprintf(num[1], sizeof(num[1]), "%u", (unsigned)f->unseen);
        }
        shell_printf(sh, "%8s  %6s  ", num[0], num[1]);
        char shown[IMAP_TOKEN_MAX * 3 + 1];
        mail_folder_display(fs->names + f->off, f->len, shown, sizeof(shown));
        put_out(sh, shown);
        const char *sp = special(f->attrs);
        if (sp)
            shell_printf(sh, "  (%s)", sp);
        if (!holds_mail(f))
            shell_printf(sh, "  (holds only folders)");
        else if (f->why)
            shell_printf(sh, "  (not kept on the card: %s)", f->why);
        shell_printf(sh, "\n");
    }
    if (fs->dropped)
        shell_printf(sh, "(%u more not shown: at most %d folders)\n", fs->dropped, FOLDERS_MAX);
}

static bool folders_work(shell_t *sh, login_job_t *j) {
    folders_t *fs = j->work_state;
    if (fs->phase == 0) {
        mail_session_handler(&j->s, &folders_handler, fs);
        imap_cmd_t *c = mail_session_command(&j->s, "LIST");
        if (!c) {
            fail(sh, "mail folders", j->a.name, "the session isn't ready for LIST");
            return true;
        }
        imap_cmd_string(c, "", 0);
        imap_cmd_string(c, "*", 1);
        fs->phase = 1;
        return !mail_session_send(&j->s, now_ms());
    }
    if (fs->phase == 1) {
        if (mail_session_result(&j->s) != IMAP_OK) {
            fail(sh, "mail folders", j->a.name, mail_session_text(&j->s));
            return true;
        }
        folders_map(fs);
        fs->phase = 2;
        fs->next = 0;
    } else if (fs->phase == 2 && mail_session_result(&j->s) != IMAP_OK) {
        fs->f[fs->cur].has_status = false;  // a folder that went away meanwhile: shown as "-"
    }
    while (fs->next < fs->n && !holds_mail(&fs->f[fs->next]))
        fs->next++;
    if (fs->next < fs->n) {
        fs->cur = fs->next++;
        folder_t *f = &fs->f[fs->cur];
        imap_cmd_t *c = mail_session_command(&j->s, "STATUS");
        if (!c) {                               // only when not READY: can't happen here
            fail(sh, "mail folders", j->a.name, "the session isn't ready for STATUS");
            return true;
        }
        imap_cmd_string(c, fs->names + f->off, f->len);
        imap_cmd_raw(c, "(MESSAGES UNSEEN)");
        return !mail_session_send(&j->s, now_ms());
    }
    fs->phase = 3;
    folders_print(sh, j, fs);
    return true;
}

static void mail_folders(shell_t *sh, const char *name) {
    login_job_t *j = new_job(sh, "mail folders");
    if (!j)
        return;
    const char *err = mail_store_load(name, &j->a);
    if (!err)
        err = mailkey_open(&j->a, j->pw, sizeof(j->pw));
    if (!err && !(j->work_state = heap_zalloc(HEAP_MAIL, sizeof(folders_t))))
        err = "out of memory";
    if (err) {
        fail(sh, "mail folders", name, err);
        job_free(j);
        return;
    }
    j->pw_len = strlen(j->pw);
    j->work = folders_work;
    start_login(sh, j);
}

// --- mail check, accounts, remove ----------------------------------------------------------------

static void mail_check(shell_t *sh, const char *name) {
    login_job_t *j = new_job(sh, "mail check");
    if (!j)
        return;
    const char *err = mail_store_load(name, &j->a);
    if (!err)
        err = mailkey_open(&j->a, j->pw, sizeof(j->pw));
    if (err) {
        fail(sh, "mail check", name, err);
        job_free(j);
        return;
    }
    j->pw_len = strlen(j->pw);
    start_login(sh, j);
}

typedef struct {
    shell_t *sh;
    unsigned n;
} list_ctx_t;

static void list_one(const char *name, const mail_account_t *a, const char *err, void *arg) {
    list_ctx_t *c = arg;
    c->n++;
    if (!a) {
        shell_printf(c->sh, "%-16s  (unreadable: %s)\n", name, err);
        return;
    }
    char pw[MAIL_PASSWORD_MAX + 1];
    const char *closed = mailkey_open(a, pw, sizeof(pw));  // does it open? never shown
    keyprov_wipe(pw, sizeof(pw));
    shell_printf(c->sh, "%-16s  %s:%u  user %s  from %s  keep %u%s\n", a->name, a->host,
                 (unsigned)a->port, a->user, a->from, a->cap,
                 closed ? "  (password won't open: add the account again)" : "");
}

static void mail_accounts(shell_t *sh) {
    list_ctx_t c = {sh, 0};
    const char *err = mail_store_each(list_one, &c);
    if (err && err[0]) {
        fail(sh, "mail accounts", NULL, err);
        return;
    }
    if (c.n == 0)
        shell_printf(sh, "no accounts (mail add <name> on the console)\n");
    else if (c.n == MAIL_ACCOUNTS_MAX)
        shell_printf(sh, "(the first %d files; there may be more in %s)\n", MAIL_ACCOUNTS_MAX,
                     MAIL_ACCTS_DIR);
}

static char remove_name[MAIL_NAME_MAX + 1];     // the account a `mail remove` question is about

static void confirm_remove(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    const char *name = remove_name;
    if (answer && (!strcmp(trim(answer), "y") || !strcmp(trim(answer), "yes"))) {
        const char *err = mail_store_remove(name);
        if (err)
            fail(sh, "mail remove", name, err);
        else {
            shell_printf(sh, "mail: account '%s' removed\n", name);
            log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "mail: account %s removed", name);
        }
    } else {
        shell_printf(sh, "mail remove: nothing removed\n");
    }
}

static void mail_remove(shell_t *sh, const char *name) {
    if (!sh->io->admin) {
        fail(sh, "mail remove", NULL, "only on the serial console");
        return;
    }
    if (!mail_store_exists(name)) {
        fail(sh, "mail remove", name, "no such account");
        return;
    }
    static char prompt[80];
    strcpy(remove_name, name);              // mail_store_exists() checked the name
    snprintf(prompt, sizeof(prompt), "Remove account '%s' (its mail on the card stays)? [y/N] ",
             name);
    shell_ask(sh, prompt, false, confirm_remove, NULL);
}

static void usage(shell_t *sh) {
    shell_eprintf(sh, "usage: mail accounts | mail add <name> | mail check <name> | "
                      "mail folders <name> | mail remove <name>\n");
    shell_job_failed(sh);
}

static void run_mail(shell_t *sh, int argc, char **argv) {
    const char *sub = argc > 1 ? argv[1] : "";
    if (!strcmp(sub, "accounts") && argc == 2)
        mail_accounts(sh);
    else if (!strcmp(sub, "add") && argc == 3)
        mail_add(sh, argv[2]);
    else if (!strcmp(sub, "check") && argc == 3)
        mail_check(sh, argv[2]);
    else if (!strcmp(sub, "remove") && argc == 3)
        mail_remove(sh, argv[2]);
    else if (!strcmp(sub, "folders") && argc == 3)
        mail_folders(sh, argv[2]);
    else
        usage(sh);
}

// Tab: the account names on the card.
static void tab_accounts(shell_t *sh, shell_value_fn fn, void *arg) {
    (void)sh;
    if (!sdcard_mounted())
        return;
    DIR d;
    FILINFO fi;
    if (f_opendir(&d, MAIL_ACCTS_DIR) != FR_OK)
        return;
    while (f_readdir(&d, &fi) == FR_OK && fi.fname[0])
        if (!(fi.fattrib & AM_DIR) && mail_name_ok(fi.fname))
            fn(fi.fname, NULL, arg);
    f_closedir(&d);
}

static const shell_values_t account_names = SHELL_VALUES_INIT(tab_accounts);

static const shell_word_t mail_words[] = {
    {"accounts", NULL, 0},
    {"add", NULL, SHELL_ADMIN},
    {"check", SHELL_VALUES_OF(account_names), 0},
    {"folders", SHELL_VALUES_OF(account_names), 0},
    {"remove", SHELL_VALUES_OF(account_names), SHELL_ADMIN},
    {NULL, NULL, 0},
};

const shell_cmd_t mail_commands[] = {
    {"mail", NULL, run_mail, mail_words, 0},
    {0},
};

void mail_help(shell_t *sh) {
    shell_printf(sh, "mail accounts     mail accounts on the card (mail add|check|remove <name>)\n");
    shell_printf(sh, "mail folders <name>  an account's folders, with message counts\n");
}
