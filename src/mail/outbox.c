// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// mail send on the card (see outbox.h), through the file layer (src/fs) as the cred of the shell
// that started the send.

#include "mail/outbox.h"

#include <stdio.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/sha256.h>

#include "files/holds.h"
#include "files/stage.h"

#define CHUNK 512

typedef enum {
    P_PARSE1,
    P_PARSE2,
    P_DONE,
    P_FAILED,
} phase_t;

struct outbox_build {
    draft_t d;                          // the first parse, then the second
    draft_rcpt_t rcpt[DRAFT_RCPT_MAX];
    phase_t phase;
    const fs_cred_t *who;               // every file call of the build (outbox_build_start())
    fs_file_t draft;
    bool draft_open;
    files_hold_t draft_hold;            // the files hold while draft is open (#849)
    stage_t stage;
    bool stage_open;
    wc_Sha256 sha;                      // the .eml's bytes as written
    bool sha_open;
    uint8_t digest1[WC_SHA256_DIGEST_SIZE];  // the first parse's shape and envelope
    mail_msg_t msg;
    mail_msg_opts_t o;
    outbox_env_t *env;
    char draft_path[OUTBOX_PATH_MAX];
    char out_dir[OUTBOX_PATH_MAX];
    char wbuf[CHUNK];                   // the .eml on its way to the card
    size_t wlen;
    fs_err_t werr;                      // the first write failure (FS_OK: none)
    unsigned preview_lines;
    size_t preview_len;
    char rbuf[CHUNK];
    char error[128];
};

size_t outbox_build_size(void) {
    return sizeof(outbox_build_t);
}

// A result's words: fs_strerror()'s, but for the card's failures, which this file says shorter
// (as sync.c's err_text()).
static const char *err_text(fs_err_t err) {
    switch (err) {
    case FS_IO: return "card error";
    case FS_NOCARD: return "no card";
    default: return fs_strerror(err);
    }
}

// Close the draft, if open, and give back its files hold (once).
static void draft_close(outbox_build_t *b) {
    if (!b->draft_open)
        return;
    fs_close(&b->draft);
    b->draft_open = false;
    files_release(b->draft_hold);
}

static void close_all(outbox_build_t *b) {
    draft_close(b);
    if (b->stage_open) {
        stage_abort(&b->stage);
        b->stage_open = false;
    }
    if (b->sha_open) {
        wc_Sha256Free(&b->sha);
        b->sha_open = false;
    }
}

static void fail(outbox_build_t *b, const char *what, const char *detail) {
    if (b->phase == P_FAILED)
        return;
    // Cut to fit, on purpose; the length is looked at so GCC -O2 knows the cut is meant.
    int n = detail && detail[0] ? snprintf(b->error, sizeof(b->error), "%s: %s", what, detail)
                                : snprintf(b->error, sizeof(b->error), "%s", what);
    if (n < 0)
        b->error[0] = '\0';
    close_all(b);
    b->phase = P_FAILED;
}

static void fail_draft(outbox_build_t *b) {
    char why[sizeof(b->d.error) + 24];         // "line 4294967295: " and the error
    if (b->d.error_line)
        snprintf(why, sizeof(why), "line %u: %s", b->d.error_line, b->d.error);
    else
        snprintf(why, sizeof(why), "%s", b->d.error);
    fail(b, "the draft can't be sent", why);
}

// Whether `path` is there. The stat on its own frame (noinline), off its callers'.
static __attribute__((noinline)) bool there(const fs_cred_t *who, const char *path) {
    fs_stat_t st;
    return fs_stat(who, path, &st) == FS_OK;
}

// Each directory of p that isn't there, made as `who`. A name that is there already is passed
// (FS_EXIST: the backend says so before it tests the directory's rights; a refusal, FS_ACCES, is a
// directory on the way that `who` may not enter, or one it may not write). (files_make_dirs()'s
// rule, but a file in the way passes here as it did: the stage then fails on it.)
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

// The shape and envelope of a parse, digested: two parses that agree give the same digest.
static void digest(const draft_t *d, uint8_t out[WC_SHA256_DIGEST_SIZE]) {
    wc_Sha256 s;
    wc_InitSha256(&s);
    uint32_t nums[4] = {d->nrcpt, d->body_len, d->body_ascii, d->longest_line};
    wc_Sha256Update(&s, (const byte *)nums, sizeof(nums));
    for (unsigned i = 0; i < d->nrcpt; i++) {
        uint8_t kind = (uint8_t)d->rcpt[i].kind;
        wc_Sha256Update(&s, &kind, 1);
        wc_Sha256Update(&s, (const byte *)d->rcpt[i].addr, (word32)strlen(d->rcpt[i].addr) + 1);
        wc_Sha256Update(&s, (const byte *)d->rcpt[i].name, (word32)strlen(d->rcpt[i].name) + 1);
    }
    wc_Sha256Update(&s, (const byte *)d->subject, (word32)strlen(d->subject) + 1);
    wc_Sha256Update(&s, (const byte *)d->in_reply_to, (word32)strlen(d->in_reply_to) + 1);
    wc_Sha256Update(&s, (const byte *)d->references, (word32)strlen(d->references) + 1);
    wc_Sha256Final(&s, out);
    wc_Sha256Free(&s);
}

// --- the .eml writer -----------------------------------------------------------------------------

static void flush(outbox_build_t *b) {
    if (!b->wlen || b->werr != FS_OK)
        return;
    size_t wrote = 0;
    fs_err_t err = fs_write(&b->stage.f, b->wbuf, b->wlen, &wrote);
    if (err == FS_OK && wrote != b->wlen)
        err = FS_NOSPC;                     // short: full
    if (err != FS_OK)
        b->werr = err;
    b->wlen = 0;
}

static void writer(void *ctx, const char *s, size_t n) {
    outbox_build_t *b = ctx;
    wc_Sha256Update(&b->sha, (const byte *)s, (word32)n);
    b->env->size += (uint32_t)n;
    while (n) {
        size_t k = sizeof(b->wbuf) - b->wlen < n ? sizeof(b->wbuf) - b->wlen : n;
        memcpy(b->wbuf + b->wlen, s, k);
        b->wlen += k;
        s += k;
        n -= k;
        if (b->wlen == sizeof(b->wbuf))
            flush(b);
    }
}

// The second parse's body: its first lines kept to show, all of it to the builder.
static void on_body(void *ctx, const char *data, size_t n, bool eol) {
    outbox_build_t *b = ctx;
    outbox_env_t *e = b->env;
    if (b->preview_lines < OUTBOX_PREVIEW_LINES) {
        size_t room = OUTBOX_PREVIEW_MAX - b->preview_len;
        size_t k = n < room ? n : room;
        if (k < n) {
            while (k && ((unsigned char)data[k] & 0xc0) == 0x80)
                k--;                        // a whole character, not a piece
            e->preview_cut = true;
            b->preview_lines = OUTBOX_PREVIEW_LINES;
        }
        memcpy(e->preview + b->preview_len, data, k);
        b->preview_len += k;
        if (eol && b->preview_lines < OUTBOX_PREVIEW_LINES && b->preview_len < OUTBOX_PREVIEW_MAX) {
            e->preview[b->preview_len++] = '\n';
            b->preview_lines++;
        }
        e->preview[b->preview_len] = '\0';
    } else if (n || eol) {
        e->preview_cut = true;
    }
    mail_msg_body(&b->msg, data, n, eol);
}

// --- the build -----------------------------------------------------------------------------------

// The draft's size and time now, to tell an edit at the settle. The stat on its own frame.
static __attribute__((noinline)) void stamp(const fs_cred_t *who, const char *draft_path,
                                            outbox_env_t *env) {
    fs_stat_t st;
    if (fs_stat(who, draft_path, &st) == FS_OK) {
        env->draft_size = (uint32_t)st.size;
        env->draft_mtime = st.mtime;
    }
}

bool outbox_build_start(outbox_build_t *b, const fs_cred_t *who, const char *draft_path,
                        const char *out_dir, const mail_msg_opts_t *o, outbox_env_t *env) {
    memset(b, 0, sizeof(*b));
    memset(env, 0, sizeof(*env));
    b->env = env;
    b->who = who;
    b->o = *o;
    b->phase = P_PARSE1;
    b->werr = FS_OK;
    if (strlen(draft_path) >= sizeof(b->draft_path) ||
        strlen(out_dir) + 1 + 36 + 1 > sizeof(env->eml)) {     // dir / <32 hex>.eml NUL
        fail(b, "a path is too long", NULL);
        return false;
    }
    strcpy(b->draft_path, draft_path);
    strcpy(b->out_dir, out_dir);
    fs_err_t err = fs_open(&b->draft, who, draft_path, FS_O_READ);
    if (err != FS_OK) {
        fail(b, "the draft can't be opened", err == FS_NOENT ? "no such draft" : err_text(err));
        return false;
    }
    b->draft_open = true;
    b->draft_hold = files_hold();
    stamp(who, draft_path, env);            // what it is now, to tell an edit at the settle
    draft_init(&b->d, b->rcpt, DRAFT_RCPT_MAX, NULL, NULL);
    return true;
}

// Read up to OUTBOX_STEP_READ of the draft into the parser. True at its end (the parse ended
// well); false otherwise (more to come, or failed: see the phase).
static bool feed(outbox_build_t *b) {
    for (size_t taken = 0; taken < OUTBOX_STEP_READ; taken += CHUNK) {
        size_t got = 0;
        fs_err_t err = fs_read(&b->draft, b->rbuf, CHUNK, &got);
        if (err != FS_OK) {
            fail(b, "the draft can't be read", err_text(err));
            return false;
        }
        if (got == 0) {
            if (!draft_end(&b->d)) {
                fail_draft(b);
                return false;
            }
            return true;
        }
        if (!draft_feed(&b->d, b->rbuf, got)) {
            fail_draft(b);
            return false;
        }
    }
    return false;
}

// The first parse is in: its digest, the .eml staged, its headers written, the draft from the top.
static void begin_message(outbox_build_t *b) {
    digest(&b->d, b->digest1);
    static const char hex[] = "0123456789abcdef";
    char name[40];
    for (int i = 0; i < 16; i++) {
        name[2 * i] = hex[b->o.random[i] >> 4];
        name[2 * i + 1] = hex[b->o.random[i] & 15];
    }
    strcpy(name + 32, ".eml");
    size_t dl = strlen(b->out_dir);         // fits: outbox_build_start() checked dir + 38
    memcpy(b->env->eml, b->out_dir, dl);
    b->env->eml[dl] = '/';
    memcpy(b->env->eml + dl + 1, name, 37);
    fs_err_t err = make_dirs(b->who, b->out_dir);
    if (err == FS_OK)
        err = stage_open(&b->stage, b->who, b->env->eml);      // under /var/mail/_out
    if (err != FS_OK) {
        fail(b, "the message can't be written", err_text(err));
        return;
    }
    b->stage_open = true;
    if (wc_InitSha256(&b->sha) != 0) {
        fail(b, "the message can't be hashed", NULL);
        return;
    }
    b->sha_open = true;
    if (!mail_msg_begin(&b->msg, &b->o, &b->d, writer, b)) {
        fail(b, "the message can't be built", b->msg.error);
        return;
    }
    err = fs_seek(&b->draft, 0);
    if (err != FS_OK) {
        fail(b, "the draft can't be read", err_text(err));
        return;
    }
    draft_init(&b->d, b->rcpt, DRAFT_RCPT_MAX, on_body, b);
    b->phase = P_PARSE2;
}

static void finish_message(outbox_build_t *b) {
    mail_msg_end(&b->msg);
    flush(b);
    if (b->werr != FS_OK) {
        fail(b, "the message can't be written", err_text(b->werr));
        return;
    }
    uint8_t digest2[WC_SHA256_DIGEST_SIZE];
    digest(&b->d, digest2);
    if (memcmp(digest2, b->digest1, sizeof(digest2)) != 0) {
        fail(b, "the draft changed while the message was being built", "send it again");
        return;
    }
    wc_Sha256Final(&b->sha, b->env->hash);
    wc_Sha256Free(&b->sha);
    b->sha_open = false;
    draft_close(b);
    fs_err_t err = stage_commit(&b->stage);
    b->stage_open = false;
    if (err != FS_OK) {
        fail(b, "the message can't be written", err_text(err));
        return;
    }
    // The envelope, from the second parse: what is shown and what RCPT TO uses.
    outbox_env_t *e = b->env;
    snprintf(e->from, sizeof(e->from), "%s", b->o.from);
    for (unsigned i = 0; i < b->d.nrcpt; i++) {
        memcpy(e->rcpt[i], b->d.rcpt[i].addr, sizeof(e->rcpt[i]));
        e->kind[i] = (uint8_t)b->d.rcpt[i].kind;
    }
    e->nrcpt = b->d.nrcpt;
    memcpy(e->subject, b->d.subject, sizeof(e->subject));
    memcpy(e->in_reply_to, b->d.in_reply_to, sizeof(e->in_reply_to));
    memcpy(e->message_id, b->msg.message_id, sizeof(e->message_id));
    b->phase = P_DONE;
}

outbox_result_t outbox_build_step(outbox_build_t *b) {
    switch (b->phase) {
    case P_PARSE1:
        if (feed(b))
            begin_message(b);
        break;
    case P_PARSE2:
        if (feed(b))
            finish_message(b);
        else if (b->phase == P_PARSE2)
            flush(b);                       // what this step built, to the card
        break;
    case P_DONE:
    case P_FAILED:
        break;
    }
    return b->phase == P_DONE ? OUTBOX_DONE : b->phase == P_FAILED ? OUTBOX_FAILED
                                                                   : OUTBOX_RUNNING;
}

const char *outbox_build_error(const outbox_build_t *b) {
    return b->error;
}

void outbox_build_end(outbox_build_t *b) {
    close_all(b);
}

// --- the send ------------------------------------------------------------------------------------

struct outbox_source {
    fs_file_t f;
    bool open;
    files_hold_t hold;                  // the files hold while f is open (#849)
    wc_Sha256 sha;
    bool sha_open;
    uint32_t size;
    bool changed;
    const outbox_env_t *env;
};

size_t outbox_source_size(void) {
    return sizeof(outbox_source_t);
}

static const char *changed_text = "the message changed on the card after it was built";

// The file only: the hash stays for source_check().
static void source_close_file(outbox_source_t *s) {
    if (s->open) {
        fs_close(&s->f);
        files_release(s->hold);
    }
    s->open = false;
}

static int source_read(void *ctx, uint8_t *buf, size_t cap) {
    outbox_source_t *s = ctx;
    size_t got = 0;
    if (!s->open)                           // read to its end already (closed there)
        return 0;
    if (fs_read(&s->f, buf, cap, &got) != FS_OK)
        return -1;
    if (got == 0) {
        source_close_file(s);               // the end: nothing more is read from the card
        return 0;
    }
    if (got > s->env->size - s->size) {     // longer than built: not the confirmed message
        s->changed = true;
        return -1;
    }
    wc_Sha256Update(&s->sha, buf, (word32)got);
    s->size += (uint32_t)got;               // fits: at most what is left of env->size
    return (int)got;
}

static const char *source_check(void *ctx) {
    outbox_source_t *s = ctx;
    uint8_t h[WC_SHA256_DIGEST_SIZE];
    wc_Sha256Final(&s->sha, h);
    if (s->changed || s->size != s->env->size || memcmp(h, s->env->hash, sizeof(h)) != 0)
        return changed_text;
    return NULL;
}

bool outbox_source_open(outbox_source_t *s, const fs_cred_t *who, const outbox_env_t *env) {
    memset(s, 0, sizeof(*s));
    s->env = env;
    if (fs_open(&s->f, who, env->eml, FS_O_READ) != FS_OK)
        return false;
    s->open = true;
    s->hold = files_hold();
    if (wc_InitSha256(&s->sha) != 0) {
        outbox_source_close(s);
        return false;
    }
    s->sha_open = true;
    return true;
}

smtp_body_t outbox_source_body(outbox_source_t *s) {
    smtp_body_t body = {source_read, source_check, s};
    return body;
}

mail_source_t outbox_source_literal(outbox_source_t *s) {
    mail_source_t src = {source_read, source_check, s};
    return src;
}

bool outbox_source_reading(const outbox_source_t *s) {
    return s->open;
}

void outbox_source_close(outbox_source_t *s) {
    source_close_file(s);
    if (s->sha_open)
        wc_Sha256Free(&s->sha);
    s->sha_open = false;
}

// --- afterwards ----------------------------------------------------------------------------------

static bool mark_path(const char *draft_path, char *out, size_t cap) {
    int n = snprintf(out, cap, "%s.maybe", draft_path);
    return n > 0 && (size_t)n < cap;
}

bool outbox_maybe_sent(const fs_cred_t *who, const char *draft_path) {
    char mark[OUTBOX_PATH_MAX + 8];
    return mark_path(draft_path, mark, sizeof(mark)) && there(who, mark);
}

void outbox_unmark(const fs_cred_t *who, const char *draft_path) {
    char mark[OUTBOX_PATH_MAX + 8];
    if (mark_path(draft_path, mark, sizeof(mark)))
        (void)fs_remove(who, mark);
}

// Remove the .eml: true if it's gone (FS_BUSY while a source still has it open).
static bool gone(const fs_cred_t *who, const char *eml) {
    fs_err_t err = fs_remove(who, eml);
    return err == FS_OK || err == FS_NOENT;
}

static const char *eml_left = "the message's copy in /var/mail/_out couldn't be removed";

// The mark made (emptied if there) and on the card when this returns, one from an earlier attempt
// too: it may be as new. A heap too short for the commit leaves it for the group's (ext4.md §16).
// The handle on its own frame (noinline), off its callers'.
static __attribute__((noinline)) fs_err_t make_mark(const fs_cred_t *who, const char *mark) {
    fs_file_t f;
    fs_err_t err = fs_open(&f, who, mark, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC);
    if (err != FS_OK)
        return err;
    err = fs_sync(&f);
    fs_err_t closed = fs_close(&f);
    if (err == FS_NOMEM)                    // again: a commit that ran out partway left the card
        err = fs_sync_all();                // read-only, and this says so
    return err == FS_OK || err == FS_NOMEM ? closed : err;
}

bool outbox_mark_inflight(const fs_cred_t *who, outbox_env_t *env, const char *draft_path) {
    char mark[OUTBOX_PATH_MAX + 8];
    if (!mark_path(draft_path, mark, sizeof(mark)))
        return false;
    env->mark_before = there(who, mark);
    env->mark_made = true;                  // even if the next fails: the settle removes it
    return make_mark(who, mark) == FS_OK;
}

// The draft is still the one built (size and time as at the build): false if edited since. The
// stat on its own frame (noinline).
static __attribute__((noinline)) bool draft_as_built(const fs_cred_t *who, const outbox_env_t *env,
                                                     const char *draft_path) {
    fs_stat_t st;
    if (fs_stat(who, draft_path, &st) != FS_OK)
        return true;                        // gone: nothing to keep
    return st.size == env->draft_size && fs_time_same(st.mtime, env->draft_mtime);
}

const char *outbox_settle(const fs_cred_t *who, const outbox_env_t *env, const char *draft_path,
                          smtp_outcome_t outcome, bool keep_copy) {
    char mark[OUTBOX_PATH_MAX + 8];
    if (!mark_path(draft_path, mark, sizeof(mark)))
        return "a path is too long";
    fs_err_t err = FS_OK;
    switch (outcome) {
    case SMTP_SENT: {
        const char *kept = NULL;
        if (!draft_as_built(who, env, draft_path)) {
            kept = "the draft was changed since it was built: kept (what was sent is the version "
                   "shown)";
            (void)fs_remove(who, mark);     // what the mark was about has gone out
        } else {
            err = fs_remove(who, draft_path);
            if (err != FS_OK && err != FS_NOENT)
                return "the draft couldn't be removed";     // its mark stays with it (F039)
            (void)fs_remove(who, mark);
        }
        if (!keep_copy && !gone(who, env->eml))
            return eml_left;
        return kept;
    }
    case SMTP_NOT_SENT:
        if (env->mark_made && !env->mark_before)
            (void)fs_remove(who, mark);     // this attempt's: nothing went out
        return gone(who, env->eml) ? NULL : eml_left;
    case SMTP_MAYBE_SENT: {
        if (env->mark_made && there(who, mark))
            return NULL;                    // on the card since before the message went out
        err = make_mark(who, mark);
        return err == FS_OK ? NULL : "the draft couldn't be marked";
    }
    }
    return NULL;
}
