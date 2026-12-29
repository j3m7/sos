// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The render job (mime_view.h, docs/design/email-mime.md §7). Two passes over the stored file,
// a few KB per step:
//   1. SCAN: the whole file through mime_text_scan(); then the part to show is picked (D3).
//   2. BODY: that part's byte range read again, through mime_text_body(), into the view file.
// Then the part list, the file closed, the lock released, and `done`.
//
// Through the file layer (src/fs) as the shell the render is for (files_cred()): the message in
// /var/mail and the view file in /var/tmp are mail data, the shell's own.

#include "mail/mime_view.h"

#include <stdalign.h>
#include <stdio.h>
#include <string.h>

#include "core/cardpaths.h"
#include "core/heaptag.h"
#include "files/files.h"
#include "files/holds.h"
#include "files/stage.h"
#include "fs/fs.h"
#include "mail/mail_cmd.h"
#include "mail/mime_text.h"
#include "edit/edit.h"

#define OUT_BUF     1024                // the view file is written in pieces this big
#define PATH_MAX_   320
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
    size_t on;
    uint8_t obuf[OUT_BUF];
    uint8_t ibuf[MIME_VIEW_STEP_BYTES];
    alignas(8) unsigned char text[];    // the text's state: mime_text_size() bytes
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

static mime_text_t *text(view_t *v) {
    return (mime_text_t *)v->text;
}

// mime_text's sink.
static void put(void *arg, const uint8_t *b, size_t n) {
    view_t *v = arg;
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

// Pass 1 is over: open the view file, write the header block, set up pass 2.
static bool start_body(view_t *v, bool *replaced) {
    if (!open_out(v, replaced))
        return false;
    if (!mime_text_start(text(v), &v->pos, &v->end)) {
        v->phase = P_LIST;
        return true;
    }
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
            mime_text_scan(text(v), v->ibuf, got);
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
            mime_text_body(text(v), v->ibuf, got);
            v->pos += got;
        }
        shell_job_ready(sh);
        if (got && v->pos < v->end && !v->werr)
            return true;
        mime_text_body_end(text(v));
        v->phase = P_LIST;
        return true;
    }
    if (v->phase == P_LIST) {
        mime_text_list(text(v));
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
        if ((v->flags & MIME_VIEW_TEXT_ONLY) && !mime_text_wrote(text(v)))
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
    if ((v->flags & MIME_VIEW_TEXT_ONLY) && !mime_text_wrote(text(v)))
        st = MIME_VIEW_NO_TEXT;
    finish(v, st, &replaced);
    return replaced;
}

size_t mime_view_size(void) {
    return sizeof(view_t) + mime_text_size();
}

bool mime_view_render(shell_t *sh, const char *cmd, const char *msg_path, const char *out_path,
                      unsigned flags, mime_view_done_fn done, void *arg) {
    // Embeds file handles, and ibuf is fs_read()'s buffer: FS_HEAP_FILES (#1166)
    view_t *v = heap_zalloc_in(HEAP_MAIL, FS_HEAP_FILES, sizeof(view_t) + mime_text_size());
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
    mime_text_init(text(v), flags & (MIME_VIEW_TEXT_ONLY | MIME_VIEW_HEADER_ONLY), put, v);
    shell_run_job(sh, view_step, v);
    return true;
}

// --- one view file per shell and user --------------------------------------------------------------

// Slots are held by live shells and given back when one ends (mime_view_forget(), from sshd's
// teardown). Handing one more the next slot round (as before #530) could take one from a
// live shell whose pager still had its view open (refused, busy) or overwrite its text.
#define SLOTS (2 * SHELL_MAX_SHELLS)            // every shell, as its login and as root
// A slot is a shell's and one user's: what a line of root's put there is never the login's next line's
// (docs/design/sudo.md §5.1).
static struct {
    const shell_t *sh;                  // NULL: free
    uint16_t uid;                       // shell_uid() when it was taken
} slots[SLOTS];

// In that user's staging directory, /var/tmp/<uid> (permissions.md §5).
static void slot_file(unsigned k, char *out) {
    char dir[16];                       // "/var/tmp/65535"
    stage_user_dir(files_cred_of(slots[k].uid), dir, sizeof(dir));
    snprintf(out, MIME_VIEW_PATH_MAX, "%s/mail-view-%u.txt", dir, k);
}

bool mime_view_path(const shell_t *sh, char *out) {
    unsigned k = 0, free_k = SLOTS;
    const uint16_t uid = sh->io ? shell_uid(sh) : SHELL_UID_NOBODY;      // as files_cred() has it
    for (; k < SLOTS && (slots[k].sh != sh || slots[k].uid != uid); k++)
        if (!slots[k].sh && free_k == SLOTS)
            free_k = k;
    if (k == SLOTS) {                   // not seen yet: the first free slot
        if (free_k == SLOTS) {
            out[0] = '\0';
            return false;
        }
        k = free_k;
        slots[k].sh = sh;
        slots[k].uid = uid;
    }
    slot_file(k, out);
    return true;
}

void mime_view_forget(const shell_t *sh) {
    for (unsigned k = 0; k < SLOTS; k++)
        if (slots[k].sh == sh) {
            char path[MIME_VIEW_PATH_MAX];
            slot_file(k, path);
            slots[k].sh = NULL;
            // A message's text: not left for the next session. As the user whose file it is.
            fs_remove(files_cred_of(slots[k].uid), path);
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
