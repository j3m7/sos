// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// mail compose, mail drafts, mail send (see mail_send.h; docs/design/email-send.md).
//
// mail send runs in three parts:
//   1. a job builds the message (outbox.h) without a connection, then shows the envelope and the
//      body's first lines and asks "Send? Type yes:" (in every shell, D2). The question is bound
//      to the build's envelope and the .eml's SHA-256 held in RAM (§7), not to the files.
//   2. on "yes", a job connects to the SMTP server (implicit TLS), logs in, sends the .eml (its
//      bytes hashed again on the way; no final dot if they aren't the confirmed ones), QUITs.
//   3. the outcome settles the files (outbox_settle()) and is said plainly: sent, not sent (with
//      the server's refusal), or "may have been sent: check Sent before sending again".
// The mail lock is held while the card or the connection is in use, not while the question
// waits: a question that is never answered holds nothing but its own block, freed by the next.
//
// Every file call goes through the file layer (src/fs) as the account's owner (mail_ref_t's
// credential: the user's own for their account, whoever typed the command), taken once when the
// work starts and kept with it: in the question (pending_t) and the send that follows for mail
// send, in the job for mail reply. Drafts, their marks and the outbox are mail data in the
// owner's /var/mail/<uid> (stage.h's /var/tmp/<uid> for the staged writes).

#include "mail/mail_send.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "pico/time.h"

#include "core/cardpaths.h"
#include "core/heap.h"
#include "core/heaptag.h"
#include "core/keyprov.h"
#include "core/log.h"
#include "core/random.h"
#include "files/bigjob.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "files/stage.h"
#include "fs/fs.h"
#include "mail/account.h"
#include "mail/answered.h"
#include "mail/change.h"
#include "mail/draft.h"
#include "mail/header.h"
#include "mail/mail_cmd.h"
#include "mail/mail_net.h"
#include "mail/mail_read.h"
#include "mail/maildir.h"
#include "mail/mailkey.h"
#include "mail/mime_view.h"
#include "mail/imap.h"
#include "mail/outbox.h"
#include "mail/reply.h"
#include "mail/smtp.h"
#include "mail/smtp_conn.h"
#include "mail/store.h"
#include "mail/sync.h"
#include "shell/termtext.h"
#include "time/timesync.h"
#include "time/tzshow.h"
#include "tls/tls.h"
#include "tls/tls_admit.h"

_Static_assert(DRAFT_RCPT_MAX <= SMTP_RCPT_MAX, "every recipient a draft holds fits the engine");

#include "edit/edit.h"

#define CONNECT_TIMEOUT_MS 20000
#define DRAFTS_LISTED      100

static uint32_t now_ms(void) {
    return (uint32_t)to_ms_since_boot(get_absolute_time());
}

// The send's time limit (MAIL_SEND_TIME_LIMIT_MS). A test build can shorten it, to see a board
// send stop on it: -DSOS_TEST_MAIL_SEND_LIMIT_S=<seconds> (CMakeLists.txt).
static uint32_t send_limit_ms(void) {
#ifdef SOS_TEST_MAIL_SEND_LIMIT_S
    return (uint32_t)SOS_TEST_MAIL_SEND_LIMIT_S * 1000u;
#else
    return MAIL_SEND_TIME_LIMIT_MS;
#endif
}

static void fail(shell_t *sh, const char *cmd, const char *what, const char *why) {
    if (what)
        shell_eprintf(sh, "%s: %s: %s\n", cmd, what, why);
    else
        shell_eprintf(sh, "%s: %s\n", cmd, why);
    shell_job_failed(sh);
}

// Someone else's text (a draft's, a server's), filtered for the terminal.
static void put_text(shell_t *sh, const char *s) {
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

bool mail_draft_name_ok(const char *name) {
    size_t n = strlen(name);
    if (n == 0 || n > MAIL_DRAFT_NAME_MAX)
        return false;
    for (size_t i = 0; i < n; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_'))
            return false;
    }
    return true;
}

static bool draft_dir(const mail_ref_t *ref, char *out, size_t cap) {
    return mail_path(MAIL_P_DRAFTS, ref, NULL, out, cap);
}

static bool draft_file(const mail_ref_t *ref, const char *draft, char *out, size_t cap) {
    return mail_path(MAIL_P_DRAFTS, ref, draft, out, cap);
}

// Each directory of p that isn't there, made as `who`. A name that is there already is passed
// (FS_EXIST: the backend says so before it tests the directory's rights; a refusal, FS_ACCES, is a
// directory on the way that `who` may not enter, or one it may not write). (files_make_dirs()'s
// rule, but a file in the way passes here as it did: the draft's write then fails on it.)
static fs_err_t make_dirs(const fs_cred_t *who, const char *p) {
    char buf[OUTBOX_PATH_MAX];
    size_t n = strlen(p);
    if (n >= sizeof(buf))
        return FS_INVAL;
    memcpy(buf, p, n + 1);
    for (size_t i = 1; i <= n; i++) {
        if (buf[i] != '/' && buf[i] != '\0')
            continue;
        char c = buf[i];
        buf[i] = '\0';
        fs_err_t err = fs_mkdir(who, buf);
        buf[i] = c;
        if (err != FS_OK && err != FS_EXIST)
            return err;
    }
    return FS_OK;
}

// Up to `cap` bytes from the start of `path` into buf (*got), read as `who`. False if it can't be
// opened; else *read_err is the read's result. The handle on its own frame (noinline), off its
// callers'.
static __attribute__((noinline)) bool read_start(const fs_cred_t *who, const char *path, void *buf,
                                                 size_t cap, size_t *got, fs_err_t *read_err) {
    fs_file_t f;
    *got = 0;
    if (fs_open(&f, who, path, FS_O_READ) != FS_OK)
        return false;
    *read_err = fs_read(&f, buf, cap, got);
    fs_close(&f);
    return true;
}

// `path` made as a new empty file (FS_O_EXCL), as `who`: false if it exists or can't be made. The
// handle on its own frame (noinline).
static __attribute__((noinline)) bool made_new(const fs_cred_t *who, const char *path) {
    fs_file_t f;
    if (fs_open(&f, who, path, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL) != FS_OK)
        return false;
    fs_close(&f);
    return true;
}

// The account the shell names with `spec`, checked: NULL and *a (and its owner's reference in
// *ref), or why not (said already).
static bool load_account(shell_t *sh, const char *cmd, const char *spec, mail_ref_t *ref,
                         mail_account_t *a) {
    if (!mail_ref_for(sh, cmd, spec, ref) || !sdcard_mount(sh))
        return false;
    const char *err = mail_store_load(ref, a);
    if (err) {
        fail(sh, cmd, spec, err);
        return false;
    }
    return true;
}

// The account is there and readable: loaded into a block for the call only, wiped. False after
// saying why.
static bool account_there(shell_t *sh, const char *cmd, const char *name, mail_ref_t *ref) {
    char why[128];
    if (mail_account_admission(why, sizeof(why))) {
        fail(sh, cmd, name, why);
        return false;
    }
    // secret (psram.md §3.3)
    mail_account_t *a = heap_alloc_or_reclaim_in(HEAP_MAIL, HEAP_INTERNAL, sizeof(*a));
    if (!a) {
        fail(sh, cmd, name, "out of memory");
        return false;
    }
    bool ok = load_account(sh, cmd, name, ref, a);
    keyprov_wipe(a, sizeof(*a));            // it only had to exist: no sealed blob left about
    heap_release(HEAP_MAIL, a);
    return ok;
}

// An account loaded for one call: wiped and given back.
static void account_give(mail_account_t *a) {
    keyprov_wipe(a, sizeof(*a));
    heap_release(HEAP_MAIL, a);
}

// <draft>.re: the reply mark beside a draft (mail/reply.h).
static bool mark_of(const char *draft_path, char *out, size_t cap) {
    int k = snprintf(out, cap, "%s.re", draft_path);
    return k > 0 && (size_t)k < cap;
}

// The first free "draft-<k>" (k 1-99) of the account, into name. NULL, or why not (name is then
// empty). With `reserve`, the name is taken at once with an empty file (FS_O_EXCL): a draft
// written over several steps (mail reply) can't meet another shell's `mail compose` picking the
// same name. An empty draft-<k> already there is such a placeholder that a reset left (#526,
// F031), and is taken again: mail reply holds the mail lock, so no other reply is filling it.
static const char *pick_draft_name(const fs_cred_t *who, const mail_ref_t *account,
                                   char name[MAIL_DRAFT_NAME_MAX + 1], bool reserve) {
    fs_stat_t *st = heap_alloc_or_reclaim(HEAP_MAIL, sizeof(*st));  // off the stack
    if (!st) {
        name[0] = '\0';
        return "out of memory";
    }
    char path[OUTBOX_PATH_MAX];
    bool found = false;
    for (unsigned k = 1; k < 100 && !found; k++) {
        snprintf(name, MAIL_DRAFT_NAME_MAX + 1, "draft-%u", k);
        if (!draft_file(account, name, path, sizeof(path)))
            continue;
        if (!reserve) {
            found = fs_stat(who, path, st) != FS_OK;
            continue;
        }
        if (made_new(who, path))
            found = true;
        else
            found = fs_stat(who, path, st) == FS_OK && st->size == 0 &&
                    st->kind != FS_KIND_DIR;
    }
    heap_release(HEAP_MAIL, st);
    if (found)
        return NULL;
    name[0] = '\0';
    return "99 drafts already: send or remove some";
}

// As pick_draft_name(), the failure said as `cmd`'s.
static bool new_draft_name(shell_t *sh, const fs_cred_t *who, const char *cmd,
                           const mail_ref_t *account, const char *spec,
                           char name[MAIL_DRAFT_NAME_MAX + 1], bool reserve) {
    const char *why = pick_draft_name(who, account, name, reserve);
    if (why)
        fail(sh, cmd, spec, why);
    return why == NULL;
}

// --- mail compose --------------------------------------------------------------------------------

static const char draft_template[] = "To: \nCc: \nBcc: \nSubject: \n\n";

typedef struct {
    fs_stat_t fi;
    stage_t st;
} compose_work_t;

// The draft file `draft` (a new draft-<k> when NULL) of the account, made from the template if
// it isn't there, its path into `path`. NULL, or why not, with `what` the thing it is about (the
// account or the draft's name: "mail compose: <what>: <why>").
static const char *compose_draft(const fs_cred_t *who, const mail_ref_t *account, const char *spec,
                                 const char *draft, compose_work_t *w, char path[OUTBOX_PATH_MAX],
                                 const char **what, char name[MAIL_DRAFT_NAME_MAX + 1]) {
    char dir[OUTBOX_PATH_MAX];
    *what = spec;
    if (!draft_dir(account, dir, sizeof(dir)))
        return "the path is too long";
    if (draft) {
        snprintf(name, MAIL_DRAFT_NAME_MAX + 1, "%s", draft);
    } else {
        const char *why = pick_draft_name(who, account, name, false);
        if (why)
            return why;
    }
    *what = name;
    if (!draft_file(account, name, path, OUTBOX_PATH_MAX))
        return "the path is too long";
    if (fs_stat(who, path, &w->fi) != FS_OK) {
        char mark[OUTBOX_PATH_MAX + 4];
        // A removed draft's.
        if (mark_of(path, mark, sizeof(mark)) && fs_remove(who, mark) == FS_OK)
            log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE,
                    "mail compose: %s: a reply mark left by a draft no longer there was removed "
                    "(its message isn't marked \\Answered)", name);
        outbox_unmark(who, path);
        fs_err_t err = make_dirs(who, dir);
        if (err == FS_OK)
            err = stage_open(&w->st, who, path);
        if (err == FS_OK) {
            size_t wr = 0;
            err = fs_write(&w->st.f, draft_template, sizeof(draft_template) - 1, &wr);
            if (err == FS_OK && wr != sizeof(draft_template) - 1)
                err = FS_NOSPC;
            if (err == FS_OK)
                err = stage_commit(&w->st);
            else
                stage_abort(&w->st);
        }
        if (err != FS_OK)
            return "the draft can't be written";
    }
    return NULL;
}

// What the draft's name says against it: NULL, or why, and `what` the one it is about.
static const char *compose_names(const char *draft, const char **what) {
    if (draft && !mail_draft_name_ok(draft)) {
        *what = draft;
        return "a draft's name is 1-32 of a-z, 0-9, '-' and '_'";
    }
    return NULL;
}

// The account is there and readable: NULL, or why not. As account_there(), without a word.
static const char *account_why(const mail_ref_t *ref) {
    static char no[128];                    // returned: the main loop's, one call at a time
    if (mail_account_admission(no, sizeof(no)))
        return no;
    // secret (psram.md §3.3)
    mail_account_t *a = heap_alloc_or_reclaim_in(HEAP_MAIL, HEAP_INTERNAL, sizeof(*a));
    if (!a)
        return "out of memory";
    const char *err = mail_store_load(ref, a);
    keyprov_wipe(a, sizeof(*a));
    heap_release(HEAP_MAIL, a);
    return err;
}

// compose_draft() with its work space: the draft made, its path into `path`. NULL, or why not;
// *what as there, which may point into `name`, the caller's room for the draft's name.
static const char *compose_make(const fs_cred_t *who, const mail_ref_t *account, const char *spec,
                                const char *draft, char path[OUTBOX_PATH_MAX], const char **what,
                                char name[MAIL_DRAFT_NAME_MAX + 1]) {
    *what = spec;
    // Off the stack; small (680 B), so SRAM: it embeds a file handle (fs.h FS_HEAP_FILES).
    compose_work_t *w = heap_alloc_or_reclaim_in(HEAP_MAIL, HEAP_INTERNAL, sizeof(*w));
    if (!w)
        return "out of memory";
    const char *why = compose_draft(who, account, spec, draft, w, path, what, name);
    heap_release(HEAP_MAIL, w);
    return why;
}

const char *mail_compose_make(shell_t *sh, const char *account, const char *draft,
                              char path[OUTBOX_PATH_MAX]) {
    const char *what;
    char name[MAIL_DRAFT_NAME_MAX + 1];
    const char *why = compose_names(draft, &what);
    if (why)
        return why;
    mail_ref_t ref;
    if ((why = mail_ref_resolve(sh, account, &ref)) != NULL)
        return why;
    if (!sdcard_mount(NULL))
        return "the card isn't mounted (sd mount)";
    why = account_why(&ref);
    return why ? why : compose_make(ref.who, &ref, account, draft, path, &what, name);
}

void mail_compose_cmd(shell_t *sh, const char *account, const char *draft) {
    char path[OUTBOX_PATH_MAX], name_buf[MAIL_DRAFT_NAME_MAX + 1];
    const char *what;
    const char *why = compose_names(draft, &what);
    mail_ref_t ref;
    if (!why && !account_there(sh, "mail compose", account, &ref))
        return;                                 // said
    if (!why)
        why = compose_make(ref.who, &ref, account, draft, path, &what, name_buf);
    if (why) {
        fail(sh, "mail compose", what, why);
        return;
    }
    const char *name = strrchr(path, '/') + 1;
    shell_printf(sh, "draft %s: %s\nsend it with: mail send %s %s\n", name, path, account, name);
    char cmd[] = "edit";
    char *argv[] = {cmd, path, NULL};
    edit_command(sh, 2, argv);
}

// --- mail drafts ---------------------------------------------------------------------------------

typedef struct {
    draft_t d;
    draft_rcpt_t rcpt[2];               // the first, and the others in turn (draft_init())
    char buf[512];
    char path[OUTBOX_PATH_MAX];
} drafts_work_t;

// One draft's line: name, size, first recipient, subject (or why it can't be sent). On its own
// frame (noinline), with the draft's handle: off mail_drafts_cmd()'s.
static __attribute__((noinline)) void draft_line(shell_t *sh, drafts_work_t *w,
                                                 const fs_cred_t *who, const mail_ref_t *account,
                                                 const fs_stat_t *fi) {
    if (!draft_file(account, fi->name, w->path, sizeof(w->path)))
        return;
    fs_file_t f;
    draft_init(&w->d, w->rcpt, 2, NULL, NULL);
    bool ok = fs_open(&f, who, w->path, FS_O_READ) == FS_OK;
    if (ok) {
        size_t got = 0;
        // The header block is all this shows: 4 KB at most, then the parse stops at the body.
        while (fs_read(&f, w->buf, sizeof(w->buf), &got) == FS_OK && got &&
               draft_feed(&w->d, w->buf, got) && !w->d.in_body) {
        }
        fs_close(&f);
        ok = !w->d.failed && w->d.in_body;
        if (ok && w->d.nrcpt == 0) {
            ok = false;
            snprintf(w->d.error, sizeof(w->d.error), "no recipient yet");
        }
    }
    shell_printf(sh, "%-12s %6lu  ", fi->name, (unsigned long)fi->size);
    if (fi->size == 0) {                    // a reply's placeholder a reset left (#526)
        shell_printf(sh, "(empty: the next mail reply reuses it)");
    } else if (!ok) {
        shell_printf(sh, "(not sendable: ");
        if (w->d.error_line)
            shell_printf(sh, "line %u: ", w->d.error_line);
        put_text(sh, w->d.error[0] ? w->d.error : "can't be read");
        shell_printf(sh, ")");
    } else {
        shell_printf(sh, "to %s", w->d.rcpt[0].addr);
        if (w->d.nrcpt > 1)
            shell_printf(sh, " +%u", w->d.nrcpt - 1);
        shell_printf(sh, "  ");
        put_text(sh, w->d.subject[0] ? w->d.subject : "(no subject)");
    }
    if (outbox_maybe_sent(who, w->path))
        shell_printf(sh, "  [may have been sent]");
    shell_printf(sh, "\n");
}

void mail_drafts_cmd(shell_t *sh, const char *account) {
    mail_ref_t ref;
    // The listing's block, more than the account's before it; the pool's: only that one's asked.
    size_t sram = mail_files_sram(sizeof(drafts_work_t));
    char why[128];
    if (sram && mail_admission(sram + heap_reserve(), sram, "to list the drafts", why,
                               sizeof(why))) {
        fail(sh, "mail drafts", NULL, why);
        return;
    }
    if (!account_there(sh, "mail drafts", account, &ref))
        return;
    const fs_cred_t *who = ref.who;
    char dir[OUTBOX_PATH_MAX];
    fs_dir_t d;
    if (!draft_dir(&ref, dir, sizeof(dir)) || fs_opendir(&d, who, dir) != FS_OK) {
        shell_printf(sh, "no drafts (mail compose %s)\n", account);
        return;
    }
    // fs_read()'s buffer: FS_HEAP_FILES, no reserve as before (fs/fs.h). A draft's text is not a
    // secret (user, 2026-12-18; psram.md §3.3), so the wipe stays but no longer keeps it in SRAM.
    drafts_work_t *w = fs_files_alloc(HEAP_MAIL, sizeof(*w));
    if (!w) {
        fs_closedir(&d);
        fail(sh, "mail drafts", NULL, "out of memory");
        return;
    }
    fs_stat_t fi;
    unsigned n = 0;
    while (n < DRAFTS_LISTED && fs_readdir(&d, &fi) == FS_OK && fi.name[0]) {
        if (fi.kind == FS_KIND_DIR || !mail_draft_name_ok(fi.name))
            continue;                       // a ".maybe" mark, or someone else's file
        draft_line(sh, w, who, &ref, &fi);
        n++;
    }
    fs_closedir(&d);
    keyprov_wipe(w, sizeof(*w));
    heap_release(HEAP_MAIL, w);
    if (n == 0)
        shell_printf(sh, "no drafts (mail compose %s)\n", account);
}

// --- mail send -----------------------------------------------------------------------------------

// What the question is bound to: the account, the draft, and the build's envelope and hash.
typedef struct {
    mail_account_t a;
    mail_ref_t ref;                     // whose it is, and the owner's credential (below)
    char draft_path[OUTBOX_PATH_MAX];
    outbox_env_t env;
    uint32_t seq;                       // which question this is (the answer must name it)
    const shell_t *sh;                  // the shell it was asked in
    const fs_cred_t *who;               // the account's owner's, from the build: every file call of
                                        //   the build, the question and the send that follows
    fs_card_t gen;                      // fs_card_id() at the build: the card it's on
} pending_t;

static pending_t *pending;              // the one question waiting (HEAP_MAIL), or NULL
static uint32_t pending_seq;            // the last question's number

// Whether p's files are on the card now in (not another card, nor the same one mounted again).
static bool same_card(const pending_t *p) {
    fs_card_t now = fs_card_id();           // 0: none mounted
    return now && now == p->gen;
}

// A question replaced or never answered: its .eml is the record of nothing sent.
static void drop_pending(void) {
    if (!pending)
        return;
    if (same_card(pending))
        (void)fs_remove(pending->who, pending->env.eml);
    keyprov_wipe(pending, sizeof(*pending));
    heap_release(HEAP_MAIL, pending);
    pending = NULL;
}

typedef struct {
    pending_t *p;                       // owned from the build on
    outbox_build_t *b;
    mail_send_ready_fn ready;           // told when the build is done (the question's turn)
    void *ready_arg;
    // The send.
    tls_conn_t *tls;
    smtp_t *m;
    starttls_t *clear;                  // smtp_conn_poll()'s
    outbox_source_t *src;
    bool started, sending, settled;
    const char *why;                    // why not sent, when no server refusal says it
    uint32_t t0;
    uint32_t read_by_ms;                // now_ms() when the open source's time is up (#941)
    const void *big;                    // its bigjob owner, from its start (shell_job_owner())
    // The copy in Sent (sent=append, §5.3): after SMTP, an IMAP session (one connection at a
    // time) that finds the folder LIST marks \Sent and APPENDs the .eml there.
    bool append_due;
    mail_session_t *imap;
    bool imap_started, listing, appending;
    char sent_box[IMAP_TOKEN_MAX + 1];
    size_t sent_len;
    // A sent reply's \Answered (answered()): due from the outcome, done once the SMTP connection
    // is closed (#915). The mark's text and fields here, taken with the job after the admission,
    // so that reading it never fails for memory.
    bool answer_due;
    char ans_text[MAIL_REPLY_MARK_MAX + 1];
    mail_reply_mark_t ans_mark;
    mail_answered_work_t ans_keep;          // to keep the mark when memory is short
} send_job_t;

static void job_free(send_job_t *j) {
    if (j->b) {
        outbox_build_end(j->b);
        heap_release(HEAP_MAIL, j->b);
    }
    if (j->src) {
        outbox_source_close(j->src);
        heap_release(HEAP_MAIL, j->src);
    }
    smtp_conn_drop(&j->clear);
    tls_close(j->tls);
    if (j->imap) {
        mail_session_wipe(j->imap);
        heap_release(HEAP_MAIL, j->imap);
    }
    if (j->m) {
        keyprov_wipe(j->m, sizeof(*j->m));
        heap_release(HEAP_MAIL, j->m);
    }
    if (j->p) {
        keyprov_wipe(j->p, sizeof(*j->p));
        heap_release(HEAP_MAIL, j->p);
    }
    if (j->big)
        bigjob_end(j->big);
    heap_release(HEAP_MAIL, j);
    mail_lock_release();
}

// The big-job slot (email-sync.md §4: a send and a fetch or tar don't starve the heap together).
static bool big_take(shell_t *sh, send_job_t *j) {
    const char *other = bigjob_try_begin("mail send", shell_job_owner(sh));
    if (other) {
        shell_bigjob_busy(sh, "mail send: ", other);
        shell_job_failed(sh);
        return false;
    }
    j->big = shell_job_owner(sh);
    return true;
}

static const char *kind_name(int k) {
    return k == DRAFT_TO ? "To" : k == DRAFT_CC ? "Cc" : "Bcc";
}

static void on_answer(shell_t *sh, char *answer, void *arg);

// `mail send`'s own `ready`: everything that goes out, then the question.
static void ask_ready(shell_t *sh, const mail_send_ready_t *r, void *arg) {
    (void)arg;
    const outbox_env_t *e = r->env;
    shell_printf(sh, "From:    %s\n", e->from);
    for (int k = DRAFT_TO; k <= DRAFT_BCC; k++) {
        bool any = false;
        for (unsigned i = 0; i < e->nrcpt; i++) {
            if (e->kind[i] != k)
                continue;
            if (any)
                shell_printf(sh, ", %s", e->rcpt[i]);
            else
                shell_printf(sh, "%s:%*s%s", kind_name(k), (int)(8 - strlen(kind_name(k))), "",
                             e->rcpt[i]);
            any = true;
        }
        if (any)
            shell_printf(sh, "%s\n", k == DRAFT_BCC ? "  (not shown to the others)" : "");
    }
    shell_printf(sh, "Subject: ");
    put_text(sh, e->subject[0] ? e->subject : "(none)");
    shell_printf(sh, "\nSize:    %lu bytes, via %s:%u\n", (unsigned long)e->size, r->smtp,
                 r->smtp_port);
    shell_printf(sh, "-----\n");
    put_text(sh, e->preview);
    if (e->preview[0] && e->preview[strlen(e->preview) - 1] != '\n')
        shell_printf(sh, "\n");
    if (e->preview_cut)
        shell_printf(sh, "... (more)\n");
    shell_printf(sh, "-----\n");
    if (outbox_maybe_sent(pending->who, pending->draft_path))   // build_done() has just set it
        shell_eprintf(sh, "mail send: this draft may have been sent already: check Sent first\n");
    // What was typed while the build ran must not answer: the envelope hasn't been read yet.
    if (!shell_in_background(sh))         // a background job's input is the foreground's (jobs.md)
        shell_ahead_drop(sh);
    // Bound by its number, not its address: a freed block can come back as another question's.
    shell_ask(sh, "Send? Type yes: ", false, on_answer, (void *)(uintptr_t)r->seq);
}

// The build is done: the question is the one waiting (a newer build replaces an older, whose
// .eml goes), and the caller is told, with the lock still the build's.
static void build_done(shell_t *sh, send_job_t *j) {
    drop_pending();
    pending = j->p;                     // the question owns it now
    j->p = NULL;
    pending->seq = ++pending_seq;
    pending->sh = sh;
    mail_send_ready_t r = {.seq = pending->seq, .env = &pending->env, .smtp = pending->a.smtp,
                           .smtp_port = pending->a.smtp_port};
    j->ready(sh, &r, j->ready_arg);
}

static bool build_step(shell_t *sh, void *arg, bool cancel) {
    send_job_t *j = arg;
    if (cancel) {
        shell_eprintf(sh, "mail send: stopped; nothing sent\n");
        job_free(j);
        return false;
    }
    outbox_result_t r = outbox_build_step(j->b);
    if (r == OUTBOX_RUNNING) {
        shell_job_ready(sh);            // the next piece of the draft: card work
        return true;
    }
    if (r == OUTBOX_FAILED) {
        fail(sh, "mail send", NULL, outbox_build_error(j->b));
        job_free(j);
        return false;
    }
    outbox_build_end(j->b);
    heap_release(HEAP_MAIL, j->b);
    j->b = NULL;
    build_done(sh, j);
    job_free(j);                        // the lock goes: the question holds nothing else
    return false;
}

void mail_send_make(shell_t *sh, const char *account, const char *draft, mail_send_ready_fn ready,
                    void *arg) {
    if (!mail_draft_name_ok(draft)) {
        fail(sh, "mail send", draft, "not a draft's name");
        return;
    }
    if (!timesync_clock_set()) {
        fail(sh, "mail send", NULL, "the clock isn't set (a message needs its date, and the "
                                    "server's certificate its check); run 'timectl sync'");
        return;
    }
    // The build: its job, the question's block and the build's own, over the reserve.
    char room[128];
    size_t build = mail_files_sram(outbox_build_size());
    if (mail_admission(sizeof(send_job_t) + sizeof(pending_t) + build + heap_reserve(),
                       build > sizeof(pending_t) ? build : sizeof(pending_t), "to send", room,
                       sizeof(room))) {
        fail(sh, "mail send", NULL, room);
        return;
    }
    if (!mail_lock_take()) {
        fail(sh, "mail send", NULL, "busy: a mail command is running in another shell");
        return;
    }
    // DMA target: fs_read's buffer (psram.md §3.2)
    send_job_t *j = heap_zalloc_in(HEAP_MAIL, HEAP_INTERNAL, sizeof(*j));
    if (j) {
        j->p = heap_zalloc_in(HEAP_MAIL, HEAP_INTERNAL, sizeof(*j->p));    // secret (psram.md §3.3)
        // Zeroed: job_free() before outbox_build_start() is safe. It embeds file handles and the
        // .eml's buffers: FS_HEAP_FILES, PSRAM on an ext4 board that has it (#1166). Its SHA-256
        // state hashes the message's text, no key (psram.md §3.3).
        j->b = heap_zalloc_in(HEAP_MAIL, FS_HEAP_FILES, outbox_build_size());
    }
    if (!j || !j->p || !j->b) {
        fail(sh, "mail send", NULL, "out of memory");
        if (j)
            job_free(j);
        else
            mail_lock_release();
        return;
    }
    if (!big_take(sh, j) || !load_account(sh, "mail send", account, &j->p->ref, &j->p->a)) {
        job_free(j);
        return;
    }
    j->ready = ready ? ready : ask_ready;
    j->ready_arg = arg;
    j->p->gen = fs_card_id();
    j->p->who = j->p->ref.who;
    char out_dir[OUTBOX_PATH_MAX];
    if (!draft_file(&j->p->ref, draft, j->p->draft_path, sizeof(j->p->draft_path)) ||
        !mail_path(MAIL_P_OUT, &j->p->ref, NULL, out_dir, sizeof(out_dir))) {
        fail(sh, "mail send", draft, "the path is too long");
        job_free(j);
        return;
    }
    mail_msg_opts_t o = {.from = j->p->a.from, .date = (int64_t)time(NULL)};
    o.utc_offset = tzrule_at(tzshow_rule(), o.date).offset;     // the saved zone (#672)
    if (!random_bytes(NULL, o.random, sizeof(o.random))) {
        fail(sh, "mail send", NULL, "no random numbers for the Message-ID");
        job_free(j);
        return;
    }
    if (!outbox_build_start(j->b, j->p->who, j->p->draft_path, out_dir, &o, &j->p->env)) {
        fail(sh, "mail send", draft, outbox_build_error(j->b));
        job_free(j);
        return;
    }
    shell_run_job(sh, build_step, j);
}

void mail_send_cmd(shell_t *sh, const char *account, const char *draft) {
    mail_send_make(sh, account, draft, NULL, NULL);
}

// --- the send ------------------------------------------------------------------------------------

// The domain EHLO falls back to: the From address's, else "localhost" (as mail_cmd.c's).
static const char *from_domain(const char *from) {
    const char *at = strrchr(from, '@');
    if (!at || !at[1])
        return "localhost";
    for (const char *p = at + 1; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') ||
              *p == '-' || *p == '.'))
            return "localhost";
    return at + 1;
}

// After a sent reply: \Answered on the message its mark names, if the mark is this draft's (its
// Message-ID the draft's In-Reply-To) and the folder wasn't reset since (its UIDVALIDITY), pushed
// at the next sync like any flag change. Nothing said without a mark; a line when it isn't
// applied (the message is sent all the same). The mark goes when applied or when it never can
// be; when memory or the card stood in the way it is kept, and the account's next `mail sync`
// applies it (mail/answered.h; the user's decision D6).
static void answered(shell_t *sh, send_job_t *j) {
    const pending_t *p = j->p;
    char mark[OUTBOX_PATH_MAX + 4];
    size_t got = 0;
    fs_err_t err = FS_OK;
    if (!mark_of(p->draft_path, mark, sizeof(mark)) ||
        !read_start(p->who, mark, j->ans_text, sizeof(j->ans_text), &got, &err))
        return;
    mail_reply_mark_t *m = &j->ans_mark;
    const char *why;
    if (err != FS_OK || got > MAIL_REPLY_MARK_MAX || !mail_reply_mark_parse(j->ans_text, got, m)) {
        why = "the draft's reply mark isn't valid";
    } else if (strcmp(m->message_id, p->env.in_reply_to) != 0) {
        why = "the draft's In-Reply-To isn't the message it was made for";
    } else {
        why = mail_answered_apply(p->who, &p->ref, m);
        if (why && !mail_answered_final(why)) {
            const char *lost = mail_answered_keep(p->who, &p->ref, mark, m, &j->ans_keep);
            if (!lost) {
                shell_eprintf(sh, "mail send: the message answered isn't marked so yet: %s (the "
                                  "next mail sync marks it)\n", why);
                return;
            }
            log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
                    "mail: %s: \\Answered for UID %lu is lost: %s, and its mark can't be kept: %s",
                    p->a.name, (unsigned long)m->uid, why, lost);
            shell_eprintf(sh, "mail send: the message answered isn't marked so: %s; its mark "
                              "can't be kept for later: %s\n", why, lost);
            return;
        }
    }
    (void)fs_remove(p->who, mark);
    if (why)
        shell_eprintf(sh, "mail send: the message answered isn't marked so: %s\n", why);
}

// The SMTP connection is over: closed, and its blocks given back; then the reply's \Answered
// (answered()) in their room (#915). Before the copy for Sent opens its connection, or at the end.
static void answer_now(shell_t *sh, send_job_t *j) {
    if (j->src) {
        outbox_source_close(j->src);
        heap_release(HEAP_MAIL, j->src);
        j->src = NULL;
    }
    tls_close(j->tls);
    j->tls = NULL;
    if (j->m) {
        keyprov_wipe(j->m, sizeof(*j->m));
        heap_release(HEAP_MAIL, j->m);
        j->m = NULL;
    }
    if (j->answer_due) {
        j->answer_due = false;
        if (same_card(j->p))                // a card swapped since: its mark isn't this card's
            answered(sh, j);
    }
}

// The job's end once its outcome is known: the mark's turn, then everything given back.
static void job_end(shell_t *sh, send_job_t *j) {
    answer_now(sh, j);
    job_free(j);
}

// The outcome, said and settled once.
static void report(shell_t *sh, send_job_t *j) {
    if (j->settled)
        return;
    j->settled = true;
    pending_t *p = j->p;
    smtp_outcome_t out = j->m ? smtp_outcome(j->m) : SMTP_NOT_SENT;
    bool keep = out == SMTP_SENT && p->a.sent_append;
    if (j->src)
        outbox_source_close(j->src);        // settling can't remove an open .eml (FS_BUSY)
    // Another card (or the same one mounted again) holds other files under these names.
    const char *left = same_card(p) ? outbox_settle(p->who, &p->env, p->draft_path, out, keep)
                                    : "the card changed meanwhile: its files weren't touched";
    switch (out) {
    case SMTP_SENT:
        shell_printf(sh, "mail send: sent to %u recipient%s (%u ms); the server says: ",
                     p->env.nrcpt, p->env.nrcpt == 1 ? "" : "s", (unsigned)(now_ms() - j->t0));
        put_text(sh, smtp_text(j->m));
        shell_printf(sh, "\n");
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "mail: %s sent %s to %u recipients", p->a.name,
                p->env.message_id, p->env.nrcpt);
        j->append_due = keep && same_card(p);   // the copy for Sent, next
        j->answer_due = same_card(p);           // once the connection is closed: answer_now()
        break;
    case SMTP_NOT_SENT: {
        shell_eprintf(sh, "mail send: not sent: ");
        smtp_state_t at = j->m ? smtp_refused_at(j->m) : SMTP_S_READY;
        if (at < SMTP_S_MAIL)               // no message was put to the server: nothing refused
            at = SMTP_S_READY;
        if (at == SMTP_S_RCPT && smtp_refused(j->m) >= 0) {
            shell_eprintf(sh, "the server refused %s (%u ", p->env.rcpt[smtp_refused(j->m)],
                          smtp_code(j->m));
            put_text(sh, smtp_text(j->m));
            shell_eprintf(sh, "); nobody got it");
        } else if (at != SMTP_S_READY) {
            shell_eprintf(sh, "the server refused the %s (%u ",
                          at == SMTP_S_MAIL ? "sender" : "message", smtp_code(j->m));
            put_text(sh, smtp_text(j->m));
            shell_eprintf(sh, ")");
        } else {
            const char *why = j->why                            ? j->why
                              : j->m && smtp_error(j->m)[0] ? smtp_error(j->m)
                                                            : "the connection failed";
            put_text(sh, why);
        }
        shell_eprintf(sh, "\nmail send: the draft is kept\n");
        shell_job_failed(sh);
        break;
    }
    case SMTP_MAYBE_SENT:
        shell_eprintf(sh, "mail send: may have been sent: the message went out but the server's "
                          "answer didn't come (");
        put_text(sh, j->why ? j->why : smtp_error(j->m));
        shell_eprintf(sh, ")\nmail send: check Sent before sending it again; the draft is kept "
                          "and marked\n");
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "mail: %s may have sent %s", p->a.name,
                p->env.message_id);
        shell_job_failed(sh);
        break;
    }
    if (left)
        shell_eprintf(sh, "mail send: %s\n", left);
}

// --- the copy in Sent (sent=append) --------------------------------------------------------------

static void on_list(void *ctx, unsigned attrs, char delim, const char *name, size_t len,
                    bool cut) {
    send_job_t *j = ctx;
    (void)delim;
    if (j->sent_len || cut || len >= sizeof(j->sent_box) ||
        !(attrs & IMAP_LIST_SENT) || (attrs & (IMAP_LIST_NOSELECT | IMAP_LIST_NONEXISTENT)))
        return;
    memcpy(j->sent_box, name, len);
    j->sent_box[len] = '\0';
    j->sent_len = len;
}

static const imap_handler_t list_handler = {.list = on_list};

// The message is sent; its copy didn't reach Sent: it stays as the record.
// The message's file still open past its time (MAIL_SEND_TIME_LIMIT_MS): logged once, as the
// transfer stops on it.
static bool too_slow(send_job_t *j) {
    if (!j->src || !outbox_source_reading(j->src) || (int32_t)(now_ms() - j->read_by_ms) < 0)
        return false;
    log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "mail: send %s %s: %s (%u s)", j->p->a.name,
            j->imap ? "copy to Sent" : "message", MAIL_SEND_LIMIT_WHY,
            (unsigned)(send_limit_ms() / 1000));
    return true;
}

static bool append_failed(shell_t *sh, send_job_t *j, const char *why) {
    shell_eprintf(sh, "mail send: the message was sent, but no copy is in Sent: ");
    put_text(sh, why);
    shell_eprintf(sh, "\nmail send: the copy is kept in %s\n", j->p->env.eml);
    job_free(j);
    return false;
}

// SMTP is done: close it, then the IMAP connection for the copy.
static bool append_begin(shell_t *sh, send_job_t *j) {
    answer_now(sh, j);                      // SMTP closed and freed; the reply's mark first
    // secret (psram.md §3.3)
    j->imap = heap_zalloc_in(HEAP_MAIL, HEAP_INTERNAL, sizeof(*j->imap));
    // Zeroed: a failure before outbox_source_open() (in append_step) ends in job_free(), whose
    // outbox_source_close() reads the open flags (#481).
    // Small (256 B), so SRAM: embeds a file handle (fs.h FS_HEAP_FILES)
    j->src = heap_zalloc_in(HEAP_MAIL, HEAP_INTERNAL, outbox_source_size());
    if (j->imap && j->src)
        j->tls = tls_open(j->p->a.host, j->p->a.port, NULL, CONNECT_TIMEOUT_MS, TLS_USER);
    if (!j->imap || !j->src || !j->tls)
        return append_failed(sh, j, "out of memory");
    shell_printf(sh, "mail send: adding the copy to Sent (%s:%u)...\n", j->p->a.host,
                 (unsigned)j->p->a.port);
    return true;
}

static bool append_step(shell_t *sh, send_job_t *j, bool cancel) {
    if (cancel)
        return append_failed(sh, j, "stopped");
    if (!j->imap_started) {
        tls_state_t st = tls_poll(j->tls);
        if (st == TLS_FAILED || st == TLS_CLOSED)
            return append_failed(sh, j, tls_error(j->tls));
        if (st != TLS_READY)
            return true;
        char pw[MAIL_PASSWORD_MAX + 1];
        const char *err = mailkey_open(&j->p->a, pw, sizeof(pw));
        mail_io_t io = mail_net_io(j->tls);
        bool ok = !err && mail_session_start(j->imap, &io, j->p->a.user, pw, strlen(pw), now_ms());
        keyprov_wipe(pw, sizeof(pw));
        j->imap_started = true;
        if (!ok)
            return append_failed(sh, j, err ? err : mail_session_error(j->imap));
    }
    if (j->appending && too_slow(j))
        return append_failed(sh, j, MAIL_SEND_LIMIT_WHY);
    if (tls_poll(j->tls) == TLS_FAILED) {
        if (!j->append_due) {               // the copy is in; only the logout was cut
            job_free(j);
            return false;
        }
        return append_failed(sh, j, tls_error(j->tls));
    }
    mail_state_t st = mail_session_step(j->imap, now_ms());
    if (st == MAIL_S_FAILED && j->append_due)
        return append_failed(sh, j, mail_session_error(j->imap));
    if (st == MAIL_S_DONE || st == MAIL_S_FAILED) {       // logged out (or not) after the copy
        job_free(j);
        return false;
    }
    if (st != MAIL_S_READY)
        return true;
    if (!j->listing && !j->appending && !j->sent_len) {
        mail_session_handler(j->imap, &list_handler, j);
        imap_cmd_t *c = mail_session_command(j->imap, "LIST");
        if (!c)
            return append_failed(sh, j, "the session isn't ready");
        imap_cmd_string(c, "", 0);
        imap_cmd_string(c, "*", 1);
        j->listing = true;
        if (!mail_session_send(j->imap, now_ms()))
            return append_failed(sh, j, mail_session_error(j->imap));
        return true;
    }
    if (j->listing) {
        j->listing = false;
        mail_session_handler(j->imap, NULL, NULL);
        if (mail_session_result(j->imap) != IMAP_OK || !j->sent_len)
            return append_failed(sh, j, "the account has no folder marked as Sent");
        // A fresh pass over the file, hashed again: the copy is the confirmed message too.
        mail_source_t src;
        bool ok = same_card(j->p) && outbox_source_open(j->src, j->p->who, &j->p->env);
        if (ok)
            src = outbox_source_literal(j->src);
        j->read_by_ms = now_ms() + send_limit_ms();
        if (!ok || !mail_session_append(j->imap, j->sent_box, j->sent_len, "(\\Seen)",
                                        j->p->env.size, &src, now_ms()))
            return append_failed(sh, j, ok ? mail_session_error(j->imap)
                                           : "the copy can't be read from the card");
        j->appending = true;
        return true;
    }
    if (j->appending) {
        j->appending = false;
        if (mail_session_result(j->imap) != IMAP_OK) {
            const char *t = mail_session_text(j->imap);
            return append_failed(sh, j, t[0] ? t : "the server refused it");
        }
        outbox_source_close(j->src);        // an open file can't be removed (FS_BUSY)
        if (same_card(j->p))                // the APPEND took seconds: settle on this card only
            (void)fs_remove(j->p->who, j->p->env.eml);
        shell_printf(sh, "mail send: a copy is in ");
        put_text(sh, j->sent_box);
        shell_printf(sh, "\n");
        j->append_due = false;
        mail_session_logout(j->imap, now_ms());
        return true;
    }
    return true;
}

static bool send_step_inner(shell_t *sh, send_job_t *j, bool cancel) {
    if (j->imap)
        return append_step(sh, j, cancel);
    if (cancel) {
        if (j->m)
            smtp_abort(j->m);               // before the dot: not sent; after: maybe
        shell_eprintf(sh, "mail send: stopped\n");
        report(sh, j);
        job_end(sh, j);
        return false;
    }
    if (!j->started) {
        tls_state_t st = smtp_conn_poll(j->tls, &j->clear);
        if (st == TLS_FAILED || st == TLS_CLOSED) {
            j->why = tls_error(j->tls);         // lives until job_free() closes the connection
            report(sh, j);
            job_free(j);
            return false;
        }
        if (st != TLS_READY)
            return true;
        // The certificate's dates were checked: with the clock unset, tls/ doesn't start a
        // TLS_USER connection (tls_admit_clock()).
        char pw[MAIL_PASSWORD_MAX + 1];
        const char *err = mailkey_open(&j->p->a, pw, sizeof(pw));
        mail_io_t io = mail_net_io(j->tls);
        bool ok = !err && smtp_conn_login(&j->p->a, j->m, &io, pw, strlen(pw),
                                          from_domain(j->p->a.from), now_ms());
        keyprov_wipe(pw, sizeof(pw));
        j->started = true;
        if (!ok) {
            j->why = err;                       // else smtp_error() says it
            report(sh, j);
            job_free(j);
            return false;
        }
    }
    if (tls_poll(j->tls) == TLS_FAILED && j->m->st != SMTP_S_DONE) {
        j->why = tls_error(j->tls);         // the connection, not a Ctrl-C
        smtp_abort(j->m);
    } else if (j->sending && too_slow(j)) {
        j->why = MAIL_SEND_LIMIT_WHY;       // still reading the file: no dot has gone, not sent
        smtp_abort(j->m);
    }
    smtp_state_t st = smtp_step(j->m, now_ms());
    if (st == SMTP_S_READY && !j->sending) {
        j->sending = true;
        // as in append_begin(): small, so SRAM
        j->src = heap_zalloc_in(HEAP_MAIL, HEAP_INTERNAL, outbox_source_size());
        // On this frame: smtp_send() copies the pointers (the addresses stay in j->p).
        const char *rcpt[DRAFT_RCPT_MAX];
        for (unsigned i = 0; i < j->p->env.nrcpt; i++)
            rcpt[i] = j->p->env.rcpt[i];
        smtp_envelope_t e = {.from = j->p->env.from, .rcpt = rcpt, .nrcpt = j->p->env.nrcpt,
                             .size = j->p->env.size};
        smtp_body_t body;
        bool ok = j->src && outbox_source_open(j->src, j->p->who, &j->p->env);
        if (ok)
            body = outbox_source_body(j->src);
        j->read_by_ms = now_ms() + send_limit_ms();
        // The "maybe sent" mark before anything goes out (#526): a reset while the server's
        // answer is awaited (it can take minutes) leaves the warning on the draft. Settled
        // with the outcome. Not sent without it.
        bool marked = ok && outbox_mark_inflight(j->p->who, &j->p->env, j->p->draft_path);
        if (!marked || !smtp_send(j->m, &e, &body, now_ms())) {
            j->why = !ok       ? "the message can't be read from the card"
                     : !marked ? "the draft can't be marked while it is sent"
                               : smtp_error(j->m);
            report(sh, j);
            smtp_quit(j->m, now_ms());
        }
        return true;
    }
    if (st == SMTP_S_READY && j->sending) {
        report(sh, j);                      // the message's outcome is known
        smtp_quit(j->m, now_ms());
        return true;
    }
    if (st == SMTP_S_DONE || st == SMTP_S_FAILED) {
        report(sh, j);                      // once: a failure after the outcome changes nothing
        if (j->append_due)
            return append_begin(sh, j);
        job_end(sh, j);
        return false;
    }
    return true;
}

static bool send_step(shell_t *sh, void *arg, bool cancel) {
    send_job_t *j = arg;
    bool copying = j->imap != NULL;
    mail_net_step();
    if (!send_step_inner(sh, j, cancel))
        return false;                       // j is gone
    if (!copying && j->imap)
        shell_job_ready(sh);                // the copy's connection was just opened: its first look
    else if (copying ? !j->imap_started : !j->started)
        mail_net_wait(sh);
    else
        mail_net_next(sh, !copying || j->imap->st != MAIL_S_READY);
    return true;
}

// Why not to send: the account as saved now differs from the one the message was built with
// (server, login, From, Sent policy or the sealed password), or it can't be compared. NULL: the
// same.
static const char *account_changed(const pending_t *p) {
    static const char changed_why[] = "not sent: the account was changed meanwhile; send it again";
    static const char oom_why[] = "not sent: out of memory";
    // Off the stack; a secret (psram.md §3.3).
    mail_account_t *now = heap_alloc_or_reclaim_in(HEAP_MAIL, HEAP_INTERNAL, sizeof(*now));
    if (!now)
        return oom_why;
    const char *err = mail_store_load(&p->ref, now);
    bool changed = err != NULL ||
                   strcmp(now->host, p->a.host) || now->port != p->a.port ||
                   strcmp(now->smtp, p->a.smtp) || now->smtp_port != p->a.smtp_port ||
                   now->smtp_starttls != p->a.smtp_starttls ||
                   strcmp(now->user, p->a.user) || strcmp(now->from, p->a.from) ||
                   now->sent_append != p->a.sent_append || now->sealed_len != p->a.sealed_len ||
                   memcmp(now->sealed, p->a.sealed, now->sealed_len) != 0;
    keyprov_wipe(now, sizeof(*now));
    heap_release(HEAP_MAIL, now);
    if (err == mail_store_oom)
        return oom_why;
    return changed ? changed_why : NULL;
}

// Whether question `seq` is the one waiting, and was asked in `sh`.
static bool waiting(const shell_t *sh, uint32_t seq) {
    return pending && seq == pending->seq && pending->sh == sh;
}

// The question is answered yes: what was built must still be there, then the send, a job.
// Everything it says and every way it fails is as the command's (the question is dropped when it
// can't go on).
static void answer_yes(shell_t *sh) {
    // What was built must still be there: the same card, the account not removed meanwhile.
    if (!same_card(pending)) {
        fail(sh, "mail send", NULL, "not sent: the card changed since the message was built");
        drop_pending();
        return;
    }
    if (!mail_store_exists(&pending->ref)) {
        fail(sh, "mail send", pending->a.name, "not sent: the account was removed meanwhile");
        drop_pending();
        return;
    }
    // The connection and the job itself (with the \Answered mark's room, #915), the room
    // promised to other TLS connections still opening (#914, the user's decision D5), and what
    // the file system may still take as the send writes its copies (fs_heap_growth(), #1372).
    // Said before the lock is taken, and before the account is read again.
    char room[160];
    const char *why = mail_admission(TLS_HEAP_NEEDED + MAIL_HEAP_KEEP + sizeof(smtp_t) +
                                     sizeof(send_job_t) + heap_reserve_opening_share() +
                                     fs_heap_growth(0), sizeof(send_job_t), "to send", room,
                                     sizeof(room));
    if (why) {
        size_t n = strlen(why);             // as every refusal here says, nothing went out
        snprintf(room + n, sizeof(room) - n, "; not sent");
        fail(sh, "mail send", NULL, why);
        drop_pending();
        return;
    }
    // Removed and added again with other settings while the question was open (#527, F048):
    // the message was built for the old From and would go out with the old password, server
    // and Sent policy. Asked again instead.
    why = account_changed(pending);
    if (why) {
        fail(sh, "mail send", pending->a.name, why);
        drop_pending();
        return;
    }
    if (!mail_lock_take()) {
        fail(sh, "mail send", NULL, "busy: a mail command is running in another shell (not sent)");
        drop_pending();
        return;
    }
    // DMA target: fs_read's buffer (psram.md §3.2)
    send_job_t *j = heap_zalloc_in(HEAP_MAIL, HEAP_INTERNAL, sizeof(*j));
    if (j)
        j->m = heap_zalloc_in(HEAP_MAIL, HEAP_INTERNAL, sizeof(*j->m));    // secret (psram.md §3.3)
    if (j && j->m)
        j->tls = smtp_conn_open(&pending->a, CONNECT_TIMEOUT_MS);
    if (!j || !j->m || !j->tls) {
        fail(sh, "mail send", NULL, "out of memory (not sent)");
        if (j) {
            j->p = NULL;
            job_free(j);
        } else {
            mail_lock_release();
        }
        drop_pending();
        return;
    }
    j->p = pending;                         // the job owns it now
    pending = NULL;
    if (!big_take(sh, j)) {
        shell_eprintf(sh, "mail send: not sent\n");
        outbox_settle(j->p->who, &j->p->env, j->p->draft_path, SMTP_NOT_SENT, false);
        job_free(j);
        return;
    }
    j->t0 = now_ms();
    shell_printf(sh, "mail send: connecting to %s:%u...\n", j->p->a.smtp,
                 (unsigned)j->p->a.smtp_port);
    shell_run_job(sh, send_step, j);
}

static void on_answer(shell_t *sh, char *answer, void *arg) {
    if (!waiting(sh, (uint32_t)(uintptr_t)arg)) {
        if (answer)                         // what this shell was shown isn't waiting any more
            shell_eprintf(sh, "mail send: not sent: another send replaced this question\n");
        return;
    }
    if (!answer || strcmp(answer, "yes") != 0) {
        shell_printf(sh, "mail send: not sent\n");
        drop_pending();
        return;
    }
    answer_yes(sh);
}

void mail_send_answer(shell_t *sh, uint32_t seq) {
    if (!waiting(sh, seq)) {
        fail(sh, "mail send", NULL, "not sent: another send replaced this question");
        return;
    }
    answer_yes(sh);
}

void mail_send_drop(uint32_t seq) {
    if (pending && pending->seq == seq)
        drop_pending();
}

// --- mail reply ----------------------------------------------------------------------------------
//
// mail reply [-a] <account> <n> [<folder>] (email-send.md §8): the stored message's header fields
// make the draft's head (reply.h) while the mail lock is held; the lock goes to phase 3's render
// (TEXT_ONLY). Its `done` reserves the draft's name and stages the head; reply_step then quotes
// the rendered text 4 KB per step, commits the draft, writes its mark and opens the editor. Not
// in a line: an editor can't run in one.

#define REPLY_HEADER_READ (16u << 10)       // bytes of the message read for its header fields
#define REPLY_FIELD_MAX   4096
// The quote's cap: the draft (head + quote + the answer) must open in the editor, which takes
// EDITOR_MAX_TEXT (128 KB, or `mem limit edit` in a test build) and needs the file's size plus
// 64 KB of heap free.
#define REPLY_QUOTE_MAX   (96u << 10)

#define REPLY_STEP_BYTES 4096              // of the view file quoted per step (as 3b, 3c)

typedef struct {
    const fs_cred_t *who;                   // the account's owner's, for every file call of the
                                            //   reply
    mail_ref_t ref;                         // the account
    char account[MAIL_SPEC_MAX];            // as the shell typed it, for what is said
    char head[MAIL_REPLY_HEAD_MAX];
    size_t head_len;
    mail_reply_info_t info;
    mail_reply_mark_t mark;
    bool header_only, no_text;
    mail_reply_done_fn done;                // told with the draft's path once it is complete
    void *done_arg;
    bool reserved;                          // j->path is our empty placeholder until committed
    fs_card_t gen;                          // fs_card_id() when it was made (#526, F052)
    // The draft being written (the quote step's state).
    char name[MAIL_DRAFT_NAME_MAX + 1];
    char path[OUTBOX_PATH_MAX], markp[OUTBOX_PATH_MAX + 4];
    stage_t st;                             // the draft, staged
    bool st_open;
    fs_file_t view;                         // the render's text
    bool view_open;
    fs_err_t view_err;                      // the rendered text couldn't be opened
    files_hold_t view_hold;                 // the files hold while view is open (#849)
    mail_quote_t q;
    fs_err_t err;                           // the first write error
    char out[512];
    size_t out_len;
    char in[REPLY_STEP_BYTES];
} reply_job_t;

// The header fields, read once (the main loop: one reply at a time).
typedef struct {
    char hdr[REPLY_HEADER_READ];
    char from[1024], reply_to[1024], to[REPLY_FIELD_MAX], cc[REPLY_FIELD_MAX], subject[1024],
        date[128], message_id[1024], references[REPLY_FIELD_MAX];
} reply_fields_t;

// The head from the message's header (read whole, or the first REPLY_HEADER_READ bytes).
static bool reply_head(shell_t *sh, reply_job_t *j, const char *path, const mail_account_t *a,
                       bool all) {
    // hdr is fs_read()'s buffer: FS_HEAP_FILES (#1166)
    reply_fields_t *f = heap_zalloc_in(HEAP_MAIL, FS_HEAP_FILES, sizeof(*f));
    if (!f) {
        fail(sh, "mail reply", NULL, "out of memory");
        return false;
    }
    size_t got = 0;
    fs_err_t err = FS_OK;
    bool ok = read_start(j->who, path, f->hdr, sizeof(f->hdr), &got, &err) && err == FS_OK;
    if (!ok) {
        heap_release(HEAP_MAIL, f);
        fail(sh, "mail reply", NULL, "the message can't be read from the card");
        return false;
    }
    mail_reply_src_t src = {.all = all, .self = {a->from, a->user}};
    static const struct {
        const char *name;
        size_t off, cap;
    } fields[] = {
        {"From", offsetof(reply_fields_t, from), sizeof(((reply_fields_t *)0)->from)},
        {"Reply-To", offsetof(reply_fields_t, reply_to), sizeof(((reply_fields_t *)0)->reply_to)},
        {"To", offsetof(reply_fields_t, to), sizeof(((reply_fields_t *)0)->to)},
        {"Cc", offsetof(reply_fields_t, cc), sizeof(((reply_fields_t *)0)->cc)},
        {"Subject", offsetof(reply_fields_t, subject), sizeof(((reply_fields_t *)0)->subject)},
        {"Date", offsetof(reply_fields_t, date), sizeof(((reply_fields_t *)0)->date)},
        {"Message-ID", offsetof(reply_fields_t, message_id),
         sizeof(((reply_fields_t *)0)->message_id)},
        {"References", offsetof(reply_fields_t, references),
         sizeof(((reply_fields_t *)0)->references)},
    };
    const char **into[] = {&src.from, &src.reply_to, &src.to, &src.cc,
                           &src.subject, &src.date, &src.message_id, &src.references};
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        char *out = (char *)f + fields[i].off;
        if (mail_header_field(f->hdr, got, fields[i].name, out, fields[i].cap))
            *into[i] = out;
    }
    j->head_len = mail_reply_head(&src, j->head, sizeof(j->head), &j->info);
    heap_release(HEAP_MAIL, f);
    if (!j->head_len) {
        fail(sh, "mail reply", NULL,
             j->info.oom ? "out of memory" : "the draft's head doesn't fit");
        return false;
    }
    if (!j->info.no_id)
        snprintf(j->mark.message_id, sizeof(j->mark.message_id), "%s", j->info.message_id);
    return true;
}

static void reply_flush(reply_job_t *j) {
    if (j->err == FS_OK && j->out_len) {
        size_t w = 0;
        j->err = fs_write(&j->st.f, j->out, j->out_len, &w);
        if (j->err == FS_OK && w != j->out_len)
            j->err = FS_NOSPC;              // card full
    }
    j->out_len = 0;
}

static void reply_write(void *ctx, const char *data, size_t n) {
    reply_job_t *j = ctx;
    while (n) {
        size_t k = sizeof(j->out) - j->out_len < n ? sizeof(j->out) - j->out_len : n;
        memcpy(j->out + j->out_len, data, k);
        j->out_len += k;
        data += k;
        n -= k;
        if (j->out_len == sizeof(j->out))
            reply_flush(j);
    }
}

// NULL, or why the mark isn't written.
static const char *write_mark(const fs_cred_t *who, const reply_job_t *j) {
    char text[MAIL_REPLY_MARK_MAX];
    size_t n = mail_reply_mark_format(&j->mark, text, sizeof(text));
    if (!n)
        return "the mark can't be written";
    // Off the stack; small (392 B), so SRAM: it embeds a file handle (fs.h FS_HEAP_FILES).
    stage_t *st = heap_alloc_or_reclaim_in(HEAP_MAIL, HEAP_INTERNAL, sizeof(*st));
    if (!st)
        return "out of memory";
    fs_err_t err = stage_open(st, who, j->markp);
    size_t w = 0;
    if (err == FS_OK)
        err = fs_write(&st->f, text, n, &w);
    if (err == FS_OK && w != n)
        err = FS_NOSPC;
    if (err == FS_OK)
        err = stage_commit(st);
    else
        stage_abort(st);
    heap_release(HEAP_MAIL, st);
    return err == FS_OK ? NULL : "the mark can't be written";
}

// Close the render's text, if open, and give back its files hold (once).
static void view_close(reply_job_t *j) {
    if (!j->view_open)
        return;
    fs_close(&j->view);
    j->view_open = false;
    files_release(j->view_hold);
}

static void reply_free(reply_job_t *j) {
    view_close(j);
    if (j->st_open)
        stage_abort(&j->st);                // not committed: the draft never appears
    // The placeholder new_draft_name() made, on the card it was made on: after a card swap the
    // name is another card's file (F052).
    if (j->reserved && fs_card_id() && fs_card_id() == j->gen)
        (void)fs_remove(j->who, j->path);
    heap_release(HEAP_MAIL, j);
}

// The draft is complete: its mark, what to know about it, then j freed (the editor needs the
// heap: the draft's size plus 64 KB) and `done` (the command's opens the editor). Returns whether
// `done` started a job (the editor): the step must then keep going, mime_view.h's rule.
static bool reply_finish(shell_t *sh, reply_job_t *j, bool cut) {
    const char *unmarked = j->info.no_id ? "it has no Message-ID"
                           : !j->mark.uid ? "its place on the card isn't known"
                                         : write_mark(j->who, j);
    shell_printf(sh, "draft %s: %s\n", j->name, j->path);
    if (j->info.left_out) {
        shell_eprintf(sh, "mail reply: %u address%s left out (not one mail send takes, or past "
                          "20): ", j->info.left_out, j->info.left_out == 1 ? "" : "es");
        put_text(sh, j->info.first_left_out);
        shell_eprintf(sh, "%s\n", j->info.left_out > 1 ? ", ..." : "");
    }
    if (!j->info.taken)
        shell_eprintf(sh, "mail reply: no address to answer to: fill in To\n");
    if (j->header_only)
        shell_eprintf(sh, "mail reply: only the message's header is on the card: nothing "
                          "quoted\n");
    else if (j->no_text)
        shell_eprintf(sh, "mail reply: the message has no text part: nothing quoted\n");
    else if (j->view_err != FS_OK)
        shell_eprintf(sh, "mail reply: the message's text can't be read (%s): nothing quoted\n",
                      fs_strerror(j->view_err));
    if (cut)
        shell_eprintf(sh, "mail reply: the quote was cut to fit the draft\n");
    if (unmarked)
        shell_eprintf(sh, "mail reply: the original won't be marked answered (%s)\n", unmarked);
    shell_printf(sh, "send it with: mail send %s %s\n", j->account, j->name);
    char path[OUTBOX_PATH_MAX];
    memcpy(path, j->path, sizeof(path));
    mail_reply_done_fn done = j->done;
    void *done_arg = j->done_arg;
    reply_free(j);
    shell_job_fn job = sh->job.fn;
    void *job_arg = sh->job.arg;
    if (done)
        done(sh, path, done_arg);
    return sh->job.fn != job || sh->job.arg != job_arg;
}

// The quote, REPLY_STEP_BYTES of the view file per step; then the stage committed.
static bool reply_step(shell_t *sh, void *arg, bool cancel) {
    reply_job_t *j = arg;
    if (cancel) {
        shell_eprintf(sh, "mail reply: stopped: no draft\n");
        reply_free(j);
        return false;
    }
    size_t got = 0;
    fs_err_t err = FS_OK;
    if (j->view_open && j->err == FS_OK && !j->q.cut) {
        err = fs_read(&j->view, j->in, sizeof(j->in), &got);
        if (err == FS_OK && got) {
            mail_quote_feed(&j->q, j->in, got);
            shell_job_ready(sh);
            return true;                    // the next piece next step
        }
    }
    bool cut = j->view_open && mail_quote_end(&j->q);
    view_close(j);
    reply_flush(j);
    if (j->err == FS_OK && err != FS_OK)
        j->err = err;
    if (j->err == FS_OK)
        j->err = stage_commit(&j->st);      // replaces the placeholder
    else
        stage_abort(&j->st);
    j->st_open = false;
    if (j->err == FS_OK)
        j->reserved = false;                // the draft now: not ours to remove
    if (j->err != FS_OK) {
        fail(sh, "mail reply", j->name, fs_strerror(j->err));
        reply_free(j);
        return false;
    }
    return reply_finish(sh, j, cut);        // frees j
}

// The render is done: the draft's head written, then the quote as a stepped job.
static void reply_rendered(shell_t *sh, mime_view_status_t status, const char *out_path,
                           void *arg) {
    reply_job_t *j = arg;
    char dir[OUTBOX_PATH_MAX];
    if (status == MIME_VIEW_STOPPED) {
        shell_eprintf(sh, "mail reply: stopped: no draft\n");
        reply_free(j);
        return;
    }
    if (status == MIME_VIEW_FAILED) {       // said why already
        reply_free(j);
        return;
    }
    if (!draft_dir(&j->ref, dir, sizeof(dir)) || make_dirs(j->who, dir) != FS_OK) {
        fail(sh, "mail reply", NULL, "the drafts directory can't be made");
        reply_free(j);
        return;
    }
    if (!new_draft_name(sh, j->who, "mail reply", &j->ref, j->account, j->name, true)) {
        reply_free(j);
        return;
    }
    j->reserved = true;
    j->gen = fs_card_id();
    if (!draft_file(&j->ref, j->name, j->path, sizeof(j->path)) ||
        !mark_of(j->path, j->markp, sizeof(j->markp))) {
        fail(sh, "mail reply", NULL, "the path is too long");
        reply_free(j);
        return;
    }
    (void)fs_remove(j->who, j->markp);      // a removed draft's: not this one's
    outbox_unmark(j->who, j->path);
    j->err = stage_open(&j->st, j->who, j->path);
    if (j->err != FS_OK) {
        fail(sh, "mail reply", j->name, fs_strerror(j->err));
        reply_free(j);
        return;
    }
    j->st_open = true;
    reply_write(j, j->head, j->head_len);
    j->no_text = status == MIME_VIEW_NO_TEXT;
    // The rendered text is the shell's user's (mime_view.h), who may be root on another's account.
    if (status == MIME_VIEW_DONE)
        j->view_err = fs_open(&j->view, files_cred(sh), out_path, FS_O_READ);
    if (status == MIME_VIEW_DONE && j->view_err == FS_OK) {
        j->view_open = true;
        j->view_hold = files_hold();
        mail_quote_init(&j->q, REPLY_QUOTE_MAX, reply_write, j);
    }
    shell_run_job(sh, reply_step, j);       // mime_view.h: not in a line, not STOPPED
}

// `mail reply`'s own `done`: the draft in the editor.
static void reply_edit(shell_t *sh, const char *draft_path, void *arg) {
    (void)arg;
    char path[OUTBOX_PATH_MAX];
    snprintf(path, sizeof(path), "%s", draft_path);
    char cmd[] = "edit";
    char *argv[] = {cmd, path, NULL};
    edit_command(sh, 2, argv);
}

// What a reply takes at its most (mail-reader.md §6: 60 KB, and the reserve): the account's
// addresses, the job, the header fields read once and the head's working space. The render after
// them, with the job alone, takes less. In *block the largest single one.
static size_t reply_need(size_t *block) {
    size_t files = mail_files_sram(sizeof(reply_job_t) + sizeof(reply_fields_t));
    *block = files ? sizeof(reply_fields_t) : 0;
    return sizeof(mail_account_t) + files + heap_bulk_sram(mail_reply_head_size()) +
           heap_reserve();
}

// Message `number` of the folder's list (`mail reply`), or the one with `uid` (the reader, which
// never names a message by a number: `number` is NULL), answered as `all` says; `done` is told
// the draft's path once it is written. Admitted before anything is taken, the lock included.
static void reply_start(shell_t *sh, const char *account, const char *number, uint32_t uid,
                        const char *folder, bool all, mail_reply_done_fn done, void *done_arg) {
    // A line with stages or a chain has no editor to open; the reader's captured run is neither
    // (shell_capture_call(): `done` only tells it the draft, and the reader opens its own editor).
    if ((shell_output_piped(sh) && !shell_captured_for_view(sh)) || sh->job.chain) {
        fail(sh, "mail reply", NULL, "opens the editor: not in a line with |, ; or &&");
        return;
    }
    char room[128];
    size_t block, need = reply_need(&block);
    if (mail_admission(need, block, "to reply", room, sizeof(room))) {
        fail(sh, "mail reply", NULL, room);
        return;
    }
    // Off the stack; a secret (psram.md §3.3).
    mail_account_t *a = heap_alloc_or_reclaim_in(HEAP_MAIL, HEAP_INTERNAL, sizeof(*a));
    if (!a) {
        fail(sh, "mail reply", account, "out of memory");
        return;
    }
    mail_ref_t ref;
    if (!load_account(sh, "mail reply", account, &ref, a)) {
        account_give(a);
        return;
    }
    keyprov_wipe(a->sealed, sizeof(a->sealed));     // only the addresses are needed
    // Embeds file handles (the draft's stage, the rendered text): FS_HEAP_FILES (#1166)
    reply_job_t *j = heap_zalloc_in(HEAP_MAIL, FS_HEAP_FILES, sizeof(*j));
    if (!j) {
        account_give(a);
        fail(sh, "mail reply", NULL, "out of memory");
        return;
    }
    j->ref = ref;
    j->who = ref.who;
    j->done = done;
    j->done_arg = done_arg;
    snprintf(j->account, sizeof(j->account), "%s", account);
    if (!mail_lock_take()) {
        account_give(a);
        heap_release(HEAP_MAIL, j);
        fail(sh, "mail reply", NULL, "busy: a mail command is running in another shell");
        return;
    }
    char path[MAIL_SYNC_PATH_MAX];
    bool ok = (number ? mail_msg_path(sh, "mail reply", account, number, folder, path,
                                      sizeof(path), &j->header_only)
                      : mail_msg_path_uid(sh, "mail reply", account, uid, folder, path,
                                          sizeof(path), &j->header_only)) &&
              reply_head(sh, j, path, a, all);
    account_give(a);
    if (!ok) {
        mail_lock_release();
        heap_release(HEAP_MAIL, j);
        return;
    }
    char mail_dir[24];
    if (!mail_dir_data(j->ref.uid, mail_dir, sizeof(mail_dir)) ||
        !mail_reply_mark_of_path(mail_dir, j->ref.name, path, &j->mark))
        j->mark.uid = 0;                    // no mark: the reply is written all the same
    char out[MIME_VIEW_PATH_MAX];
    if (!mime_view_path(sh, out)) {
        mail_lock_release();
        heap_release(HEAP_MAIL, j);
        fail(sh, "mail reply", NULL, MIME_VIEW_BUSY);
        return;
    }
    mime_view_render(sh, "mail reply", path, out,
                     MIME_VIEW_TEXT_ONLY | (j->header_only ? MIME_VIEW_HEADER_ONLY : 0),
                     reply_rendered, j);    // takes the lock; reply_rendered frees j
}

void mail_reply_cmd(shell_t *sh, const char *account, const char *number, const char *folder,
                    bool all) {
    reply_start(sh, account, number, 0, folder, all, reply_edit, NULL);
}

void mail_reply_make(shell_t *sh, const char *account, const char *folder, uint32_t uid, bool all,
                     mail_reply_done_fn done, void *arg) {
    reply_start(sh, account, NULL, uid, folder, all, done, arg);
}
