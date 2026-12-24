// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The render job (mime_view.h, docs/design/email-mime.md §7). Two passes over the stored file,
// a few KB per step:
//   1. SCAN: the walker (mime_parse) over the whole file, keeping each part's record, and the top
//      header's Date/From/To/Cc/Subject; then the part to show is picked (D3).
//   2. BODY: that part's byte range read again, through its transfer decoding, the charset step,
//      HTML to text when it is HTML, and the safe step, into the view file.
// Then the part list, the file closed, the lock released, and `done`.
//
// Through the file layer (src/fs) as the shell the render is for (files_cred()): the message in
// /var/mail and the view file in /var/tmp are mail data, the shell's own.

#include "mail/mime_view.h"

#include <stdalign.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "core/cardpaths.h"
#include "core/heaptag.h"
#include "files/files.h"
#include "files/holds.h"
#include "files/stage.h"
#include "fs/fs.h"
#include "mail/mail_cmd.h"
#include "mail/mime.h"
#include "edit/edit.h"

#define FIELD_MAX   MIME_HDR_LINE_MAX   // one top header field kept, raw (D9: 1 KB shown)
#define OUT_BUF     1024                // the view file is written in pieces this big
#define PATH_MAX_   320
#define RULE "------------------------------------------------------------\n"

enum { F_DATE, F_FROM, F_TO, F_CC, F_SUBJECT, F_COUNT };
static const char *const field_names[F_COUNT] = {"Date", "From", "To", "Cc", "Subject"};

enum { P_SCAN, P_BODY, P_LIST, P_OUTPUT };

typedef struct {
    shell_t *sh;
    char cmd[24];
    char msg[PATH_MAX_];
    char out[PATH_MAX_];
    unsigned flags;
    mime_view_done_fn done;
    void *arg;
    const fs_cred_t *who;               // the shell's (files_cred()), for every call
    fs_file_t in, of;
    bool in_open, out_open;
    files_hold_t in_hold, out_hold;     // the files holds while in / of are open (#849)
    bool locked;                        // the mail lock is still held (released before P_OUTPUT)
    bool werr;                          // a write to the view file failed
    uint8_t phase;
    uint64_t pos, end;                  // where the next read starts; where the range ends
    // The top header, collected in pass 1: logical (unfolded) lines, up to FIELD_MAX bytes each.
    bool hdr_done;
    bool line_cut;
    bool line_ended;                    // an LF came: the next byte says if the line is folded
    size_t line_n;
    char line[FIELD_MAX];
    char field[F_COUNT][FIELD_MAX];
    bool field_cut[F_COUNT];
    // The parts, in the walker's order (post-order: the message's own record last).
    mime_part_t parts[MIME_VIEW_PARTS_MAX];
    unsigned nparts;
    bool parts_cut;                     // more than MIME_VIEW_PARTS_MAX: the rest not listed
    int shown;                          // index of the part shown, or -1
    // The chain for the shown part.
    mime_cte_t cte;
    bool html;
    bool wrote_text, last_lf;
    mime_qp_t qp;
    mime_b64_t b64;
    mime_cs_t cs;
    mime_html_t ht;
    mime_safe_t safe;
    size_t on;
    uint8_t obuf[OUT_BUF];
    uint8_t ibuf[MIME_VIEW_STEP_BYTES];
    alignas(8) unsigned char walker[];  // mime_parse_size() bytes
} view_t;

// --- the view file ------------------------------------------------------------------------------

static void flush(view_t *v) {
    if (v->on && !v->werr) {
        size_t w = 0;
        if (fs_write(&v->of, v->obuf, v->on, &w) != FS_OK || w != v->on)
            v->werr = true;
    }
    v->on = 0;
}

static void put(view_t *v, const void *data, size_t n) {
    const uint8_t *b = data;
    while (n) {
        size_t k = sizeof(v->obuf) - v->on;
        if (k > n)
            k = n;
        memcpy(v->obuf + v->on, b, k);
        v->on += k;
        b += k;
        n -= k;
        if (v->on == sizeof(v->obuf))
            flush(v);
    }
}

static void puts_(view_t *v, const char *s) {
    put(v, s, strlen(s));
}

// --- the decoder chain: cte -> charset -> (html) -> safe -> file ----------------------------------

static void to_file(void *arg, const uint8_t *b, size_t n) {
    view_t *v = arg;
    put(v, b, n);
    v->wrote_text = true;
    v->last_lf = b[n - 1] == '\n';
}

static void after_html(void *arg, const uint8_t *b, size_t n) {
    view_t *v = arg;
    mime_safe_feed(&v->safe, b, n, to_file, v);
}

static void after_cs(void *arg, const uint8_t *b, size_t n) {
    view_t *v = arg;
    if (v->html)
        mime_html_feed(&v->ht, b, n, after_html, v);
    else
        mime_safe_feed(&v->safe, b, n, to_file, v);
}

static void after_cte(void *arg, const uint8_t *b, size_t n) {
    view_t *v = arg;
    mime_cs_feed(&v->cs, b, n, after_cs, v);
}

static void chain_feed(view_t *v, const uint8_t *b, size_t n) {
    if (v->cte == MIME_CTE_QP)
        mime_qp_feed(&v->qp, b, n, after_cte, v);
    else if (v->cte == MIME_CTE_BASE64)
        mime_b64_feed(&v->b64, b, n, after_cte, v);
    else
        after_cte(v, b, n);
}

static void chain_end(view_t *v) {
    if (v->cte == MIME_CTE_QP)
        mime_qp_end(&v->qp, after_cte, v);
    else if (v->cte == MIME_CTE_BASE64)
        mime_b64_end(&v->b64, after_cte, v);
    mime_cs_end(&v->cs, after_cs, v);
    if (v->html)
        mime_html_end(&v->ht, after_html, v);
    mime_safe_end(&v->safe, to_file, v);
}

// --- pass 1: the top header's fields and the parts ------------------------------------------------

static void line_done(view_t *v) {
    char *colon = memchr(v->line, ':', v->line_n);
    if (!colon)
        return;
    size_t nl = (size_t)(colon - v->line);
    for (int f = 0; f < F_COUNT; f++) {
        if (v->field[f][0] || strlen(field_names[f]) != nl ||
            strncasecmp(v->line, field_names[f], nl))
            continue;
        const char *s = colon + 1;
        size_t n = v->line_n - nl - 1;
        while (n && (*s == ' ' || *s == '\t')) {
            s++;
            n--;
        }
        while (n && (s[n - 1] == ' ' || s[n - 1] == '\t'))
            n--;
        if (n >= FIELD_MAX)
            n = FIELD_MAX - 1;
        memcpy(v->field[f], s, n);
        v->field[f][n] = '\0';
        for (size_t i = 0; i < n; i++)  // NUL bytes would end it early
            if (!v->field[f][i])
                v->field[f][i] = ' ';
        v->field_cut[f] = v->line_cut;
        return;
    }
}

// The top header, a byte at a time: lines unfolded (RFC 5322 §2.2.3: a line break before a blank
// is removed), ended by the empty line. CRs are dropped; LF ends a line.
static void header_feed(view_t *v, const uint8_t *b, size_t n) {
    for (size_t i = 0; i < n && !v->hdr_done; i++) {
        uint8_t c = b[i];
        if (c == '\r')
            continue;
        if (c == '\n') {
            if (v->line_n == 0 && !v->line_ended) {
                v->hdr_done = true;     // the empty line
                return;
            }
            if (v->line_ended) {        // an empty line after a full one
                line_done(v);
                v->hdr_done = true;
                return;
            }
            v->line_ended = true;       // the next byte says whether the line is folded
            continue;
        }
        if (v->line_ended) {
            v->line_ended = false;
            if (c != ' ' && c != '\t') {
                line_done(v);
                v->line_n = 0;
                v->line_cut = false;
            }
        }
        if (v->line_n < FIELD_MAX - 1)
            v->line[v->line_n++] = (char)c;
        else
            v->line_cut = true;
    }
}

static void header_end(view_t *v) {
    if (!v->hdr_done && v->line_n)
        line_done(v);
    v->hdr_done = true;
}

static void on_part(void *arg, const mime_part_t *p) {
    view_t *v = arg;
    // The message's own record (depth 0, last) always has a place.
    if (v->nparts < MIME_VIEW_PARTS_MAX - (p->depth ? 1u : 0u))
        v->parts[v->nparts++] = *p;
    else if (p->depth)
        v->parts_cut = true;
}

// --- choosing the part (D3) -------------------------------------------------------------------------

static bool is_text(const mime_part_t *p) {
    return !p->multipart && !p->attachment &&
           (!strcmp(p->type, "text/plain") || !strcmp(p->type, "text/html"));
}

static bool inside(const mime_part_t *c, const mime_part_t *p) {
    return p->body_start >= c->body_start && p->body_end <= c->body_end;
}

static bool child_of(const view_t *v, unsigned c, unsigned i) {
    return i < c && v->parts[i].depth == v->parts[c].depth + 1 && inside(&v->parts[c], &v->parts[i]);
}

// The part to show in container or leaf c, or -1.
static int pick(const view_t *v, unsigned c, unsigned level) {
    const mime_part_t *p = &v->parts[c];
    if (!p->multipart)
        return is_text(p) ? (int)c : -1;
    if (!strncmp(p->type, "message/", 8) || level > MIME_DEPTH_MAX)
        return -1;                      // listed, not opened (D3)
    if (p->attachment)
        return -1;                      // an attachment, whatever is inside: listed, never the
                                        // text shown or quoted (#530, F055)
    bool alt = !strcmp(p->type, "multipart/alternative");
    int other = -1;
    for (unsigned i = 0; i < c; i++) {
        if (!child_of(v, c, i))
            continue;
        const mime_part_t *k = &v->parts[i];
        if (alt && !k->multipart && is_text(k) && !strcmp(k->type, "text/plain"))
            return (int)i;              // alternative: plain text first
        int r = pick(v, i, level + 1);
        if (r >= 0 && !alt)
            return r;                   // mixed, related, ...: the first that has text
        if (r >= 0 && other < 0)
            other = r;
    }
    return other;
}

// --- the header block and the part list -------------------------------------------------------------

static void header_block(view_t *v) {
    char *out = v->line;                // pass 1 is over: its line buffer is free (stack, §2)
    for (int f = 0; f < F_COUNT; f++) {
        if (!v->field[f][0])
            continue;
        mime_hdr_decode(v->field[f], out, FIELD_MAX);
        puts_(v, field_names[f]);
        puts_(v, ": ");
        puts_(v, out);
        if (v->field_cut[f])
            puts_(v, " ...");
        puts_(v, "\n");
    }
    puts_(v, "\n");
}

// Inside a message/rfc822 part (listed as one, D3), or a container: not a line of the list.
static bool listed(const view_t *v, unsigned i) {
    const mime_part_t *p = &v->parts[i];
    if (!p->depth)
        return false;
    if (p->multipart && strncmp(p->type, "message/", 8))
        return false;
    for (unsigned c = i + 1; c < v->nparts; c++) {
        const mime_part_t *q = &v->parts[c];
        if (q->depth && q->depth < p->depth && q->multipart && !strncmp(q->type, "message/", 8) &&
            inside(q, p))
            return false;
    }
    return true;
}

// s cut to `max` characters (UTF-8), control bytes made blanks, padded with blanks to `width`
// characters (at least one blank after it).
static void column(view_t *v, const char *s, size_t max, size_t width) {
    char b[160];
    size_t n = 0, chars = 0;
    for (size_t i = 0; s[i] && n < sizeof(b) - 1; i++) {
        unsigned char c = (unsigned char)s[i];
        bool lead = (c & 0xc0) != 0x80;
        if (lead && chars == max)
            break;
        if (lead && c >= 0xc0) {        // a whole sequence must fit
            size_t len = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : 2;
            if (n + len > sizeof(b) - 1)
                break;
        }
        chars += lead;
        b[n++] = c < 0x20 ? ' ' : (char)c;
    }
    b[n] = '\0';
    puts_(v, b);
    for (size_t i = chars; i < width || i == chars; i++)
        put(v, " ", 1);
}

static void size_text(uint64_t n, char *out, size_t cap) {
    if (n < 1024)
        snprintf(out, cap, "%u B", (unsigned)n);
    else if (n < 1024 * 1024)
        snprintf(out, cap, "%u KB", (unsigned)((n + 1023) / 1024));
    else
        snprintf(out, cap, "%u.%u MB", (unsigned)(n / (1024 * 1024)),
                 (unsigned)(n % (1024 * 1024) * 10 / (1024 * 1024)));
}

static void part_list(view_t *v) {
    bool any = false;
    size_t numw = 5;                    // the widest part number listed
    for (unsigned i = 0; i < v->nparts; i++)
        if ((int)i != v->shown && listed(v, i) && strlen(v->parts[i].num) > numw)
            numw = strlen(v->parts[i].num);
    for (unsigned i = 0; i < v->nparts; i++) {
        if ((int)i == v->shown || !listed(v, i))
            continue;
        const mime_part_t *p = &v->parts[i];
        if (!any) {
            if (v->last_lf || !v->wrote_text)
                puts_(v, "\n" RULE);
            else
                puts_(v, "\n\n" RULE);
            any = true;
        }
        uint64_t len = p->body_end - p->body_start;
        if (p->cte == MIME_CTE_BASE64)
            len = len * 3 / 4;
        char sz[24];
        size_text(len, sz, sizeof(sz));
        column(v, p->num, MIME_PART_NUM_MAX, numw + 1);
        column(v, p->name[0] ? p->name : "-", 28, 29);
        column(v, p->type, 40, 22);
        char right[48];
        snprintf(right, sizeof(right), "%9s%s\n", sz, p->opaque ? "  (not opened)" : "");
        puts_(v, right);
    }
    if (v->parts_cut)
        puts_(v, any ? "(more parts: not listed)\n" : "\n" RULE "(more parts: not listed)\n");
    if (any)
        puts_(v, "('mail save <account> <n> <part>' writes one to /var/mail/_saved/<account>/)\n");
}

// --- the job --------------------------------------------------------------------------------------------

static void finish(view_t *v, mime_view_status_t st, bool *replaced);

static bool fail(view_t *v, const char *why, bool *replaced) {
    shell_eprintf(v->sh, "%s: %s\n", v->cmd, why);
    shell_job_failed(v->sh);
    finish(v, MIME_VIEW_FAILED, replaced);
    return false;
}

static bool view_step(shell_t *sh, void *arg, bool cancel);

// A line with stages: output piped on, or a chain of commands (`x | mail read a 1` too). Not the
// reader's captured run (shell_capture_call()): its output is piped to a block as well, but it is
// no line, and the job `done` starts is the capture's to step. Read here, inside the captured
// work, where the predicate means "my output is captured now" (shell.h).
static bool in_line(const shell_t *sh) {
    return (shell_output_piped(sh) && !shell_captured_for_view(sh)) || sh->job.chain != NULL;
}

// Opened: one more holder of the files layer, until the matching close below (#849).
static void in_opened(view_t *v) {
    v->in_open = true;
    v->in_hold = files_hold();
}

static void in_close(view_t *v) {
    if (!v->in_open)
        return;
    fs_close(&v->in);
    v->in_open = false;
    files_release(v->in_hold);
}

// True if it closed (or wasn't open).
static bool out_close(view_t *v) {
    if (!v->out_open)
        return true;
    fs_err_t err = fs_close(&v->of);
    v->out_open = false;
    files_release(v->out_hold);
    return err == FS_OK;
}

// Close, release the lock, free, call done: what `done` starts (the pager and its window) finds the
// render's memory given back (#1373). *replaced: done started another job in this shell.
static void finish(view_t *v, mime_view_status_t st, bool *replaced) {
    shell_t *sh = v->sh;
    in_close(v);
    if (v->out_open) {
        flush(v);
        if (!out_close(v) && st == MIME_VIEW_DONE)
            v->werr = true;
    }
    if (v->locked)
        mail_lock_release();
    v->locked = false;
    if (v->werr && (st == MIME_VIEW_DONE || st == MIME_VIEW_NO_TEXT)) {
        shell_eprintf(sh, "%s: the view file can't be written (is the card full?)\n", v->cmd);
        shell_job_failed(sh);
        st = MIME_VIEW_FAILED;
    }
    char out[PATH_MAX_];
    memcpy(out, v->out, sizeof(out));
    // Did `done` start a job? What runs this step now (view_step, or a line's chain_step) against
    // what runs after `done`: never (view_step, v), which a chain never has. The new job's block may
    // lie where v was, so its function tells them apart: `done` starts no render.
    shell_job_fn job = sh->job.fn;
    void *job_arg = sh->job.arg;
    mime_view_done_fn done = v->done;
    void *arg = v->arg;
    heap_release(HEAP_MAIL, v);
    if (done)
        done(sh, st, out, arg);
    // In a line (a chain), the command's step must end when it says so, whatever `done` did.
    if (replaced)
        *replaced = !in_line(sh) && (sh->job.fn != job || sh->job.arg != job_arg);
}

static bool open_out(view_t *v, bool *replaced) {
    // A message's text: private, in the user's own staging directory (permissions.md §5).
    const unsigned mode = FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC | FS_O_PRIVATE;
    char dir[MIME_VIEW_PATH_MAX];
    stage_user_dir(v->who, dir, sizeof(dir));
    size_t dn = strlen(dir);
    // A view file in the staging directory: it must be the user's own and private, not one
    // another user made first (a missing one: the mount makes it, and so does this).
    bool staged = !strncmp(v->out, dir, dn) && v->out[dn] == '/';
    fs_err_t err = FS_OK;
    if (staged) {
        err = stage_user_dir_check(v->who, dir);
        if (err == FS_NOENT || err == FS_NOPATH) {
            err = stage_user_dir_make(v->who);       // /var/tmp is root's: the firmware makes it
            if (err == FS_OK)
                err = stage_user_dir_check(v->who, dir);
        }
    }
    if (err == FS_OK)
        err = fs_open(&v->of, v->who, v->out, mode);
    if (err == FS_BUSY)                 // open elsewhere: another session reads the message
        return fail(v, "the message is being read in another session", replaced);
    if (err != FS_OK)
        return fail(v, "the view file can't be written", replaced);
    v->out_open = true;
    v->out_hold = files_hold();
    return true;
}

// Pass 1 is over: choose, open the view file, write the header block, set up pass 2.
static bool start_body(view_t *v, bool *replaced) {
    mime_parse_end((mime_parse_t *)v->walker);
    header_end(v);
    v->shown = -1;
    if (!(v->flags & MIME_VIEW_HEADER_ONLY) && v->nparts) {
        unsigned root = v->nparts - 1;
        if (!v->parts[root].multipart && root > 0)
            root--;                     // not multipart: its one part, "1", just before
        v->shown = pick(v, root, 0);
    }
    if (!open_out(v, replaced))
        return false;
    bool text_only = v->flags & MIME_VIEW_TEXT_ONLY;
    if (!text_only)
        header_block(v);
    if (v->flags & MIME_VIEW_HEADER_ONLY) {
        if (!text_only)
            puts_(v, "(stored as its header only: over 1 MB)\n");
        v->phase = P_LIST;
        return true;
    }
    if (v->shown < 0) {
        if (!text_only)
            puts_(v, "(no text part to show)\n");
        v->phase = P_LIST;
        return true;
    }
    const mime_part_t *p = &v->parts[v->shown];
    v->cte = p->cte;
    v->html = !strcmp(p->type, "text/html");
    if (v->html && !text_only)
        puts_(v, "(HTML, shown as text)\n\n");
    mime_qp_init(&v->qp);
    mime_b64_init(&v->b64);
    mime_cs_init(&v->cs, mime_cs_lookup(p->charset));
    mime_html_init(&v->ht);
    mime_safe_init(&v->safe);
    v->pos = p->body_start;
    v->end = p->body_end;
    if (fs_seek(&v->in, v->pos) != FS_OK)
        return fail(v, "the message can't be read", replaced);
    v->phase = P_BODY;
    return true;
}

static bool view_step(shell_t *sh, void *arg, bool cancel) {
    view_t *v = arg;
    bool replaced = false;
    if (cancel) {
        finish(v, MIME_VIEW_STOPPED, NULL);
        return false;
    }
    if (v->phase == P_SCAN) {
        size_t got = 0;
        if (fs_read(&v->in, v->ibuf, sizeof(v->ibuf), &got) != FS_OK)
            return fail(v, "the message can't be read", &replaced), replaced;
        if (got) {
            if (!v->hdr_done)
                header_feed(v, v->ibuf, got);
            if (!(v->flags & MIME_VIEW_HEADER_ONLY))
                mime_parse_feed((mime_parse_t *)v->walker, v->ibuf, got);
            shell_job_ready(sh);            // the next piece: card work, as below
            return true;
        }
        if (!start_body(v, &replaced))
            return replaced;
        shell_job_ready(sh);
        return true;
    }
    if (v->phase == P_BODY) {
        uint64_t left = v->end - v->pos;
        size_t want = left < sizeof(v->ibuf) ? (size_t)left : sizeof(v->ibuf), got = 0;
        if (want && fs_read(&v->in, v->ibuf, want, &got) != FS_OK)
            return fail(v, "the message can't be read", &replaced), replaced;
        if (got) {
            chain_feed(v, v->ibuf, got);
            v->pos += got;
        }
        shell_job_ready(sh);
        if (got && v->pos < v->end && !v->werr)
            return true;
        chain_end(v);
        if (v->wrote_text && !v->last_lf)
            puts_(v, "\n");
        v->phase = P_LIST;
        return true;
    }
    if (v->phase == P_LIST) {
        if (!(v->flags & MIME_VIEW_TEXT_ONLY))
            part_list(v);
        if (v->flags & MIME_VIEW_OUTPUT) {
            // The file complete, the message closed and the lock given back before the text goes
            // out: a slow reader at the end of the line doesn't hold up mail commands.
            flush(v);
            in_close(v);
            bool closed = out_close(v);
            mail_lock_release();
            v->locked = false;
            if (!closed || v->werr) {
                v->werr = true;
                finish(v, MIME_VIEW_DONE, &replaced);   // says why
                return replaced;
            }
            if (fs_open(&v->in, v->who, v->out, FS_O_READ) != FS_OK)
                return fail(v, "the view file can't be read", &replaced), replaced;
            in_opened(v);
            v->phase = P_OUTPUT;
            shell_job_ready(sh);
            return true;
        }
        mime_view_status_t st = MIME_VIEW_DONE;
        if ((v->flags & MIME_VIEW_TEXT_ONLY) && !v->wrote_text)
            st = MIME_VIEW_NO_TEXT;
        finish(v, st, &replaced);
        return replaced;
    }
    // P_OUTPUT: the file to the output, as `cat` does it: as much as the output takes now.
    int space = shell_write_space(sh) / 2;          // room for "\n" -> "\r\n"
    if (space < 64) {
        shell_job_wait_room(sh, shell_now_us() + SHELL_WAIT_MAX_US);
        return true;
    }
    size_t want = space < (int)sizeof(v->ibuf) ? (size_t)space : sizeof(v->ibuf), got = 0;
    if (fs_read(&v->in, v->ibuf, want, &got) != FS_OK)
        return fail(v, "the view file can't be read", &replaced), replaced;
    if (got) {
        shell_write(sh, (const char *)v->ibuf, got);
        shell_job_ready(sh);                // until there is no room (above)
        return true;
    }
    mime_view_status_t st = MIME_VIEW_DONE;
    if ((v->flags & MIME_VIEW_TEXT_ONLY) && !v->wrote_text)
        st = MIME_VIEW_NO_TEXT;
    finish(v, st, &replaced);
    return replaced;
}

size_t mime_view_size(void) {
    return sizeof(view_t) + mime_parse_size();
}

bool mime_view_render(shell_t *sh, const char *cmd, const char *msg_path, const char *out_path,
                      unsigned flags, mime_view_done_fn done, void *arg) {
    // Embeds file handles, and ibuf is fs_read()'s buffer: FS_HEAP_FILES (#1166)
    view_t *v = heap_zalloc_in(HEAP_MAIL, FS_HEAP_FILES, sizeof(view_t) + mime_parse_size());
    if (!v) {
        mail_lock_release();
        shell_eprintf(sh, "%s: out of memory\n", cmd);
        shell_job_failed(sh);
        if (done)
            done(sh, MIME_VIEW_FAILED, out_path, arg);
        return false;
    }
    v->sh = sh;
    v->who = files_cred(sh);
    v->locked = true;                   // handed over by the caller
    snprintf(v->cmd, sizeof(v->cmd), "%s", cmd);
    snprintf(v->out, sizeof(v->out), "%s", out_path);
    v->flags = flags;
    v->done = done;
    v->arg = arg;
    if (snprintf(v->msg, sizeof(v->msg), "%s", msg_path) >= (int)sizeof(v->msg) ||
        strlen(out_path) >= sizeof(v->out)) {
        fail(v, "the path is too long", NULL);
        return false;
    }
    if (fs_open(&v->in, v->who, v->msg, FS_O_READ) != FS_OK) {
        fail(v, "the message isn't on the card (mail sync it again?)", NULL);
        return false;
    }
    in_opened(v);
    mime_parse_init((mime_parse_t *)v->walker, on_part, v);
    shell_run_job(sh, view_step, v);
    return true;
}

// --- one view file per shell ------------------------------------------------------------------------

// Slots are held by live shells and given back when one ends (mime_view_forget(), from sshd's
// teardown). Handing a ninth shell the next slot round (as before #530) could take one from a
// live shell whose pager still had its view open (refused, busy) or overwrite its text.
#define SLOTS 8
static const shell_t *slots[SLOTS];

// In the shell's user's staging directory, /var/tmp/<uid> (permissions.md §5).
static void slot_file(const shell_t *sh, unsigned k, char *out) {
    char dir[16];                       // "/var/tmp/65535"
    stage_user_dir(files_cred(sh), dir, sizeof(dir));
    snprintf(out, MIME_VIEW_PATH_MAX, "%s/mail-view-%u.txt", dir, k);
}

bool mime_view_path(const shell_t *sh, char *out) {
    unsigned k = 0, free_k = SLOTS;
    for (; k < SLOTS && slots[k] != sh; k++)
        if (!slots[k] && free_k == SLOTS)
            free_k = k;
    if (k == SLOTS) {                   // a shell not seen yet: the first free slot
        if (free_k == SLOTS) {
            out[0] = '\0';
            return false;
        }
        k = free_k;
        slots[k] = sh;
    }
    slot_file(sh, k, out);
    return true;
}

void mime_view_forget(const shell_t *sh) {
    for (unsigned k = 0; k < SLOTS; k++)
        if (slots[k] == sh) {
            slots[k] = NULL;
            char path[MIME_VIEW_PATH_MAX];
            slot_file(sh, k, path);
            // A message's text: not left for the next session. As the shell that is ending, whose
            // file it is.
            fs_remove(files_cred(sh), path);
        }
}

// --- mail read --------------------------------------------------------------------------------------

static void opened(shell_t *sh, mime_view_status_t st, const char *out_path, void *arg) {
    if (st != MIME_VIEW_DONE || arg)    // arg: the text went to the line's output
        return;
    edit_view_file(sh, out_path, "mail read");
}

void mail_view_open(shell_t *sh, const char *msg_path, bool header_only) {
    char out[MIME_VIEW_PATH_MAX];
    if (!mime_view_path(sh, out)) {
        shell_eprintf(sh, "mail read: " MIME_VIEW_BUSY "\n");
        shell_job_failed(sh);
        return;
    }
    // A line with stages (`mail read a 1 | grep x`, `| more`, `> f`): the text, not the pager, as
    // `more <file>` and `man` do. The pager can't start from inside a line's command.
    bool piped = in_line(sh);
    unsigned flags = (header_only ? MIME_VIEW_HEADER_ONLY : 0) | (piped ? MIME_VIEW_OUTPUT : 0);
    mime_view_render(sh, "mail read", msg_path, out, flags, opened, piped ? (void *)1 : NULL);
}
