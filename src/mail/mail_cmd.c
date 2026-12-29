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
#include "core/heap.h"
#include "core/log.h"
#ifdef SOS_TEST_COMMANDS
#include "core/stackmon.h"
#endif
#include "files/sdcard.h"
#include "files/files.h"
#include "files/stage.h"
#include "fs/fs.h"
#include "mail/account.h"
#include "mail/answered.h"
#include "mail/change.h"
#include "mail/folder.h"
#include "mail/folderlist.h"
#include "mail/mail_net.h"
#include "mail/mail_owner.h"
#include "mail/mail_read.h"
#include "mail/mail_save.h"
#include "mail/mail_send.h"
#include "mail/maildir.h"
#include "mail/mailkey.h"
#include "mail/mailpath.h"
#include "mail/reader.h"
#include "mail/session.h"
#include "mail/smtp.h"
#include "mail/smtp_conn.h"
#include "mail/store.h"
#include "mail/state.h"
#include "mail/sync.h"
#include "shell/termtext.h"
#include "tls/tls.h"
#include "tls/tls_admit.h"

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

// Whose accounts a command's are: the shell's user's. Cron's runner has its entry's user
// (permissions.md §8.1), so a scheduled mail command is that user's: their accounts, and no one
// else's unless the entry is root's.
uint16_t mail_caller_uid(const shell_t *sh) {
    return shell_uid(sh);
}

// mail_old_store()'s words, and before them its scratch for the paths it looks at (so the
// buffer is written even when the answer is NULL): nothing of it on the stack. The longest words
// are 146 characters with a name of 16 and a uid of five digits, so a line that puts the
// account's name before them takes up to 164: more than the reader's list shows, which is why it
// has a short line of its own for this (reader.c build()).
static char old_words[176];
static const char old_oom[] = "not enough free memory to look at the account's mail";

bool mail_old_refusal(const char *why) {
    return why && (why == old_words || why == old_oom);
}

// The first bytes of the state file at `path`, read as `who`: *other is NULL, or the words that
// refuse a state of that form (mail_fstate_refused()).
static fs_err_t state_form(const fs_cred_t *who, const char *path, const char **other) {
    fs_file_t f;
    uint8_t head[8];
    size_t got = 0;
    fs_err_t err = fs_open(&f, who, path, FS_O_READ);
    if (err != FS_OK)
        return err;
    err = fs_read(&f, head, sizeof(head), &got);
    fs_close(&f);
    *other = err == FS_OK ? mail_fstate_refused(head, got) : NULL;
    return err;
}

// Whether `path` is a directory. The stat on its own frame (noinline).
static __attribute__((noinline)) bool dir_there(const fs_cred_t *who, const char *path) {
    fs_stat_t st;
    return fs_stat(who, path, &st) == FS_OK && st.kind == FS_KIND_DIR;
}

// mail_old_store()'s look into a directory, on the heap for the call.
typedef struct {
    fs_dir_t d;
    fs_stat_t ent;
    // "/var/mail/65535/_state/" and a name of MAIL_NAME_MAX fit in 40.
    char dir[48], path[48 + 1 + sizeof(((fs_stat_t *)0)->name)];
} old_look_t;

#define OLD_LOOK_FILES 32                   // entries of the INBOX's cur/ looked at

const char *mail_old_store(const mail_ref_t *ref) {
    // No card: nothing to look at, and the command's own mount says so. Without the owner's
    // credential nothing of the account is opened either (mail_ref_resolve()).
    if (!ref->who || !sdcard_mount(NULL))
        return NULL;
    // The INBOX's state says it for nearly every account: one open and one read, no memory taken.
    const char *other = NULL;               // a state of another form: state.h's words for it
    bool old = false;
    fs_err_t err = mail_path(MAIL_P_STATE, ref, "INBOX.state", old_words, sizeof(old_words))
                       ? state_form(ref->who, old_words, &other)
                       : FS_NAMETOOLONG;
    bool none = err == FS_NOPATH || err == FS_NOTDIR;   // no state directory, so no state file
    old_look_t *w = NULL;
    if (err == FS_NOENT) {
        // A state directory without it (the INBOX never synced): the first state file there is.
        if (!(w = heap_alloc_or_reclaim_in(HEAP_MAIL, FS_HEAP_FILES, sizeof(*w))))
            return old_oom;                 // closed: not taken for an account with no old mail
        err = mail_path(MAIL_P_STATE, ref, NULL, w->dir, sizeof(w->dir))
                  ? fs_opendir(&w->d, ref->who, w->dir)
                  : FS_NAMETOOLONG;
        bool open = err == FS_OK;
        none = true;
        while (err == FS_OK) {
            if ((err = fs_readdir_name(&w->d, &w->ent)) != FS_OK || !w->ent.name[0])
                break;
            size_t n = strlen(w->ent.name);
            if (w->ent.kind != FS_KIND_FILE || n < 6 || strcmp(w->ent.name + n - 6, ".state") != 0)
                continue;
            snprintf(w->path, sizeof(w->path), "%s/%s", w->dir, w->ent.name);
            err = state_form(ref->who, w->path, &other);
            none = false;
            break;                          // one says it: an account's are one firmware's
        }
        if (open)
            fs_closedir(&w->d);
    }
    // No state file at all: an older SOS's mail whose state directory was removed is still its
    // mail, and a sync would fetch every message again beside files nothing removes. The first
    // message files of the INBOX say it (the sync looks at each folder's the same way before it
    // makes or asks anything, sync.c step_look()). An account never synced pays one stat.
    if (none && (err == FS_OK || err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR) &&
        mail_path(MAIL_P_MAILDIR, ref, "cur", old_words, sizeof(old_words)) &&
        dir_there(ref->who, old_words)) {
        if (!w && !(w = heap_alloc_or_reclaim_in(HEAP_MAIL, FS_HEAP_FILES, sizeof(*w))))
            return old_oom;
        err = fs_opendir(&w->d, ref->who, old_words);
        bool open = err == FS_OK;
        uint32_t uid, uv;
        for (unsigned k = 0; err == FS_OK && k < OLD_LOOK_FILES; k++) {
            if ((err = fs_readdir_name(&w->d, &w->ent)) != FS_OK || !w->ent.name[0])
                break;
            old = mail_maildir_old(w->ent.name);
            if (old || mail_maildir_parse(w->ent.name, &uid, &uv))
                break;                      // the first of SOS's says it
        }
        if (open)
            fs_closedir(&w->d);
    }
    if (w)
        heap_release(HEAP_MAIL, w);
    if (old || (other && !strcmp(other, MAIL_OLD_STATE))) {
        // The two directories, each written where the words have got to.
        static const char first[] = "its mail was stored by an older SOS and is not read: rm -r ";
        static const char last[] = ", then mail sync";
        size_t n = sizeof(first) - 1;
        memcpy(old_words, first, n + 1);
        if (mail_path(MAIL_P_MAILDIR, ref, NULL, old_words + n, sizeof(old_words) - n)) {
            n += strlen(old_words + n);
            if (n + 1 < sizeof(old_words))
                old_words[n++] = ' ';
            if (mail_path(MAIL_P_STATE, ref, NULL, old_words + n, sizeof(old_words) - n)) {
                n += strlen(old_words + n);
                snprintf(old_words + n, sizeof(old_words) - n, "%s", last);
                return old_words;
            }
        }
        err = FS_NAMETOOLONG;
    } else if (other) {
        // Not this one's to say what to remove: a later SOS reads it.
        snprintf(old_words, sizeof(old_words),
                 "its mail was stored by another version of SOS and is not read by this one "
                 "(man mail)");
        return old_words;
    }
    // No state directory is no mail yet. Anything else the card says is closed: a state that
    // can't be read is not taken for one that isn't another version's.
    if (err != FS_OK && err != FS_NOENT && err != FS_NOPATH && err != FS_NOTDIR) {
        snprintf(old_words, sizeof(old_words), "its mail on the card can't be looked at: %s",
                 fs_strerror(err));
        return old_words;
    }
    return NULL;
}

const char *mail_ref_resolve(const shell_t *sh, const char *spec, mail_ref_t *ref) {
    uint16_t caller = mail_caller_uid(sh);
    const char *err = mail_ref_parse(caller, spec, ref);
    if (!err && !ref->who) {
        // No record for the owner (the table is full, or the user is gone): root's own, for root;
        // for anyone else a refusal, never "nobody"'s rights or another's. That is a session left
        // after `user del` or `config reset` (permissions.md §8).
        if (caller != 0)
            return "no credential record for this user: the board needs a restart";
        ref->who = &FS_ROOT;
    }
    return err ? err : mail_old_store(ref);
}

bool mail_ref_for(shell_t *sh, const char *cmd, const char *spec, mail_ref_t *ref) {
    const char *err = mail_ref_resolve(sh, spec, ref);
    if (err)
        fail(sh, cmd, spec, err);
    return err == NULL;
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

bool mail_lock_take(void) {
    if (busy)
        return false;
    busy = true;
    return true;
}

void mail_lock_release(void) {
    busy = false;
}

// --- the login job: connect, log in, log out -----------------------------------------------------

typedef struct login_job login_job_t;

// Work done once logged in (mail folders, ...): called while the session is READY; true when
// finished (the job then logs out). NULL: log in and out only.
typedef bool (*work_fn)(shell_t *sh, login_job_t *j);

struct login_job {
    mail_account_t a;
    mail_ref_t ref;                     // whose it is: a.owner and a.name, with the owner's credential
    char spec[MAIL_SPEC_MAX];           // as the shell typed it (what a job it starts is told)
    bool adding;                        // save the account once the login works
    work_fn work;
    void *work_state;                   // the work's own, freed with the job (HEAP_MAIL)
    void (*work_end)(login_job_t *j, bool cancelled);   // before the job is freed (may be NULL)
    // What is left to do once the connection is closed and its memory free, however the logout went
    // (set by `work`; NULL: nothing). Not when the job is stopped before that, by Ctrl-C or the
    // shell's end.
    void (*after)(shell_t *sh, login_job_t *j);
    char pw[MAIL_PASSWORD_MAX + 1];     // until the session has encoded it
    size_t pw_len;
    tls_conn_t *tls;
    bool started;                       // the session has begun (the connection is ready)
    uint32_t t0;
    mail_session_t s;
    // Then the SMTP login (mail add, mail check: email-send.md §6): a second connection once
    // IMAP has logged out, never both at once (one TLS slot).
    bool smtp_too;
    smtp_t *m;                          // HEAP_MAIL, while the SMTP phase runs
    starttls_t *smtp_clear;             // smtp_conn_poll()'s
    bool smtp_started;
};

// The account the shell typed into j->ref (and j->spec), loaded into j->a. NULL, or why not.
static const char *job_load(shell_t *sh, login_job_t *j, const char *spec) {
    snprintf(j->spec, sizeof(j->spec), "%s", spec);
    const char *err = mail_ref_resolve(sh, spec, &j->ref);
    return err ? err : mail_store_load(&j->ref, &j->a);
}

// Where a sync's network time goes (#456): time inside tls_read() (lwIP's copy and wolfSSL's
// decrypt), what it returned, and how often the job was stepped. One mail job runs at a time.
static struct {
    uint64_t read_us, bytes, t0, last;
    uint32_t reads, empty, steps, gap_max_us, step_max_us;
} meter;

static void meter_reset(void) {
    memset(&meter, 0, sizeof(meter));
    meter.t0 = meter.last = time_us_64();
}

static void meter_step(void) {
    uint64_t now = time_us_64();
    if (now - meter.last > meter.gap_max_us)
        meter.gap_max_us = (uint32_t)(now - meter.last);
    meter.last = now;
    meter.steps++;
}

static mail_io_t net;                   // mail_net_io()'s, under the meter

static int io_read(void *ctx, uint8_t *buf, size_t cap) {
    uint64_t t0 = time_us_64();
    int r = net.read(ctx, buf, cap);
    meter.read_us += time_us_64() - t0;
    if (r > 0) {
        meter.reads++;
        meter.bytes += (uint64_t)r;
    } else if (r == 0) {
        meter.empty++;
    }
    return r;
}

// The job's transport: mail_net.h's, its reads metered.
static mail_io_t metered_io(tls_conn_t *c) {
    net = mail_net_io(c);
    mail_io_t io = net;
    io.read = io_read;
    return io;
}

#ifdef SOS_TEST_COMMANDS
// `mem stack sync` (docs/design/ext4.md §12, decision 27), test builds only: the stack peak of a
// mail sync alone, without its TLS login's. mail_sync_run() takes the request (stackmon.h); the
// sync's work repaints the stack when it first runs, the session logged in (sync_work()); and the
// peak since is said when the work ends (stack_said()). A job that ends any other way (Ctrl-C,
// the connection lost) says nothing. One mail job runs at a time.
static enum { STACK_OFF, STACK_ARMED, STACK_COUNTING } stack_watch;

static void stack_said(shell_t *sh) {
    if (stack_watch == STACK_COUNTING)
        shell_printf(sh, "mail sync: stack: peak %u of %u bytes from its login's end (mem stack "
                         "sync)\n", (unsigned)stackmon_peak(), (unsigned)stackmon_size());
    stack_watch = STACK_OFF;
}
#endif

static void job_free(login_job_t *j) {
#ifdef SOS_TEST_COMMANDS
    stack_watch = STACK_OFF;                // a request not met goes with its job
#endif
    if (j->work_end)
        j->work_end(j, false);
    if (j->m) {
        keyprov_wipe(j->m, sizeof(*j->m));
        heap_release(HEAP_MAIL, j->m);
        j->m = NULL;
    }
    smtp_conn_drop(&j->smtp_clear);
    heap_release(HEAP_MAIL, j->work_state);
    tls_close(j->tls);
    mail_session_wipe(&j->s);
    keyprov_wipe(j, sizeof(*j));
    heap_release(HEAP_MAIL, j);
    busy = false;
}

// The end of a job that wasn't stopped: the connection closed, then what waited for that.
static void job_done(shell_t *sh, login_job_t *j) {
    if (j->after) {
        tls_close(j->tls);
        j->tls = NULL;
        mail_session_wipe(&j->s);
        j->after(sh, j);
    }
    job_free(j);
}

static void tls_failed(shell_t *sh, login_job_t *j) {
    const char *host = j->m ? j->a.smtp : j->a.host;
    unsigned port = j->m ? j->a.smtp_port : j->a.port;
    shell_eprintf(sh, "mail: %s:%u: ", host, port);
    put_text(sh, tls_error(j->tls));
    shell_ewrite(sh, "\n", 1);
    const tls_stats_t *ts = tls_stats(j->tls);
    if (ts && ts->untrusted) {
        if (ts->untrusted_issuer[0]) {
            shell_eprintf(sh, "mail: no trusted root for ");
            put_text(sh, ts->untrusted_issuer);
            shell_ewrite(sh, "\n", 1);
        }
        if (j->m && j->a.smtp_starttls) {
            // tls roots add speaks TLS from the start, so it can't ask this port.
            shell_eprintf(sh, "mail: to trust its root, add it to /var/conf/tls/roots.pem and run "
                              "'tls roots approve' as root (man tls)\n");
        } else {
            char ps[8] = "";                    // tls roots add checks port 443 unless told
            if (port != 443)
                snprintf(ps, sizeof(ps), ":%u", port);
            shell_eprintf(sh, "mail: to trust its root, run 'tls roots add %s%s' as root "
                              "(man tls)\n", host, ps);
        }
    }
    shell_job_failed(sh);
}

// --- the account's sync state belongs to one mailbox (#527, F047) ------------------------------
//
// mail remove keeps the mail and its sync state on the card, so that `mail add` of the same
// mailbox (with another cap, say) goes on from it. But the name may come back for another
// mailbox: its states would push the old mailbox's queued flags, moves and deletes at the new
// server. So `mail add` stamps the state directory with the server and the login (`owner`), and a
// stamp for another mailbox has the old states removed first, their pending changes counted.

// claim_state()'s working space: on the heap for the call only.
typedef struct {
    char dir[MAIL_SYNC_PATH_MAX], have[MAIL_HOST_MAX + MAIL_USER_MAX + 4];
    char path[MAIL_SYNC_PATH_MAX + 264];    // dir, '/' and a long file name
    fs_stat_t st;                           // claim_state()'s listing, then
    fs_dir_t d;                             //   mail_answered_drop_all()'s
    fs_file_t f;                            // the owner stamp, then each state file
    stage_t stage;                          // the new stamp
} claim_work_t;

// The local changes not yet sent in the state file at path (0 if it can't be read), read as
// `who` through f.
static uint32_t state_pending(const fs_cred_t *who, const char *path, fs_file_t *f) {
    uint8_t buf[MAIL_STATE_HEADER];
    size_t got = 0;
    if (fs_open(f, who, path, FS_O_READ) != FS_OK)
        return 0;
    mail_fstate_t st = {0};
    uint32_t count = 0, pending = 0, last = 0;
    if (fs_read(f, buf, MAIL_STATE_HEADER, &got) == FS_OK && got == MAIL_STATE_HEADER &&
        !mail_fstate_header(buf, &st, &count)) {
        for (uint32_t i = 0; i < count; i++) {
            mail_rec_t r;
            if (fs_read(f, buf, MAIL_STATE_RECORD, &got) != FS_OK || got != MAIL_STATE_RECORD ||
                mail_fstate_record(buf, &st, last, &r))
                break;
            last = r.uid;
            pending += mail_rec_pending(&r);
        }
    }
    fs_close(f);
    return pending;
}

// Every call as the account's owner (ref->who): the account's sync state is mail data in the
// owner's /var/mail/<uid>.
static void claim_state(shell_t *sh, const mail_ref_t *ref, const mail_account_t *a,
                        claim_work_t *w) {
    const fs_cred_t *who = ref->who;
    char want[MAIL_HOST_MAX + MAIL_USER_MAX + 4];
    int wn = snprintf(want, sizeof(want), "%s\n%s\n", a->host, a->user);
    if (!mail_path(MAIL_P_STATE, ref, NULL, w->dir, sizeof(w->dir)))
        return;
    snprintf(w->path, sizeof(w->path), "%s/owner", w->dir);
    size_t got = 0;
    bool stamped = fs_open(&w->f, who, w->path, FS_O_READ) == FS_OK;
    if (stamped) {
        fs_read(&w->f, w->have, sizeof(w->have) - 1, &got);
        fs_close(&w->f);
        w->have[got] = '\0';
    }
    if (stamped && strcmp(w->have, want) != 0 && fs_opendir(&w->d, who, w->dir) == FS_OK) {
        uint32_t states = 0, pending = 0;
        while (fs_readdir(&w->d, &w->st) == FS_OK && w->st.name[0]) {
            const char *name = w->st.name;
            size_t n = strlen(name);
            bool state = n > 6 && !strcmp(name + n - 6, ".state");
            bool index = (n > 4 && !strcmp(name + n - 4, ".idx")) ||  // its summaries (#961)
                         (n > 8 && !strcmp(name + n - 8, ".idx.new"));
            if (w->st.kind == FS_KIND_DIR || !(state || index || !strcmp(name, "folders") ||
                                                !strcmp(name, MAIL_FLIST_NAME)))
                continue;
            int pn = snprintf(w->path, sizeof(w->path), "%s/%s", w->dir, name);
            if (pn < 0 || (size_t)pn >= sizeof(w->path))
                continue;
            if (state)
                pending += state_pending(who, w->path, &w->f);
            if (fs_remove(who, w->path) == FS_OK)
                states += state;
        }
        fs_closedir(&w->d);
        mail_answered_drop_all(who, ref, &w->d, &w->st, w->path, sizeof(w->path));  // #915
        shell_printf(sh, "mail add: '%s' was another mailbox before: its sync state here (%u "
                         "folder(s), %u local change(s) not sent) was removed\n",
                     a->name, (unsigned)states, (unsigned)pending);
        snprintf(w->path, sizeof(w->path), "%s/owner", w->dir);
    }
    if (stamped && !strcmp(w->have, want))
        return;                             // the same mailbox: its stamp stays as it is
    // Staged: a cut leaves the old stamp or the new one, never an empty one, which the next
    // `mail add` would take for another mailbox's.
    (void)mail_make_dirs(who, w->dir);
    fs_err_t err = stage_open(&w->stage, who, w->path);
    if (err == FS_OK) {
        size_t wr = 0;
        err = fs_write(&w->stage.f, want, (size_t)wn, &wr);
        if (err == FS_OK && wr != (size_t)wn)
            err = FS_NOSPC;
        if (err == FS_OK)
            err = stage_commit(&w->stage);
        else
            stage_abort(&w->stage);
    }
    // The old stamp must not stay: it would say that this mailbox's states are the other's. Emptied,
    // it is nobody's, and the next `mail add` removes them.
    if (err != FS_OK && stamped &&
        fs_open(&w->f, who, w->path, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC) == FS_OK)
        fs_close(&w->f);
    if (err != FS_OK)
        shell_eprintf(sh, "mail add: whose mailbox '%s' is couldn't be noted beside its sync state "
                          "(%s)\n", a->name, fs_strerror(err));
}

static void logged_in(shell_t *sh, login_job_t *j) {
    uint32_t ms = now_ms() - j->t0;
    if (j->work)
        return;                         // the work said what it found
    if (!j->adding) {
        shell_printf(sh, "mail: %s: logged in to %s and %s as %s and out again (%u ms)\n",
                     j->a.name, j->a.host, j->a.smtp, j->a.user, (unsigned)ms);
        return;
    }
    // The state stamp's working space first: an account saved is an account claimed.
    // Small (1.9 KB): stays in SRAM, not worth the pool (psram.md §5). The reserve isn't kept: the
    // connection, still open, is in the room it was counted in (new_job()), and an account isn't
    // refused for that once both its logins worked.
    claim_work_t *cw = heap_alloc_in(HEAP_MAIL, HEAP_FAST, sizeof(*cw));
    const char *err = cw ? mail_store_add(&j->a) : "out of memory";
    if (err) {
        heap_release(HEAP_MAIL, cw);
        fail(sh, "mail add", j->a.name, err);
        shell_eprintf(sh, "mail add: the account isn't saved\n");
        return;
    }
    shell_printf(sh, "mail: account '%s' added: logged in to %s and %s as %s (%u ms)\n",
                 j->a.name, j->a.host, j->a.smtp, j->a.user, (unsigned)ms);
    claim_state(sh, &j->ref, &j->a, cw);
    heap_release(HEAP_MAIL, cw);
    shell_log_change(sh, "mail: account %s added (%s, user %s)", j->a.name,
                     j->a.host, j->a.user);
}

// The domain EHLO falls back to: the From address's, else "localhost".
static const char *from_domain(const mail_account_t *a) {
    const char *at = strrchr(a->from, '@');
    if (!at || !at[1])
        return "localhost";
    for (const char *p = at + 1; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') ||
              *p == '-' || *p == '.'))
            return "localhost";
    return at + 1;
}

// IMAP logged out cleanly: the SMTP login. False if it can't start (said why; job freed).
static bool smtp_begin(shell_t *sh, login_job_t *j) {
    tls_close(j->tls);
    j->tls = NULL;
    mail_session_wipe(&j->s);
    j->m = heap_zalloc_in(HEAP_MAIL, HEAP_INTERNAL, sizeof(*j->m));    // secret (psram.md §3.3)
    if (j->m)
        j->tls = smtp_conn_open(&j->a, CONNECT_TIMEOUT_MS);
    if (!j->m || !j->tls) {
        fail(sh, "mail", j->a.name, "out of memory");
        if (j->adding)
            shell_eprintf(sh, "mail add: the account isn't saved\n");
        job_free(j);
        return false;
    }
    shell_eprintf(sh, "mail: logging in to %s:%u (SMTP)...\n", j->a.smtp,
                  (unsigned)j->a.smtp_port);
    shell_job_ready(sh);                    // the connection's first look: no wake comes for it
    return true;
}

// The SMTP phase of the job: connect, log in, QUIT. True while it goes on.
static bool smtp_phase(shell_t *sh, login_job_t *j) {
    if (!j->smtp_started) {
        tls_state_t st = smtp_conn_poll(j->tls, &j->smtp_clear);
        if (st == TLS_FAILED || st == TLS_CLOSED) {
            tls_failed(sh, j);
            if (j->adding)
                shell_eprintf(sh, "mail add: the account isn't saved\n");
            job_free(j);
            return false;
        }
        if (st != TLS_READY) {
            mail_net_wait(sh);
            return true;
        }
        char pw[MAIL_PASSWORD_MAX + 1];
        const char *err = mailkey_open(&j->a, pw, sizeof(pw));
        mail_io_t io = metered_io(j->tls);
        bool ok = !err && smtp_conn_login(&j->a, j->m, &io, pw, strlen(pw), from_domain(&j->a),
                                          now_ms());
        keyprov_wipe(pw, sizeof(pw));
        j->smtp_started = true;
        if (!ok) {
            fail(sh, "mail", j->a.name, err ? err : smtp_error(j->m));
            if (j->adding)
                shell_eprintf(sh, "mail add: the account isn't saved\n");
            job_free(j);
            return false;
        }
    }
    if (tls_poll(j->tls) == TLS_FAILED) {
        tls_failed(sh, j);
        if (j->adding)
            shell_eprintf(sh, "mail add: the account isn't saved\n");
        job_free(j);
        return false;
    }
    smtp_state_t st = smtp_step(j->m, now_ms());
    if (st == SMTP_S_READY) {
        smtp_quit(j->m, now_ms());
        st = smtp_step(j->m, now_ms());
    }
    if (st == SMTP_S_DONE) {
        logged_in(sh, j);
        job_free(j);
        return false;
    }
    if (st == SMTP_S_FAILED) {
        shell_eprintf(sh, "mail: %s: SMTP %s:%u: ", j->a.name, j->a.smtp, (unsigned)j->a.smtp_port);
        put_text(sh, smtp_error(j->m));
        shell_ewrite(sh, "\n", 1);
        if (j->adding)
            shell_eprintf(sh, "mail add: the account isn't saved\n");
        shell_job_failed(sh);
        job_free(j);
        return false;
    }
    mail_net_next(sh, true);
    return true;
}

static bool login_step_inner(shell_t *sh, void *arg, bool cancel);

// One step of the job, timed: its longest step is what the main loop (SSH, USB, the watchdog)
// waits for (#456).
static bool login_step(shell_t *sh, void *arg, bool cancel) {
    uint64_t t0 = time_us_64();
    mail_net_step();
    bool more = login_step_inner(sh, arg, cancel);
    uint32_t us = (uint32_t)(time_us_64() - t0);
    if (us > meter.step_max_us)
        meter.step_max_us = us;
    return more;
}

static bool login_step_inner(shell_t *sh, void *arg, bool cancel) {
    login_job_t *j = arg;
    if (!cancel && j->m)
        return smtp_phase(sh, j);
    if (cancel) {
        shell_eprintf(sh, "mail: stopped%s\n", j->adding ? "; the account isn't saved" : "");
        if (j->work_end) {
            j->work_end(j, true);           // a sync writes its state now
            j->work_end = NULL;
        }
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
        if (st != TLS_READY) {
            mail_net_wait(sh);
            return true;
        }
        // With the clock unset, tls/ doesn't start this connection at all (TLS_USER,
        // tls_admit_clock()): the certificate's dates were checked.
        mail_io_t io = metered_io(j->tls);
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
        job_done(sh, j);
        return false;
    }
    mail_state_t st = mail_session_step(&j->s, now_ms());
    bool working = st == MAIL_S_READY || (st == MAIL_S_BUSY && j->work);
    if (working && (!j->work || j->work(sh, j))) {
#ifdef SOS_TEST_COMMANDS
        stack_said(sh);                     // the work is over: before the logout
#endif
        mail_session_logout(&j->s, now_ms());
        st = mail_session_step(&j->s, now_ms());
    }
    if (st != MAIL_S_DONE && st != MAIL_S_FAILED) {
        // READY after a work's step: its next one is card work or a command, nothing awaited. A
        // session held for card work, or with bytes left to parse, read nothing: ready too.
        mail_net_next(sh, j->s.st != MAIL_S_READY);
        return true;
    }
    if (mail_session_alert(&j->s)[0]) {
        shell_eprintf(sh, "mail: the server says: ");
        put_text(sh, mail_session_alert(&j->s));
        shell_ewrite(sh, "\n", 1);
    }
    if (st == MAIL_S_DONE && j->smtp_too)
        return smtp_begin(sh, j);
    if (st == MAIL_S_DONE)
        logged_in(sh, j);
    else
        fail(sh, "mail", j->a.name, mail_session_error(&j->s));
    job_done(sh, j);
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

// The job of a command that logs in, admitted first: itself, the TLS connection still to come (with
// the room promised to others still opening, #914) and the largest block the command then takes
// beside them, `extra` bytes of SRAM (0: none there, or none at all). NULL after saying why
// (job_admitted(): false, for a command that asks questions before its job, mail add). With `what` NULL the caller has its own admission to make, once it has read the account (mail sync).
//
// `extra` may be a HEAP_BULK block's fallback, which keeps the reserve: an admitted one finds it
// inside the room counted for the connection. The sync's admission (sync_need()) leans on the same
// room, with MAIL_HEAP_KEEP over it.
_Static_assert(TLS_HEAP_NEEDED >= HEAP_RESERVE,
               "an admitted table's SRAM fallback keeps the reserve inside the connection's room");
static bool job_admitted(shell_t *sh, const char *cmd, size_t extra, const char *what) {
    if (busy) {
        fail(sh, cmd, NULL, "busy: a mail command is running in another shell");
        return false;
    }
    const size_t own = sizeof(login_job_t);
    char why[128];
    if (what && mail_admission(own + extra + TLS_HEAP_NEEDED + heap_reserve_opening_share(),
                               extra > own ? extra : own, what, why, sizeof(why))) {
        fail(sh, cmd, NULL, why);
        return false;
    }
    return true;
}

static login_job_t *new_job(shell_t *sh, const char *cmd, size_t extra, const char *what) {
    if (!job_admitted(sh, cmd, extra, what))
        return NULL;
    // secret (psram.md §3.3)
    login_job_t *j = heap_zalloc_in(HEAP_MAIL, HEAP_INTERNAL, sizeof(*j));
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
// coming (the session ends, the console locks), and nothing must be left held then. One form is
// enough because a `mail add` is refused while another shell's question is open (mail_add(),
// shell_question_taken(), users.md §8.1); one whose question was dropped starts it again. The
// password isn't kept here: its answer is sealed into a job at once.

static mail_account_t form;
static mail_ref_t form_ref;             // whose it is (form.owner, form.name), as mail_add() resolved it
static char form_spec[MAIL_SPEC_MAX];   // as typed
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
    memset(&form_ref, 0, sizeof(form_ref));
    return true;
}

static void got_password(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (cancelled(sh, answer))
        return;
    size_t n = strlen(answer);
    login_job_t *j = new_job(sh, "mail add", sizeof(smtp_t), "for the login");
    const char *err = NULL;
    if (j) {
        j->a = form;
        j->ref = form_ref;
        snprintf(j->spec, sizeof(j->spec), "%s", form_spec);
        err = mailkey_seal(&j->a, answer, n);           // checks it, and seals it for the file
        if (!err) {
            memcpy(j->pw, answer, n);
            j->pw_len = n;
        }
    }
    keyprov_wipe(answer, n);
    memset(&form, 0, sizeof(form));
    memset(&form_ref, 0, sizeof(form_ref));
    if (!j)
        return;
    if (err) {
        fail(sh, "mail add", j->a.name, err);
        job_free(j);
        return;
    }
    j->adding = true;
    j->smtp_too = true;                 // saved only once both logins work
    start_login(sh, j);
}

// P1: the newest 500 messages per folder unless set otherwise, up to 2000.
static void got_cap(shell_t *sh, char *answer, void *arg);
static char cap_prompt[48];

static void ask_cap(shell_t *sh) {
    snprintf(cap_prompt, sizeof(cap_prompt), "Messages to keep per folder [%d]: ",
             MAIL_CAP_DEFAULT);
    shell_ask(sh, cap_prompt, false, got_cap, NULL);
}

static void got_cap(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (cancelled(sh, answer))
        return;
    char *v = trim(answer);
    unsigned cap = MAIL_CAP_DEFAULT;
    if (*v) {
        char *end;
        unsigned long c = strtoul(v, &end, 10);
        if (*end || c == 0 || c > MAIL_CAP_MAX || *v < '1' || *v > '9') {
            shell_eprintf(sh, "mail add: keep 1-%d messages per folder\n", MAIL_CAP_MAX);
            ask_cap(sh);
            return;
        }
        cap = (unsigned)c;
    }
    form.cap = cap;
    shell_printf(sh, "The app password is sealed for this board and kept on the card.\n");
    shell_ask(sh, "App password: ", true, got_password, NULL);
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
    // An address mail send can use: a bare login name (the default when none is typed) saved
    // here made every send fail later (#527, F045).
    const char *err = mail_account_from_ok(form.from)
                          ? mail_account_check(&form)
                          : "the From address isn't one mail can be sent from (name@domain)";
    if (err) {
        shell_eprintf(sh, "mail add: %s\n", err);
        shell_ask(sh, from_prompt, false, got_from, NULL);
        return;
    }
    ask_cap(sh);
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

// The SMTP server (email-send.md §6): by default the IMAP host with "smtp." for "imap.".
static void got_smtp(shell_t *sh, char *answer, void *arg);
static void got_smtp_port(shell_t *sh, char *answer, void *arg);
static char smtp_prompt[MAIL_HOST_MAX + 24];
static char smtp_default[MAIL_HOST_MAX + 1];

static void ask_smtp(shell_t *sh) {
    smtp_default[0] = '\0';
    size_t n = strnlen(form.host, MAIL_HOST_MAX);      // "smtp." is as long as "imap."
    if (n > 5 && !strncmp(form.host, "imap.", 5)) {
        memcpy(smtp_default, "smtp.", 5);
        memcpy(smtp_default + 5, form.host + 5, n - 5);
        smtp_default[n] = '\0';
    }
    if (smtp_default[0])
        snprintf(smtp_prompt, sizeof(smtp_prompt), "SMTP server [%s]: ", smtp_default);
    else
        snprintf(smtp_prompt, sizeof(smtp_prompt), "SMTP server: ");
    shell_ask(sh, smtp_prompt, false, got_smtp, NULL);
}

static void got_smtp(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (cancelled(sh, answer))
        return;
    char *v = trim(answer);
    for (char *p = v; *p; p++)
        if (*p >= 'A' && *p <= 'Z')
            *p = (char)(*p - 'A' + 'a');
    if (!*v)
        v = smtp_default;
    if (!mail_host_ok(v)) {
        shell_eprintf(sh, "mail add: a host name is letters, digits, '-' and '.', 1-%d "
                          "(smtp.gmail.com)\n", MAIL_HOST_MAX);
        shell_ask(sh, smtp_prompt, false, got_smtp, NULL);
        return;
    }
    strcpy(form.smtp, v);
    shell_ask(sh, "SMTP port [465]: ", false, got_smtp_port, NULL);
}

// TLS from the start, or asked for in the clear (email.md §10). The usual one for the port is
// offered, and what is answered is saved: never worked out from the port later.
static const char *smtp_tls_prompt(void) {
    return form.smtp_port == 587 ? "SMTP security, tls or starttls [starttls]: "
                                 : "SMTP security, tls or starttls [tls]: ";
}

static void got_smtp_tls(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (cancelled(sh, answer))
        return;
    char *v = trim(answer);
    if (*v && strcasecmp(v, "tls") != 0 && strcasecmp(v, "starttls") != 0) {
        shell_eprintf(sh, "mail add: tls (from the start, as on port 465) or starttls (asked for "
                          "first, as on 587); there is no login without TLS\n");
        shell_ask(sh, smtp_tls_prompt(), false, got_smtp_tls, NULL);
        return;
    }
    form.smtp_starttls = *v ? strcasecmp(v, "starttls") == 0 : form.smtp_port == 587;
    shell_ask(sh, "User name: ", false, got_user, NULL);
}

static void got_smtp_port(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (cancelled(sh, answer))
        return;
    char *v = trim(answer);
    unsigned port = 465;
    if (*v) {
        char *end;
        unsigned long p = strtoul(v, &end, 10);
        if (*end || p == 0 || p > 65535 || *v < '1' || *v > '9') {
            shell_eprintf(sh, "mail add: a port is 1-65535 (465: TLS from the start; 587: "
                              "STARTTLS)\n");
            shell_ask(sh, "SMTP port [465]: ", false, got_smtp_port, NULL);
            return;
        }
        port = (unsigned)p;
    }
    form.smtp_port = (uint16_t)port;
    shell_ask(sh, smtp_tls_prompt(), false, got_smtp_tls, NULL);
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
    ask_smtp(sh);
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
    // D-4-3 (the user's): Gmail keeps its own copy of mail sent through it; elsewhere the board
    // appends one to Sent.
    form.sent_append = strcmp(form.host, "imap.gmail.com") != 0;
    shell_ask(sh, "Port [993]: ", false, got_port, NULL);
}

static void mail_add(shell_t *sh, const char *name) {
    mail_ref_t ref;
    const char *why = mail_ref_resolve(sh, name, &ref);
    if (why) {
        fail(sh, "mail add", name, why);
        return;
    }
    why = mailkey_unavailable();
    if (why) {
        fail(sh, "mail add", NULL, why);
        return;
    }
    if (mail_store_exists(&ref)) {
        fail(sh, "mail add", name, "the account exists (mail remove it first)");
        return;
    }
    // Before the questions, and again when the password is in.
    if (!job_admitted(sh, "mail add", sizeof(smtp_t), "for the login"))
        return;
    // One form, so one asker: with two shells a second `mail add` would write over the answers of
    // the first (users.md §8.1). One whose question was dropped holds nothing.
    static const shell_answer_fn steps[] = {got_host, got_port, got_user, got_from, got_smtp,
                                            got_smtp_port, got_smtp_tls, got_cap,
                                            got_password};
    if (shell_question_taken(sh, "mail add", SHELL_QUESTIONS(steps)))
        return;
    memset(&form, 0, sizeof(form));
    form_ref = ref;
    snprintf(form_spec, sizeof(form_spec), "%s", name);
    form.owner = ref.uid;
    strcpy(form.name, ref.name);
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
    uint16_t map_off;                   // its card name in mapped[] (with why NULL)
} folder_t;

typedef struct {
    unsigned phase;                     // 0: LIST to send, 1: LIST out, 2: STATUSes, 3: done
    unsigned n, next, cur;
    unsigned dropped;                   // more than FOLDERS_MAX, or names past the buffer
    folder_t f[FOLDERS_MAX];
    char names[FOLDER_NAMES_MAX];
    size_t used;
    char mapped[FOLDER_NAMES_MAX * 2];  // card names, NUL-terminated (escapes lengthen them)
    size_t mapped_used;
} folders_t;

static const char *mapped_name(const folders_t *fs, const folder_t *f) {
    return fs->mapped + f->map_off;
}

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

// Map every name. (#564 marked every one of a group FAT would take for one name; on ext4 a
// name is its bytes, and the mapping gives no two server names one card name.)
static void folders_map(folders_t *fs) {
    for (unsigned i = 0; i < fs->n; i++) {
        folder_t *f = &fs->f[i];
        char out[MAIL_FOLDER_MAX + 1];
        f->why = f->cut ? "the server's name is too long"
                        : mail_folder_map(fs->names + f->off, f->len, f->delim, out, sizeof(out));
        if (f->why)
            continue;                   // out wasn't written (#564)
        size_t n = strlen(out) + 1;
        if (n - 1 + sizeof(".state") - 1 > 255)
            f->why = "the name is too long for the card";  // its state file's name would be
        else if (n > sizeof(fs->mapped) - fs->mapped_used)
            f->why = "too many long names to list";
        if (f->why)
            continue;
        f->map_off = (uint16_t)fs->mapped_used;
        memcpy(fs->mapped + fs->mapped_used, out, n);
        fs->mapped_used += n;
    }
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
    if (j->s.st != MAIL_S_READY)
        return false;                       // a command is out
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

size_t mail_files_sram(size_t n) {
    return FS_HEAP_FILES == HEAP_BULK ? heap_bulk_sram(n) : n;
}

const char *mail_admission(size_t need, size_t block, const char *what, char *why, size_t cap) {
    bool total = !heap_admits(need);
    size_t largest = total || !block ? 0 : heap_largest_free();
    if (!total && largest >= block)
        return NULL;
    snprintf(why, cap, "not enough free memory %s (%u KB needed%s, %u KB %s; closing an SSH "
                       "session may help)", what,
             (unsigned)(((total ? need : block) + 1023) >> 10), total ? "" : " in one piece",
             (unsigned)((total ? heap_free() : largest) >> 10),
             total ? "free" : "the largest free");
    return why;
}

const char *mail_account_admission(char *why, size_t cap) {
    return mail_admission(sizeof(mail_account_t) + MAIL_ACCOUNT_FILE_MAX + 1 + heap_reserve(), 0,
                          "to read the account", why, cap);
}

static void mail_folders(shell_t *sh, const char *name) {
    login_job_t *j = new_job(sh, "mail folders", heap_bulk_sram(sizeof(folders_t)),
                             "for the folder list");
    if (!j)
        return;
    const char *err = job_load(sh, j, name);
    if (!err)
        err = mailkey_open(&j->a, j->pw, sizeof(j->pw));
    // LIST's table: names from the network, nothing a file reads or writes into (psram.md §5)
    if (!err && !(j->work_state = heap_zalloc_in(HEAP_MAIL, HEAP_BULK, sizeof(folders_t))))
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

// --- mail sync: LIST, then each chosen folder through mail/sync.h -----------------------------------
//
// LIST's table (folders_t, about 30 KB) is only needed to choose the folders: the chosen ones are
// copied out and the table freed before the folders' own block (mail_sync_size(): 29 KB at the
// default cap of 500, 94 KB at 2,000) is taken, so the two are never held together (#1374).

#define SYNC_TARGETS  4

typedef struct {
    char name[IMAP_TOKEN_MAX + 1];      // the server's name
    uint16_t len;
    char maildir[MAIL_SYNC_PATH_MAX];
    char state[MAIL_SYNC_PATH_MAX];
} sync_target_t;

typedef struct {
    const fs_cred_t *who;               // the account's owner's (j->ref): every folder's sync
    folders_t *fs;                      // LIST's answer until the targets are chosen (HEAP_MAIL)
    struct pick_work *pick;             // the Trash and targets' choice, freed with fs (HEAP_MAIL):
                                        // taken with the rest at the admission, not after login
                                        // when the connection's heap leaves no reserve (#915)
    mail_sync_t *y;                     // the folder being synced (HEAP_MAIL): taken once fs and
                                        // pick are given back (sync_take_block()), NULL until then
    unsigned phase;                     // 0 LIST to send, 1 LIST out, 2 next target, 3 syncing
    char only[IMAP_TOKEN_MAX + 1];      // the folder named on the command line ("" for P8's)
    sync_target_t target[SYNC_TARGETS];
    unsigned nt, t;
    // 2d: where pushed changes go, from this sync's LIST (never typed or read from the card
    // unchecked): the Trash, and the move targets by index (NULL: not in LIST).
    char trash[IMAP_TOKEN_MAX + 1];
    bool trash_marked;                  // LIST marks it \\Trash: only there is a delete permanent
    char targets_text[MAIL_TARGETS_FILE_MAX + 1];
    const char *targets[MAIL_TARGETS_MAX];
    unsigned ntargets;
    bool targets_bad;                   // the targets file broke a rule: no move pushed
    uint64_t bytes;                     // downloaded by the folders done so far (P7 is per sync)
    files_card_t gen;                   // files_card_last() when the account was read
    uint32_t deadline_ms;               // now_ms() when the sync's time limit is up
    bool late_logged;                   // its log line written (one per sync)
    bool failed;
} sync_work_t;

// The sync's time limit (MAIL_SYNC_TIME_LIMIT_MS). A test build can shorten it, to see a board
// sync stop on it: -DSOS_TEST_MAIL_SYNC_LIMIT_S=<seconds> (CMakeLists.txt).
static uint32_t sync_limit_ms(void) {
#ifdef SOS_TEST_MAIL_SYNC_LIMIT_S
    return (uint32_t)SOS_TEST_MAIL_SYNC_LIMIT_S * 1000u;
#else
    return MAIL_SYNC_TIME_LIMIT_MS;
#endif
}

// The one log line of a sync its time limit stopped, naming the folder it was on (or the next).
static void late_log(const login_job_t *j, sync_work_t *w, const char *folder, size_t len) {
    if (w->late_logged)
        return;
    w->late_logged = true;
    log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "mail: sync %s %.*s: %s (%u s)", j->a.name,
            (int)(len > 40 ? 40 : len), folder, MAIL_SYNC_DEADLINE_WHY,
            (unsigned)(sync_limit_ms() / 1000));
}

// The running sync's work, for mail_sync_progress(): set when its job starts, cleared when it
// ends (one mail job runs at a time). Its `y` is NULL until the folders are chosen, and once the
// folder's state has been given back.
static const sync_work_t *running_sync;
static uint32_t syncs_ended;                // mail_sync_count()

static void sync_end(login_job_t *j, bool cancelled) {
    sync_work_t *w = j->work_state;
    if (!w)
        return;
    syncs_ended++;
    if (running_sync == w)
        running_sync = NULL;
    if (w->y) {
        // Ctrl-C: what was downloaded is kept and its records saved (one staged write), unless
        // the card has gone: then there is nowhere to write and nothing to wait for.
        if (cancelled && sdcard_mounted())
            mail_sync_save_now(w->y);
        mail_sync_end(w->y);
        heap_release(HEAP_MAIL, w->y);
        w->y = NULL;
    }
    heap_release(HEAP_MAIL, w->fs);
    w->fs = NULL;
    heap_release(HEAP_MAIL, w->pick);
    w->pick = NULL;
}

static bool is_inbox_name(const char *s, size_t n) {
    return n == 5 && !strncasecmp(s, "INBOX", 5);
}

// noinline, with only_matches, sync_report and read_targets: each has a buffer of its own (a
// shown name, the targets line), and inlined into sync_work they piled up to 1848 bytes in an
// -O2 build, past -Wstack-usage's 1536 (#500). Apart, each is a leaf below sync_work, and the
// deepest chain stays under that figure.
static __attribute__((noinline)) void say_folder(shell_t *sh, const char *name, size_t len,
                                                 const char *what) {
    char shown[IMAP_TOKEN_MAX * 3 + 1];
    mail_folder_display(name, len, shown, sizeof(shown));
    shell_eprintf(sh, "mail sync: ");
    put_text(sh, shown);
    shell_eprintf(sh, ": %s\n", what);
}

// A target's paths. NULL, or why they can't be used (the name too long for the card).
static const char *target_paths(const mail_ref_t *ref, const char *mapped, sync_target_t *t) {
    const char *base = mapped[0] ? mapped : "INBOX";
    if (strlen(base) + sizeof(".state") - 1 > 255)
        return "the name is too long for the card";
    // The longest file under the Maildir: <maildir>/cur/<name>.
    if (!mail_path_folder(ref, mapped, t->maildir, sizeof(t->maildir), t->state, sizeof(t->state)) ||
        strlen(t->maildir) + 5 + MAIL_FILE_NAME_MAX >= sizeof(t->maildir) ||
        strlen(t->state) >= STAGE_PATH_MAX)
        return "the name is too long for the card";
    return NULL;
}

// The folders to sync: the one named (by its server name or as shown), else INBOX and the
// folder marked \Sent (P8). Copied out of LIST's table, which is then freed.
// A LIST'd name exactly, or NULL.
// The index of a LIST'd folder (that holds mail) named exactly `name`, or -1. LIST's names sit
// in fs->names one after another without terminators: copy one out with folder_name().
static int listed_index(const folders_t *fs, const char *name) {
    size_t n = strlen(name);
    for (unsigned i = 0; i < fs->n; i++)
        if (fs->f[i].len == n && !memcmp(fs->names + fs->f[i].off, name, n) &&
            holds_mail(&fs->f[i]))
            return (int)i;
    return -1;
}

// Folder i's name as a C string into out (cap bytes, IMAP_TOKEN_MAX + 1 is enough).
static void folder_name(const folders_t *fs, unsigned i, char *out, size_t cap) {
    size_t n = fs->f[i].len < cap - 1 ? fs->f[i].len : cap - 1;
    memcpy(out, fs->names + fs->f[i].off, n);
    out[n] = '\0';
}

static bool wire_name_ok(const char *name, size_t n) {
    return n && !memchr(name, '\r', n) && !memchr(name, '\n', n) && !memchr(name, '\0', n);
}

// The account's move-target file into names[] (text keeps them), read as `who` (the sync's).
// -1 if it breaks a rule, 0 if there is none.
static __attribute__((noinline)) int read_targets(const fs_cred_t *who, const mail_ref_t *ref,
                                                  char *text,
                                                  const char *names[MAIL_TARGETS_MAX]) {
    char path[MAIL_SYNC_PATH_MAX];
    if (!mail_path(MAIL_P_STATE, ref, "folders", path, sizeof(path)))
        return -1;
    fs_file_t f;
    fs_err_t err = fs_open(&f, who, path, FS_O_READ);
    if (err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR || err == FS_ISDIR)
        return 0;                           // no map yet (a file on the way: FS_NOTDIR on ext4;
                                            //   a directory in its place: FS_ISDIR)
    if (err != FS_OK)
        return -1;                          // there but unreadable: not "none" (#528, F044)
    uint64_t size = fs_size(&f);
    size_t got = 0;
    bool fits = size <= MAIL_TARGETS_FILE_MAX;
    if (fits)
        err = fs_read(&f, text, (size_t)size, &got);
    fs_close(&f);
    if (!fits || err != FS_OK)
        return -1;
    return mail_targets_parse(text, got, names);
}

// The Trash (the folder LIST marks \Trash, else one named Trash or [Gmail]/Trash) and the move
// targets that are in this LIST: mail_folder_pick()'s input and output, on the heap from the
// sync's admission until the targets are chosen (sync_work_t.pick).
typedef struct pick_work {
    mail_list_entry_t list[FOLDERS_MAX];    // LIST's folders (over the packed names, by length)
    int idx[MAIL_TARGETS_MAX];
} pick_work_t;

static unsigned pick_entries(const folders_t *fs, mail_list_entry_t *list) {
    for (unsigned i = 0; i < fs->n; i++) {
        list[i].name = fs->names + fs->f[i].off;
        list[i].len = fs->f[i].len;
        list[i].attrs = fs->f[i].attrs;
    }
    return fs->n;
}

// The Trash and the move targets of this sync, from this LIST only (mail_folder_pick()), in
// the block taken at the admission.
static void sync_trash_and_targets(shell_t *sh, login_job_t *j, sync_work_t *w) {
    folders_t *fs = w->fs;
    pick_work_t *pw = w->pick;
    const char **names = w->targets;        // the file's names, then those LIST has (or NULL)
    int n = read_targets(w->who, &j->ref, w->targets_text, names);
    w->targets_bad = n < 0;
    w->ntargets = n > 0 ? (unsigned)n : 0;
    if (w->targets_bad)
        shell_eprintf(sh, "mail sync: %s's move targets file isn't valid: no move is sent this "
                          "time\n", j->a.name);
    int trash;
    mail_folder_pick(pw->list, pick_entries(fs, pw->list), names, w->ntargets, &trash,
                     &w->trash_marked, pw->idx);
    w->trash[0] = '\0';
    if (trash >= 0)
        folder_name(fs, (unsigned)trash, w->trash, sizeof(w->trash));
    for (unsigned i = 0; i < w->ntargets; i++)      // the file's copy: the same bytes as LIST's
        if (pw->idx[i] < 0)
            w->targets[i] = NULL;
}

// LIST's answer kept on the card for the reader's folder browser (folderlist.h), staged and only
// when it differs from the file there. Every card call as the account's owner. A failure costs the
// browser its news, not the sync: one line in the log.
typedef struct {
    fs_file_t f;
    stage_t stage;
    char path[MAIL_SYNC_PATH_MAX];
    char line[MAIL_FLIST_LINE_MAX];
    char have[MAIL_FLIST_LINE_MAX];
    char out[1024];                         // the staged file's writes, gathered
    size_t used;
} flist_work_t;

// Line i of the file for this LIST: the header, a line a folder (0 bytes for one it leaves out),
// and at fs->n + 1 the mark that the server has more, if any was left out.
static size_t flist_line(const folders_t *fs, unsigned i, char out[MAIL_FLIST_LINE_MAX]) {
    if (i > fs->n) {
        bool more = fs->dropped != 0;
        for (unsigned k = 1; !more && k <= fs->n; k++)
            more = flist_line(fs, k, out) == 0;
        memcpy(out, MAIL_FLIST_MORE, sizeof(MAIL_FLIST_MORE) - 1);
        return more ? sizeof(MAIL_FLIST_MORE) - 1 : 0;
    }
    if (i == 0) {
        memcpy(out, MAIL_FLIST_HEADER, sizeof(MAIL_FLIST_HEADER) - 1);
        return sizeof(MAIL_FLIST_HEADER) - 1;
    }
    const folder_t *f = &fs->f[i - 1];
    return f->cut ? 0 : mail_flist_line(out, f->attrs, f->delim, fs->names + f->off, f->len);
}

static bool flist_same(const fs_cred_t *who, const folders_t *fs, flist_work_t *w) {
    if (fs_open(&w->f, who, w->path, FS_O_READ) != FS_OK)
        return false;
    uint64_t total = 0;
    bool same = true;
    for (unsigned i = 0; same && i <= fs->n + 1; i++) {
        size_t n = flist_line(fs, i, w->line), got = 0;
        same = !n || (fs_read(&w->f, w->have, n, &got) == FS_OK && got == n &&
                      !memcmp(w->have, w->line, n));
        total += n;
    }
    same = same && fs_size(&w->f) == total;
    fs_close(&w->f);
    return same;
}

static fs_err_t flist_flush(flist_work_t *w) {
    size_t wrote = 0;
    fs_err_t err = w->used ? fs_write(&w->stage.f, w->out, w->used, &wrote) : FS_OK;
    if (err == FS_OK && wrote != w->used)
        err = FS_NOSPC;
    w->used = 0;
    return err;
}

// The stamp `mail add` writes beside an account's states (claim_state()), for a state directory
// that has none: one made anew since, after its removal by hand (man mail, UPDATING). This sync
// takes the states there for this mailbox's, so it says whose they are; without the stamp a
// later `mail add` of the name for another mailbox would keep them. Staged, as there.
static fs_err_t sync_stamp(const login_job_t *j, const fs_cred_t *who, flist_work_t *w) {
    if (!mail_path(MAIL_P_STATE, &j->ref, "owner", w->path, sizeof(w->path)))
        return FS_NAMETOOLONG;
    fs_err_t err = fs_open(&w->f, who, w->path, FS_O_READ);
    if (err == FS_OK)
        fs_close(&w->f);
    if (err != FS_NOENT)
        return err;
    int n = snprintf(w->out, sizeof(w->out), "%s\n%s\n", j->a.host, j->a.user);
    if (n < 0 || (size_t)n >= sizeof(w->out))
        return FS_NAMETOOLONG;
    if ((err = stage_open(&w->stage, who, w->path)) != FS_OK)
        return err;
    size_t wrote = 0;
    err = fs_write(&w->stage.f, w->out, (size_t)n, &wrote);
    if (err == FS_OK && wrote != (size_t)n)
        err = FS_NOSPC;
    if (err != FS_OK) {
        stage_abort(&w->stage);
        return err;
    }
    return stage_commit(&w->stage);
}

static __attribute__((noinline)) void sync_keep_list(const login_job_t *j, const sync_work_t *sw) {
    const folders_t *fs = sw->fs;
    // Small (3 KB) and for the call only: no reserve kept, as the connection, still open, is in the
    // room it was counted in (claim_work_t).
    flist_work_t *w = heap_alloc_in(HEAP_MAIL, HEAP_FAST, sizeof(*w));
    fs_err_t err = FS_OK;
    if (w) {
        w->used = 0;
        if (!mail_path(MAIL_P_STATE, &j->ref, NULL, w->path, sizeof(w->path)))
            err = FS_NAMETOOLONG;
        else
            err = mail_make_dirs(sw->who, w->path);
        if (err == FS_OK && (err = sync_stamp(j, sw->who, w)) != FS_OK) {
            log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
                    "mail: sync %s: whose mailbox it is isn't noted beside its state: %s",
                    j->a.name, fs_strerror(err));
            err = FS_OK;                    // the list all the same
        }
        if (err == FS_OK &&
            !mail_path(MAIL_P_STATE, &j->ref, MAIL_FLIST_NAME, w->path, sizeof(w->path)))
            err = FS_NAMETOOLONG;
        if (err == FS_OK && !flist_same(sw->who, fs, w) &&
            (err = stage_open(&w->stage, sw->who, w->path)) == FS_OK) {
            for (unsigned i = 0; err == FS_OK && i <= fs->n + 1; i++) {
                size_t n = flist_line(fs, i, w->line);
                if (n > sizeof(w->out) - w->used)
                    err = flist_flush(w);
                memcpy(w->out + w->used, w->line, n);
                w->used += n;
            }
            if (err == FS_OK)
                err = flist_flush(w);
            if (err == FS_OK)
                err = stage_commit(&w->stage);
            else
                stage_abort(&w->stage);
        }
    }
    heap_release(HEAP_MAIL, w);
    if (!w || err != FS_OK)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "mail: sync %s: the folder list isn't saved: %s",
                j->a.name, w ? fs_strerror(err) : "out of memory");
}

// Whether `sync <folder>` names this folder: its server name, its shown name, or INBOX.
static __attribute__((noinline)) bool only_matches(const char *only, const char *name,
                                                   size_t len) {
    char shown[IMAP_TOKEN_MAX * 3 + 1];
    mail_folder_display(name, len, shown, sizeof(shown));
    return (strlen(only) == len && !memcmp(only, name, len)) || !strcmp(only, shown) ||
           (is_inbox_name(name, len) && !strcasecmp(only, "INBOX"));
}

static void sync_choose(shell_t *sh, login_job_t *j, sync_work_t *w) {
    folders_t *fs = w->fs;
    w->nt = 0;
    for (unsigned i = 0; i < fs->n && w->nt < SYNC_TARGETS; i++) {
        folder_t *f = &fs->f[i];
        const char *name = fs->names + f->off;
        bool want;
        if (w->only[0]) {
            want = only_matches(w->only, name, f->len);
        } else {
            want = is_inbox_name(name, f->len) || (f->attrs & IMAP_LIST_SENT);
        }
        if (!want)
            continue;
        const char *why = !holds_mail(f) ? "it holds only folders" : f->why;
        sync_target_t *t = &w->target[w->nt];
        if (!why)
            why = target_paths(&j->ref, mapped_name(fs, f), t);
        if (why) {
            char what[160];
            snprintf(what, sizeof(what), "not synced: %s", why);
            say_folder(sh, name, f->len, what);
            continue;
        }
        memcpy(t->name, name, f->len);
        t->name[f->len] = '\0';
        t->len = f->len;
        w->nt++;
    }
    heap_release(HEAP_MAIL, w->fs);
    w->fs = NULL;
    heap_release(HEAP_MAIL, w->pick);
    w->pick = NULL;
    if (w->nt == 0) {
        fail(sh, "mail sync", j->a.name,
             w->only[0] ? "no such folder that can be synced (mail folders lists them)"
                        : "neither INBOX nor a Sent folder can be synced");
        w->failed = true;
    }
}

static __attribute__((noinline)) void sync_report(shell_t *sh, sync_work_t *w,
                                                  const sync_target_t *t) {
    const mail_sync_stats_t *st = mail_sync_stats(w->y);
    char shown[IMAP_TOKEN_MAX * 3 + 1];
    mail_folder_display(t->name, t->len, shown, sizeof(shown));
    put_out(sh, shown);
    shell_printf(sh, ": %u new", (unsigned)st->downloaded);
    if (st->header_only)
        shell_printf(sh, " (%u as header only: over 1 MB)", (unsigned)st->header_only);
    if (st->oversized_kept)
        shell_printf(sh, " (%u as header only: larger than the server announced)",
                     (unsigned)st->oversized_kept);
    if (st->oversized)                      // #484: the rest of its batch was kept
        shell_printf(sh, " (UID %u: the server sent %llu bytes for a message it announced as %u;"
                         " %s%s)",
                     (unsigned)st->oversized_uid, (unsigned long long)st->oversized_seen,
                     (unsigned)st->oversized_size,
                     st->oversized_header ? "its header was too large too, so it is skipped"
                                          : "skipped, its header comes at the next sync",
                     st->oversized > 1 ? "; others too" : "");
    if (st->removed)
        shell_printf(sh, ", %u removed", (unsigned)st->removed);
    if (st->trimmed)                        // #527: the cap was lowered
        shell_printf(sh, " (%u record(s) over the account's cap dropped, the oldest first; "
                         "local changes kept)", (unsigned)st->trimmed);
    if (st->state_broken)
        shell_printf(sh, " (the folder's state here wasn't valid: started again)");
    if (st->refetched)                      // #531
        shell_printf(sh, " (%u downloaded again: their files had gone)",
                     (unsigned)st->refetched);
    if (!st->late || st->listed)            // stopped by its time limit before the listing: not known
        shell_printf(sh, "; %u kept of %u on the server", (unsigned)st->listed,
                     (unsigned)st->exists);
    if (st->reset)
        shell_printf(sh, " (the server reset the folder: its copy here started again)");
    if (st->pushed_flags)
        shell_printf(sh, ", %u flag change(s) sent", (unsigned)st->pushed_flags);
    if (st->pushed_deletes)
        shell_printf(sh, ", %u moved to Trash", (unsigned)st->pushed_deletes);
    if (st->permanent)
        shell_printf(sh, ", permanently deleted %u", (unsigned)st->permanent);
    if (st->pushed_moves)
        shell_printf(sh, ", %u moved", (unsigned)st->pushed_moves);
    if (st->flagged_only)
        shell_printf(sh, ", %u flagged \\Deleted, not expunged (the server has no UIDPLUS)",
                     (unsigned)st->flagged_only);
    if (st->self_dropped)
        shell_printf(sh, " (%u delete(s) or move(s) into this folder itself can't be done: back "
                         "in the list%s)", (unsigned)st->self_dropped,
                     w->trash[0] && !w->trash_marked ? "; the server doesn't mark its Trash, so "
                     "nothing is deleted for good there" : "");
    if (st->unconfirmed)
        shell_printf(sh, " (%u delete(s) in Trash weren't confirmed as permanent: back in the "
                         "list, delete again to be asked)", (unsigned)st->unconfirmed);
    if (st->left_pending)
        shell_printf(sh, " (%u change(s) not sent this time)", (unsigned)st->left_pending);
    if (st->dropped_pending)
        shell_printf(sh, " (%u local change(s) dropped: gone on the server, reset, or over the "
                         "account's cap)",
                     (unsigned)st->dropped_pending);
    if (st->short_listing)
        shell_printf(sh, " (the server listed fewer messages than it has: nothing removed this "
                         "time)");
    else if (st->unreliable)
        shell_printf(sh, " (the server changed the folder while it was listed: nothing removed "
                         "this time)");
    if (st->stopped)
        shell_printf(sh, " (%s)", st->stop_why ? st->stop_why : "stopped");
    shell_printf(sh, "\n");
}

static uint64_t clock_us(void) {
    return time_us_64();
}

// A line per folder in the log (daemon, info): what it did and where the time went, to size
// first syncs (#427 board run).
static void sync_log(const login_job_t *j, const sync_work_t *w, const sync_target_t *t) {
    const mail_sync_stats_t *st = mail_sync_stats(w->y);
    unsigned n = st->downloaded ? st->downloaded : 1;
    log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO,
            "mail: sync %s %.40s: %u new, %u removed, %lu KB; per message %u ms (card writes "
            "%u ms); %u state saves, %u ms each; index %u (%u made, %u backfilled), %u ms%s",
            j->a.name, t->name, (unsigned)st->downloaded,
            (unsigned)st->removed, (unsigned long)(st->bytes >> 10),
            (unsigned)(st->dl_us / 1000 / n), (unsigned)(st->write_us / 1000 / n),
            (unsigned)st->saves, (unsigned)(st->saves ? st->save_us / 1000 / st->saves : 0),
            (unsigned)st->index_records, (unsigned)st->index_made,
            (unsigned)st->index_backfilled, (unsigned)(st->index_us / 1000),
            st->index_cut ? " (left: the card changed)" : "");
    uint64_t wall = time_us_64() - meter.t0;
    log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO,
            "mail: net %s %.40s: %lu KB in %u ms; %u reads (%u B avg, %u empty), %u ms in "
            "tls_read; %u steps, %u us apart (max %u ms), longest step %u ms", j->a.name, t->name,
            (unsigned long)(meter.bytes >> 10), (unsigned)(wall / 1000), (unsigned)meter.reads,
            (unsigned)(meter.reads ? meter.bytes / meter.reads : 0), (unsigned)meter.empty,
            (unsigned)(meter.read_us / 1000), (unsigned)meter.steps,
            (unsigned)(meter.steps ? wall / meter.steps : 0), (unsigned)(meter.gap_max_us / 1000),
            (unsigned)(meter.step_max_us / 1000));
}

// The folders' block, in the room LIST's table left: no folder is open and nothing was sent yet, so
// a refusal here only ends the sync (kept \Answered marks it applied before the login stay in
// their folders' pending changes, for the next one's push). What it needs was counted at the admission
// (sync_need()), but others may have taken memory since, or left it in pieces: said with figures
// again. False after saying why. On its own frame (noinline), as say_folder().
static __attribute__((noinline)) bool sync_take_block(shell_t *sh, const login_job_t *j,
                                                      sync_work_t *w) {
    size_t n = mail_sync_size(j->a.cap), sram = mail_files_sram(n);
    char why[128];
    const char *no = sram ? mail_admission(sram + MAIL_HEAP_KEEP + heap_reserve_opening_share(), sram,
                                           "for a sync", why, sizeof(why)) : NULL;
    // Embeds file handles (#1166). No reserve kept if it falls back to SRAM: the connection, up by
    // now, is in the room the reserve was counted in.
    if (!no && !(w->y = fs_files_zalloc(HEAP_MAIL, n)))
        no = "out of memory";
    if (no) {
        fail(sh, "mail sync", j->a.name, no);
        w->failed = true;
    }
    return no == NULL;
}

static bool sync_work(shell_t *sh, login_job_t *j) {
    sync_work_t *w = j->work_state;
    if (w->phase == 3) {
        sync_target_t *t = &w->target[w->t];
        meter_step();
        mail_sync_result_t r = mail_sync_step(w->y, now_ms());
        if (r == MAIL_SYNC_RUNNING)
            return false;
        if (r == MAIL_SYNC_FAILED) {
            say_folder(sh, t->name, t->len, mail_sync_error(w->y));
            shell_job_failed(sh);
            w->failed = true;
            mail_sync_end(w->y);
            return true;                    // the session may be gone: no next folder
        }
        sync_report(sh, w, t);
        sync_log(j, w, t);
        const mail_sync_stats_t *st = mail_sync_stats(w->y);
        if (st->late)
            late_log(j, w, t->name, t->len);
        w->bytes += st->bytes;
        // A batch cut short ended the session (#439, email-sync.md §5a): a clean stop, but the
        // other folders wait for the next sync.
        if (st->cut) {
            const char *why = st->stop_why ? st->stop_why : "stopped";
            for (w->t++; w->t < w->nt; w->t++) {
                char line[160];
                snprintf(line, sizeof(line), "not synced this time: %s", why);
                say_folder(sh, w->target[w->t].name, w->target[w->t].len, line);
            }
            mail_sync_end(w->y);
            return true;
        }
        mail_sync_end(w->y);
        w->t++;
        w->phase = 2;
        return false;
    }
    if (j->s.st != MAIL_S_READY)
        return false;
    if (w->phase == 0) {
#ifdef SOS_TEST_COMMANDS
        if (stack_watch == STACK_ARMED) {   // logged in: the sync's own work starts here
            (void)stackmon_repaint();
            stack_watch = STACK_COUNTING;
        }
#endif
        mail_session_handler(&j->s, &folders_handler, w->fs);
        imap_cmd_t *c = mail_session_command(&j->s, "LIST");
        if (!c) {
            fail(sh, "mail sync", j->a.name, "the session isn't ready for LIST");
            return true;
        }
        imap_cmd_string(c, "", 0);
        imap_cmd_string(c, "*", 1);
        w->fs->phase = w->phase = 1;
        return !mail_session_send(&j->s, now_ms());
    }
    if (w->phase == 1) {
        mail_session_handler(&j->s, NULL, NULL);
        if (mail_session_result(&j->s) != IMAP_OK) {
            fail(sh, "mail sync", j->a.name, mail_session_text(&j->s));
            return true;
        }
        folders_map(w->fs);
        if (files_card_last() != w->gen) {      // the targets file below is the card's
            fail(sh, "mail sync", j->a.name, "the card changed during the sync");
            return true;
        }
        sync_keep_list(j, w);
        sync_trash_and_targets(sh, j, w);
        sync_choose(sh, j, w);
        if (w->failed || !sync_take_block(sh, j, w))
            return true;
        w->t = 0;
        w->phase = 2;
    }
    // phase 2: the next target, or done.
    if (w->t >= w->nt)
        return true;
    sync_target_t *t = &w->target[w->t];
    if (mail_sync_past(now_ms(), w->deadline_ms)) {    // the time limit: the rest waits
        late_log(j, w, t->name, t->len);
        for (; w->t < w->nt; w->t++)
            say_folder(sh, w->target[w->t].name, w->target[w->t].len,
                       "not synced this time: " MAIL_SYNC_DEADLINE_WHY);
        return true;
    }
    uint32_t left = mail_sync_bytes_left(w->bytes);
    if (left == 0) {                        // the sync's cap is spent: the rest waits
        for (; w->t < w->nt; w->t++)
            say_folder(sh, w->target[w->t].name, w->target[w->t].len,
                       "not synced this time: the per-sync limit of downloads was reached");
        return true;
    }
    mail_sync_opts_t o = {
        .who = w->who, .folder = t->name, .folder_len = t->len, .maildir = t->maildir,
        .state_file = t->state, .cap = j->a.cap, .bytes_cap = left, .clock_us = clock_us,
        .card_gen = files_card_last, .gen = w->gen,
        .deadline = true, .deadline_ms = w->deadline_ms,
        .trash = w->trash[0] ? w->trash : NULL,
        .in_trash = w->trash_marked && w->trash[0] && !strcmp(w->trash, t->name),
        .targets = w->targets, .ntargets = w->targets_bad ? 0 : w->ntargets,
    };
    if (!mail_sync_start(w->y, &j->s, &o)) {
        fail(sh, "mail sync", j->a.name, mail_sync_error(w->y));
        return true;
    }
    w->phase = 3;
    meter_reset();
    return false;
}

// Sent replies whose original wasn't marked \Answered then (memory or the card, mail/answered.h):
// queued now into their folders' pending changes, which the push sends. Right after the admission,
// before the sync's own blocks and the connection take the room it counted (#915).
static void sync_kept_answers(shell_t *sh, const mail_ref_t *ref) {
    mail_answered_result_t r;
    if (mail_answered_flush(ref->who, ref, &r) != NULL ||
        r.applied + r.dropped + r.left == 0)
        return;
    shell_printf(sh, "mail sync: %s: replies sent earlier: %u marked \\Answered", ref->name,
                 r.applied);
    if (r.dropped)
        shell_printf(sh, ", %u no longer can be (see dmesg)", r.dropped);
    if (r.left)
        shell_printf(sh, ", %u for a later sync", r.left);
    shell_printf(sh, "\n");
}

// Bytes as "820 B", "37 KB" or "1.2 MB".
static void size_text(uint64_t n, char *out, size_t cap) {
    if (n < 1024)
        snprintf(out, cap, "%u B", (unsigned)n);
    else if (n < 1024 * 1024)
        snprintf(out, cap, "%u KB", (unsigned)(n >> 10));
    else
        snprintf(out, cap, "%u.%u MB", (unsigned)(n >> 20), (unsigned)((n & 0xfffff) * 10 >> 20));
}

uint32_t mail_sync_count(void) {
    return syncs_ended;
}

bool mail_sync_progress(char *out, size_t cap) {
    const sync_work_t *w = running_sync;
    if (!w)
        return false;
    if (w->phase < 3 || !w->y) {                    // logging in, listing, or between folders
        snprintf(out, cap, "syncing: starting");
        return true;
    }
    const mail_sync_stats_t *st = mail_sync_stats(w->y);
    char size[16];
    size_text(st->bytes, size, sizeof(size));
    snprintf(out, cap, "syncing: %u new, %s", (unsigned)st->downloaded, size);
    return true;
}

// What a sync takes at its most, in SRAM (email-sync.md §3, psram.md §4.3), and in *block its
// largest single block there (0: none of note). The TLS connection still to come and
// MAIL_HEAP_KEEP, plus the room promised to other TLS connections still opening (#914, the user's
// decision D5), plus what the file system may still take for itself as the sync writes
// (fs_heap_growth(), #1372): ext4's cache and transactions up to its budget, about 30 KB on the
// Pico 2 W; on a Plus 2 W only its small blocks while the pool has room for its big ones beside
// the sync's own bulk blocks. And the sync's own: its work state, held throughout, and the larger
// of LIST's table with the targets' choice and the folders' block, which follow one another
// (sync_take_block()).
//
// LIST's table and the targets' choice are HEAP_BULK, and so are the other two where their class,
// FS_HEAP_FILES, is (the Plus 2 W, #1166; elsewhere they are SRAM's). The bulk blocks are SRAM's
// only when the PSRAM pool's largest free block can't hold them all, side by side to be safe.
// Should they fall back after all (a pool filled meanwhile), the reserve the fallback keeps is
// inside TLS_HEAP_NEEDED + MAIL_HEAP_KEEP + the share, which nothing has taken yet when
// mail_sync_run() allocates them.
static size_t sync_need(unsigned cap, size_t *block) {
    size_t list = sizeof(folders_t) + sizeof(pick_work_t), w = sizeof(sync_work_t),
           y = mail_sync_size(cap);
    bool files_bulk = FS_HEAP_FILES == HEAP_BULK;
    size_t bulk = list + (files_bulk ? w + y : 0);
    bool pool = heap_bulk_sram(bulk + HEAP_BULK_SLACK) == 0;
    size_t own = w + (pool || y > list ? y : list);
    *block = pool || y > sizeof(folders_t) ? y : sizeof(folders_t);
    if (pool && files_bulk)
        own = *block = 0;
    return own + TLS_HEAP_NEEDED + MAIL_HEAP_KEEP + heap_reserve_opening_share() +
           fs_heap_growth(pool ? bulk : 0);
}

void mail_sync_run(shell_t *sh, const char *name, const char *folder) {
    login_job_t *j = new_job(sh, "mail sync", 0, NULL);
    if (!j)
        return;
#ifdef SOS_TEST_COMMANDS
    stack_watch = stackmon_take_arm() ? STACK_ARMED : STACK_OFF;    // `mem stack sync`, once
#endif
    const char *err = job_load(sh, j, name);
    if (!err)
        err = mailkey_open(&j->a, j->pw, sizeof(j->pw));
    if (!err && folder && strlen(folder) > IMAP_TOKEN_MAX)
        err = "the folder name is too long";
    char why[128];
    if (!err) {
        size_t block, need = sync_need(j->a.cap, &block);
        err = mail_admission(need, block, "for a sync", why, sizeof(why));
    }
    // Replies' kept \Answered marks first, while the sync's blocks aren't taken yet: loading a big
    // folder's state needs that room (#915).
    if (!err)
        sync_kept_answers(sh, &j->ref);
    sync_work_t *w = NULL;
    folders_t *fs = NULL;
    pick_work_t *pick = NULL;
    if (!err) {
        // LIST's table and the targets' choice: from the network and the parsed targets file,
        // nothing a file reads or writes into (psram.md §5). First, before w takes from the room
        // the admission counted when it is SRAM's: a fallback to SRAM then still finds the
        // reserve it keeps.
        fs = heap_zalloc_in(HEAP_MAIL, HEAP_BULK, sizeof(folders_t));
        pick = heap_zalloc_in(HEAP_MAIL, HEAP_BULK, sizeof(pick_work_t));
        // targets_text is read_targets()'s fs_read() buffer: FS_HEAP_FILES (#1166)
        w = heap_zalloc_in(HEAP_MAIL, FS_HEAP_FILES, sizeof(*w));
        j->work_state = w;
        if (w) {
            w->fs = fs;
            w->pick = pick;
        }
        if (!w || !fs || !pick)
            err = "out of memory";
    }
    if (err) {
        heap_release(HEAP_MAIL, fs);
        heap_release(HEAP_MAIL, pick);
        if (w) {
            w->fs = NULL;
            w->pick = NULL;
        }
        fail(sh, "mail sync", name, err);
        job_free(j);
        return;
    }
    if (folder)
        strcpy(w->only, folder);
    w->who = j->ref.who;                    // the sync's file calls, all of them (sync.h): the account's owner's
    w->gen = files_card_last();             // the card the account came from
    w->deadline_ms = now_ms() + sync_limit_ms();    // from the job's start, login included
    j->pw_len = strlen(j->pw);
    j->work = sync_work;
    j->work_end = sync_end;
    running_sync = w;
    start_login(sh, j);
}

// --- mail move: the target checked against LIST, then the local change ----------------------------

typedef struct {
    uint32_t uid, uidvalidity;          // the message, and its folder as it was when chosen
    char number[12];                    // as the command was typed ("" from the reader)
    char folder[IMAP_TOKEN_MAX + 1], target[IMAP_TOKEN_MAX + 1];
    char shown[IMAP_TOKEN_MAX * 3 + 1], name[IMAP_TOKEN_MAX + 1];  // scratch, off the stack
    bool has_folder;
    unsigned phase;
    folders_t fs;                       // last: given back before the change (move_after())
} move_work_t;

// The change here, once the target is known and the connection closed: the folder's state may take
// more than the connection leaves (#1509).
static void move_after(shell_t *sh, login_job_t *j) {
    move_work_t *m = j->work_state;
    move_work_t *head = heap_realloc(HEAP_MAIL, m, offsetof(move_work_t, fs));
    if (head)                               // (never refused to a smaller block; else kept whole)
        j->work_state = m = head;
    if (mail_move_local(sh, j->spec, m->has_folder ? m->folder : NULL, m->uid, m->uidvalidity,
                        m->name))
        shell_printf(sh, "mail: message%s%s moved here; to the server's folder at the next sync\n",
                     m->number[0] ? " " : "", m->number);
    else
        shell_job_failed(sh);
}

static bool move_work(shell_t *sh, login_job_t *j) {
    move_work_t *m = j->work_state;
    if (j->s.st != MAIL_S_READY)
        return false;
    if (m->phase == 0) {
        mail_session_handler(&j->s, &folders_handler, &m->fs);
        imap_cmd_t *c = mail_session_command(&j->s, "LIST");
        if (!c) {
            fail(sh, "mail move", j->a.name, "the session isn't ready for LIST");
            return true;
        }
        imap_cmd_string(c, "", 0);
        imap_cmd_string(c, "*", 1);
        m->fs.phase = m->phase = 1;
        return !mail_session_send(&j->s, now_ms());
    }
    mail_session_handler(&j->s, NULL, NULL);
    if (mail_session_result(&j->s) != IMAP_OK) {
        fail(sh, "mail move", j->a.name, mail_session_text(&j->s));
        return true;
    }
    // The target exactly as LIST names it, or as `mail folders` shows it: never the typed bytes.
    int target = listed_index(&m->fs, m->target);
    for (unsigned i = 0; i < m->fs.n && target < 0; i++) {
        mail_folder_display(m->fs.names + m->fs.f[i].off, m->fs.f[i].len, m->shown,
                            sizeof(m->shown));
        if (!strcmp(m->shown, m->target) && holds_mail(&m->fs.f[i]))
            target = (int)i;
    }
    char *name = m->name;
    if (target >= 0)
        folder_name(&m->fs, (unsigned)target, m->name, sizeof(m->name));
    if (target < 0 || strlen(name) != m->fs.f[target].len || !wire_name_ok(name, strlen(name))) {
        fail(sh, "mail move", m->target, "no such folder on the server (mail folders lists them)");
        return true;
    }
    // The source folder as LIST names it (INBOX when none was given): a move to itself would
    // take the message off the list here and send nothing.
    int source = m->has_folder ? listed_index(&m->fs, m->folder) : -1;
    for (unsigned i = 0; i < m->fs.n && m->has_folder && source < 0; i++) {
        mail_folder_display(m->fs.names + m->fs.f[i].off, m->fs.f[i].len, m->shown,
                            sizeof(m->shown));
        if (!strcmp(m->shown, m->folder))
            source = (int)i;
    }
    bool same = source >= 0 ? source == target
                       : (!m->has_folder && !strcasecmp(name, "INBOX")) ||
                             (m->has_folder && !strcmp(m->folder, name));
    if (same) {
        fail(sh, "mail move", m->target, "that's the folder the message is in");
        return true;
    }
    j->after = move_after;
    return true;
}

// The move's start, for the command (`number` is the message's number as typed, resolved here to
// its UID) and the reader (`number` NULL: `uid` and `uidvalidity` are its own).
static void move_start(shell_t *sh, const char *name, const char *folder, uint32_t uid,
                       uint32_t uidvalidity, const char *number, const char *target) {
    if (strlen(target) > IMAP_TOKEN_MAX || (number && strlen(number) >= 12) ||
        (folder && strlen(folder) > IMAP_TOKEN_MAX) || strpbrk(target, "\r\n")) {
        fail(sh, "mail move", NULL, "a name is too long or has a line break");
        return;
    }
    login_job_t *j = new_job(sh, "mail move", heap_bulk_sram(sizeof(move_work_t)), "for a move");
    if (!j)
        return;
    move_work_t *m = NULL;
    const char *err = job_load(sh, j, name);
    if (!err)
        err = mailkey_open(&j->a, j->pw, sizeof(j->pw));
    // LIST's table and the names typed: nothing a file reads or writes into (psram.md §5)
    if (!err && !(m = j->work_state = heap_zalloc_in(HEAP_MAIL, HEAP_BULK, sizeof(move_work_t))))
        err = "out of memory";
    if (err) {
        fail(sh, "mail move", name, err);
        job_free(j);
        return;
    }
    // The command's number is the message's UID now, before the login and LIST: a list that
    // changes while they wait (another shell's sync renumbers it) doesn't move the command to
    // another message, and a folder reset before the change refuses it (the UIDVALIDITY goes with
    // the UID). Said as it always was ("no message 9"), only sooner. Either way the folder's state
    // is loaded here with m held: what fits now fits again once the connection and m's table are
    // gone, when the change is made.
    if (!(number ? mail_msg_uid(sh, "mail move", name, number, folder, &uid, &uidvalidity)
                 : mail_move_check(sh, name, folder, uid, uidvalidity))) {
        job_free(j);
        return;
    }
    m->uid = uid;
    m->uidvalidity = uidvalidity;
    snprintf(m->number, sizeof(m->number), "%s", number ? number : "");
    snprintf(m->target, sizeof(m->target), "%s", target);
    m->has_folder = folder != NULL;
    snprintf(m->folder, sizeof(m->folder), "%s", folder ? folder : "");
    j->pw_len = strlen(j->pw);
    j->work = move_work;
    start_login(sh, j);
}

void mail_move_run(shell_t *sh, const char *account, const char *folder, uint32_t uid,
                   uint32_t uidvalidity, const char *target) {
    if (!uidvalidity) {                     // 0 would switch the reset check off
        fail(sh, "mail move", NULL, "the folder's UIDVALIDITY isn't known: sync it first");
        return;
    }
    move_start(sh, account, folder, uid, uidvalidity, NULL, target);
}

static void mail_move_cmd(shell_t *sh, const char *name, const char *number, const char *target,
                          const char *folder) {
    move_start(sh, name, folder, 0, 0, number, target);
}

// --- mail check, accounts, remove ----------------------------------------------------------------

static void mail_check(shell_t *sh, const char *name) {
    login_job_t *j = new_job(sh, "mail check", sizeof(smtp_t), "for the login");
    if (!j)
        return;
    const char *err = job_load(sh, j, name);
    if (!err)
        err = mailkey_open(&j->a, j->pw, sizeof(j->pw));
    if (err) {
        fail(sh, "mail check", name, err);
        job_free(j);
        return;
    }
    j->pw_len = strlen(j->pw);
    j->smtp_too = true;
    start_login(sh, j);
}

// `mail accounts` is a job: one directory entry or one account's file a pass of the main loop, as
// `ls` is, so the board isn't held however many accounts there are. A user lists their own; root,
// everyone's, each named as it is typed (alice/work).
typedef struct {
    mail_store_walk_t w;
    mail_ref_t ref;
    mail_account_t a;                   // with its sealed secret: wiped at the end
    unsigned n;
    uint16_t caller;
} accounts_job_t;

#define ACCOUNT_LINE_MAX 320

static bool accounts_step(shell_t *sh, void *arg, bool cancel) {
    accounts_job_t *j = arg;
    if (!cancel && !shell_job_room(sh, ACCOUNT_LINE_MAX))
        return true;
    const char *err = NULL;
    mail_walk_t r = cancel ? MAIL_WALK_END : mail_store_walk(&j->w, &j->ref, &j->a, &err);
    if (r == MAIL_WALK_MORE) {
        shell_job_ready(sh);
        return true;
    }
    if (r == MAIL_WALK_END) {
        if (!cancel && err)
            fail(sh, "mail accounts", NULL, err);
        else if (!cancel && j->n == 0)
            shell_printf(sh, "no accounts (mail add <name>%s)\n",
                         j->caller == 0 ? " as root" : "");
        keyprov_wipe(j, sizeof(*j));
        heap_release(HEAP_MAIL, j);
        return false;
    }
    j->n++;
    char label[MAIL_SPEC_MAX];
    mail_ref_label(&j->ref, j->caller, label, sizeof(label));
    if (err) {
        shell_printf(sh, "%-16s  (unreadable: %s)\n", label, err);
    } else {
        char pw[MAIL_PASSWORD_MAX + 1];
        const char *closed = mailkey_open(&j->a, pw, sizeof(pw));  // does it open? never shown
        keyprov_wipe(pw, sizeof(pw));
        shell_printf(sh, "%-16s  %s:%u  smtp %s:%u%s  user %s  from %s  keep %u  sent %s%s\n",
                     label, j->a.host, (unsigned)j->a.port, j->a.smtp, (unsigned)j->a.smtp_port,
                     j->a.smtp_starttls ? " starttls" : "", j->a.user, j->a.from, j->a.cap,
                     j->a.sent_append ? "append" : "server",
                     closed ? "  (password won't open: add the account again)" : "");
    }
    shell_job_ready(sh);
    return true;
}

static void mail_accounts(shell_t *sh) {
    accounts_job_t *j = heap_zalloc_in(HEAP_MAIL, HEAP_INTERNAL, sizeof(*j));   // a secret
    if (!j) {
        fail(sh, "mail accounts", NULL, "out of memory");
        return;
    }
    j->caller = mail_caller_uid(sh);
    mail_store_walk_begin(&j->w, j->caller == 0 ? MAIL_STORE_ALL : (int)j->caller);
    shell_run_job(sh, accounts_step, j);
}

static mail_ref_t remove_ref;           // the account a `mail remove` question is about
static char remove_name[MAIL_SPEC_MAX]; // ... as typed

static void confirm_remove(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    const char *name = remove_name;
    if (answer && (!strcmp(trim(answer), "y") || !strcmp(trim(answer), "yes"))) {
        const char *err = mail_store_remove(&remove_ref);
        if (err)
            fail(sh, "mail remove", name, err);
        else {
            shell_printf(sh, "mail: account '%s' removed\n", name);
            shell_log_change(sh, "mail: account %s removed", name);
        }
    } else {
        shell_printf(sh, "mail remove: nothing removed\n");
    }
}

static void mail_remove(shell_t *sh, const char *name) {
    mail_ref_t ref;
    const char *why = mail_ref_resolve(sh, name, &ref);
    if (why || !mail_store_exists(&ref)) {
        fail(sh, "mail remove", name, why ? why : "no such account");
        return;
    }
    // One account name and one prompt kept for the question: a second asker would change what
    // the first one's 'y' removes (users.md §8.1).
    static const shell_answer_fn asking[] = {confirm_remove};
    if (shell_question_taken(sh, "mail remove", SHELL_QUESTIONS(asking)))
        return;
    static char prompt[128];
    remove_ref = ref;
    snprintf(remove_name, sizeof(remove_name), "%s", name);
    snprintf(prompt, sizeof(prompt), "Remove account '%s' (its mail on the card stays)? [y/N] ",
             name);
    shell_ask(sh, prompt, false, confirm_remove, NULL);
}

// mail sent <name> server|append: who files the copy of a sent message (email-send.md §5.3).
// The account's owner's, and root's, like the other account changes; no question: either value is
// safe to set.
static void mail_sent_cmd(shell_t *sh, const char *name, const char *how) {
    bool append = !strcmp(how, "append");
    if (!append && strcmp(how, "server") != 0) {
        fail(sh, "mail sent", how, "say server (the server files the copy) or append");
        return;
    }
    bool changed = false;
    mail_ref_t ref;
    char why[128];
    const char *err = mail_ref_resolve(sh, name, &ref);
    if (!err)
        err = mail_account_admission(why, sizeof(why));
    if (!err)
        err = mail_store_set_sent(&ref, append, &changed);
    if (err) {
        fail(sh, "mail sent", name, err);
        return;
    }
    if (!changed) {
        shell_printf(sh, "account '%s' already has sent=%s\n", name, how);
        return;
    }
    shell_printf(sh, "account '%s' now has sent=%s\n", name, how);
    shell_log_change(sh, "mail: account %s set to sent=%s", name, how);
}

// mail save <name> <n> <part> [-f] [<folder>]: -f anywhere after the part.
static void save_args(shell_t *sh, int argc, char **argv) {
    bool force = false;
    const char *folder = NULL;
    for (int i = 5; i < argc; i++) {
        bool f = !strcmp(argv[i], "-f");
        if (f && !force) {
            force = true;
        } else if (!f && !folder) {
            folder = argv[i];
        } else {                        // a second -f or a second folder
            shell_eprintf(sh, "usage: mail save <name> <n> <part> [-f] [<folder>]\n");
            shell_job_failed(sh);
            return;
        }
    }
    mail_save_cmd(sh, argv[2], argv[3], argv[4], force, folder);
}

static void usage(shell_t *sh) {
    // One line a call: shell_eprintf() formats at most 255 bytes (#650).
    shell_eprintf(sh, "usage: mail | mail open <name> [<folder>] |\n");
    shell_eprintf(sh, "       mail accounts | mail add <name> | mail check <name> |\n");
    shell_eprintf(sh, "       mail folders <name> | mail sync <name> [<folder>] |\n");
    shell_eprintf(sh, "       mail list <name> [<folder>] |\n");
    shell_eprintf(sh, "       mail read [-r] <name> <n> [<folder>] |\n");
    shell_eprintf(sh, "       mail save <name> <n> <part> [-f] [<folder>] |\n");
    shell_eprintf(sh, "       mail flag <name> <n> seen|unseen|flagged|unflagged [<folder>] |\n");
    shell_eprintf(sh, "       mail delete <name> <n> [<folder>] |\n");
    shell_eprintf(sh, "       mail move <name> <n> <to-folder> [<folder>] |\n");
    shell_eprintf(sh, "       mail remove <name> |\n");
    shell_eprintf(sh, "       mail compose <name> [<draft>] | mail drafts <name> |\n");
    shell_eprintf(sh, "       mail reply [-a] <name> <n> [<folder>] |\n");
    shell_eprintf(sh, "       mail send <name> <draft> | mail sent <name> server|append |\n");
    shell_eprintf(sh, "       mail owner <user>/<name> <user>\n");
    shell_job_failed(sh);
}

// The account files are read as the firmware (FS_SYSTEM), whoever asks. On a card that isn't
// adopted (permissions.md §6) that would show an ordinary user a foreign card's account names, and
// perhaps its server and login: refused, with the layer's words, unless the user is root.
static bool card_not_for(const shell_t *sh) {
    return fs_card_not_adopted() && !shell_is_root(sh);
}

static void run_mail(shell_t *sh, int argc, char **argv) {
    const char *sub = argc > 1 ? argv[1] : "";
    if (card_not_for(sh)) {
        shell_eprintf(sh, "mail: %s\n", fs_strerror(FS_ACCES));
        shell_job_failed(sh);
        return;
    }
    const char *old = mail_store_old_shape();
    if (old) {
        shell_eprintf(sh, "mail: %s\n", old);
        shell_job_failed(sh);
        return;
    }
    if (argc == 1)
        mail_reader_run(sh, NULL, NULL);
    else if (!strcmp(sub, "open") && (argc == 3 || argc == 4))
        mail_reader_run(sh, argv[2], argc == 4 ? argv[3] : NULL);
    else if (!strcmp(sub, "accounts") && argc == 2)
        mail_accounts(sh);
    else if (!strcmp(sub, "add") && argc == 3)
        mail_add(sh, argv[2]);
    else if (!strcmp(sub, "check") && argc == 3)
        mail_check(sh, argv[2]);
    else if (!strcmp(sub, "remove") && argc == 3)
        mail_remove(sh, argv[2]);
    else if (!strcmp(sub, "folders") && argc == 3)
        mail_folders(sh, argv[2]);
    else if (!strcmp(sub, "sync") && (argc == 3 || argc == 4))
        mail_sync_run(sh, argv[2], argc == 4 ? argv[3] : NULL);
    else if (!strcmp(sub, "list") && (argc == 3 || argc == 4))
        mail_list_cmd(sh, argv[2], argc == 4 ? argv[3] : NULL);
    else if (!strcmp(sub, "read") && argc >= 5 && argc <= 6 && !strcmp(argv[2], "-r"))
        mail_read_cmd(sh, argv[3], argv[4], argc == 6 ? argv[5] : NULL, true);
    else if (!strcmp(sub, "read") && (argc == 4 || argc == 5))
        mail_read_cmd(sh, argv[2], argv[3], argc == 5 ? argv[4] : NULL, false);
    else if (!strcmp(sub, "save") && argc >= 5 && argc <= 7)
        save_args(sh, argc, argv);
    else if (!strcmp(sub, "flag") && (argc == 5 || argc == 6))
        mail_flag_cmd(sh, argv[2], argv[3], argv[4], argc == 6 ? argv[5] : NULL);
    else if (!strcmp(sub, "delete") && (argc == 4 || argc == 5))
        mail_delete_cmd(sh, argv[2], argv[3], argc == 5 ? argv[4] : NULL);
    else if (!strcmp(sub, "move") && (argc == 5 || argc == 6))
        mail_move_cmd(sh, argv[2], argv[3], argv[4], argc == 6 ? argv[5] : NULL);
    else if (!strcmp(sub, "compose") && (argc == 3 || argc == 4))
        mail_compose_cmd(sh, argv[2], argc == 4 ? argv[3] : NULL);
    else if (!strcmp(sub, "drafts") && argc == 3)
        mail_drafts_cmd(sh, argv[2]);
    else if (!strcmp(sub, "send") && argc == 4)
        mail_send_cmd(sh, argv[2], argv[3]);
    else if (!strcmp(sub, "reply") && argc >= 5 && argc <= 6 && !strcmp(argv[2], "-a"))
        mail_reply_cmd(sh, argv[3], argv[4], argc == 6 ? argv[5] : NULL, true);
    else if (!strcmp(sub, "reply") && (argc == 4 || argc == 5) && strcmp(argv[2], "-a") != 0)
        mail_reply_cmd(sh, argv[2], argv[3], argc == 5 ? argv[4] : NULL, false);
    else if (!strcmp(sub, "sent") && argc == 4)
        mail_sent_cmd(sh, argv[2], argv[3]);
    else if (!strcmp(sub, "owner") && argc == 4)
        mail_owner_cmd(sh, argv[2], argv[3]);
    else
        usage(sh);
}

// Tab: the caller's own account names on the card.
static void tab_accounts(shell_t *sh, shell_value_fn fn, void *arg) {
    if (!sdcard_mounted() || card_not_for(sh))
        return;
    fs_dir_t d;
    fs_stat_t st;
    char dir[24];
    if (!mail_dir_conf(mail_caller_uid(sh), dir, sizeof(dir)) ||
        fs_opendir(&d, &FS_SYSTEM, dir) != FS_OK)       // the store's own (store.c)
        return;
    while (fs_readdir(&d, &st) == FS_OK && st.name[0])
        if (st.kind != FS_KIND_DIR && mail_name_ok(st.name))
            fn(st.name, NULL, arg);
    fs_closedir(&d);
}

static const shell_values_t account_names = SHELL_VALUES_INIT(tab_accounts);

static const shell_word_t mail_words[] = {
    {"open", SHELL_VALUES_OF(account_names), 0},
    {"accounts", NULL, 0},
    {"add", NULL, 0},
    {"check", SHELL_VALUES_OF(account_names), 0},
    {"folders", SHELL_VALUES_OF(account_names), 0},
    {"sync", SHELL_VALUES_OF(account_names), 0},
    {"list", SHELL_VALUES_OF(account_names), 0},
    {"read", SHELL_VALUES_OF(account_names), 0},
    {"save", SHELL_VALUES_OF(account_names), 0},
    {"flag", SHELL_VALUES_OF(account_names), 0},
    {"delete", SHELL_VALUES_OF(account_names), 0},
    {"move", SHELL_VALUES_OF(account_names), 0},
    {"compose", SHELL_VALUES_OF(account_names), 0},
    {"drafts", SHELL_VALUES_OF(account_names), 0},
    {"send", SHELL_VALUES_OF(account_names), 0},
    {"reply", SHELL_VALUES_OF(account_names), 0},
    {"sent", SHELL_VALUES_OF(account_names), 0},
    {"remove", SHELL_VALUES_OF(account_names), 0},
    {"owner", SHELL_VALUES_OF(account_names), SHELL_ROOT},
    {NULL, NULL, 0},
};

const shell_cmd_t mail_commands[] = {
    {"mail", NULL, run_mail, mail_words, 0},
    {0},
};

void mail_help(shell_t *sh) {
    shell_printf(sh, "mail  the mail reader: the messages on the card (mail open <name> [<folder>])\n");
    shell_printf(sh, "mail accounts     mail accounts on the card (mail add|check|remove <name>)\n");
    shell_printf(sh, "mail folders <name>  an account's folders, with message counts\n");
    shell_printf(sh, "mail sync <name> [<folder>]  copy new mail to the card (INBOX and Sent)\n");
    shell_printf(sh, "mail list <name> [<folder>]  the mail on the card; mail read <name> <n>\n");
    shell_printf(sh, "mail save <name> <n> <part> [-f]  a part of a message to /var/mail/<uid>/_saved\n");
    shell_printf(sh, "mail flag|delete|move <name> <n> ...  change mail here; sent at the next sync\n");
    shell_printf(sh, "mail compose <name> [<draft>]  write a message; mail drafts <name>\n");
    shell_printf(sh, "mail reply [-a] <name> <n>  a draft answering message n, quoted\n");
    shell_printf(sh, "mail send <name> <draft>  show what goes out, ask, send over SMTP\n");
    shell_printf(sh, "mail sent <name> server|append  who files the copy in Sent\n");
    shell_printf(sh, "mail owner <user>/<name> <user>  give an account (root)\n");
}
