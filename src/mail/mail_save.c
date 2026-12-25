// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `mail save` (mail_save.h). Two passes over the stored message, a few KB a step:
//   1. FIND: the walker over the file until part <part> has been reported (its record kept).
//   2. COPY: that part's byte range again, through its transfer decoding, into a staged file;
//      then the stage committed over the chosen name. The decoders give it in pieces of any
//      size (base64: up to 96 bytes); it is gathered and written in whole pieces of GATHER,
//      each at a multiple of GATHER in the file, and the rest at the end.
//
// Through the file layer (src/fs) as the account's owner (mail_ref_t), for the message read, the
// directories made and the stage alike: all mail data in the owner's /var/mail/<uid>.

#include "mail/mail_save.h"

#include <stdalign.h>
#include <stdio.h>
#include <string.h>

#include "core/cardpaths.h"
#include "core/heaptag.h"
#include "files/files.h"
#include "files/path.h"
#include "files/stage.h"
#include "fs/fs.h"
#include "mail/mail_cmd.h"
#include "mail/mail_read.h"
#include "mail/mailpath.h"
#include "mail/mime.h"

#define PATH_MAX_ 320
#define NUMBERED_MAX 99                 // report-2.pdf ... report-99.pdf

#define GATHER 4096                     // the part is written in pieces this big: a card block

enum { S_FIND, S_COPY };

typedef struct {
    shell_t *sh;
    const fs_cred_t *who;               // the account's owner's, for every call
    char dir[PATH_MAX_];
    char target[PATH_MAX_];
    char want[MIME_PART_NUM_MAX];
    bool force;
    files_card_t card;                  // the card the message was opened on (#446)
    bool found;
    bool staged;
    fs_file_t in;
    bool in_open;
    files_hold_t in_hold;               // the files hold while `in` is open (#849)
    uint8_t phase;
    mime_part_t part;
    uint64_t pos, end, written;
    size_t gathered;                    // COPY: bytes in block[] not yet written
    mime_qp_t qp;
    mime_b64_t b64;
    stage_t st;
    fs_err_t werr;                      // the first write failure (FS_OK: none)
    uint8_t buf[MAIL_SAVE_STEP_BYTES];
    // FIND: the walker (mime_parse_size() bytes). COPY: the bytes gathered (GATHER). The walker
    // is done with when COPY starts, so one block serves both: block_size().
    alignas(8) unsigned char block[];
} save_t;

static size_t block_size(void) {
    size_t walker = mime_parse_size();
    return walker > GATHER ? walker : GATHER;
}

void mail_save_numbered(const char *name, unsigned k, char *out, size_t cap) {
    char suffix[12];
    int sn = snprintf(suffix, sizeof(suffix), "-%u", k);
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name || strlen(dot) > 11)
        dot = name + strlen(name);      // no extension (or a long tail): the suffix at the end
    size_t ext = strlen(dot), stem = (size_t)(dot - name);
    if (cap < (size_t)sn + ext + 2) {
        snprintf(out, cap, "%s", suffix + 1);
        return;
    }
    size_t room = cap - 1 - (size_t)sn - ext;
    if (stem > room) {
        stem = room;
        while (stem && ((unsigned char)name[stem] & 0xc0) == 0x80)
            stem--;                     // not inside a UTF-8 character
    }
    snprintf(out, cap, "%.*s%s%s", (int)stem, name, suffix, dot);
}

// --- the job ------------------------------------------------------------------------------------

static void on_part(void *arg, const mime_part_t *p) {
    save_t *s = arg;
    if (!s->found && p->depth && !strcmp(p->num, s->want)) {
        s->part = *p;
        s->found = true;
    }
}

static void write_piece(save_t *s, const uint8_t *b, size_t n) {
    size_t w = 0;
    s->werr = fs_write(&s->st.f, b, n, &w);
    if (s->werr == FS_OK && w != n)
        s->werr = FS_NOSPC;                 // short: full
    s->written += w;
}

// The decoders' sink. After a failed write the rest is dropped: the step sees werr.
static void to_stage(void *arg, const uint8_t *b, size_t n) {
    save_t *s = arg;
    while (n && s->werr == FS_OK) {
        if (!s->gathered && n >= GATHER) {  // a whole piece as it came, not copied
            write_piece(s, b, GATHER);
            b += GATHER;
            n -= GATHER;
            continue;
        }
        size_t k = GATHER - s->gathered;
        if (k > n)
            k = n;
        memcpy(s->block + s->gathered, b, k);
        s->gathered += k;
        b += k;
        n -= k;
        if (s->gathered == GATHER) {
            write_piece(s, s->block, GATHER);
            s->gathered = 0;
        }
    }
}

// The part's end: what is gathered and less than a piece.
static void write_rest(save_t *s) {
    if (s->gathered && s->werr == FS_OK)
        write_piece(s, s->block, s->gathered);
    s->gathered = 0;
}

static void end_job(save_t *s, bool ok) {
    if (s->in_open) {
        fs_close(&s->in);
        s->in_open = false;
        files_release(s->in_hold);
    }
    if (s->staged && !ok)
        stage_abort(&s->st);
    mail_lock_release();
    if (!ok)
        shell_job_failed(s->sh);
    heap_release(HEAP_MAIL, s);
}

static bool fail(save_t *s, const char *why) {
    shell_eprintf(s->sh, "mail save: %s\n", why);
    end_job(s, false);
    return false;
}

// The same for a file system call's failure, with its reason (#1371).
static bool fail_fs(save_t *s, const char *what, fs_err_t err) {
    char why[128];
    snprintf(why, sizeof(why), "%s: %s", what, fs_strerror(err));
    return fail(s, why);
}

static void size_text(uint64_t n, char *out, size_t cap) {
    if (n < 1024)
        snprintf(out, cap, "%u bytes", (unsigned)n);
    else if (n < 1024 * 1024)
        snprintf(out, cap, "%u KB", (unsigned)((n + 1023) / 1024));
    else
        snprintf(out, cap, "%u.%u MB", (unsigned)(n / (1024 * 1024)),
                 (unsigned)(n % (1024 * 1024) * 10 / (1024 * 1024)));
}

// Whether `path` is taken. The stat on its own frame (noinline), off start_copy()'s.
static __attribute__((noinline)) bool taken(const fs_cred_t *who, const char *path) {
    fs_stat_t st;
    return fs_stat(who, path, &st) == FS_OK;
}

// The file name: the part's own made safe, then the first free numbered form unless -f.
static bool choose_target(save_t *s) {
    char name[MIME_SAVE_NAME_MAX + 1], cand[MIME_SAVE_NAME_MAX + 8];
    mime_save_name(s->part.name, s->part.num, s->part.type, name);
    snprintf(cand, sizeof(cand), "%s", name);
    for (unsigned k = 2;; k++) {
        if (path_remote_name_check(cand))
            return false;               // never: mime_save_name's promise (checked anyway)
        int n = snprintf(s->target, sizeof(s->target), "%s/%s", s->dir, cand);
        if (n < 0 || (size_t)n >= sizeof(s->target))
            return false;
        if (s->force || !taken(s->who, s->target))
            return true;
        if (k > NUMBERED_MAX)
            return false;
        mail_save_numbered(name, k, cand, sizeof(cand));
    }
}

// The part found: check it can be saved, choose the name, open the stage.
static bool start_copy(save_t *s) {
    mime_parse_end((mime_parse_t *)s->block);
    if (files_card_changed(s->card))    // paths opened from here on: the card must be the same
        return fail(s, FILES_CARD_CHANGED);
    if (!s->found) {
        char why[96];
        snprintf(why, sizeof(why), "the message has no part %s (mail read lists them)", s->want);
        return fail(s, why);
    }
    // A container's parts are saved one by one; a forwarded message (message/rfc822, opened by
    // the walker) is saved whole, as .eml.
    if (s->part.multipart && strncmp(s->part.type, "message/", 8)) {
        char why[96];
        snprintf(why, sizeof(why), "part %s holds other parts: save those", s->want);
        return fail(s, why);
    }
    if (s->part.opaque) {               // a container past the limits: not one file's bytes
        char why[112];
        snprintf(why, sizeof(why), "part %s holds parts that weren't opened (nested too deep)",
                 s->want);
        return fail(s, why);
    }
    fs_err_t err = mail_make_dirs(s->who, s->dir);  // /var/mail/<uid>/_saved/<account>
    if (err != FS_OK)
        return fail_fs(s, "can't make the directory for saved parts", err);
    if (!choose_target(s))
        return fail(s, "no free name for it (more than 99 with that name; -f replaces)");
    err = stage_open(&s->st, s->who, s->target);
    if (err != FS_OK)
        return fail_fs(s, "can't write on the card", err);
    s->staged = true;
    mime_qp_init(&s->qp);
    mime_b64_init(&s->b64);
    s->pos = s->part.body_start;
    s->end = s->part.body_end;
    if (fs_seek(&s->in, s->pos) != FS_OK)
        return fail(s, "the message can't be read");
    s->phase = S_COPY;
    return true;
}

static bool save_step(shell_t *sh, void *arg, bool cancel) {
    save_t *s = arg;
    if (cancel) {
        end_job(s, false);              // the stage aborted: nothing left
        return false;
    }
    if (s->phase == S_FIND) {
        size_t got = 0;
        if (fs_read(&s->in, s->buf, sizeof(s->buf), &got) != FS_OK)
            return fail(s, "the message can't be read");
        if (got) {
            mime_parse_feed((mime_parse_t *)s->block, s->buf, got);
            shell_job_ready(sh);            // the next piece: card work
            return true;
        }
        shell_job_ready(sh);
        return start_copy(s);
    }
    uint64_t left = s->end - s->pos;
    size_t want = left < sizeof(s->buf) ? (size_t)left : sizeof(s->buf), got = 0;
    if (want && fs_read(&s->in, s->buf, want, &got) != FS_OK)
        return fail(s, "the message can't be read");
    if (got) {
        if (s->part.cte == MIME_CTE_QP)
            mime_qp_feed(&s->qp, s->buf, got, to_stage, s);
        else if (s->part.cte == MIME_CTE_BASE64)
            mime_b64_feed(&s->b64, s->buf, got, to_stage, s);
        else
            to_stage(s, s->buf, got);
        s->pos += got;
        if (s->werr != FS_OK)
            return fail_fs(s, "can't write on the card", s->werr);
        if (s->pos < s->end) {
            shell_job_ready(sh);
            return true;
        }
    }
    if (s->part.cte == MIME_CTE_QP)
        mime_qp_end(&s->qp, to_stage, s);
    else if (s->part.cte == MIME_CTE_BASE64)
        mime_b64_end(&s->b64, to_stage, s);
    write_rest(s);
    if (s->werr != FS_OK)
        return fail_fs(s, "can't write on the card", s->werr);
    if (files_card_changed(s->card))    // (stage_commit checks too; this says why)
        return fail(s, FILES_CARD_CHANGED);
    // Without -f the name was free when chosen; a file made there since is kept (#556).
    fs_err_t err = s->force ? stage_commit(&s->st) : stage_commit_new(&s->st);
    if (err == FS_EXIST && !s->force) {
        shell_eprintf(s->sh, "mail save: %s appeared while saving: kept (run it again)\n",
                      s->target);
        end_job(s, false);
        return false;
    }
    if (err != FS_OK)
        return fail_fs(s, "can't write on the card", err);
    s->staged = false;
    char sz[24];
    size_text(s->written, sz, sizeof(sz));
    shell_printf(s->sh, "mail save: part %s, %s, written to %s%s\n", s->want, sz, s->target,
                 s->part.cte == MIME_CTE_OTHER ? " (saved as sent: unknown encoding)" : "");
    end_job(s, true);
    return false;
}

bool mail_save_start(shell_t *sh, const fs_cred_t *who, const char *msg_path, const char *part,
                     bool force, const char *dir) {
    // Embeds file handles and their buffers: FS_HEAP_FILES (#1166)
    save_t *s = heap_zalloc_in(HEAP_MAIL, FS_HEAP_FILES, sizeof(save_t) + block_size());
    if (!s) {
        mail_lock_release();
        shell_eprintf(sh, "mail save: out of memory\n");
        shell_job_failed(sh);
        return false;
    }
    s->sh = sh;
    s->who = who;
    s->force = force;
    if (snprintf(s->dir, sizeof(s->dir), "%s", dir) >= (int)sizeof(s->dir) ||
        snprintf(s->want, sizeof(s->want), "%s", part) >= (int)sizeof(s->want))
        return fail(s, "no such part");
    if (fs_open(&s->in, s->who, msg_path, FS_O_READ) != FS_OK)
        return fail(s, "the message isn't on the card (mail sync it again?)");
    s->in_open = true;
    s->in_hold = files_hold();
    s->card = files_card();
    mime_parse_init((mime_parse_t *)s->block, on_part, s);
    shell_run_job(sh, save_step, s);
    return true;
}

// Part numbers as IMAP writes them: digits, dots between, nothing else.
static bool part_ok(const char *p) {
    if (!*p || strlen(p) >= MIME_PART_NUM_MAX || *p == '.')
        return false;
    for (const char *c = p; *c; c++)
        if (!((*c >= '0' && *c <= '9') || (*c == '.' && c[1] && c[1] != '.')))
            return false;
    return true;
}

void mail_save_cmd(shell_t *sh, const char *account, const char *number, const char *part,
                   bool force, const char *folder) {
    if (!part_ok(part)) {
        shell_eprintf(sh, "mail save: %s: not a part number (mail read lists them: 2, 1.2, ...)\n",
                      part);
        shell_job_failed(sh);
        return;
    }
    if (!mail_lock_take()) {
        shell_eprintf(sh, "mail save: busy: a mail command is running in another shell\n");
        shell_job_failed(sh);
        return;
    }
    char path[PATH_MAX_];
    bool header_only = false;
    if (!mail_msg_path(sh, "mail save", account, number, folder, path, sizeof(path),
                       &header_only)) {
        mail_lock_release();
        return;
    }
    if (header_only) {
        mail_lock_release();
        shell_eprintf(sh, "mail save: only that message's header is stored (over 1 MB)\n");
        shell_job_failed(sh);
        return;
    }
    mail_ref_t ref;
    char dir[PATH_MAX_];
    if (!mail_ref_for(sh, "mail save", account, &ref) ||        // checked once more, as the owner's
        !mail_path(MAIL_P_SAVED, &ref, NULL, dir, sizeof(dir))) {
        mail_lock_release();
        shell_job_failed(sh);
        return;
    }
    mail_save_start(sh, ref.who, path, part, force, dir);
}
