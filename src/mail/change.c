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
static const char NOT_DELETED[] = "that message isn't deleted or moved";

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
    if (opened != FS_OK) {      // only no file is final: the card's errors may pass, and a kept
                                // \Answered mark waits for that (#915)
        *why = opened == FS_NOENT || opened == FS_NOPATH || opened == FS_NOTDIR
                   ? NOT_SYNCED
                   : fs_strerror(opened);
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
        *why = err != FS_OK ? fs_strerror(err) : STATE_BAD;     // not read: may pass too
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
    return err == FS_OK ? NULL : fs_strerror(err);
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

// --- a change of many -----------------------------------------------------------------------------

typedef struct {
    uint16_t rec;                       // its record's index
    uint8_t want;                       // a flag change: the file's name when it is done
} item_t;

typedef enum {
    PH_LOOK,                            // the files of records whose name may be out of date
    PH_SAVE,                            // step 1
    PH_FILES,                           // step 2, one a call
    PH_NAMES,                           // step 3 (flags)
    PH_DONE,
} phase_t;

struct mail_many {
    mail_change_t c;
    mail_many_what_t what;
    loaded_t *l;
    phase_t phase;
    uint32_t n, at;                     // items, and the next one of the phase
    uint32_t renamed;                   // names in the records that the card's state hasn't yet
    mail_many_result_t res;
    const char *why;
    item_t item[];
};

static unsigned name_now(const mail_rec_t *r) {
    return mail_change_seen_flags(r->flags, r->pending) & 0x1f;
}

mail_many_t *mail_many_start(const mail_change_t *c, mail_many_what_t what, const uint32_t *uids,
                             uint32_t n, const char **why) {
    *why = NULL;
    if (what.op == MAIL_MANY_FLAG &&
        (!what.flag || (what.flag & (what.flag - 1)) || what.flag > 0x1f)) {
        *why = NOT_FLAG;
        return NULL;
    }
    if (what.op == MAIL_MANY_MOVE && what.target >= MAIL_TARGETS_MAX) {
        *why = "no such move target";
        return NULL;
    }
    loaded_t *l = load(c->who, c->state_file, why);
    if (!l)
        return NULL;
    if (c->uidvalidity && l->st.uidvalidity != c->uidvalidity) {
        heap_release(HEAP_MAIL, l);
        *why = RESET;
        return NULL;
    }
    // A change of one, or of a screenful, is a few hundred bytes; 2000 are 8 KB.
    mail_many_t *m = heap_alloc_or_reclaim_in(HEAP_MAIL, n > 64 ? HEAP_BULK : HEAP_FAST,
                                              sizeof(*m) + (size_t)n * sizeof(item_t));
    if (!m) {
        heap_release(HEAP_MAIL, l);
        *why = "not enough free memory for the change";
        return NULL;
    }
    memset(m, 0, sizeof(*m));
    m->c = *c;
    m->what = what;
    m->l = l;
    for (uint32_t i = 0; i < n; i++) {
        const mail_rec_t *r = mail_fstate_find(&l->st, uids[i]);
        uint8_t needs = what.op == MAIL_MANY_UNDELETE ? MAIL_REC_DELETE | MAIL_REC_MOVE
                                                      : MAIL_REC_STORED;
        if (!r) {
            m->res.gone++;
        } else if (!(r->state & needs)) {
            m->res.passed++;
        } else {
            m->res.done++;
            if (what.op != MAIL_MANY_FLAG ||
                ((mail_change_seen_flags(r->flags, r->pending) & what.flag) != 0) != what.on)
                m->item[m->n++].rec = (uint16_t)(r - l->st.r);
        }
    }
    if (!m->n)                              // nothing to do, or all already so
        m->phase = PH_DONE;
    return m;
}

// A flag change that was cut after its rename left the record naming the file by its old flags.
// Put right before this change is saved: after it the flags no longer tell the name the file has.
static void look(mail_many_t *m, mail_rec_t *r) {
    char path[PATH_MAX_];
    fs_stat_t st;
    unsigned now = name_now(r);
    if (m->what.op == MAIL_MANY_UNDELETE || now == r->name_flags)
        return;
    if (file_of(&m->c, m->l, r->uid, r->name_flags, path) &&
        fs_stat(m->c.who, path, &st) != FS_NOENT)
        return;
    if (file_of(&m->c, m->l, r->uid, now, path) && fs_stat(m->c.who, path, &st) == FS_OK)
        r->name_flags = (uint8_t)now;
}

static void mark(const mail_many_t *m, mail_rec_t *r) {
    switch (m->what.op) {
    case MAIL_MANY_FLAG:
        r->pending |= (uint16_t)m->what.flag;
        if (m->what.on)
            r->pending |= (uint16_t)(m->what.flag << 8);
        else
            r->pending &= (uint16_t)~(m->what.flag << 8);
        return;                             // the state stays: STORED
    case MAIL_MANY_DELETE:
        r->state = MAIL_REC_DELETE;
        break;
    case MAIL_MANY_DELETE_PERMANENT:
        r->state = MAIL_REC_DELETE | MAIL_REC_PERMANENT;
        break;
    case MAIL_MANY_MOVE:
        r->state = MAIL_REC_MOVE;
        break;
    case MAIL_MANY_UNDELETE:
        // No bit says where the message is: the next sync downloads it again (sync.c file_due()),
        // its flags as the server has them. The file went with the delete or move, so there is nothing
        // else to do here.
        r->state = 0;
        break;
    }
    r->move_to = m->what.op == MAIL_MANY_MOVE ? (uint8_t)m->what.target : 0;
    r->pending = 0;
}

static void touch_file(mail_many_t *m, const item_t *it) {
    mail_rec_t *r = &m->l->st.r[it->rec];
    char from[PATH_MAX_], to[PATH_MAX_];
    if (!file_of(&m->c, m->l, r->uid, r->name_flags, from))
        return;
    if (m->what.op != MAIL_MANY_FLAG) {
        fs_remove(m->c.who, from);          // left behind, the sync's reconcile pass deletes it
    } else if (it->want != r->name_flags && file_of(&m->c, m->l, r->uid, it->want, to) &&
               fs_rename(m->c.who, from, to, 0) == FS_OK) {
        r->name_flags = it->want;           // else the change stands; the name waits
        m->renamed++;
    }
}

static bool stop(mail_many_t *m, const char *why) {
    m->why = why;
    m->phase = PH_DONE;
    return false;
}

bool mail_many_step(mail_many_t *m) {
    mail_rec_t *recs = m->l->st.r;
    switch (m->phase) {
    case PH_LOOK:
        // Most records name their file right and cost nothing: on to the first that may not.
        while (m->at < m->n) {
            mail_rec_t *r = &recs[m->item[m->at++].rec];
            if (name_now(r) != r->name_flags) {
                look(m, r);
                return true;
            }
        }
        m->phase = PH_SAVE;
        return true;
    case PH_SAVE:
        if (!step(&m->c, 1))
            return stop(m, "cut");
        for (uint32_t i = 0; i < m->n; i++) {
            mail_rec_t *r = &recs[m->item[i].rec];
            mark(m, r);
            m->item[i].want = (uint8_t)name_now(r);
        }
        if ((m->why = save(&m->c, m->l)) != NULL)
            return stop(m, m->why);
        m->res.saved = true;
        m->at = 0;
        m->phase = m->what.op == MAIL_MANY_UNDELETE ? PH_DONE : PH_FILES;
        return m->phase != PH_DONE;
    case PH_FILES:
        if (!step(&m->c, 2))
            return stop(m, "cut");
        touch_file(m, &m->item[m->at++]);
        if (m->at < m->n)
            return true;
        m->phase = m->renamed ? PH_NAMES : PH_DONE;
        return m->renamed != 0;
    case PH_NAMES:
        if (!step(&m->c, 3))
            return stop(m, "cut");
        m->phase = PH_DONE;
        m->renamed = 0;
        m->why = save(&m->c, m->l);
        return false;
    case PH_DONE:
        break;
    }
    return false;
}

void mail_many_progress(const mail_many_t *m, uint32_t *at, uint32_t *n) {
    *n = m->n;
    *at = m->phase == PH_FILES ? m->at : m->phase > PH_FILES ? m->n : 0;
}

const char *mail_many_end(mail_many_t *m, bool card_here, mail_many_result_t *res) {
    // Stopped among the renames: the names given so far are saved, as they would be at the end.
    if ((m->phase == PH_FILES || m->phase == PH_NAMES) && m->renamed && card_here)
        m->why = save(&m->c, m->l);
    m->res.left = m->phase == PH_FILES ? m->n - m->at : 0;
    if (!m->res.saved && m->n)              // stopped or refused before the change was made
        m->res.done = 0;
    *res = m->res;
    const char *why = m->why;
    heap_release(HEAP_MAIL, m->l);
    heap_release(HEAP_MAIL, m);
    return why;
}

// --- a change of one ------------------------------------------------------------------------------

static const char *one(const mail_change_t *c, mail_many_what_t what, uint32_t uid) {
    const char *why;
    mail_many_result_t res;
    mail_many_t *m = mail_many_start(c, what, &uid, 1, &why);
    if (!m)
        return why;
    while (mail_many_step(m))
        ;
    why = mail_many_end(m, true, &res);
    if (res.gone)
        return NO_SUCH;
    if (res.passed)
        return what.op == MAIL_MANY_UNDELETE ? NOT_DELETED : NO_SUCH;
    return why;
}

const char *mail_change_flag(const mail_change_t *c, uint32_t uid, unsigned flag, bool on) {
    return one(c, (mail_many_what_t){.op = MAIL_MANY_FLAG, .flag = flag, .on = on}, uid);
}

const char *mail_change_delete(const mail_change_t *c, uint32_t uid) {
    return one(c, (mail_many_what_t){.op = MAIL_MANY_DELETE}, uid);
}

const char *mail_change_delete_permanent(const mail_change_t *c, uint32_t uid,
                                         uint32_t uidvalidity) {
    static const char changed[] = "the folder changed since the question; nothing deleted";
    if (!uidvalidity)
        return changed;
    if (c->uidvalidity && c->uidvalidity != uidvalidity)
        return RESET;                       // it can't be both
    mail_change_t asked = *c;
    asked.uidvalidity = uidvalidity;
    const char *why = one(&asked, (mail_many_what_t){.op = MAIL_MANY_DELETE_PERMANENT}, uid);
    return why == RESET && !c->uidvalidity ? changed : why;
}

const char *mail_change_undelete(const mail_change_t *c, uint32_t uid) {
    return one(c, (mail_many_what_t){.op = MAIL_MANY_UNDELETE}, uid);
}

const char *mail_change_move(const mail_change_t *c, uint32_t uid, unsigned target) {
    return one(c, (mail_many_what_t){.op = MAIL_MANY_MOVE, .target = target}, uid);
}

const char *mail_change_refused(mail_fstate_t *st, uint32_t uid, uint32_t uidvalidity) {
    if (uidvalidity && st->uidvalidity != uidvalidity)
        return RESET;
    const mail_rec_t *r = mail_fstate_find(st, uid);
    return r && (r->state & MAIL_REC_STORED) ? NULL : NO_SUCH;
}

bool mail_rec_file(const fs_cred_t *who, const char *maildir, uint32_t uidvalidity,
                   const mail_rec_t *r, char *out, size_t cap) {
    fs_stat_t st;
    unsigned now = name_now(r);
    if (now != r->name_flags && mail_maildir_path(maildir, r->uid, uidvalidity, r->name_flags, out, cap) &&
        fs_stat(who, out, &st) == FS_NOENT &&
        mail_maildir_path(maildir, r->uid, uidvalidity, now, out, cap) &&
        fs_stat(who, out, &st) == FS_OK)
        return true;
    return mail_maildir_path(maildir, r->uid, uidvalidity, r->name_flags, out, cap);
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
        why = fs_strerror(ofr);
        goto out;
    }
    if (ofr == FS_OK) {
        uint64_t size = fs_size(f);
        size_t got = 0;
        bool fits = size <= MAIL_TARGETS_FILE_MAX;
        fs_err_t err = fits ? fs_read(f, text, (size_t)size, &got) : FS_OK;
        fs_close(f);
        if (err != FS_OK) {
            why = fs_strerror(err);
            goto out;
        }
        n = fits ? mail_targets_parse(text, got, names) : -1;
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
