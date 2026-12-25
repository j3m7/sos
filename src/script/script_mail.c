// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.mail on core 0: see script_mail.h.

#include "script/script_mail.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "core/heap.h"
#include "core/heaptag.h"
#include "files/files.h"
#include "files/holds.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "script/script_info.h"
#include "mail/change.h"
#include "mail/folder.h"
#include "mail/imap.h"
#include "mail/mail_cmd.h"
#include "mail/mail_read.h"
#include "mail/mailpath.h"
#include "mail/state.h"
#include "mail/store.h"
#include "mail/sync.h"
#include "script/script_mail_ask.h"
#include "shell/shell.h"

#define NOT_SYNCED "the folder hasn't been synced"
#define STATE_BAD  "the folder's state isn't valid; sync it again"
#define RESET      "the folder was reset since"
#define CHANGED    "the card changed"
#define NO_MEMORY  "not enough free memory for the script's mail request"

#define PIECE_RECS 64
#define TAIL       32                       // `next` after the messages, and their list's end

// Where a request's folder is, and what a page is read with. Off the stack, and an open file.
typedef struct {
    mail_ref_t ref;
    char mapped[MAIL_FOLDER_MAX + 1];       // its card name, "" for INBOX
    char maildir[MAIL_SYNC_PATH_MAX];
    char state[MAIL_SYNC_PATH_MAX];
    char path[MAIL_SYNC_PATH_MAX + 64];
    char server[IMAP_TOKEN_MAX + 1];
    fs_file_t f;
    uint8_t piece[PIECE_RECS * MAIL_STATE_RECORD];
} place_t;

// The move under way: NULL, or the lock and a hold on the card are ours.
static struct {
    place_t *at;                            // its paths: the change points to them
    mail_many_t *many;
    files_hold_t hold;
} job;

// The script's account and folder, looked up as the script's user. NULL, or why not.
static const char *find(const script_mail_req_t *q, place_t *p) {
    if (q->uid == 0 || q->uid == MAIL_UID_NOBODY)
        return "this script runs as nobody, who has no mail: start it as an ordinary user";
    if (!sdcard_mounted())
        return "the card isn't mounted (sd mount)";
    if (fs_card_not_adopted())
        return fs_strerror(FS_ACCES);
    const char *err = mail_store_old_shape();
    if (err)
        return err;
    char account[MAIL_NAME_MAX + 1];
    size_t n = strcspn(q->path, "/");
    if (n >= sizeof(account))
        return "no such account";
    memcpy(account, q->path, n);
    account[n] = '\0';
    const char *folder = q->path[n] && q->path[n + 1] ? q->path + n + 1 : NULL;
    if ((err = mail_ref_make(q->uid, account, &p->ref)) != NULL)
        return err;
    if (!p->ref.who)
        return "no credential record for this user: the board needs a restart";
    if (!mail_store_exists(&p->ref))
        return "no such account";
    if ((err = mail_old_store(&p->ref)) != NULL)
        return err;                         // an older SOS's mail: not read, not changed
    switch (mail_folder_resolve(p->ref.who, &p->ref, folder, p->mapped, sizeof(p->mapped), p->state,
                                sizeof(p->state))) {
    case MAIL_FIND_OK:          break;
    case MAIL_FIND_NOT_SYNCED:  return NOT_SYNCED;
    case MAIL_FIND_LIST_UNREAD: return MAIL_LIST_UNREAD;
    }
    return mail_folder_maildir(&p->ref, p->mapped, p->maildir, sizeof(p->maildir))
               ? NULL : "the path is too long";
}

static place_t *place_new(void) {
    place_t *p = heap_alloc_or_reclaim_in(HEAP_MAIL, FS_HEAP_FILES, sizeof(*p));
    if (p)
        memset(p, 0, sizeof(*p));
    return p;
}

// --- a page of messages ----------------------------------------------------------------------------

// `n` records from record `at` on into p->piece. NULL, or why not.
static const char *read_recs(place_t *p, uint32_t at, uint32_t n) {
    size_t got = 0, want = (size_t)n * MAIL_STATE_RECORD;
    fs_err_t err = fs_seek(&p->f, MAIL_STATE_HEADER + (uint64_t)at * MAIL_STATE_RECORD);
    if (err == FS_OK)
        err = fs_read(&p->f, p->piece, want, &got);
    return err != FS_OK ? fs_strerror(err) : got != want ? STATE_BAD : NULL;
}

// The first of the `count` records with a UID over `after`: they rise (each one is checked against
// the one before when it is used).
static const char *first_after(place_t *p, const mail_fstate_t *st, uint32_t count, uint32_t after,
                               uint32_t *at) {
    uint32_t lo = 0, hi = after ? count : 0;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        mail_rec_t r;
        const char *err = read_recs(p, mid, 1);
        if (err)
            return err;
        if (mail_fstate_record(p->piece, st, 0, &r))
            return STATE_BAD;
        if (r.uid > after)
            hi = mid;
        else
            lo = mid + 1;
    }
    *at = lo;
    return NULL;
}

// One message at the writer's end; false, with the writer as it was, if there is no room.
static bool put_message(script_info_t *w, place_t *p, uint32_t uidvalidity, const mail_rec_t *r) {
    // The name its record gives, not looked at on the card (a stat a message): where the file is
    // unless a rename was left undone, which the next complete sync puts right.
    if (!mail_rec_path(p->maildir, uidvalidity, r, p->path, sizeof(p->path)))
        return true;                        // no path to give: as if it weren't there
    script_info_t was = *w;
    unsigned flags = mail_change_seen_flags(r->flags, r->pending);
    script_info_open(w, "");
    script_info_int(w, "uid", r->uid);
    script_info_int(w, "size", r->size);
    script_info_str(w, "name", strrchr(p->path, '/') + 1);
    script_info_bool(w, "seen", flags & IMAP_FLAG_SEEN);
    script_info_bool(w, "flagged", flags & IMAP_FLAG_FLAGGED);
    script_info_bool(w, "answered", flags & IMAP_FLAG_ANSWERED);
    script_info_bool(w, "header_only", r->state & MAIL_REC_HEADER_ONLY);
    script_info_close(w);
    if (!w->failed)
        return true;
    *w = was;
    return false;
}

// The open state file's header, checked against the folder the script means (`uidvalidity`, or 0 for
// any). NULL, or why not.
static const char *read_header(place_t *p, uint32_t uidvalidity, mail_fstate_t *st, uint32_t *count) {
    size_t got = 0;
    fs_err_t e = fs_read(&p->f, p->piece, MAIL_STATE_HEADER, &got);
    if (e != FS_OK)
        return fs_strerror(e);
    const char *other = mail_fstate_refused(p->piece, got);
    if (other)
        return other;                       // another version of SOS's: not read (state.h)
    if (got != MAIL_STATE_HEADER || mail_fstate_header(p->piece, st, count) ||
        fs_size(&p->f) != MAIL_STATE_HEADER + (uint64_t)*count * MAIL_STATE_RECORD)
        return STATE_BAD;
    return uidvalidity && uidvalidity != st->uidvalidity ? RESET : NULL;
}

static const char *page(const script_mail_req_t *q, place_t *p, script_info_t *w) {
    mail_fstate_t st = {0};
    uint32_t count = 0, at = 0;
    const char *err = read_header(p, q->uidvalidity, &st, &count);
    if (err)
        return err;
    if ((err = first_after(p, &st, count, q->after, &at)) != NULL)
        return err;
    script_info_int(w, "uidvalidity", st.uidvalidity);
    snprintf(p->path, sizeof(p->path), "%s/cur", p->maildir);
    script_info_str(w, "dir", p->path);
    script_info_open(w, "messages");
    if (w->failed || w->cap - w->len < 256 + TAIL)
        return "the answer didn't fit";     // not a caller's 4 KB
    w->cap -= TAIL;
    uint32_t last = q->after;
    bool full = false;
    while (at < count && !full) {
        uint32_t n = count - at < PIECE_RECS ? count - at : PIECE_RECS;
        if ((err = read_recs(p, at, n)) != NULL)
            return err;
        for (uint32_t i = 0; i < n && !full; i++) {
            mail_rec_t r;
            if (mail_fstate_record(p->piece + i * MAIL_STATE_RECORD, &st, last, &r))
                return STATE_BAD;
            full = (r.state & MAIL_REC_STORED) && !put_message(w, p, st.uidvalidity, &r);
            if (!full)
                last = r.uid;
        }
        at += n;
    }
    w->cap += TAIL;
    script_info_close(w);
    if (full)
        script_info_int(w, "next", last);
    return NULL;
}

size_t script_mail_list(const script_mail_req_t *q, uint8_t *out, size_t cap, const char **err) {
    if (q->after && !q->uidvalidity) {      // the UIDs of a folder reset meanwhile start again
        *err = "a page after the first needs the folder's uidvalidity";
        return 0;
    }
    place_t *p = place_new();
    if (!p) {
        *err = NO_MEMORY;
        return 0;
    }
    script_info_t w;
    script_info_begin(&w, out, cap);
    *err = find(q, p);
    if (!*err) {
        fs_err_t e = fs_open(&p->f, p->ref.who, p->state, FS_O_READ);
        *err = e == FS_OK ? page(q, p, &w) : fs_strerror(e);
        if (e == FS_OK)
            fs_close(&p->f);
    }
    heap_release(HEAP_MAIL, p);
    size_t n = *err ? 0 : script_info_end(&w);
    if (!n && !*err)
        *err = "the answer didn't fit";
    return n;
}

// --- a move ------------------------------------------------------------------------------------------

// The server's name of the folder to move to, into p->server: one the last sync's list has.
static const char *target(place_t *p, const char *to) {
    char mapped[MAIL_FOLDER_MAX + 1] = "";
    bool inbox = !strcasecmp(to, "INBOX");
    if (inbox) {
        snprintf(p->server, sizeof(p->server), "INBOX");
    } else {
        // Synced or not: a folder in the list has its card name either way.
        if (mail_folder_resolve(p->ref.who, &p->ref, to, mapped, sizeof(mapped), p->path,
                                sizeof(p->path)) == MAIL_FIND_LIST_UNREAD)
            return MAIL_LIST_UNREAD;
        mail_standing_t s = mapped[0] ? mail_folder_standing(p->ref.who, &p->ref, mapped, p->server,
                                                             sizeof(p->server))
                                      : MAIL_FOLDER_UNKNOWN;
        if (s == MAIL_FOLDER_UNREAD)
            return MAIL_LIST_UNREAD;
        if (s != MAIL_FOLDER_LISTED)
            return "no such folder to move to in the server's list, as the last sync saved it";
    }
    return strcmp(mapped, p->mapped) ? NULL : "that's the folder the messages are in";
}

// Under the mail lock: a sync, which saves a new list and state, holds it too.
static const char *move_start(const script_mail_req_t *q, const script_mail_ask_t *ask) {
    place_t *p = job.at;
    const char *err = find(q, p);
    if (err || (err = target(p, ask->to)) != NULL)
        return err;
    char name[IMAP_TOKEN_MAX + 1];
    switch (mail_folder_standing(p->ref.who, &p->ref, p->mapped, name, sizeof(name))) {
    case MAIL_FOLDER_GONE:   return "the server doesn't have this folder any more";
    case MAIL_FOLDER_UNREAD: return MAIL_LIST_UNREAD;
    default:                 break;
    }
    // Before the target's name is added: the file of targets holds 255 and is never compacted.
    mail_fstate_t st = {0};
    uint32_t count;
    fs_err_t e = fs_open(&p->f, p->ref.who, p->state, FS_O_READ);
    if (e != FS_OK)
        return fs_strerror(e);
    err = read_header(p, q->uidvalidity, &st, &count);
    fs_close(&p->f);
    if (err)
        return err;
    if (!mail_path(MAIL_P_STATE, &p->ref, "folders", p->path, sizeof(p->path)))
        return "the path is too long";
    int index = -1;
    if ((err = mail_targets_add(p->ref.who, p->path, p->server, &index, NULL, NULL)) != NULL)
        return err;
    mail_change_t c = {.who = p->ref.who, .maildir = p->maildir, .state_file = p->state,
                       .uidvalidity = q->uidvalidity};
    mail_many_what_t what = {.op = MAIL_MANY_MOVE, .target = (unsigned)index};
    job.many = mail_many_start(&c, what, ask->uids, ask->n, &err);
    return job.many ? NULL : err;
}

static const char *move_begin(const script_mail_req_t *q) {
    if (!q->uidvalidity)                    // 0 would switch the check for a reset off
        return "a move needs the folder's uidvalidity";
    script_mail_ask_t *ask = heap_alloc_or_reclaim_in(HEAP_MAIL, HEAP_BULK, sizeof(*ask));
    if (!ask)
        return NO_MEMORY;
    const char *err = NULL;
    if (!script_mail_unpack(ask, q->data, q->len, q->count))
        err = "not a list of messages and a folder";
    else if (!mail_lock_take())
        err = "busy: a mail command is running";
    else if (!(job.at = place_new())) {
        mail_lock_release();
        err = NO_MEMORY;
    } else {
        job.hold = files_hold();
        err = move_start(q, ask);
        if (err)
            script_mail_drop();
    }
    heap_release(HEAP_MAIL, ask);
    return err;
}

// The end of the move, finished or not: its lock, hold and memory go back.
static const char *move_end(mail_many_result_t *res) {
    const char *err = job.many ? mail_many_end(job.many, res) : NULL;
    files_release(job.hold);
    heap_release(HEAP_MAIL, job.at);
    memset(&job, 0, sizeof(job));
    mail_lock_release();
    return err;
}

bool script_mail_move(const script_mail_req_t *q, uint8_t *out, size_t cap, size_t *len,
                      const char **err) {
    *len = 0;
    *err = NULL;
    if (!job.at) {
        *err = move_begin(q);
        return *err != NULL;
    }
    bool here = !files_card_changed(job.hold);
    if (here && mail_many_step(job.many))
        return false;
    mail_many_result_t res = {0};
    const char *why = move_end(&res);
    if (!res.saved && (why || !here)) {     // saved: the move stands, whatever came after
        *err = why ? why : CHANGED;
        return true;
    }
    script_info_t w;
    script_info_begin(&w, out, cap);
    script_info_int(&w, "moved", res.done);
    script_info_int(&w, "gone", res.gone);
    script_info_int(&w, "passed", res.passed);
    *len = script_info_end(&w);
    if (!*len)
        *err = "the answer didn't fit";
    return true;
}

void script_mail_drop(void) {
    mail_many_result_t res;
    if (job.at)
        move_end(&res);
}
