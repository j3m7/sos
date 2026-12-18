// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Changes made on the board (see change.h), through the file layer (src/fs) as the cred the
// caller gives (c->who, mail_targets_add()'s `who`: the shell or job that started the mail work).
// The files are under /var/mail, which isn't protected.

#include "mail/change.h"

#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "files/stage.h"
#include "fs/fs.h"
#include "mail/imap.h"
#include "mail/maildir.h"
#include "mail/state.h"

#define PATH_MAX_ 320

// The refusals that no later try can change (mail_change_final()): one object each, so that
// they are told apart by pointer.
static const char NOT_SYNCED[] = "the folder hasn't been synced";
static const char STATE_BAD[] = "the folder's state isn't valid; sync it again";
static const char NO_SUCH[] = "no such message here";
static const char NOT_FLAG[] = "not a flag that can be changed";
static const char RESET[] = "the folder was reset since";
static const char NOT_DELETED[] = "that message isn't marked deleted";

// Not final: the card may read it at the next try (a kept \Answered mark waits, #915).
static const char UNREADABLE[] = "the folder's state can't be opened now";

bool mail_change_final(const char *why) {
    return why == NOT_SYNCED || why == STATE_BAD || why == NO_SUCH || why == NOT_FLAG ||
           why == RESET ||
           why == NOT_DELETED;
}

typedef struct {
    mail_fstate_t st;
    uint8_t *raw;
    size_t raw_cap;
    mail_rec_t recs[];
} loaded_t;

static loaded_t *load(const fs_cred_t *who, const char *state_file, const char **why) {
    fs_file_t f;                // where the FIL was
    fs_err_t opened = fs_open(&f, who, state_file, FS_O_READ);
    if (opened != FS_OK) {      // only no file is final: the card's errors may pass (#915)
        *why = opened == FS_NOENT || opened == FS_NOPATH || opened == FS_NOTDIR ? NOT_SYNCED
                                                                               : UNREADABLE;
        return NULL;
    }
    uint64_t size = fs_size(&f);
    if (size > MAIL_STATE_FILE_MAX || size < MAIL_STATE_HEADER) {
        fs_close(&f);
        *why = STATE_BAD;
        return NULL;
    }
    uint32_t n = (uint32_t)((size - MAIL_STATE_HEADER) / MAIL_STATE_RECORD);
    size_t need = sizeof(loaded_t) + n * sizeof(mail_rec_t) + (size_t)size;
    // Leaves HEAP_RESERVE free; fs_read()'s buffer: FS_HEAP_FILES (#1166). Up to about 80 KB at
    // the largest cap, for flag, delete, move and a sync's kept \Answered marks.
    loaded_t *l = heap_alloc_or_reclaim_in(HEAP_MAIL, FS_HEAP_FILES, need);
    if (l)
        memset(l, 0, need);
    else {
        fs_close(&f);
        *why = "not enough free memory for the folder's state";
        return NULL;
    }
    l->raw = (uint8_t *)&l->recs[n];
    l->raw_cap = (size_t)size;
    l->st.r = l->recs;
    l->st.cap = n;
    size_t got = 0;
    fs_err_t err = fs_read(&f, l->raw, (size_t)size, &got);
    fs_close(&f);
    if (err != FS_OK || mail_fstate_parse(l->raw, got, &l->st) != NULL) {
        heap_release(HEAP_MAIL, l);
        *why = STATE_BAD;
        return NULL;
    }
    return l;
}

static const char *staged_write(const fs_cred_t *who, const char *path, const void *data,
                                size_t n) {
    // Off the stack; small (392 B), so SRAM: it embeds a file handle (fs.h FS_HEAP_FILES).
    stage_t *stage = heap_alloc_or_reclaim_in(HEAP_MAIL, HEAP_INTERNAL, sizeof(*stage));
    if (!stage)
        return "out of memory";
    fs_err_t err = stage_open(stage, who, path);           // under /var/mail (change.h)
    if (err == FS_OK) {
        size_t wrote = 0;
        err = fs_write(&stage->f, data, n, &wrote);
        if (err == FS_OK && wrote != n)
            err = FS_NOSPC;
        if (err == FS_OK)
            err = stage_commit(stage);
        else
            stage_abort(stage);
    }
    heap_release(HEAP_MAIL, stage);
    return err == FS_OK ? NULL : "the change can't be written to the card";
}

static const char *save(const mail_change_t *c, loaded_t *l) {
    size_t n = mail_fstate_write(&l->st, l->raw, l->raw_cap);
    return n ? staged_write(c->who, c->state_file, l->raw, n)
             : "the folder's state can't be written";
}

static bool step(const mail_change_t *c, unsigned k) {
    return !c->hook || c->hook(c->hook_arg, k);
}

static bool file_of(const mail_change_t *c, const loaded_t *l, uint32_t uid, unsigned flags,
                    char *out) {
    return mail_maildir_path(c->maildir, uid, l->st.uidvalidity, flags, out, PATH_MAX_);
}

unsigned mail_change_seen_flags(uint16_t flags, uint16_t pending) {
    unsigned mask = pending & 0x1f, values = (pending >> 8) & 0x1f;
    return (flags & ~mask) | values;
}

// The STORED record for uid, or NULL with why.
static mail_rec_t *stored(loaded_t *l, uint32_t uid, const char **why) {
    mail_rec_t *r = mail_fstate_find(&l->st, uid);
    if (!r || !(r->state & MAIL_REC_STORED)) {
        *why = NO_SUCH;
        return NULL;
    }
    return r;
}

const char *mail_change_flag(const mail_change_t *c, uint32_t uid, unsigned flag, bool on) {
    const char *why = NULL;
    unsigned bit = 0;
    while (bit < 5 && (1u << bit) != flag)
        bit++;
    if (bit == 5)
        return NOT_FLAG;
    loaded_t *l = load(c->who, c->state_file, &why);
    mail_rec_t *r = l ? stored(l, uid, &why) : NULL;
    if (!r)
        goto out;
    if (c->uidvalidity && l->st.uidvalidity != c->uidvalidity) {
        why = RESET;
        goto out;
    }
    if (((mail_change_seen_flags(r->flags, r->pending) & flag) != 0) == on)
        goto out;                                           // already so
    // 1: the change, saved before anything is renamed.
    r->pending |= (uint16_t)(1u << bit);
    if (on)
        r->pending |= (uint16_t)(1u << (8 + bit));
    else
        r->pending &= (uint16_t)~(1u << (8 + bit));
    if (!step(c, 1)) {
        why = "cut";
        goto out;
    }
    if ((why = save(c, l)) != NULL)
        goto out;
    // 2: the file to its new name; 3: the record names it.
    unsigned want = mail_change_seen_flags(r->flags, r->pending) & 0x1f;
    char from[PATH_MAX_], to[PATH_MAX_];
    if (!file_of(c, l, uid, r->name_flags, from) || !file_of(c, l, uid, want, to))
        goto out;                                           // the change stands; the name waits
    if (!step(c, 2)) {
        why = "cut";
        goto out;
    }
    if (fs_rename(c->who, from, to, 0) != FS_OK)
        goto out;
    r->name_flags = (uint8_t)want;
    if (!step(c, 3)) {
        why = "cut";
        goto out;
    }
    why = save(c, l);
out:
    heap_release(HEAP_MAIL, l);
    return why;
}

// Delete and move: the record first, then the file.
static const char *take_away(const mail_change_t *c, uint32_t uid, uint8_t state,
                             unsigned target, uint32_t uidvalidity) {
    const char *why = NULL;
    loaded_t *l = load(c->who, c->state_file, &why);
    mail_rec_t *r = l ? stored(l, uid, &why) : NULL;
    if (!r)
        goto out;
    if (c->uidvalidity && l->st.uidvalidity != c->uidvalidity) {
        why = RESET;
        goto out;
    }
    if (uidvalidity && l->st.uidvalidity != uidvalidity) {
        why = "the folder changed since the question; nothing deleted";
        goto out;
    }
    char path[PATH_MAX_];
    bool have = file_of(c, l, uid, r->name_flags, path);
    r->state = state;
    r->move_to = (uint8_t)target;
    r->pending = 0;
    if (!step(c, 1)) {
        why = "cut";
        goto out;
    }
    if ((why = save(c, l)) != NULL)
        goto out;
    if (!step(c, 2)) {
        why = "cut";
        goto out;
    }
    if (have)
        fs_remove(c->who, path);
out:
    heap_release(HEAP_MAIL, l);
    return why;
}

const char *mail_change_delete(const mail_change_t *c, uint32_t uid) {
    return take_away(c, uid, MAIL_REC_DELETE, 0, 0);
}

const char *mail_change_delete_permanent(const mail_change_t *c, uint32_t uid,
                                         uint32_t uidvalidity) {
    if (!uidvalidity)
        return "the folder changed since the question; nothing deleted";
    return take_away(c, uid, MAIL_REC_DELETE | MAIL_REC_PERMANENT, 0, uidvalidity);
}

const char *mail_change_undelete(const mail_change_t *c, uint32_t uid) {
    const char *why = NULL;
    loaded_t *l = load(c->who, c->state_file, &why);
    if (!l)
        return why;
    mail_rec_t *r = mail_fstate_find(&l->st, uid);
    if (!r || !(r->state & MAIL_REC_DELETE)) {
        why = r ? NOT_DELETED : NO_SUCH;
        goto out;
    }
    if (c->uidvalidity && l->st.uidvalidity != c->uidvalidity) {
        why = RESET;
        goto out;
    }
    // No bit says where the message is: the next sync downloads it again (sync.c file_due()),
    // its flags as the server has them. The file went with the delete, so there is nothing else
    // to do here.
    r->state = 0;
    r->move_to = 0;
    r->pending = 0;
    if (!step(c, 1)) {
        why = "cut";
        goto out;
    }
    why = save(c, l);
out:
    heap_release(HEAP_MAIL, l);
    return why;
}

const char *mail_change_move(const mail_change_t *c, uint32_t uid, unsigned target) {
    if (target >= MAIL_TARGETS_MAX)
        return "no such move target";
    return take_away(c, uid, MAIL_REC_MOVE, target, 0);
}

const char *mail_targets_add(const fs_cred_t *who, const char *targets_file, const char *name,
                             int *index, mail_change_hook_fn hook, void *hook_arg) {
    size_t k = strlen(name);
    if (k == 0 || k > MAIL_TARGET_NAME_MAX || strpbrk(name, "\r\n"))
        return "not a folder name that can be a target";
    for (size_t i = 0; i < k; i++)
        if ((unsigned char)name[i] < 0x20 || name[i] == 0x7f)
            return "not a folder name that can be a target";
    // Off the stack, for the call only (about 19 KB): the targets file is read into text and
    // written from out, through f: FS_HEAP_FILES (#1166).
    struct {
        char text[MAIL_TARGETS_FILE_MAX + 1], out[MAIL_TARGETS_FILE_MAX + 1];
        const char *names[MAIL_TARGETS_MAX];
        fs_file_t f;
    } *w = heap_alloc_in(HEAP_MAIL, FS_HEAP_FILES, sizeof(*w));
    if (!w)
        return "out of memory";
    char *text = w->text, *out = w->out;
    const char **names = w->names;
    fs_file_t *f = &w->f;
    const char *why = NULL;
    int n = 0;
    // Only a missing file means "no map yet": one that is there but can't be opened (a card
    // error, FS_BUSY, a directory in its place) must not be replaced by a fresh map, whose
    // indexes the queued moves don't use (#528, F044). A file on the way is missing as well
    // (FS_NOTDIR; FS_NOPATH for a directory missing).
    fs_err_t ofr = fs_open(f, who, targets_file, FS_O_READ);
    if (ofr != FS_OK && ofr != FS_NOENT && ofr != FS_NOPATH && ofr != FS_NOTDIR) {
        why = "the move targets file can't be read";
        goto out;
    }
    if (ofr == FS_OK) {
        uint64_t size = fs_size(f);
        size_t got = 0;
        fs_err_t err = size <= MAIL_TARGETS_FILE_MAX ? fs_read(f, text, (size_t)size, &got)
                                                     : FS_ACCES;
        fs_close(f);
        n = err == FS_OK ? mail_targets_parse(text, got, names) : -1;
    }
    if (n < 0) {
        why = "the move targets file isn't valid";
        goto out;
    }
    for (int i = 0; i < n; i++)
        if (!strcmp(names[i], name)) {
            *index = i;
            goto out;
        }
    if (n == MAIL_TARGETS_MAX) {
        why = "too many different move targets (255, never compacted): "
              "use a folder already moved to";
        goto out;
    }
    size_t len = 0;
    for (int i = 0; i < n; i++) {
        size_t m = strlen(names[i]);
        memcpy(out + len, names[i], m);
        out[len + m] = '\n';
        len += m + 1;
    }
    if (len + k + 1 > MAIL_TARGETS_FILE_MAX) {
        why = "the move targets file is full (never compacted): "
              "use a folder already moved to";
        goto out;
    }
    memcpy(out + len, name, k);
    out[len + k] = '\n';
    len += k + 1;
    if (hook && !hook(hook_arg, 1)) {
        why = "cut";
        goto out;
    }
    if ((why = staged_write(who, targets_file, out, len)) == NULL)
        *index = n;
out:
    heap_release(HEAP_MAIL, w);
    return why;
}
