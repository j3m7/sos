// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// One folder synced with the server (see sync.h).

#include "sync.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "proto/maildir.h"
#include "index.h"
#include "store.h"

#define FLAGS (IMAP_FLAG_SEEN | IMAP_FLAG_ANSWERED | IMAP_FLAG_FLAGGED | IMAP_FLAG_DRAFT)     // what both sides have
#define SET_MAX 1000                    // characters of a UID set
#define BODY_MAX (SYNC_SIZE_CAP + SYNC_SLACK)
#define PIECE_MAX 4096                  // written to the card at once: what one call takes

typedef enum { ACT_NONE, ACT_DELETE, ACT_PURGE, ACT_MOVE } act_t;

// A message the server has, and what is to be done with it.
typedef struct {
    uint32_t uid, size;
    uint16_t flags;                     // the server's
    bool beyond;                        // not among the newest: asked for since it has a change here
    bool has_file;
    uint8_t here;                       // its file's flags
    uint8_t set, clear;                 // to send
    uint8_t act;                        // act_t
    bool copied;                        // its copy is where it is to go
    uint16_t folder;                    // ACT_MOVE: the target's index
} row_t;

struct sync {
    mail_session_t *s;
    sync_env_t env;
    const sync_opts_t *o;
    sync_stats_t *st;
    char error[256];
    // What the server says.
    uint32_t uidvalidity, uidnext;
    bool exists_said;
    enum { TAKE_NOTHING, TAKE_NUMBERS, TAKE_LIST, TAKE_BODY } take;
    row_t row[STORE_MAX * 2];           // the newest, then those beyond
    unsigned rows, room;                // room: how many the command under way may add
    bool expunged;                      // while listing
    // The card.
    store_state_t state;
    store_files_t files;
    store_req_t *req;
    unsigned reqs, unsaved;
    index_t index;
    char index_path[STORE_PATH];        // "": not read yet
    // The message coming in.
    struct { uint32_t uid, limit; bool taken; } batch[SYNC_BATCH];
    unsigned nbatch;
    bool headers;                       // the batch asks for headers
    uint32_t body_seq;
    size_t body_n;
    bool body_on, body_done, body_over, card_failed;
    int part;                           // <maildir>/tmp/sync.part, open while a message comes in; or -1
    int part_error;                     // errno: the card didn't take all of it; 0: it did
    size_t piece_n;
    uint8_t piece[PIECE_MAX];           // of the message, not written yet
    char set[SET_MAX + 16];
    union {
        uint8_t head[MAIL_HDR_WINDOW];  // the message's first bytes, for its summary
        uint8_t file[STATE_FILE_MAX];   // never while a message comes in
    };
};

static bool fail(sync_t *y, const char *what, const char *why) {
    if (!y->error[0])
        snprintf(y->error, sizeof y->error, "%s%s%s", what, why && why[0] ? ": " : "", why && why[0] ? why : "");
    return false;
}

static bool card(sync_t *y, const char *what) { return fail(y, what, strerror(errno)); }

static bool stop(sync_t *y) {
    if (!y->st->stopped && y->env.stop && y->env.stop(y->env.arg))
        y->st->stopped = true;
    return y->st->stopped;
}

const char *sync_error(const sync_t *y) { return y->error; }

// --- the server ----------------------------------------------------------------------------------------

static void on_number(void *arg, uint32_t n, const char *what) {
    sync_t *y = arg;
    if (!strcmp(what, "EXISTS")) {
        y->st->exists = n;
        y->exists_said = true;
    } else if (!strcmp(what, "EXPUNGE")) {
        y->expunged = true;
    }
}

static void on_status(void *arg, const char *tag, imap_status_t st, const char *code, bool cut, const char *text) {
    sync_t *y = arg;
    (void)tag, (void)st, (void)cut, (void)text;
    if (y->take != TAKE_NUMBERS)        // only what SELECT says: these go into names and the state
        return;
    imap_code_number(code, "UIDVALIDITY", &y->uidvalidity);
    imap_code_number(code, "UIDNEXT", &y->uidnext);
}

// The message goes to the card as it comes, into tmp/; only a whole one gets a name in cur/.
static bool part_path(const sync_t *y, char out[STORE_PATH + 16]) {
    return snprintf(out, STORE_PATH + 16, "%s/tmp/sync.part", y->o->maildir) < STORE_PATH + 16;
}

static void part_flush(sync_t *y) {
    for (size_t at = 0; !y->part_error && at < y->piece_n;) {
        ssize_t k = write(y->part, y->piece + at, y->piece_n - at);
        if (k <= 0)
            y->part_error = k ? errno : ENOSPC;
        else
            at += (size_t)k;
    }
    y->piece_n = 0;
}

static void part_drop(sync_t *y) {
    char path[STORE_PATH + 16];
    if (y->part < 0)
        return;
    close(y->part);
    y->part = -1;
    if (part_path(y, path))
        unlink(path);                   // or the next sync does
}

static void part_begin(sync_t *y) {
    char path[STORE_PATH + 16];
    part_drop(y);
    y->piece_n = 0;
    y->part_error = y->card_failed ? EIO : ENAMETOOLONG;
    if (!y->card_failed && part_path(y, path)) {
        y->part = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        y->part_error = y->part < 0 ? errno : 0;
    }
}

static void part_add(sync_t *y, const uint8_t *b, size_t n) {
    if (y->body_n < sizeof y->head)
        memcpy(y->head + y->body_n, b, n < sizeof y->head - y->body_n ? n : sizeof y->head - y->body_n);
    y->body_n += n;
    while (n && !y->part_error) {
        size_t k = sizeof y->piece - y->piece_n < n ? sizeof y->piece - y->piece_n : n;
        memcpy(y->piece + y->piece_n, b, k);
        y->piece_n += k;
        b += k;
        n -= k;
        if (y->piece_n == sizeof y->piece)
            part_flush(y);
    }
}

static void on_body(void *arg, uint32_t seq, const char *section, const uint8_t *b, size_t n, bool done) {
    sync_t *y = arg;
    if (y->take != TAKE_BODY || strcmp(section, y->headers ? "BODY[HEADER]" : "BODY[]"))
        return;
    if (!y->body_on || y->body_seq != seq) {
        if (y->body_on && y->body_done)
            return;                     // more than one message in an answer: only its first
        y->body_on = true;
        y->body_seq = seq;
        y->body_n = 0;
        y->body_done = y->body_over = false;
        part_begin(y);
    }
    if (y->body_done)
        return;
    y->st->bytes += n;
    if (y->body_over || n > BODY_MAX - y->body_n) {
        y->body_over = true;
    } else if (n) {
        part_add(y, b, n);
    }
    y->body_done = done;
}

static void take_message(sync_t *y, uint32_t uid);

static void on_fetch(void *arg, const imap_fetch_t *f) {
    sync_t *y = arg;
    if (y->take == TAKE_LIST) {
        if (f->has_uid && f->has_flags && f->has_size && f->uid && y->room) {
            y->row[y->rows++] = (row_t){ .uid = f->uid, .size = f->size, .flags = (uint16_t)f->flags };
            y->room--;
        }
    } else if (y->take == TAKE_BODY) {
        if (y->body_on && y->body_done && f->has_uid && f->seq == y->body_seq)
            take_message(y, f->uid);
        part_drop(y);                   // if it wasn't taken
        y->body_on = false;
    }
}

static const imap_handler_t handler = { .number = on_number, .status = on_status, .fetch = on_fetch, .body = on_body };

// Send the command and wait for its end. False: the session failed; the server's own no is in mail_session_result().
static bool run(sync_t *y, imap_cmd_t *c) {
    if (!c || !mail_session_send(y->s, y->env.now_ms(y->env.arg)))
        return fail(y, "the connection", mail_session_error(y->s));
    for (;;) {
        mail_state_t st = mail_session_step(y->s, y->env.now_ms(y->env.arg));
        if (st == MAIL_S_READY)
            return true;
        if (st != MAIL_S_BUSY)
            return fail(y, "the connection", mail_session_error(y->s));
        y->env.idle(y->env.arg);
    }
}

static bool said_ok(const sync_t *y) { return mail_session_result(y->s) == IMAP_OK; }

// --- the card ------------------------------------------------------------------------------------------

static bool save(sync_t *y) {
    y->unsaved = 0;
    y->state.uidvalidity = y->uidvalidity;
    y->state.uidnext = y->uidnext;
    return store_state_save(y->o->state, &y->state, y->file) || card(y, "the state can't be saved");
}

// At a folder's end: only if something is new since the last time.
static bool save_rest(sync_t *y) {
    return (!y->unsaved && y->state.uidvalidity == y->uidvalidity && y->state.uidnext == y->uidnext) || save(y);
}

static bool file_path(const sync_t *y, char out[STORE_PATH + 64], uint32_t uid, unsigned flags) {
    return mail_maildir_path(y->o->maildir, uid, y->uidvalidity, flags, out, STORE_PATH + 64);
}

static bool is_there(const sync_t *y, uint32_t uid, unsigned flags) {
    char path[STORE_PATH + 64];
    struct stat st;
    return file_path(y, path, uid, flags) && stat(path, &st) == 0;
}

// Remove all the files uid had when they were listed. False: one is still there, by an error.
static bool remove_files(sync_t *y, uint32_t uid) {
    unsigned n;
    bool ok = true;
    const store_file_t *f = store_files_of(&y->files, uid, &n);
    for (unsigned i = 0; i < n; i++) {
        char path[STORE_PATH + 64];
        if (!file_path(y, path, uid, f[i].flags) || (unlink(path) < 0 && errno != ENOENT))
            ok = false;
    }
    return ok;
}

static bool rename_file(sync_t *y, uint32_t uid, unsigned from, unsigned to) {
    char a[STORE_PATH + 64], b[STORE_PATH + 64];
    return file_path(y, a, uid, from) && file_path(y, b, uid, to) && rename(a, b) == 0;
}

static const store_req_t *request(const sync_t *y, uint32_t uid, bool purge) {
    for (unsigned i = 0; i < y->reqs; i++)
        if (y->req[i].uid == uid && y->req[i].purge == purge)
            return &y->req[i];
    return NULL;
}

static bool unask(sync_t *y, uint32_t uid, bool purge) {
    return !request(y, uid, purge) || store_unask(y->o->requests, y->o->folder, y->uidvalidity, uid, purge);
}

// --- opening and listing -------------------------------------------------------------------------------

static bool open_folder(sync_t *y) {
    y->uidvalidity = y->uidnext = 0;
    y->exists_said = false;
    imap_cmd_t *c = mail_session_command(y->s, "SELECT");
    if (c)
        imap_cmd_string(c, y->o->folder, strlen(y->o->folder));
    y->take = TAKE_NUMBERS;
    bool ok = run(y, c);
    y->take = TAKE_NOTHING;
    if (!ok)
        return false;
    if (!said_ok(y))
        return fail(y, "the server won't open the folder", mail_session_text(y->s));
    if (!y->uidvalidity)
        return fail(y, "the server gave the folder no UIDVALIDITY", NULL);
    if (!y->exists_said)                // else all that is here would look gone
        return fail(y, "the server didn't say how many messages the folder has", NULL);
    return true;
}

static int by_uid(const void *a, const void *b) {
    const row_t *x = a, *y = b;
    return x->uid < y->uid ? -1 : x->uid > y->uid;
}

// By UID, each once.
static void sort_rows(sync_t *y) {
    unsigned k = 0;
    qsort(y->row, y->rows, sizeof *y->row, by_uid);
    for (unsigned i = 0; i < y->rows; i++)
        if (!k || y->row[k - 1].uid != y->row[i].uid)
            y->row[k++] = y->row[i];
    y->rows = k;
}

static bool list_server(sync_t *y) {
    y->rows = 0;
    y->expunged = false;
    uint32_t exists = y->st->exists;
    if (!exists)
        return true;
    uint32_t n = exists < y->o->cap ? exists : y->o->cap;
    char range[24];
    snprintf(range, sizeof range, "%u:*", (unsigned)(exists - n + 1));
    imap_cmd_t *c = mail_session_command(y->s, "FETCH");
    if (c) {
        imap_cmd_raw(c, range);
        imap_cmd_raw(c, "(UID FLAGS RFC822.SIZE)");
    }
    y->room = STORE_MAX;
    y->take = TAKE_LIST;
    bool ok = run(y, c);
    y->take = TAKE_NOTHING;
    if (!ok)
        return false;
    if (!said_ok(y))
        return fail(y, "the server won't list the folder's messages", mail_session_text(y->s));
    sort_rows(y);
    y->st->uncertain = y->expunged || y->rows < n;      // rows are missing: it can't say what has gone
    return true;
}

static row_t *find_row(sync_t *y, uint32_t uid) {
    row_t key = { .uid = uid };
    return bsearch(&key, y->row, y->rows, sizeof key, by_uid);
}

// May the user have changed this message here? Without a record of it only the server's flags can tell.
static bool changed_here(sync_t *y, uint32_t uid) {
    unsigned n;
    const store_file_t *f = store_files_of(&y->files, uid, &n);
    const store_rec_t *r = store_find(&y->state, uid);
    if (n && (!r || !(r->state & STORE_HERE) || request(y, uid, false)))
        return true;
    for (unsigned i = 0; i < n; i++)
        if ((f[i].flags & IMAP_FLAG_DELETED) || (f[i].flags & FLAGS) != r->flags)
            return true;
    return false;
}

// Messages with a change here that aren't among the newest: does the server have them still?
static bool list_beyond(sync_t *y) {
    unsigned at = 0, newest = y->rows, room = STORE_MAX * 2 - newest;
    uint32_t last = 0;
    while (at < y->files.n) {
        size_t len = 0;
        unsigned asked = 0;
        for (; at < y->files.n; at++) {
            uint32_t uid = y->files.f[at].uid;
            row_t key = { .uid = uid };
            if (uid == last || bsearch(&key, y->row, newest, sizeof key, by_uid) || !changed_here(y, uid))
                continue;
            if (asked == room) {        // more than can be asked about: they stay
                y->st->uncertain = true;
                at = y->files.n;
                break;
            }
            char one[12];
            int k = snprintf(one, sizeof one, "%s%u", len ? "," : "", (unsigned)uid);
            if (len + (size_t)k > SET_MAX)
                break;
            memcpy(y->set + len, one, (size_t)k + 1);
            len += (size_t)k;
            last = uid;
            asked++;
        }
        if (!asked)
            break;
        room -= asked;
        imap_cmd_t *c = mail_session_command(y->s, "UID");
        if (c) {
            imap_cmd_raw(c, "FETCH");
            imap_cmd_raw(c, y->set);
            imap_cmd_raw(c, "(UID FLAGS RFC822.SIZE)");
        }
        unsigned first = y->rows;
        y->room = asked;
        y->take = TAKE_LIST;
        bool ok = run(y, c);
        y->take = TAKE_NOTHING;
        if (!ok)
            return false;
        if (!said_ok(y))
            y->st->uncertain = true;
        // Only what isn't among the newest: a UID nobody asked for may be one of those.
        unsigned k = first;
        for (unsigned i = first; i < y->rows; i++) {
            row_t w = y->row[i];
            w.beyond = true;
            if (!bsearch(&w, y->row, newest, sizeof w, by_uid))
                y->row[k++] = w;
        }
        y->rows = k;
    }
    sort_rows(y);
    return true;
}

// --- what is to be done --------------------------------------------------------------------------------

// Something a listing can show wrongly while a file is renamed: a stored message without a file, or with two.
static bool odd(sync_t *y) {
    for (unsigned i = 0; i + 1 < y->files.n; i++)
        if (y->files.f[i].uid == y->files.f[i + 1].uid)
            return true;
    for (unsigned i = 0; i < y->state.n; i++) {
        unsigned n;
        if ((y->state.r[i].state & STORE_HERE) && !store_files_of(&y->files, y->state.r[i].uid, &n))
            return true;
    }
    return false;
}

// Two files of one message: the one with the agreed flags is the old one. False: it can't be told.
static bool settle_twice(sync_t *y, const store_rec_t *r, const store_file_t *f, unsigned n, const store_file_t **left) {
    if (n != 2 || !r)
        return false;
    int old = f[0].flags == r->flags ? 0 : f[1].flags == r->flags ? 1 : -1;
    char path[STORE_PATH + 64];
    if (old < 0 || !file_path(y, path, r->uid, f[old].flags) || (unlink(path) < 0 && errno != ENOENT))
        return false;
    *left = &f[1 - old];
    return true;
}

static int folder_index(const sync_t *y, const char *name) {
    for (unsigned i = 0; i < y->o->nfolders; i++)
        if (!strcmp(y->o->folders[i], name))
            return (int)i;
    return -1;
}

static void decide_act(sync_t *y, row_t *w) {
    bool gone = w->here & IMAP_FLAG_DELETED;
    const store_req_t *move = request(y, w->uid, false), *yes = request(y, w->uid, true);
    if (yes && !gone && unask(y, w->uid, true))
        y->st->old_requests++;          // an old yes doesn't count for a later delete
    if (move) {
        int to = folder_index(y, move->target);
        if (to >= 0 && strcmp(move->target, y->o->folder)) {
            w->act = ACT_MOVE;
            w->folder = (uint16_t)to;
            return;
        }
        if (to < 0)
            y->st->no_target++;
        else if (unask(y, w->uid, false))
            y->st->old_requests++;      // it is there
    }
    if (!gone)
        return;
    if (y->o->in_trash) {
        if (yes)
            w->act = ACT_PURGE;
        else
            y->st->unconfirmed++;
    } else if (y->o->trash && strcmp(y->o->trash, y->o->folder)) {
        w->act = ACT_DELETE;
    } else {
        y->st->left++;
    }
}

// The flags of both sides against the agreed ones; renames for the server's changes happen here.
static bool decide(sync_t *y) {
    for (unsigned i = 0; i < y->rows; i++) {
        row_t *w = &y->row[i];
        unsigned n;
        const store_file_t *f = store_files_of(&y->files, w->uid, &n);
        store_rec_t *r = store_find(&y->state, w->uid);
        if (!n) {
            if (r && (r->state & STORE_HERE)) {
                r->state &= (uint8_t)~STORE_HERE;
                y->st->refetched++;
                y->unsaved++;
            }
            continue;
        }
        w->has_file = true;
        if (n > 1 && !settle_twice(y, r, f, n, &f)) {
            y->st->twice++;
            w->beyond = false;          // so that both stay
            continue;
        }
        w->here = f->flags;
        if (!r || !(r->state & STORE_HERE)) {
            // No agreed flags: what either side has set stays set, so only what both have is agreed.
            r = store_add(&y->state, w->uid);
            if (!r) {                   // full, by what is no longer among the newest: once that has gone
                y->st->left++;
                w->beyond = false;      // it stays till then
                continue;
            }
            r->size = w->size;
            r->flags = w->here & w->flags & FLAGS;
            r->state = STORE_HERE | (w->size > y->o->size_cap ? STORE_HEADER : 0);
            y->st->adopted++;
            y->unsaved++;
        }
        unsigned here = w->here & FLAGS, there = w->flags & FLAGS;
        unsigned both = ~(here ^ there) & FLAGS;            // they say the same: that is agreed
        unsigned agreed = (r->flags & ~both) | (here & both);
        if (agreed != r->flags) {
            r->flags = (uint16_t)agreed;
            y->unsaved++;
        }
        unsigned ours = here ^ agreed, theirs = there ^ agreed;
        w->set = (uint8_t)(ours & here);
        w->clear = (uint8_t)(ours & ~here);
        decide_act(y, w);
        if (w->act != ACT_DELETE && (r->state & STORE_TRASHED)) {       // taken back since
            r->state &= (uint8_t)~STORE_TRASHED;
            y->unsaved++;
        }
        const store_req_t *move = request(y, w->uid, false);
        w->copied = w->act == ACT_MOVE ? move && move->copied : r->state & STORE_TRASHED;
        if (!theirs || w->act)          // it goes anyway
            continue;
        unsigned name = (w->here & ~theirs) | (there & theirs);
        if (rename_file(y, w->uid, w->here, name)) {
            r->flags = (uint16_t)(agreed ^ theirs);
            w->here = (uint8_t)name;
            // remove_files() goes by the names listed.
            y->files.f[f - y->files.f].flags = (uint8_t)name;
            y->st->renamed++;
            y->unsaved++;
        } else if (errno != ENOENT) {
            y->st->left++;
        }                               // ENOENT: renamed meanwhile, and the next sync sees both changes
        if (y->unsaved >= 100 && !save(y))
            return false;
    }
    return !y->unsaved || save(y);
}

// --- sending -------------------------------------------------------------------------------------------

typedef bool (*wants_t)(const row_t *w, unsigned what);

static bool wants_set(const row_t *w, unsigned flag) { return w->set & flag; }
static bool wants_clear(const row_t *w, unsigned flag) { return w->clear & flag; }
static bool wants_act(const row_t *w, unsigned what) {
    return w->act && w->act == (what & 0xff) && (w->act != ACT_MOVE || w->folder == what >> 8);
}
static bool wants_copy(const row_t *w, unsigned what) { return !w->copied && wants_act(w, what); }
static bool wants_mark(const row_t *w, unsigned what) { return w->copied && wants_act(w, what); }

// Is the move still asked for, and if its copy was made, is that still the one meant? Asking anew removes .copied first.
static bool move_stands(sync_t *y, const row_t *w) {
    const char *to = y->o->folders[w->folder];
    return store_asked(y->o->requests, y->o->folder, y->uidvalidity, w->uid, to) &&
           (!w->copied || store_is_copied(y->o->requests, y->o->folder, y->uidvalidity, w->uid, to));
}

// The next rows from *at on into y->set, up to `budget` characters: how many; *at is then behind them.
static unsigned next_set(sync_t *y, wants_t wants, unsigned what, unsigned *at, size_t budget, unsigned *first) {
    size_t len = 0;
    unsigned n = 0;
    for (; *at < y->rows; ++*at) {
        row_t *w = &y->row[*at];
        if (!wants(w, what))
            continue;
        // Just before it is sent: does the file say so still? Someone may have undeleted it since it was listed.
        if ((wants == wants_act || wants == wants_copy || wants == wants_mark) &&
            !(w->act == ACT_MOVE ? move_stands(y, w) : is_there(y, w->uid, w->here))) {
            w->act = ACT_NONE;
            continue;
        }
        char one[12];
        int k = snprintf(one, sizeof one, "%s%u", len ? "," : "", (unsigned)w->uid);
        if (len + (size_t)k > budget)
            break;
        memcpy(y->set + len, one, (size_t)k + 1);
        len += (size_t)k;
        if (!n++)
            *first = *at;
    }
    return n;
}

static bool uid_command(sync_t *y, const char *what, const char *how, const char *flags, const char *folder) {
    imap_cmd_t *c = mail_session_command(y->s, "UID");
    if (c) {
        imap_cmd_raw(c, what);
        imap_cmd_raw(c, y->set);
        if (how) {
            imap_cmd_raw(c, how);
            imap_cmd_raw(c, flags);
        }
        if (folder)
            imap_cmd_string(c, folder, strlen(folder));
    }
    return run(y, c);
}

static bool send_flags(sync_t *y) {
    static const struct { uint8_t flag; const char *name; } all[] = {
        { IMAP_FLAG_SEEN, "(\\Seen)" }, { IMAP_FLAG_ANSWERED, "(\\Answered)" },
        { IMAP_FLAG_FLAGGED, "(\\Flagged)" }, { IMAP_FLAG_DRAFT, "(\\Draft)" },
    };
    for (unsigned j = 0; j < 8; j++) {
        unsigned flag = all[j / 2].flag, at = 0, first, n;
        bool set = !(j % 2);
        wants_t wants = set ? wants_set : wants_clear;
        while (!stop(y)) {
            n = next_set(y, wants, flag, &at, SET_MAX, &first);
            if (!n)
                break;
            if (!uid_command(y, "STORE", set ? "+FLAGS" : "-FLAGS", all[j / 2].name, NULL))
                return false;
            if (!said_ok(y)) {
                y->st->left += n;
                continue;
            }
            for (unsigned i = first; i < at; i++) {
                row_t *w = &y->row[i];
                store_rec_t *r = wants(w, flag) ? store_find(&y->state, w->uid) : NULL;
                if (!r)
                    continue;
                r->flags = (uint16_t)(set ? r->flags | flag : r->flags & ~flag);
                if (set)
                    w->set &= (uint8_t)~flag;
                else
                    w->clear &= (uint8_t)~flag;
                y->st->flags_sent++;
            }
            if (!save(y))
                return false;
        }
    }
    return true;
}

// A server without MOVE: first the copies, each remembered, so that neither a cut nor a refused mark copies it twice.
static bool send_copies(sync_t *y, unsigned what, const char *to, size_t budget) {
    unsigned at = 0, first, n;
    while (!stop(y)) {
        n = next_set(y, wants_copy, what, &at, budget, &first);
        if (!n)
            break;
        if (!uid_command(y, "COPY", NULL, NULL, to))
            return false;
        if (!said_ok(y)) {
            y->st->left += n;
            continue;
        }
        for (unsigned i = first; i < at; i++) {
            row_t *w = &y->row[i];
            store_rec_t *r = wants_copy(w, what) ? store_find(&y->state, w->uid) : NULL;
            if (!r)
                continue;
            if (w->act == ACT_DELETE)
                r->state |= STORE_TRASHED;
            else if (!store_copied(y->o->requests, y->o->folder, y->uidvalidity, w->uid, to))
                return card(y, "a request can't be written");
            w->copied = true;
        }
        if (!save(y))
            return false;
    }
    return true;
}

// Deletes, deletes for good and moves of one kind; `to` NULL: for good.
static bool send_act(sync_t *y, unsigned what, const char *to, uint32_t *done) {
    unsigned caps = mail_session_caps(y->s), at = 0, first, n;
    bool move = to && (caps & MAIL_CAP_MOVE), expunge = caps & MAIL_CAP_UIDPLUS;    // never a plain EXPUNGE
    size_t budget = MAIL_SESSION_OUT_MAX - 48 - (to ? 2 * strlen(to) + 16 : 0);
    if (budget > SET_MAX)
        budget = SET_MAX;
    if (to && !move && !send_copies(y, what, to, budget))
        return false;
    while (!stop(y)) {
        n = next_set(y, to && !move ? wants_mark : wants_act, what, &at, budget, &first);
        if (!n)
            break;
        if (move ? !uid_command(y, "MOVE", NULL, NULL, to) : !uid_command(y, "STORE", "+FLAGS", "(\\Deleted)", NULL))
            return false;
        if (!said_ok(y)) {
            y->st->left += n;
            continue;
        }
        if (!move && expunge && !uid_command(y, "EXPUNGE", NULL, NULL, NULL))
            return false;               // a no to this: the server keeps it, marked, and that counts as gone
        for (unsigned i = first; i < at; i++) {
            row_t *w = &y->row[i];
            if (!wants_act(w, what) || (to && !move && !w->copied))
                continue;
            ++*done;
            // The file, the requests, the record. What stays by an error goes at the next sync, as gone from the server.
            if (remove_files(y, w->uid) && unask(y, w->uid, false) && unask(y, w->uid, true))
                store_remove(&y->state, w->uid);
            w->has_file = true;         // not to be downloaded
        }
        if (!save(y))
            return false;
    }
    return true;
}

static bool send_changes(sync_t *y) {
    if (!send_flags(y) || !send_act(y, ACT_DELETE, y->o->trash, &y->st->deleted) ||
        !send_act(y, ACT_PURGE, NULL, &y->st->purged))
        return false;
    for (unsigned i = 0; i < y->rows; i++) {
        bool first = y->row[i].act == ACT_MOVE;             // of its target's
        for (unsigned k = 0; first && k < i; k++)
            first = y->row[k].act != ACT_MOVE || y->row[k].folder != y->row[i].folder;
        if (first && !send_act(y, ACT_MOVE | (unsigned)y->row[i].folder << 8, y->o->folders[y->row[i].folder], &y->st->moved))
            return false;
    }
    return true;
}

// --- removing ------------------------------------------------------------------------------------------

// What the server no longer has, or no longer among the newest. A \Deleted of another client's counts as gone.
static bool drop_gone(sync_t *y) {
    if (y->st->uncertain || y->st->stopped)
        return true;
    // One that waits for its turn, by a change that wasn't taken, stays.
    for (unsigned i = 0; i < y->rows; i++) {
        row_t *w = &y->row[i];
        if ((w->flags & IMAP_FLAG_DELETED) || (w->beyond && !w->set && !w->clear && !w->act && !(w->here & IMAP_FLAG_DELETED) &&
                                               !request(y, w->uid, false)))
            w->uid = 0;
    }
    unsigned k = 0;
    for (unsigned i = 0; i < y->rows; i++)
        if (y->row[i].uid)
            y->row[k++] = y->row[i];
    y->rows = k;
    uint32_t last = 0;
    for (unsigned i = 0; i < y->files.n; i++) {
        uint32_t uid = y->files.f[i].uid;
        if (uid == last || find_row(y, uid))
            continue;
        last = uid;
        if (store_find(&y->state, uid) && changed_here(y, uid))
            y->st->dropped++;
        if (!remove_files(y, uid)) {
            y->st->left++;
            continue;
        }
        unask(y, uid, false);
        unask(y, uid, true);
        if (store_find(&y->state, uid)) {
            store_remove(&y->state, uid);
            y->unsaved++;
            y->st->removed++;
        }
    }
    for (unsigned i = y->state.n; i-- > 0;) {           // records without a file
        unsigned n;
        uint32_t uid = y->state.r[i].uid;
        if (!find_row(y, uid) && !store_files_of(&y->files, uid, &n)) {
            store_remove(&y->state, uid);
            y->unsaved++;
        }
    }
    for (unsigned i = 0; i < y->reqs; i++)              // and requests for messages that have gone
        if (!find_row(y, y->req[i].uid) && !store_find(&y->state, y->req[i].uid) &&
            store_unask(y->o->requests, y->o->folder, y->uidvalidity, y->req[i].uid, y->req[i].purge))
            y->st->old_requests++;
    return !y->unsaved || save(y);
}

// --- downloading ---------------------------------------------------------------------------------------

// The message that has come, from tmp/ to its name in cur/. False: errno, and nothing of it stays.
static bool keep_message(sync_t *y, uint32_t uid, unsigned flags) {
    char tmp[STORE_PATH + 16], path[STORE_PATH + 64];
    part_flush(y);
    int e = y->part_error;
    if (!e && (!part_path(y, tmp) || !file_path(y, path, uid, flags)))
        e = ENAMETOOLONG;
    if (!e) {
        int fd = y->part;
        y->part = -1;
        if (close(fd) == 0 && rename(tmp, path) == 0)
            return true;
        e = errno;
        unlink(tmp);
    }
    part_drop(y);
    errno = e;
    return false;
}

// A whole answer has come, for the message the server says it is.
static void take_message(sync_t *y, uint32_t uid) {
    unsigned i = 0;
    while (i < y->nbatch && (y->batch[i].uid != uid || y->batch[i].taken))
        i++;
    row_t *w = find_row(y, uid);
    if (i == y->nbatch || !w || w->has_file || y->card_failed)
        return;
    store_rec_t *r = store_add(&y->state, uid);
    if (!r)
        return;                         // full
    y->batch[i].taken = true;
    r->size = w->size;
    r->flags = w->flags & FLAGS;
    if (y->body_over || y->body_n > y->batch[i].limit) {
        // Its header is asked for next; if that is too large as well, nothing more.
        r->state = STORE_OVERSIZED | (y->headers ? STORE_HEADER : 0);
        y->st->oversized++;
        y->unsaved++;
        return;
    }
    if (!keep_message(y, uid, r->flags)) {
        card(y, "a message can't be written");
        y->card_failed = true;
        store_remove(&y->state, uid);
        return;
    }
    r->state = (uint8_t)(STORE_HERE | (y->headers ? STORE_HEADER | (r->state & STORE_OVERSIZED) : 0));
    w->has_file = true;
    index_put(&y->index, uid, y->headers, y->head, y->body_n < sizeof y->head ? y->body_n : sizeof y->head);
    if (y->headers)
        y->st->headers++;
    else
        y->st->downloaded++;
    y->unsaved++;
}

// 0: nothing to fetch for it, 1: the message, 2: its header.
static int due(sync_t *y, const row_t *w) {
    const store_rec_t *r = store_find(&y->state, w->uid);
    if (w->has_file || w->beyond || (w->flags & IMAP_FLAG_DELETED))
        return 0;
    if (r && (r->state & STORE_OVERSIZED))
        return r->state & STORE_HEADER ? 0 : 2;
    return w->size > y->o->size_cap ? 2 : 1;
}

// The newest first.
static bool download(sync_t *y, int kind) {
    unsigned at = y->rows;
    y->headers = kind == 2;
    while (at && !stop(y)) {
        size_t len = 0;
        uint64_t sum = 0;
        y->nbatch = 0;
        while (at && y->nbatch < SYNC_BATCH) {
            row_t *w = &y->row[at - 1];
            if (due(y, w) == kind) {
                uint32_t limit = kind == 2 ? BODY_MAX : w->size + SYNC_SLACK;
                if (y->o->bytes_cap && (y->st->bytes || y->nbatch) && y->st->bytes + sum + w->size > y->o->bytes_cap &&
                    kind == 1) {        // but one always, or a large one would stop every sync
                    if (!y->nbatch) {
                        y->st->stopped = true;
                        return true;
                    }
                    break;
                }
                sum += w->size;
                len += (size_t)snprintf(y->set + len, sizeof y->set - len, "%s%u", len ? "," : "", (unsigned)w->uid);
                y->batch[y->nbatch].uid = w->uid;
                y->batch[y->nbatch].limit = limit;
                y->batch[y->nbatch++].taken = false;
            }
            at--;
        }
        if (!y->nbatch)
            break;
        y->take = TAKE_BODY;
        y->body_on = false;
        imap_cmd_t *c = mail_session_command(y->s, "UID");
        if (c) {
            imap_cmd_raw(c, "FETCH");
            imap_cmd_raw(c, y->set);
            imap_cmd_raw(c, kind == 2 ? "(UID BODY.PEEK[HEADER])" : "(UID BODY.PEEK[])");
        }
        bool ok = run(y, c);
        y->take = TAKE_NOTHING;
        part_drop(y);                   // one that was cut short
        if (y->unsaved && (!ok || y->card_failed || y->unsaved >= SYNC_SAVE_EVERY) && !save(y))
            return false;
        if (!ok || y->card_failed)
            return false;
        for (unsigned i = 0; i < y->nbatch; i++)
            if (!y->batch[i].taken)
                y->st->left++;          // gone since the list, or not given: the next sync knows more
    }
    return true;
}

// --- the summaries -------------------------------------------------------------------------------------

// For messages that have none, from their files; then the index. The sync is done by now: an error only leaves it to the next.
static void summaries(sync_t *y, bool ok) {
    if (!y->index_path[0] || y->card_failed)
        return;
    index_sort(&y->index);
    for (unsigned i = y->state.n; ok && i--;) {
        const store_rec_t *r = &y->state.r[i];
        char path[STORE_PATH + 64];
        unsigned n;
        const store_file_t *f = store_files_of(&y->files, r->uid, &n);
        if (!(r->state & STORE_HERE) || !n || index_has(&y->index, r->uid) || !file_path(y, path, r->uid, f->flags))
            continue;
        if (y->env.stop && y->env.stop(y->env.arg))
            break;                      // not `stopped`: the messages are all there
        int fd = open(path, O_RDONLY);
        if (fd < 0)
            continue;                   // renamed since
        size_t at = 0;
        ssize_t k = 0;
        while (at < MAIL_HDR_WINDOW && (k = read(fd, y->head + at, MAIL_HDR_WINDOW - at)) > 0)
            at += (size_t)k;
        close(fd);
        if (k < 0)
            continue;
        index_put(&y->index, r->uid, r->state & STORE_HEADER, y->head, at);
        y->st->summarized++;
    }
    if (y->index.changed && !index_save(y->index_path, y->uidvalidity, &y->index))
        y->st->index_failed = true;
}

// --- a folder ------------------------------------------------------------------------------------------

static bool prepare(sync_t *y) {
    char path[STORE_PATH + 16], *cut;
    static const char *const sub[] = { "cur", "new", "tmp" };
    if (!y->o->cap || y->o->cap > STORE_MAX || y->o->size_cap > SYNC_SIZE_CAP || strlen(y->o->maildir) > STORE_PATH - 8)
        return fail(y, "a bad option", NULL);
    switch (store_state_load(y->o->state, &y->state, y->file)) {
    case STATE_OTHER:
        return fail(y, "the folder was stored by another version of SOS and is not read by this one", NULL);
    case STATE_ERROR:
        return card(y, "the state can't be read");
    case STATE_BROKEN:
        y->st->state_broken = true;
        break;
    default:
        break;
    }
    snprintf(path, sizeof path, "%s", y->o->state);
    if ((cut = strrchr(path, '/')))
        *cut = '\0';
    if (!store_make_dirs(path))
        return card(y, "the state's directory");
    for (int i = 0; i < 3; i++) {
        snprintf(path, sizeof path, "%s/%s", y->o->maildir, sub[i]);
        if (!store_make_dirs(path))
            return card(y, "the Maildir");
    }
    snprintf(path, sizeof path, "%s/tmp/sync.part", y->o->maildir);
    if (unlink(path) < 0 && errno != ENOENT)
        return card(y, "the Maildir");
    return true;
}

static bool folder(sync_t *y) {
    if (!prepare(y) || !open_folder(y))
        return false;
    if (y->state.uidvalidity != y->uidvalidity) {
        // The old numbers mean nothing any more. The state first, then their files, which then have no record.
        y->st->reset = y->state.uidvalidity != 0;
        y->state.n = 0;
        if (!save(y))
            return false;
    }
    if (mail_index_path(y->o->state, false, y->index_path, sizeof y->index_path)) {
        index_tidy(y->index_path);
        index_load(y->index_path, y->uidvalidity, &y->index);
    } else {
        return fail(y, "a bad option", NULL);
    }
    if (!list_server(y))
        return false;
    if (!store_list(y->o->maildir, y->uidvalidity, &y->files))
        return card(y, "the Maildir can't be read");
    if (y->files.older)
        return fail(y, "the folder was stored by an older SOS and is not read", NULL);
    if (!store_drop_others(y->o->maildir, y->uidvalidity))
        return card(y, "old messages can't be removed");
    if (odd(y) && !store_list(y->o->maildir, y->uidvalidity, &y->files))
        return card(y, "the Maildir can't be read");
    unsigned old, bad;
    if (!store_requests(y->o->requests, y->o->folder, y->uidvalidity, &y->req, &y->reqs, &old, &bad))
        return card(y, "the requests can't be read");
    y->st->old_requests = old;
    y->st->bad_requests = bad;
    if (!list_beyond(y))
        return false;
    for (unsigned i = 0; i < y->rows; i++)
        y->st->listed += !y->row[i].beyond;
    if (!decide(y) || !send_changes(y) || !drop_gone(y))
        return false;
    index_keep(&y->index, &y->state);
    return download(y, 1) && download(y, 2) && save_rest(y);
}

bool sync_folder(sync_t *y, const sync_opts_t *o, sync_stats_t *stats) {
    memset(stats, 0, sizeof *stats);
    y->o = o;
    y->st = stats;
    y->error[0] = '\0';
    y->rows = y->reqs = y->unsaved = y->nbatch = 0;
    y->take = TAKE_NOTHING;
    y->card_failed = y->body_on = false;
    y->part = -1;
    y->files.n = 0;
    mail_session_handler(y->s, &handler, y);
    y->index_path[0] = '\0';
    bool ok = folder(y);
    summaries(y, ok);
    mail_session_handler(y->s, NULL, NULL);
    free(y->req);
    y->req = NULL;
    return ok;
}

sync_t *sync_new(mail_session_t *s, const sync_env_t *env) {
    sync_t *y = malloc(sizeof *y);
    if (y) {
        y->s = s;
        y->env = *env;
        y->req = NULL;
        y->error[0] = '\0';
    }
    return y;
}

void sync_free(sync_t *y) {
    if (y)
        free(y->req);
    free(y);
}
