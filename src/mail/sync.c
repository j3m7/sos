// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Syncing one folder to the card (see sync.h), through the file layer (src/fs) as the cred the
// sync was started with (opts.who: the shell that runs `mail sync`, files_cred()), for every
// name it makes, reads, writes, renames or removes: all of it mail data under /var/mail and its
// staging directory /var/tmp. The layer's results are worded by err_text().

#include "mail/sync.h"

#include <stdio.h>
#include <string.h>

#include "files/holds.h"
#include "files/stage.h"
#include "fs/fs.h"
#include "mail/index.h"
#include "mail/maildir.h"

typedef enum {
    // The state first, and with none a look at cur/: a folder another version of SOS stored is
    // refused before anything of it is made, removed or asked of the server.
    PH_LOAD, PH_LOOK, PH_DIRS, PH_CLEAN, PH_EXAMINE, PH_EXAMINE_WAIT, PH_PUSH, PH_PUSH_WAIT, PH_LIST,
    PH_LIST_WAIT,
    PH_PRUNE, PH_DOWNLOAD, PH_DL_WAIT, PH_RECONCILE, PH_SAVE,
    PH_IX_IDX, PH_IX_NEW, PH_IX_FILL, PH_IX_MERGE,  // the summary index's pass, after the last save
    PH_DONE, PH_FAILED,
} phase_t;

#define PART_NONE    (-2)                   // no decision yet
#define PART_DISCARD (-1)

typedef struct {
    uint32_t uid, size;
    uint16_t flags;
} listed_t;

struct mail_sync {
    mail_session_t *s;
    mail_sync_opts_t o;
    phase_t phase;
    mail_sync_stats_t stats;
    char error[200];
    bool stop;
    bool late;                          // past the sync's time limit (opts.deadline_ms)
    uint32_t sent_ms;                   // when the last command was sent
    // The state, and what the server says.
    mail_fstate_t st;
    uint32_t uidvalidity, uidnext;
    bool got_exists;
    uint32_t examined;                  // EXISTS as EXAMINE gave it
    uint32_t from, list_n;              // the listed range: sequence numbers from .. from+n-1
    listed_t *list;                     // by sequence number - from; then compacted by UID
    uint32_t i;                         // the phase's position (records, list)
    // The push: job (0-9: flag bit/2 set or cleared; 10: deletes; 11+: moves to target
    // job-11), the chunk of records [pi, pe) in its UID set, and the command of the job's steps.
    unsigned job, step, nsteps;
    bool step_again;                    // the chunk's next command, same set
    bool trash_checked;                 // unconfirmed deletes in Trash dropped (once)
    uint8_t steps[3];
    uint32_t pi, pe;
    char set[1040];                     // after the push: the name a file is renamed from
                                        // (rename_file()), and the reconcile pass's paths, off
                                        // the stack
    unsigned since_save;
    unsigned names_unsaved;             // files renamed for the listing's flags since the last
                                        // save: a sync that fails saves their records (fail(),
                                        // mail_sync_step())
    phase_t after_save;                 // where PH_SAVE goes next
    bool card_changed;                  // opts.card_gen moved: the card is never touched again
    // The download under way (§5a): a batch of messages of one kind in one UID FETCH. Each
    // answer's body goes into tmp/batch.part (f), assigned at fetch() by the UID it carried; the
    // next step renames it into cur/ (or unlinks it) while the session is held.
    fs_file_t f;                        // where the FIL was
    bool f_open, write_failed;
    files_hold_t f_hold;                // the files hold while f is open (#849)
    // The whole sync holds the files layer too, from its first step to its last state save
    // (mail_sync_step()): between two main-loop passes no file is open (after the last message,
    // while the server finishes its answer, before the save), and an `sd unmount` landing there
    // left the downloaded files without their state.
    bool sync_held;
    files_hold_t sync_hold;
    fs_err_t write_err;                 // why write_failed
    bool too_much;                      // more than the sync may be (P7): the batch is cut (a
                                        // message over its own limit is only skipped, #484)
    struct {
        uint32_t uid, size, limit;      // limit: the most its body may be (P5)
        uint16_t flags;
        bool taken;                     // its body came and was kept
    } batch[MAIL_SYNC_BATCH];
    unsigned nbatch;
    uint32_t batch_max;                 // the largest limit in the batch: before the UID is known
    uint64_t batch_limits;              // the batch's limits added up (kept within P7's room)
    bool dl_header;                     // the batch's kind: BODY[HEADER] (over the size cap)
    uint64_t dl_t0;                     // clock at the UID FETCH (opts.clock_us)
    // The answer being read.
    bool part_got, part_done;           // its section began, ended (anything more is extra)
    uint32_t part_seq, part_bytes;      // the sequence number it came with; its bytes so far
    bool part_over;                     // past the batch's largest limit: no longer written, read
                                        // to its end to learn whose it is (#484)
    uint64_t part_seen;                 // its bytes, kept or not
    int part_over_k;                    // at fetch(): the batch index it was over the limit of
    int part_to;                        // at fetch(): PART_NONE, PART_DISCARD or a batch index
    char dl_tmp[MAIL_SYNC_PATH_MAX];    // tmp/batch.part; with no download open (the listing's
                                        // records, the reconcile pass): the name a file is
                                        // renamed to, off the stack
    // The download's data on its way to the card, in whole blocks (#433: one small f_write per
    // piece the parser hands on cost about half of each message's time on an encrypted card).
    // After the downloads the same bytes hold the index pass's files.
    union {
        uint8_t wbuf[MAIL_SYNC_WRITE_BUF];
        struct {
            fs_file_t fa;               // .idx; .idx.new; a message's file (the backfill)
            fs_file_t fb;               // .idx.new (backfill appends, the merge)
            union {
                stage_t stage;          // the merge: the new .idx
                uint8_t buf[2048];      // the backfill: a message's header, read in pieces
            };
        } ix;
    };
    size_t wlen;
    // tmp/ cleanup
    fs_dir_t d;                         // where the DIR was
    bool d_open;
    files_hold_t d_hold;                // the files hold while d is open (#849)
    // The reconcile walk (#531): which records' files it met (by index in st.r), so a STORED
    // record whose file has gone is downloaded again; redownload: that pass already ran once.
    uint8_t rec_seen[(MAIL_STATE_MAX + 7) / 8];
    bool redownload;
    // The summary index (#961, mail/index.h). ix_on: kept for this folder (its paths fit, and
    // `file`, unused between state saves, holds a record). Each download's header is scanned as
    // it is written (scan); its record waits in `file` (ix_pend of them) and is appended to
    // .idx.new just before the next state save. After the sync's last save, the index pass marks
    // in rec_seen (free once the reconcile walk is over) each STORED record that .idx or .idx.new
    // has one for, makes records for the rest for up to MAIL_SYNC_BACKFILL_MS (newest first), and
    // merges both files into a new .idx (stage.h); then .idx.new goes.
    mail_hdr_scan_t scan;
    bool ix_on;
    unsigned ix_pend, ix_pend_cap;
    bool ix_fa_open, ix_fb_open, ix_stage_open;
    files_hold_t ix_fa_hold, ix_fb_hold;
    bool ix_idx_ok;                     // .idx is this folder's: the merge reads it
    uint32_t ix_idx_n, ix_idx_kept;     // its records; those of a STORED message
    uint32_t ix_i, ix_n;                // the file being read: its next record, its records; the
                                        // backfill and merge: the next state record
    uint32_t ix_last;                   // .idx's last UID read (they must increase)
    uint32_t ix_map_n, ix_map_cap;      // .idx.new's records by UID (mail_index_map_t, in list)
    uint32_t ix_left;                   // the backfill: records it may still make
    uint32_t ix_fill_end;               // the backfill: when its time is up (MAIL_SYNC_BACKFILL_MS)
    bool ix_fill_timed;                 // ix_fill_end is set (at the backfill's first step)
    uint32_t ix_cur;                    // the merge: .idx's next record
    uint32_t ix_out;                    // ...records written
    uint64_t ix_t0;
    // Room: records, the list, the state file's bytes (sized by cap).
    size_t file_cap;
    uint8_t *file;
    _Alignas(8) uint8_t room[];
};

_Static_assert(sizeof(((mail_sync_t *)0)->ix) <= MAIL_SYNC_WRITE_BUF,
               "the index pass's files fit in the download's buffer");

uint32_t mail_sync_bytes_left(uint64_t used) {
    return used >= MAIL_SYNC_BYTES_CAP ? 0 : (uint32_t)(MAIL_SYNC_BYTES_CAP - used);
}

size_t mail_sync_size(unsigned cap) {
    if (cap > MAIL_STATE_MAX)
        cap = MAIL_STATE_MAX;
    return sizeof(mail_sync_t) + cap * sizeof(mail_rec_t) + cap * sizeof(listed_t) +
           MAIL_STATE_HEADER + (size_t)MAIL_STATE_RECORD * cap;
}

static bool card_same(mail_sync_t *y);

static void fail(mail_sync_t *y, const char *what, const char *detail) {
    if (y->phase == PH_FAILED)
        return;
    // Files were renamed for the listing's flags and their records not saved yet (they count
    // towards the periodic save): kept counted, and mail_sync_step() saves the state as the
    // failed step returns, so that a sync that fails leaves every record naming its file. Only
    // a power cut parts them, and the next sync's reconcile pass puts that right. Not on
    // another card.
    if (!(y->phase >= PH_PRUNE && y->phase <= PH_RECONCILE && card_same(y)))
        y->names_unsaved = 0;
    if (detail && detail[0])
        snprintf(y->error, sizeof(y->error), "%s: %s", what, detail);
    else
        snprintf(y->error, sizeof(y->error), "%s", what);
    mail_sync_end(y);
    y->phase = PH_FAILED;
}

// A result's words: fs_strerror()'s, which say what to do about a read-only card or name the
// memory (#1371), but for a few this file says shorter.
static const char *err_text(fs_err_t err) {
    switch (err) {
    case FS_EXIST: return "it exists";
    case FS_IO: return "card error";
    case FS_NOCARD: return "no card";
    case FS_INVAL:
    case FS_NAMETOOLONG: return "not a valid name";
    default: return fs_strerror(err);
    }
}

static bool path(char *out, const char *a, const char *b, const char *c) {
    int n = snprintf(out, MAIL_SYNC_PATH_MAX, "%s%s%s", a, b, c ? c : "");
    return n > 0 && n < MAIL_SYNC_PATH_MAX;
}

// Whether `path` is there. The stat on its own frame (noinline), off its callers'.
static __attribute__((noinline)) bool there(const fs_cred_t *who, const char *path) {
    fs_stat_t st;
    return fs_stat(who, path, &st) == FS_OK;
}

// Make each directory of `p` that isn't there, as `who`. A name that is there already is passed
// (FS_EXIST: the backend says so before it tests the directory's rights; a refusal, FS_ACCES, is a
// directory on the way that `who` may not enter, or one it may not write). (outbox.c's make_dirs(); a file in the way
// passes as it did, and the opendir of tmp/ or the state's stage then fails.)
static fs_err_t make_dirs(const fs_cred_t *who, const char *p) {
    char buf[MAIL_SYNC_PATH_MAX];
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

// The file of a record (or of a message about to be: flags as the name will hold them).
static bool msg_path(mail_sync_t *y, char *out, const char *sub, uint32_t uid, unsigned flags) {
    char name[MAIL_FILE_NAME_MAX + 1];
    return mail_maildir_name(uid, y->st.uidvalidity, flags & 0x1f, name, sizeof(name)) &&
           path(out, y->o.maildir, sub, name);
}

// The flags message `uid`'s file is named by when the server's are `flags`: with its record's
// local change not yet sent applied, if it has a record (mail_rec_name_flags()).
static unsigned named_by(mail_sync_t *y, uint32_t uid, unsigned flags) {
    const mail_rec_t *r = mail_fstate_find(&y->st, uid);
    mail_rec_t as = {.flags = (uint16_t)flags, .pending = r ? r->pending : 0};
    return mail_rec_name_flags(&as);
}

// A stored record's file, from the name its flags gave before (`was`) to the one they give now:
// one card call. The record is the truth and is saved with the sync's next save: the renames
// count towards the periodic one, and a sync that stops or fails before it saves then (stop_now(),
// mail_sync_step()). So only a power cut leaves a record and its file apart, and then, as after a rename
// that fails or for a file that isn't under `was` (an earlier cut, a Maildir client's rename),
// the reconcile pass puts the name right. The paths are in the sync's block, not on the stack
// (no download is open and the push is over: dl_tmp and set are free).
static void rename_file(mail_sync_t *y, const mail_rec_t *r, unsigned was) {
    y->names_unsaved++;                     // the record's flags, whatever the rename does
    if (msg_path(y, y->set, "/cur/", r->uid, was) &&
        msg_path(y, y->dl_tmp, "/cur/", r->uid, mail_rec_name_flags(r)) &&
        fs_rename(y->o.who, y->set, y->dl_tmp, 0) == FS_OK)
        y->stats.renamed++;
}

// --- the session's calls ------------------------------------------------------------------------

static void on_status(void *ctx, const char *tag, imap_status_t st, const char *code, bool cut,
                      const char *text) {
    mail_sync_t *y = ctx;
    (void)tag;
    (void)st;
    (void)cut;
    (void)text;
    uint32_t v;
    if (imap_code_number(code, "UIDVALIDITY", &v))
        y->uidvalidity = v;
    else if (imap_code_number(code, "UIDNEXT", &v))
        y->uidnext = v;
}

static void on_number(void *ctx, uint32_t n, const char *what) {
    mail_sync_t *y = ctx;
    // An EXPUNGE, or a smaller EXISTS, while the listing is out shifts the sequence numbers it
    // is read by: a message may be missed and look gone (RFC 3501 §7.4.1 forbids it, but a
    // server may). That listing deletes nothing.
    if (y->phase == PH_LIST_WAIT &&
        (!strcmp(what, "EXPUNGE") || (!strcmp(what, "EXISTS") && n < y->examined)))
        y->stats.unreliable = true;
    if (!strcmp(what, "EXISTS")) {
        y->stats.exists = n;
        y->got_exists = true;
    } else if (!strcmp(what, "EXPUNGE") && y->phase != PH_LIST_WAIT && y->stats.exists) {
        y->stats.exists--;                  // the push's own (MOVE, UID EXPUNGE)
    }
}

// An answer with a body has ended: whose it is, by the UID it carried (never by its sequence
// number: an expunge shifts those). Kept only for a message of the batch not yet taken, complete,
// and within that message's own limit; else discarded. No card work here: the session is held
// and the next step renames or unlinks (one per step, §5a).
// A body over its message's limit is discarded and that message remembered by its UID (its header
// is fetched at the next sync); the rest of the batch goes on. Cutting the batch for it, as before,
// lost the newer messages answered after it at every sync (#484).
static void part_decide(mail_sync_t *y, const imap_fetch_t *f) {
    int to = PART_DISCARD;
    y->part_over_k = -1;
    if (f->has_uid && y->part_done && !y->too_much && !y->write_failed)
        for (unsigned k = 0; k < y->nbatch; k++) {
            if (y->batch[k].uid != f->uid || y->batch[k].taken)
                continue;
            if (y->part_over || y->part_bytes > y->batch[k].limit) {
                y->batch[k].taken = true;   // more than this message was announced as
                y->part_over_k = (int)k;
            } else {
                to = (int)k;
            }
            break;
        }
    if (to >= 0)
        y->batch[to].taken = true;
    y->part_to = to;
    mail_session_hold(y->s);
}

static void on_fetch(void *ctx, const imap_fetch_t *f) {
    mail_sync_t *y = ctx;
    if (y->phase == PH_DL_WAIT) {
        if (y->part_got && y->part_to == PART_NONE)
            part_decide(y, f);
        return;
    }
    // UID 2^32-1 is refused: nothing could follow it (UIDNEXT would wrap).
    if (y->phase != PH_LIST_WAIT || !f->has_uid || f->uid == 0 || f->uid == UINT32_MAX ||
        f->seq < y->from || f->seq - y->from >= y->list_n)
        return;
    listed_t *l = &y->list[f->seq - y->from];
    l->uid = f->uid;
    if (f->has_size)
        l->size = f->size;
    if (f->has_flags)
        l->flags = (uint16_t)f->flags;
}

// What the buffer holds, to the file.
static void write_out(mail_sync_t *y) {
    if (!y->wlen || !y->f_open || y->write_failed)
        return;
    size_t wrote = 0;
    uint64_t t0 = y->o.clock_us ? y->o.clock_us() : 0;
    fs_err_t err = fs_write(&y->f, y->wbuf, y->wlen, &wrote);
    if (y->o.clock_us)
        y->stats.write_us += y->o.clock_us() - t0;
    if (err != FS_OK || wrote != y->wlen) {
        y->write_failed = true;
        y->write_err = err != FS_OK ? err : FS_NOSPC;   // short: full
    }
    y->wlen = 0;
}

// The data of one answer to the batch's UID FETCH, into tmp/batch.part. Only the section asked
// for (BODY[] or BODY[HEADER]) is taken, once per answer: another section, or the same one again
// in that answer, is ignored. Which message it is, fetch() says when the answer ends: until then
// it may be as large as the batch's largest limit: past that it is read on but not written, and
// fetch() skips its message (#484). Past the per-sync cap (P7), nothing more of the batch is
// kept and the sync stops after it.
static void on_body(void *ctx, uint32_t seq, const char *section, const uint8_t *data, size_t n,
                    bool done) {
    mail_sync_t *y = ctx;
    if (y->phase != PH_DL_WAIT || y->part_to != PART_NONE || y->part_done)
        return;
    const char *want = y->dl_header ? "BODY[HEADER]" : "BODY[]";
    if (strcmp(section, want) != 0)
        return;                             // (one answer has one sequence number; part_* are
                                            // reset between answers by finish_part())
    y->part_seq = seq;
    y->part_got = true;
    if (done)
        y->part_done = true;
    if (!y->f_open || y->write_failed || y->too_much || n == 0)
        return;
    uint64_t sync_left = y->stats.bytes < y->o.bytes_cap ? y->o.bytes_cap - y->stats.bytes : 0;
    if (n > sync_left) {                    // the per-sync cap (P7), kept or not: the batch stops
        y->too_much = true;
        return;
    }
    y->stats.bytes += n;                    // a body over its limit still uses up the cap
    y->part_seen += n;
    if (y->part_over)
        return;
    if (n > y->batch_max - y->part_bytes) {
        y->part_over = true;                // whose it is, fetch() says at its end (#484)
        return;
    }
    y->part_bytes += (uint32_t)n;
    if (y->ix_on)
        mail_hdr_scan_feed(&y->scan, (const char *)data, n);
    while (n && !y->write_failed) {
        size_t k = sizeof(y->wbuf) - y->wlen < n ? sizeof(y->wbuf) - y->wlen : n;
        memcpy(y->wbuf + y->wlen, data, k);
        y->wlen += k;
        data += k;
        n -= k;
        if (y->wlen == sizeof(y->wbuf))
            write_out(y);
    }
}

// An answer the parser couldn't read ends without fetch(): whatever of it reached
// tmp/batch.part belongs to no UID, and the next answer's fetch() mustn't take it. Discarded at
// the next step, like any other answer that can't be kept.
static void on_error(void *ctx, const char *what) {
    mail_sync_t *y = ctx;
    (void)what;
    if (y->phase == PH_DL_WAIT && y->part_got && y->part_to == PART_NONE) {
        y->part_to = PART_DISCARD;
        mail_session_hold(y->s);
    }
}

static const imap_handler_t handler = {
    .status = on_status, .number = on_number, .fetch = on_fetch, .body = on_body,
    .error = on_error,
};

// --- the card ------------------------------------------------------------------------------------

// The download's file and the directory being walked hold the files layer while open (#849):
// `sd unmount` and `sd format` refuse meanwhile. Taken where they open, given back
// where they close, once (the flag goes false).
static void file_opened(mail_sync_t *y) {
    y->f_open = true;
    y->f_hold = files_hold();
}

static fs_err_t file_shut(mail_sync_t *y) {
    if (!y->f_open)
        return FS_OK;
    fs_err_t err = fs_close(&y->f);
    y->f_open = false;
    files_release(y->f_hold);
    return err;
}

static void dir_opened(mail_sync_t *y) {
    y->d_open = true;
    y->d_hold = files_hold();
}

static void dir_shut(mail_sync_t *y) {
    if (!y->d_open)
        return;
    fs_closedir(&y->d);
    y->d_open = false;
    files_release(y->d_hold);
}

// The sync's own hold (sync_held): taken at its first step, given back once, when its last state
// save is made (or the sync ends or fails).
static void hold_drop(mail_sync_t *y) {
    if (!y->sync_held)
        return;
    y->sync_held = false;
    files_release(y->sync_hold);
}

// Whether the card is the one the sync began on. Once it isn't, the open file and directory are
// forgotten without a close or an unlink (their names would now be another card's files) and
// nothing touches the card again.
static bool card_same(mail_sync_t *y) {
    if (!y->card_changed && (!y->o.card_gen || y->o.card_gen() == y->o.gen))
        return true;
    y->card_changed = true;
    hold_drop(y);
    if (y->f_open)                      // forgotten unclosed; the old card's holds count no more
        files_release(y->f_hold);
    if (y->d_open)
        files_release(y->d_hold);
    if (y->ix_fa_open)
        files_release(y->ix_fa_hold);
    if (y->ix_fb_open)
        files_release(y->ix_fb_hold);
    y->ix_fa_open = y->ix_fb_open = false;
    if (y->ix_stage_open) {             // stage.h touches no path of another card
        y->ix_stage_open = false;
        stage_abort(&y->ix.stage);
    }
    y->f_open = y->d_open = false;
    y->part_to = PART_NONE;             // a decided answer is never renamed here
    y->wlen = 0;
    return false;
}

// --- the summary index: its files (#961, mail/index.h) --------------------------------------------

static fs_err_t ix_open(mail_sync_t *y, fs_file_t *f, bool *open, files_hold_t *hold,
                        bool pending, unsigned flags) {
    char p[MAIL_SYNC_PATH_MAX];
    if (!mail_index_path(y->o.state_file, pending, p, sizeof(p)))
        return FS_INVAL;
    fs_err_t err = fs_open(f, y->o.who, p, flags);
    if (err == FS_OK) {
        *open = true;
        *hold = files_hold();
    }
    return err;
}

static fs_err_t ix_close(fs_file_t *f, bool *open, files_hold_t hold) {
    if (!*open)
        return FS_OK;
    fs_err_t err = fs_close(f);
    *open = false;
    files_release(hold);
    return err;
}

static void ix_unlink(mail_sync_t *y, bool pending) {
    char p[MAIL_SYNC_PATH_MAX];
    if (mail_index_path(y->o.state_file, pending, p, sizeof(p)))
        (void)fs_remove(y->o.who, p);
}

// The open index file's records: a .idx's count, which its size must match; a .idx.new's
// whole records. False when it isn't this folder's (its header, another UIDVALIDITY, its size).
static bool ix_header(mail_sync_t *y, fs_file_t *f, bool pending, uint32_t *count) {
    uint8_t h[MAIL_INDEX_HEADER];
    size_t got = 0;
    uint32_t uv = 0, n = 0;
    if (fs_read(f, h, sizeof(h), &got) != FS_OK || got != sizeof(h) ||
        mail_index_header_parse(h, &uv, &n) != NULL || uv != y->st.uidvalidity)
        return false;
    if (pending) {
        if (n != 0)
            return false;                   // a .idx.new's size decides (index.h)
        *count = mail_index_new_count(fs_size(f));
        return true;
    }
    if (!mail_index_size_ok(fs_size(f), n))
        return false;
    *count = n;
    return true;
}

// The records waiting in `file` (ix_pend), appended to .idx.new through f (a handle not in use,
// closed again before this returns). The file is made, or made again, when it isn't this
// folder's or already holds MAIL_STATE_MAX records; a partial last record (a cut append) is cut
// off first. Made again means removed and created anew, never a header written over old
// records: a power cut before the close would leave the new header in front of another
// UIDVALIDITY's records (#1098 review). The position of the first record appended, or
// UINT32_MAX if they weren't: then they are lost, and the backfill makes them again.
static uint32_t ix_flush(mail_sync_t *y, fs_file_t *f) {
    unsigned n = y->ix_pend;
    y->ix_pend = 0;
    if (!n)
        return UINT32_MAX;
    bool open = false;
    files_hold_t hold = 0;
    uint32_t have = 0;
    fs_err_t err = ix_open(y, f, &open, &hold, true, FS_O_READ | FS_O_WRITE);
    bool fresh = err != FS_OK || !ix_header(y, f, true, &have) || have >= MAIL_STATE_MAX;
    if (fresh) {
        ix_close(f, &open, hold);
        ix_unlink(y, true);
        have = 0;
        err = ix_open(y, f, &open, &hold, true, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL);
    }
    if (err == FS_OK) {
        size_t wrote = 0;
        if (fresh) {
            uint8_t h[MAIL_INDEX_HEADER];
            mail_index_header_write(h, y->st.uidvalidity, 0);
            err = fs_write(f, h, sizeof(h), &wrote);
            if (err == FS_OK && wrote != sizeof(h))
                err = FS_NOSPC;
        } else {
            err = fs_seek(f, MAIL_INDEX_HEADER + (uint64_t)have * MAIL_INDEX_RECORD);
            if (err == FS_OK)
                err = fs_truncate(f);                   // a cut append's partial record
        }
        size_t bytes = (size_t)n * MAIL_INDEX_RECORD;
        if (err == FS_OK)
            err = fs_write(f, y->file, bytes, &wrote);
        if (err == FS_OK && wrote != bytes)
            err = FS_NOSPC;
        fs_err_t cf = ix_close(f, &open, hold);
        if (err == FS_OK)
            err = cf;
    }
    return err == FS_OK ? have : UINT32_MAX;
}

// The scan's summary of message uid, waiting in `file`. True when `file` is full (flush it).
// An empty message gets none: `mail list` shows it as not on the card, as it shows an empty file.
static bool ix_add(mail_sync_t *y, uint32_t uid) {
    if (y->scan.fed == 0)
        return false;
    mail_index_rec_t r = {.uid = uid};
    mail_hdr_scan_finish(&y->scan);
    mail_summary_make(&y->scan, &r.s);
    mail_index_rec_write(&r, y->file + (size_t)y->ix_pend * MAIL_INDEX_RECORD);
    y->ix_pend++;
    return y->ix_pend >= y->ix_pend_cap;
}

// --- the state file ------------------------------------------------------------------------------

// One record of the state file open in f, at index i.
static fs_err_t read_rec(fs_file_t *f, uint32_t i, uint8_t rec[MAIL_STATE_RECORD]) {
    size_t got = 0;
    fs_err_t err = fs_seek(f, MAIL_STATE_HEADER + (uint64_t)i * MAIL_STATE_RECORD);
    if (err == FS_OK)
        err = fs_read(f, rec, MAIL_STATE_RECORD, &got);
    return err == FS_OK && got != MAIL_STATE_RECORD ? FS_CORRUPT : err;
}

// A state with more records than the account keeps now (its cap was lowered: mail remove, then
// mail add, #527). Read a record at a time (the buffers hold `cap`): every record with a local
// change not yet sent first, then the newest of the rest, up to the cap. What doesn't fit is
// counted and reported, and the trimmed state saved. False if the file can't be read (the sync
// fails, as for any unreadable state: starting again would lose the local changes).
static bool load_trimmed(mail_sync_t *y, fs_file_t *f) {
    uint8_t rec[MAIL_STATE_HEADER];
    size_t got = 0;
    uint32_t count = 0, pending = 0, last = 0;
    fs_err_t err = fs_read(f, rec, MAIL_STATE_HEADER, &got);
    if (err == FS_OK && got != MAIL_STATE_HEADER)
        err = FS_CORRUPT;
    const char *bad = err == FS_OK ? mail_fstate_header(rec, &y->st, &count) : NULL;
    const char *other = bad ? mail_fstate_refused(rec, MAIL_STATE_HEADER) : NULL;
    if (other) {
        fail(y, other, NULL);
        return false;
    }
    if (!bad && err == FS_OK &&
        fs_size(f) != MAIL_STATE_HEADER + (uint64_t)count * MAIL_STATE_RECORD)
        bad = "the size doesn't match the record count";
    mail_rec_t r;
    for (uint32_t i = 0; !bad && err == FS_OK && i < count; i++) {   // check, count the changes
        err = read_rec(f, i, rec);
        if (err == FS_OK && !(bad = mail_fstate_record(rec, &y->st, last, &r))) {
            last = r.uid;
            pending += mail_rec_pending(&r);
        }
    }
    if (err != FS_OK) {
        fail(y, "the folder's state can't be read", err_text(err));
        return false;
    }
    if (bad) {                              // as mail_fstate_parse() leaves a bad file
        y->st.n = 0;
        y->st.uidvalidity = y->st.uidnext = 0;
        y->st.modseq = 0;
        y->st.trash = false;
        y->stats.state_broken = true;
        return true;
    }
    uint32_t cap = y->st.cap;
    uint32_t keep_pending = pending < cap ? pending : cap;
    uint32_t keep_rest = cap - keep_pending;
    uint32_t rest = count - pending;
    uint32_t skip_pending = pending - keep_pending, skip_rest = rest > keep_rest ? rest - keep_rest : 0;
    uint32_t seen_pending = 0, seen_rest = 0;
    for (uint32_t i = 0; i < count; i++) {          // oldest dropped first, of each kind
        if ((err = read_rec(f, i, rec)) != FS_OK)
            break;
        mail_fstate_record(rec, &y->st, 0, &r);
        bool keep = mail_rec_pending(&r) ? seen_pending++ >= skip_pending
                                         : seen_rest++ >= skip_rest;
        if (keep)
            y->st.r[y->st.n++] = r;
    }
    if (err != FS_OK) {
        y->st.n = 0;
        fail(y, "the folder's state can't be read", err_text(err));
        return false;
    }
    y->stats.trimmed = count - y->st.n;
    y->stats.dropped_pending += skip_pending;
    y->since_save++;
    return true;
}

// The folder's state, or none when it has no state file yet (or a broken one: it starts again,
// keeping the files it finds, see step_download). Any other error fails the folder: starting
// again then would save an empty state over one that may hold local changes not yet pushed. So
// does a state of another version of SOS (mail_fstate_refused()). *none: there is no state
// to go by (no file, or a broken one), so cur/ is looked at before anything is made
// (step_look()).
static bool load_state(mail_sync_t *y, bool *none) {
    fs_file_t f;                            // where the FIL was
    y->st.n = 0;
    y->st.uidvalidity = 0;
    fs_err_t err = fs_open(&f, y->o.who, y->o.state_file, FS_O_READ);
    *none = err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR;
    if (*none)
        return true;
    if (err != FS_OK) {
        fail(y, "the folder's state can't be read", err_text(err));
        return false;
    }
    size_t got = 0;
    if (fs_size(&f) > y->file_cap) {        // more records than the account now keeps
        bool ok = load_trimmed(y, &f);
        fs_close(&f);
        *none = ok && y->stats.state_broken;
        return ok;
    }
    err = fs_read(&f, y->file, y->file_cap, &got);
    fs_close(&f);
    if (err != FS_OK) {
        fail(y, "the folder's state can't be read", err_text(err));
        return false;
    }
    if (mail_fstate_parse(y->file, got, &y->st) != NULL) {
        // Another version's state is not a broken one: starting again would write over it, with
        // the changes it holds, and leave its files beside the new ones. Nothing here is touched.
        const char *other = mail_fstate_refused(y->file, got);
        if (other) {
            fail(y, other, NULL);
            return false;
        }
        y->st.n = 0;                        // no usable state: the folder starts again
        y->stats.state_broken = got > 0;    // ...and the report says so (#527)
        *none = true;
    }
    return true;
}

// Write the state through files/stage.h: staged in the tree's staging directory (/var/tmp for
// /var/mail), then moved into place in one rename, so a power cut leaves the old state or the new
// one; the sweep at mount removes what a cut left in staging.
static bool save_state(mail_sync_t *y) {
    y->names_unsaved = 0;                   // saved by this, or not to be tried again
    // The index's waiting records first: the state is written over them. (Not while a download's
    // file is open: none is when the state is saved.)
    if (y->ix_pend && !y->f_open) {
        unsigned n = y->ix_pend;
        if (ix_flush(y, &y->f) != UINT32_MAX)
            y->stats.index_made += n;
    }
    y->ix_pend = 0;
    // UIDNEXT: the server's, or past the highest record (on_fetch refuses UID 2^32-1, so this
    // fits; a state file can still hold it: then UIDNEXT is unknown, 0).
    uint64_t top = y->st.n ? (uint64_t)y->st.r[y->st.n - 1].uid + 1 : 0;
    uint64_t next = y->uidnext > top ? y->uidnext : top;
    y->st.uidnext = next > UINT32_MAX ? 0 : (uint32_t)next;
    y->st.trash = y->o.in_trash;            // for mail delete's question, offline
    size_t n = mail_fstate_write(&y->st, y->file, y->file_cap);
    if (n == 0) {
        fail(y, "the state can't be written", "internal");
        return false;
    }
    uint64_t t0 = y->o.clock_us ? y->o.clock_us() : 0;
    stage_t stage;
    fs_err_t err = stage_open(&stage, y->o.who, y->o.state_file);   // under /var/mail (sync.h)
    if (err == FS_OK) {
        size_t wrote = 0;
        err = fs_write(&stage.f, y->file, n, &wrote);
        if (err == FS_OK && wrote != n)
            err = FS_NOSPC;
        if (err == FS_OK)
            err = stage_commit(&stage);
        else
            stage_abort(&stage);
    }
    if (err != FS_OK) {
        fail(y, "the folder's state can't be saved", err_text(err));
        return false;
    }
    y->since_save = 0;
    if (y->o.clock_us) {
        y->stats.save_us += y->o.clock_us() - t0;
        y->stats.saves++;
    }
    return true;
}

// --- the steps -----------------------------------------------------------------------------------

bool mail_sync_start(mail_sync_t *y, mail_session_t *s, const mail_sync_opts_t *o) {
    unsigned cap = o->cap > MAIL_STATE_MAX ? MAIL_STATE_MAX : o->cap;
    memset(y, 0, sizeof(*y));
    y->s = s;
    y->o = *o;
    y->o.cap = cap;
    y->part_to = PART_NONE;
    if (!y->o.size_cap)
        y->o.size_cap = MAIL_SIZE_CAP;
    if (!y->o.bytes_cap)
        y->o.bytes_cap = MAIL_SYNC_BYTES_CAP;
    y->st.r = (mail_rec_t *)(void *)y->room;
    y->st.cap = cap;
    y->list = (listed_t *)(void *)(y->room + cap * sizeof(mail_rec_t));
    y->file = y->room + cap * sizeof(mail_rec_t) + cap * sizeof(listed_t);
    y->file_cap = MAIL_STATE_HEADER + (size_t)MAIL_STATE_RECORD * cap;
    if (!y->o.backfill_ms)
        y->o.backfill_ms = MAIL_SYNC_BACKFILL_MS;
    // The index: its records wait in `file` between state saves (an account that keeps fewer than
    // 9 messages has room for none: its list reads the few files).
    size_t fit = y->file_cap / MAIL_INDEX_RECORD;
    char ip[MAIL_SYNC_PATH_MAX];
    y->ix_pend_cap = fit < MAIL_SYNC_SAVE_EVERY ? (unsigned)fit : MAIL_SYNC_SAVE_EVERY;
    y->ix_on = y->ix_pend_cap > 0 && o->state_file &&
               mail_index_path(o->state_file, true, ip, sizeof(ip));
    if (cap == 0 || !o->who || !o->folder || !o->folder_len || !o->maildir || !o->state_file ||
        !stage_dir_for(o->who, o->state_file, NULL, 0)) {
        fail(y, "the sync's options aren't valid", NULL);
        return false;
    }
    if (s->st != MAIL_S_READY) {
        fail(y, "the session isn't logged in", NULL);
        return false;
    }
    mail_session_handler(s, &handler, y);
    y->phase = PH_LOAD;
    return true;
}

void mail_sync_stop(mail_sync_t *y) {
    y->stop = true;
}

bool mail_sync_past(uint32_t now_ms, uint32_t deadline_ms) {
    return (int32_t)(now_ms - deadline_ms) >= 0;
}

// The sync's time limit has come (MAIL_SYNC_TIME_LIMIT_MS): noted once, for cut_batch() and
// step_download() to stop on.
static bool late(mail_sync_t *y, uint32_t now_ms) {
    if (!y->late && y->o.deadline && mail_sync_past(now_ms, y->o.deadline_ms))
        y->late = y->stats.late = true;
    return y->late;
}

static void stop_now(mail_sync_t *y, const char *why) {
    y->stats.stopped = true;
    if (!y->stats.stop_why)
        y->stats.stop_why = why;
    y->phase = PH_SAVE;
    y->after_save = PH_DONE;
    y->nbatch = 0;                          // a batch built but not sent goes with the phase
    y->batch_limits = 0;
}

static uint32_t pending_count(const mail_sync_t *y) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < y->st.n; i++)
        if (mail_rec_pending(&y->st.r[i]))
            n++;
    return n;
}

// A command that isn't a download has no answer yet, and MAIL_SYNC_WAIT_GRACE_MS have gone by since
// the time limit, or since the command was sent if that was later: a change pushed in steps (copy,
// then delete) isn't cut between them for being late.
static bool wait_over(const mail_sync_t *y, uint32_t now_ms) {
    if ((y->phase != PH_EXAMINE_WAIT && y->phase != PH_PUSH_WAIT && y->phase != PH_LIST_WAIT) ||
        y->s->st != MAIL_S_BUSY || !y->o.deadline)
        return false;
    uint32_t from = mail_sync_past(y->sent_ms, y->o.deadline_ms) ? y->sent_ms : y->o.deadline_ms;
    return mail_sync_past(now_ms, from + MAIL_SYNC_WAIT_GRACE_MS);
}

// ...so the session is ended, as cut_batch() ends it. A change whose push had no answer stays
// pending, as after a dropped connection. Before the folder's UIDVALIDITY is checked there is
// nothing to save.
static void cut_wait(mail_sync_t *y) {
    y->late = y->stats.late = y->stats.stopped = y->stats.cut = true;
    if (!y->stats.stop_why)
        y->stats.stop_why = MAIL_SYNC_DEADLINE_WHY;
    y->stats.left_pending = pending_count(y);
    if (y->phase == PH_EXAMINE_WAIT || save_state(y))
        y->phase = PH_DONE;
    mail_session_handler(y->s, NULL, NULL);
    mail_session_abort(y->s, "the sync's time limit was reached; the connection is dropped");
}

static bool send(mail_sync_t *y, imap_cmd_t *c, uint32_t now_ms) {
    if (!c) {
        fail(y, "the session isn't ready", NULL);
        return false;
    }
    if (!mail_session_send(y->s, now_ms)) {
        fail(y, "the server connection failed", mail_session_error(y->s));
        return false;
    }
    y->sent_ms = now_ms;
    return true;
}

// A folder with no state to go by: one entry of its cur/ per step, up to the first whose name is
// SOS's. One of the form before #1230 (";2,") is an older SOS's mail whose state is gone:
// refused like its state would be, with nothing made, removed or fetched, or the messages would
// be downloaded again beside files nothing ever removes. One of this form is a first sync cut
// before its first save: it goes on, and adopts them. Other names are someone's own files and
// are passed by. No cur/ is a folder not synced yet. The entry on its own frame (noinline); the
// path in the sync's block (no download is open).
static __attribute__((noinline)) void step_look(mail_sync_t *y) {
    fs_stat_t fi;
    uint32_t uid, uv;
    if (!y->d_open) {
        fs_err_t err = path(y->dl_tmp, y->o.maildir, "/cur", NULL)
                           ? fs_opendir(&y->d, y->o.who, y->dl_tmp)
                           : FS_NAMETOOLONG;
        if (err == FS_OK)
            dir_opened(y);
        else if (err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR || err == FS_NAMETOOLONG)
            y->phase = PH_DIRS;             // (a name too long: step_dirs() says so)
        else                                // closed: not taken for a folder with no old mail
            fail(y, "the folder's files can't be looked at", err_text(err));
        return;
    }
    fs_err_t err = fs_readdir_name(&y->d, &fi);
    if (err != FS_OK) {
        fail(y, "the folder's files can't be looked at", err_text(err));
        return;
    }
    if (fi.name[0] && mail_maildir_old(fi.name)) {
        fail(y, MAIL_OLD_STATE, NULL);
        return;
    }
    if (fi.name[0] && !mail_maildir_parse(fi.name, &uid, &uv))
        return;                             // not SOS's: the next entry
    dir_shut(y);
    y->phase = PH_DIRS;
}

static void step_dirs(mail_sync_t *y) {
    char p[MAIL_SYNC_PATH_MAX];
    static const char *const subs[] = {"/tmp", "/new", "/cur"};
    fs_err_t err = make_dirs(y->o.who, y->o.maildir);
    for (size_t k = 0; err == FS_OK && k < 3; k++)
        err = path(p, y->o.maildir, subs[k], NULL) ? make_dirs(y->o.who, p) : FS_INVAL;
    if (err == FS_OK) {
        // The state file's directory.
        size_t n = strlen(y->o.state_file);
        const char *slash = strrchr(y->o.state_file, '/');
        if (!slash || n >= sizeof(p))
            err = FS_INVAL;
        else {
            memcpy(p, y->o.state_file, (size_t)(slash - y->o.state_file));
            p[slash - y->o.state_file] = '\0';
            err = make_dirs(y->o.who, p);
        }
    }
    if (err != FS_OK) {
        fail(y, "the folder's directories can't be made", err_text(err));
        return;
    }
    err = path(p, y->o.maildir, "/tmp", NULL) ? fs_opendir(&y->d, y->o.who, p) : FS_INVAL;
    if (err != FS_OK) {
        fail(y, "the Maildir's tmp/ can't be read", err_text(err));
        return;
    }
    dir_opened(y);
    y->phase = PH_CLEAN;
}

// One leftover in tmp/ per step: a cut sync's download.
static void step_clean(mail_sync_t *y) {
    fs_stat_t fi;                           // where the FILINFO was
    char p[MAIL_SYNC_PATH_MAX];
    if (fs_readdir(&y->d, &fi) == FS_OK && fi.name[0]) {
        if (fi.kind != FS_KIND_DIR && path(p, y->o.maildir, "/tmp/", fi.name))
            (void)fs_remove(y->o.who, p);
        return;
    }
    dir_shut(y);
    y->phase = PH_EXAMINE;
}

static bool pending_any(const mail_sync_t *y) {
    for (uint32_t i = 0; i < y->st.n; i++)
        if (mail_rec_pending(&y->st.r[i]))
            return true;
    return false;
}

static void step_examine(mail_sync_t *y, uint32_t now_ms) {
    imap_cmd_t *c = mail_session_command(y->s, pending_any(y) ? "SELECT" : "EXAMINE");
    if (c)
        imap_cmd_string(c, y->o.folder, y->o.folder_len);
    if (send(y, c, now_ms))
        y->phase = PH_EXAMINE_WAIT;
}

static void examined(mail_sync_t *y) {
    if (mail_session_result(y->s) != IMAP_OK) {
        fail(y, "the server won't open the folder", mail_session_text(y->s));
        return;
    }
    if (y->uidvalidity == 0) {
        fail(y, "the server gave the folder no UIDVALIDITY", NULL);
        return;
    }
    if (!y->got_exists) {                   // else every kept message would look gone
        fail(y, "the server didn't say how many messages the folder has (EXISTS)", NULL);
        return;
    }
    y->examined = y->stats.exists;
    if (y->st.uidvalidity && y->st.uidvalidity != y->uidvalidity && y->st.n) {
        // The old UIDs mean nothing any more: the records go now (saved before any download);
        // their files go in the reconcile pass, as names no record has.
        y->stats.reset = true;
        y->stats.dropped_pending += pending_count(y);
        y->st.n = 0;
        y->since_save++;
    }
    // Any other UIDVALIDITY than the state's, a lost or empty state's (0) included: the index's
    // records may be of the old UIDs (#1098 review). Only a first sync of a folder pays the two
    // unlinks for nothing.
    if (y->st.uidvalidity != y->uidvalidity) {
        ix_unlink(y, false);
        ix_unlink(y, true);
    }
    y->st.uidvalidity = y->uidvalidity;
    y->job = y->step = 0;
    y->pi = 0;
    y->phase = pending_any(y) ? PH_PUSH : PH_LIST;
}

// --- the push (2d, email-sync.md §6a) ------------------------------------------------------------

enum { OP_STORE_FLAG, OP_STORE_DELETED, OP_MOVE, OP_COPY, OP_EXPUNGE };
#define JOB_FLAGS  10                       // 5 flags x set/cleared
#define JOB_DELETE 10
#define SET_MAX    1000                     // characters of a UID set in one command

static const char *const flag_names[5] = {"\\Seen", "\\Answered", "\\Flagged", "\\Deleted",
                                          "\\Draft"};

static bool name_ok(const char *n) {
    return n && n[0] && !strpbrk(n, "\r\n");
}

static bool job_matches(const mail_sync_t *y, unsigned job, const mail_rec_t *r) {
    if (job < JOB_FLAGS) {
        unsigned bit = job / 2, val = job % 2;
        return (r->state & MAIL_REC_STORED) && (r->pending & (1u << bit)) &&
               ((r->pending >> (8 + bit)) & 1u) == val;
    }
    if (job == JOB_DELETE)                  // in Trash, only what the owner confirmed (D-2d-1)
        return (r->state & MAIL_REC_DELETE) &&
               (!y->o.in_trash || (r->state & MAIL_REC_PERMANENT));
    return (r->state & MAIL_REC_MOVE) && r->move_to == job - JOB_DELETE - 1;
}

// The destination of a delete or move job, or NULL if it can't go anywhere now.
static const char *job_target(const mail_sync_t *y, unsigned job) {
    if (job == JOB_DELETE)
        return y->o.in_trash ? "" : (name_ok(y->o.trash) ? y->o.trash : NULL);
    unsigned t = job - JOB_DELETE - 1;
    if (t >= y->o.ntargets || !name_ok(y->o.targets[t]))
        return NULL;
    // A move into the folder itself is nothing to do.
    if (strlen(y->o.targets[t]) == y->o.folder_len &&
        !memcmp(y->o.targets[t], y->o.folder, y->o.folder_len))
        return NULL;
    return y->o.targets[t];
}

// The commands for a chunk of this job.
static void job_steps(mail_sync_t *y, unsigned job) {
    unsigned caps = mail_session_caps(y->s);
    bool move = (caps & MAIL_CAP_MOVE) != 0, uidplus = (caps & MAIL_CAP_UIDPLUS) != 0;
    y->nsteps = 0;
    if (job < JOB_FLAGS) {
        y->steps[y->nsteps++] = OP_STORE_FLAG;
    } else if (job == JOB_DELETE && y->o.in_trash) {
        y->steps[y->nsteps++] = OP_STORE_DELETED;           // D-2d-1: permanent, UIDPLUS only
        if (uidplus)
            y->steps[y->nsteps++] = OP_EXPUNGE;
    } else if (move) {
        y->steps[y->nsteps++] = OP_MOVE;
    } else {
        y->steps[y->nsteps++] = OP_COPY;
        y->steps[y->nsteps++] = OP_STORE_DELETED;
        if (uidplus)
            y->steps[y->nsteps++] = OP_EXPUNGE;             // never a plain EXPUNGE
    }
}

// What a UID set may take in this job's command: SET_MAX, less when the target's name (quoted with
// escapes, at most twice its length, or a literal) and the rest of the command must fit too.
static size_t set_budget(const mail_sync_t *y) {
    const char *t = y->job >= JOB_DELETE ? job_target(y, y->job) : NULL;
    size_t name = t ? 2 * strlen(t) + 16 : 0;
    size_t room = MAIL_SESSION_OUT_MAX - 48 - name;        // "aNNNN UID MOVE " ... "\r\n"
    return room < SET_MAX ? room : SET_MAX;
}

// The next chunk's UID set from record pi on: false if the job has no more records.
static bool next_chunk(mail_sync_t *y) {
    size_t len = 0, budget = set_budget(y);
    uint32_t i = y->pi;
    while (i < y->st.n && !job_matches(y, y->job, &y->st.r[i]))
        i++;
    if (i == y->st.n)
        return false;
    y->pi = i;
    for (; i < y->st.n; i++) {
        if (!job_matches(y, y->job, &y->st.r[i]))
            continue;
        char one[12];
        int k = snprintf(one, sizeof(one), "%s%u", len ? "," : "", (unsigned)y->st.r[i].uid);
        if (len + (size_t)k > budget)
            break;
        memcpy(y->set + len, one, (size_t)k + 1);
        len += (size_t)k;
    }
    y->pe = i;
    return true;
}

static void send_op(mail_sync_t *y, uint32_t now_ms) {
    const char *target = job_target(y, y->job);
    imap_cmd_t *c = mail_session_command(y->s, "UID");
    if (c) {
        switch (y->steps[y->step]) {
        case OP_STORE_FLAG: {
            unsigned bit = y->job / 2;
            if (bit >= sizeof(flag_names) / sizeof(flag_names[0])) {
                fail(y, "internal: not a flag job", NULL);
                return;
            }
            char flags[24];
            snprintf(flags, sizeof(flags), "(%s)", flag_names[bit]);
            imap_cmd_raw(c, "STORE");
            imap_cmd_raw(c, y->set);
            imap_cmd_raw(c, y->job % 2 ? "+FLAGS" : "-FLAGS");
            imap_cmd_raw(c, flags);
            break;
        }
        case OP_STORE_DELETED:
            imap_cmd_raw(c, "STORE");
            imap_cmd_raw(c, y->set);
            imap_cmd_raw(c, "+FLAGS");
            imap_cmd_raw(c, "(\\Deleted)");
            break;
        case OP_MOVE:
        case OP_COPY:
            imap_cmd_raw(c, y->steps[y->step] == OP_MOVE ? "MOVE" : "COPY");
            imap_cmd_raw(c, y->set);
            imap_cmd_string(c, target, strlen(target));
            break;
        case OP_EXPUNGE:
            imap_cmd_raw(c, "EXPUNGE");
            imap_cmd_raw(c, y->set);
            break;
        }
    }
    if (send(y, c, now_ms))
        y->phase = PH_PUSH_WAIT;
}

// A chunk's last command was OK: its records take the change.
static void apply_chunk(mail_sync_t *y) {
    for (uint32_t i = y->pe; i-- > y->pi;) {
        mail_rec_t *r = &y->st.r[i];
        if (!job_matches(y, y->job, r))
            continue;
        if (y->job < JOB_FLAGS) {
            unsigned bit = y->job / 2;
            r->pending &= (uint16_t)~((1u << bit) | (1u << (8 + bit)));
            if (y->job % 2)
                r->flags |= (uint16_t)(1u << bit);
            else
                r->flags &= (uint16_t)~(1u << bit);
            y->stats.pushed_flags++;
        } else {
            if (y->job == JOB_DELETE && y->o.in_trash &&
                !(mail_session_caps(y->s) & MAIL_CAP_UIDPLUS))
                y->stats.flagged_only++;    // flagged \\Deleted, not expunged (no UIDPLUS)
            else if (y->job == JOB_DELETE && y->o.in_trash)
                y->stats.permanent++;
            else if (y->job == JOB_DELETE)
                y->stats.pushed_deletes++;
            else
                y->stats.pushed_moves++;
            mail_fstate_remove(&y->st, r->uid);
            y->pe--;
        }
        y->since_save++;
    }
    if (y->job >= JOB_FLAGS)
        y->pe = y->pi;                      // the removed records' places are taken: go on there
}

// Is a delete's or move's destination the folder being synced?
static bool self_target(const mail_sync_t *y, const mail_rec_t *r) {
    const char *t = (r->state & MAIL_REC_DELETE) ? y->o.trash
                    : r->move_to < y->o.ntargets ? y->o.targets[r->move_to] : NULL;
    return t && strlen(t) == y->o.folder_len && !memcmp(t, y->o.folder, y->o.folder_len);
}

static void step_push(mail_sync_t *y, uint32_t now_ms) {
    if (!y->trash_checked) {
        y->trash_checked = true;
        for (uint32_t i = y->st.n; i-- > 0;) {
            mail_rec_t *r = &y->st.r[i];
            // A delete in Trash the owner didn't confirm as permanent (asked nothing: the folder
            // wasn't known as Trash then) is dropped: the message comes back with this listing,
            // to be deleted again with the question.
            bool unconfirmed = y->o.in_trash && (r->state & MAIL_REC_DELETE) &&
                               !(r->state & MAIL_REC_PERMANENT);
            // A delete or move whose destination is this very folder (a Trash known only by name,
            // or a target that is the folder itself) can't be done: dropped, the message back.
            // (In the marked Trash a delete is the permanent kind, not a self-target; a move
            // into it is.)
            bool self = (r->state & (MAIL_REC_DELETE | MAIL_REC_MOVE)) && self_target(y, r) &&
                        !(y->o.in_trash && (r->state & MAIL_REC_DELETE));
            if (!unconfirmed && !self)
                continue;
            if (unconfirmed)
                y->stats.unconfirmed++;
            else
                y->stats.self_dropped++;
            mail_fstate_remove(&y->st, r->uid);
            y->since_save++;
        }
    }
    if (y->step_again) {
        y->step_again = false;
        send_op(y, now_ms);
        return;
    }
    unsigned jobs = JOB_DELETE + 1 + y->o.ntargets;
    while (y->job < jobs) {
        if (y->job >= JOB_DELETE && !job_target(y, y->job)) {
            for (uint32_t i = 0; i < y->st.n; i++)          // can't go anywhere this time
                if (job_matches(y, y->job, &y->st.r[i]))
                    y->stats.left_pending++;
            y->job++;
            y->pi = 0;
            continue;
        }
        if (!next_chunk(y)) {
            y->job++;
            y->pi = 0;
            continue;
        }
        if (late(y, now_ms)) {              // more to push, no time left for it
            y->stats.left_pending = pending_count(y);
            stop_now(y, MAIL_SYNC_DEADLINE_WHY);
            return;
        }
        job_steps(y, y->job);
        y->step = 0;
        send_op(y, now_ms);
        return;
    }
    // Moves to a target past the file's names (or a file that broke a rule): not sent.
    for (uint32_t i = 0; i < y->st.n; i++)
        if ((y->st.r[i].state & MAIL_REC_MOVE) && y->st.r[i].move_to >= y->o.ntargets)
            y->stats.left_pending++;
    // Pushed what could be: saved before the listing, so a cut doesn't send it twice.
    if (y->since_save) {
        y->phase = PH_SAVE;
        y->after_save = PH_LIST;
    } else {
        y->phase = PH_LIST;
    }
}

static void pushed(mail_sync_t *y) {
    if (mail_session_result(y->s) != IMAP_OK) {
        for (uint32_t i = y->pi; i < y->pe; i++)            // refused: left for the next sync
            if (job_matches(y, y->job, &y->st.r[i]))
                y->stats.left_pending++;
        y->pi = y->pe;
        y->phase = PH_PUSH;
        return;
    }
    if (++y->step < y->nsteps) {
        y->phase = PH_PUSH;
        y->step_again = true;
        return;
    }
    apply_chunk(y);
    y->pi = y->pe;
    // Saved after each chunk the server took: a drop later doesn't send it again.
    if (y->since_save) {
        y->phase = PH_SAVE;
        y->after_save = PH_PUSH;
        return;
    }
    y->phase = PH_PUSH;
}

static void step_list(mail_sync_t *y, uint32_t now_ms) {
    y->from = mail_keep_from(y->stats.exists, y->o.cap);
    y->list_n = y->from ? y->stats.exists - y->from + 1 : 0;
    if (y->list_n > y->o.cap)
        y->list_n = y->o.cap;
    memset(y->list, 0, y->o.cap * sizeof(listed_t));
    if (y->list_n == 0) {
        y->phase = PH_PRUNE;
        y->i = y->st.n;
        return;
    }
    char range[24];
    snprintf(range, sizeof(range), "%u:*", (unsigned)y->from);
    imap_cmd_t *c = mail_session_command(y->s, "FETCH");
    if (c) {
        imap_cmd_raw(c, range);
        imap_cmd_raw(c, "(UID FLAGS RFC822.SIZE)");
    }
    if (send(y, c, now_ms))
        y->phase = PH_LIST_WAIT;
}

// The listed messages, by UID (sequence order is UID order; unreported ones dropped).
static void listed(mail_sync_t *y) {
    if (mail_session_result(y->s) != IMAP_OK) {
        fail(y, "the server won't list the folder's messages", mail_session_text(y->s));
        return;
    }
    uint32_t k = 0, reported = 0, last = 0;
    // A message flagged \\Deleted is as good as gone (it waits for an expunge): not kept.
    for (uint32_t i = 0; i < y->list_n; i++) {
        if (!y->list[i].uid || y->list[i].uid <= last)
            continue;                       // not reported, or out of UID order
        last = y->list[i].uid;
        reported++;
        if (!(y->list[i].flags & IMAP_FLAG_DELETED))
            y->list[k++] = y->list[i];
    }
    // An OK listing with fewer usable rows than the folder has (rows without a UID, out of
    // order, missing) can't say what's gone: as with an expunge during it, nothing is removed
    // (#528, F049).
    if (reported < y->list_n) {
        y->stats.short_listing = !y->stats.unreliable;  // an expunge during it says it better
        y->stats.unreliable = true;
    }
    y->list_n = k;
    y->stats.listed = k;
    // A listing that can't be trusted goes through step_prune too: the flags of the messages
    // it did name are as the server has them now (F028), and nothing is removed.
    y->i = y->st.n;
    y->phase = PH_PRUNE;
}

static listed_t *find_listed(mail_sync_t *y, uint32_t uid) {
    uint32_t lo = 0, hi = y->list_n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (y->list[mid].uid < uid)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < y->list_n && y->list[lo].uid == uid ? &y->list[lo] : NULL;
}

// The records: kept (flags updated) or removed. A removed record's file is deleted later, by the
// reconcile pass, after the state without it has been saved: a cut anywhere leaves at most a
// file no record names (the next complete sync deletes it), never a record without its file.
// A kept record whose flags changed has its file renamed to them (maildir.h), one rename a step
// (docs/design/ext4.md §4.6 rule 5): the step ends there and the next goes on. Ctrl-C and the
// sync's time limit stop it before a rename, like the downloads: the records done so far are
// saved, each naming its file, and the rest keep their flags and names for the next sync.
static void step_prune(mail_sync_t *y, uint32_t now_ms) {
    while (y->i > 0) {
        mail_rec_t *r = &y->st.r[y->i - 1];
        listed_t *l = find_listed(y, r->uid);
        if (l) {
            unsigned was = mail_rec_name_flags(r);
            uint16_t had = r->flags;
            r->flags = l->flags;
            if ((r->state & MAIL_REC_STORED) && mail_rec_name_flags(r) != was) {
                if (y->stop || late(y, now_ms)) {
                    r->flags = had;         // not renamed: its record stays as its file is
                    stop_now(y, y->stop ? "stopped" : MAIL_SYNC_DEADLINE_WHY);
                    return;
                }
                y->i--;
                rename_file(y, r, was);
                return;
            }
            y->i--;
            continue;
        }
        y->i--;
        if (y->stats.unreliable)
            continue;                       // this listing can't say what's gone
        if (mail_rec_pending(r))
            y->stats.dropped_pending++;     // the server wins: gone there, change dropped
        mail_fstate_remove(&y->st, r->uid);
        y->stats.removed++;
        y->since_save++;
    }
    y->i = y->list_n;
    if (y->since_save) {                    // removed records (or a reset): saved first
        y->phase = PH_SAVE;
        y->after_save = PH_DOWNLOAD;
        return;
    }
    y->since_save = y->names_unsaved;       // the renamed count towards the periodic save
    y->phase = PH_DOWNLOAD;
}

// The reconcile walk met record r's file.
static void seen_rec(mail_sync_t *y, const mail_rec_t *r) {
    uint32_t i = (uint32_t)(r - y->st.r);
    if (i < MAIL_STATE_MAX)
        y->rec_seen[i / 8] = (uint8_t)(y->rec_seen[i / 8] | (1u << (i % 8)));
}

// After a complete download pass: one entry of cur/ per step. A file whose name is ours (it
// parses) is
//   - deleted when no record has its UID, or its UIDVALIDITY is an old one;
//   - kept when it is exactly its record's file;
//   - with another name (other flags): deleted when the record's own file is there too (a
//     message downloaded again after a lost state), else kept and renamed to its record's name:
//     it is the message's only copy. The record is the truth, so the name follows it, whoever
//     left it behind: a flag change cut between its save and its rename, a rename that failed,
//     a Maildir client or someone over SFTP (their rename is no flag change here).
// Other names are left alone (someone's own files). Ctrl-C ends the pass at once.

// What the pass does with the entry of cur/ it has just read.
typedef enum {
    RC_NONE,                                // nothing: not ours to judge, or its record's file
    RC_RENAME,                              // to its record's name
    RC_REMOVE,
    RC_END,                                 // no more entries
} reconcile_t;

// One entry read and judged, on its own frame (noinline): the entry is large, and the rename or
// removal it asks for is made by step_reconcile() from a small frame, no deeper than the
// listing's rename. The paths are left in the sync's block: the file in `set`, its record's name
// in `dl_tmp` (no download is open and the push is over, as in rename_file()). *rec is the
// record of a file to rename.
static __attribute__((noinline)) reconcile_t reconcile_entry(mail_sync_t *y, mail_rec_t **rec) {
    fs_stat_t fi;                           // where the FILINFO was
    if (fs_readdir(&y->d, &fi) != FS_OK || !fi.name[0])
        return RC_END;
    uint32_t uid, uv;
    if (fi.kind == FS_KIND_DIR || !mail_maildir_parse(fi.name, &uid, &uv))
        return RC_NONE;
    mail_rec_t *r = mail_fstate_find(&y->st, uid);
    char own[MAIL_FILE_NAME_MAX + 1];
    // A record deleted or moved here (not STORED) has no file to keep (2d: its file goes
    // after the state is saved; a cut between leaves this one).
    bool ours = r && (r->state & MAIL_REC_STORED) && uv == y->st.uidvalidity &&
                mail_maildir_name(uid, uv, mail_rec_name_flags(r), own, sizeof(own));
    if (ours && !strcmp(own, fi.name)) {
        seen_rec(y, r);
        return RC_NONE;                     // its record's file
    }
    if (!path(y->set, y->o.maildir, "/cur/", fi.name))
        return RC_NONE;
    if (!ours)
        return RC_REMOVE;
    *rec = r;
    if (path(y->dl_tmp, y->o.maildir, "/cur/", own))
        return RC_RENAME;
    seen_rec(y, r);                         // no room for its record's name: kept as it is
    return RC_NONE;
}

static void step_reconcile(mail_sync_t *y) {
    if (y->stop) {
        dir_shut(y);
        stop_now(y, "stopped");
        return;
    }
    if (!y->d_open) {
        if (!path(y->set, y->o.maildir, "/cur", NULL) ||
            fs_opendir(&y->d, y->o.who, y->set) != FS_OK) {
            y->phase = PH_SAVE;             // nothing to reconcile with: done
            y->after_save = PH_DONE;
            return;
        }
        dir_opened(y);
        memset(y->rec_seen, 0, sizeof(y->rec_seen));
        return;
    }
    mail_rec_t *named = NULL;
    reconcile_t todo = reconcile_entry(y, &named);
    if (todo == RC_RENAME) {
        // One call: the rename itself says whether the record's own file is there (FS_EXIST).
        // Any other failure leaves the file where it is, still its message's (the walk met it).
        fs_err_t err = fs_rename(y->o.who, y->set, y->dl_tmp, 0);
        if (err == FS_EXIST) {
            todo = RC_REMOVE;
        } else {
            seen_rec(y, named);
            if (err == FS_OK)
                y->stats.renamed++;
        }
    }
    if (todo == RC_REMOVE && fs_remove(y->o.who, y->set) == FS_OK)
        y->stats.cleaned++;
    if (todo != RC_END)
        return;
    dir_shut(y);
    y->phase = PH_SAVE;
    y->after_save = PH_DONE;
    // The records the walk met no file for: their files have gone (an rm over SSH, a repair).
    // Marked not stored, pending changes kept, and downloaded again in a second pass of this
    // sync (once: what that pass can't bring waits for the next sync) (#531).
    uint32_t gone = 0;
    for (uint32_t i = 0; i < y->st.n; i++) {
        mail_rec_t *r = &y->st.r[i];
        if (!(r->state & MAIL_REC_STORED) || (y->rec_seen[i / 8] & (1u << (i % 8))))
            continue;
        // A liar's kept header goes back to "header due"; any other header-only or whole file
        // to a plain record, fetched as its size says.
        r->state = (uint8_t)(r->state & MAIL_REC_OVERSIZED ? MAIL_REC_OVERSIZED
                                                           : r->state & ~(MAIL_REC_STORED |
                                                                          MAIL_REC_HEADER_ONLY));
        gone++;
    }
    if (gone) {
        y->stats.refetched += gone;
        y->since_save += gone;
        if (!y->redownload) {
            y->redownload = true;
            y->after_save = PH_DOWNLOAD;
            y->i = y->list_n;
        }
    }
}

// The batch built so far goes out as one UID FETCH, tmp/batch.part open for its first answer.
static void send_batch(mail_sync_t *y, uint32_t now_ms) {
    if (!path(y->dl_tmp, y->o.maildir, "/tmp/batch.part", NULL)) {
        fail(y, "a message's file name doesn't fit", NULL);
        return;
    }
    fs_err_t err = fs_open(&y->f, y->o.who, y->dl_tmp,
                           FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC | FS_O_PRIVATE);
    if (err != FS_OK) {
        stop_now(y, err_text(err));
        return;
    }
    file_opened(y);
    y->write_failed = y->too_much = false;
    y->part_got = y->part_done = false;
    y->part_seq = y->part_bytes = 0;
    y->part_over = false;
    y->part_seen = 0;
    y->part_over_k = -1;
    y->part_to = PART_NONE;
    mail_hdr_scan_init(&y->scan);
    y->batch_max = 0;
    char set[MAIL_SYNC_BATCH * 11 + 1];
    size_t k = 0;
    for (unsigned b = 0; b < y->nbatch; b++) {
        if (y->batch[b].limit > y->batch_max)
            y->batch_max = y->batch[b].limit;
        k += (size_t)snprintf(set + k, sizeof(set) - k, "%s%u", b ? "," : "",
                              (unsigned)y->batch[b].uid);
    }
    y->dl_t0 = y->o.clock_us ? y->o.clock_us() : 0;
    imap_cmd_t *c = mail_session_command(y->s, "UID");
    if (c) {
        imap_cmd_raw(c, "FETCH");
        imap_cmd_raw(c, set);
        imap_cmd_raw(c, y->dl_header ? "(UID BODY.PEEK[HEADER])" : "(UID BODY.PEEK[])");
    }
    if (send(y, c, now_ms))
        y->phase = PH_DL_WAIT;
}

// A record over its announced size whose header hasn't been fetched yet (#484): the download
// asks for that header, as for a message over the size cap.
// A record whose file is to be downloaded (again): none of the state bits that say where its
// message is (#531: one whose file had gone from cur/ was cleared back to this).
static bool file_due(const mail_rec_t *r) {
    return !(r->state & (MAIL_REC_STORED | MAIL_REC_HEADER_ONLY | MAIL_REC_DELETE | MAIL_REC_MOVE |
                         MAIL_REC_OVERSIZED));
}

static bool header_due(const mail_rec_t *r) {
    return (r->state & MAIL_REC_OVERSIZED) && !(r->state & (MAIL_REC_STORED | MAIL_REC_HEADER_ONLY));
}

// A message now in cur/: its record added, or, for one remembered as oversized, updated.
static bool keep_record(mail_sync_t *y, const mail_rec_t *r) {
    mail_rec_t *have = mail_fstate_find(&y->st, r->uid);
    if (!have)
        return mail_fstate_add(&y->st, r);
    have->state = (uint8_t)(have->state | r->state);
    have->size = r->size;
    have->flags = r->flags;                 // a change not yet sent stays (named_by())
    return true;
}

// One message per step: already here (skipped), adopted from cur/ (one stat), or added to the
// batch. The batch goes out when it is full, the next message is of the other kind, or none is
// left; it is never longer than what keeps the state saved every MAIL_SYNC_SAVE_EVERY messages.
static void step_download(mail_sync_t *y, uint32_t now_ms) {
    if (y->stop) {
        stop_now(y, "stopped");
        return;
    }
    if (y->stats.bytes >= y->o.bytes_cap) {
        stop_now(y, "the per-sync limit of downloads was reached; the next sync goes on");
        return;
    }
    for (; y->i > 0; y->i--) {              // already here (an oversized one's header is not)
        const mail_rec_t *have = mail_fstate_find(&y->st, y->list[y->i - 1].uid);
        if (!have || header_due(have) || file_due(have))
            break;
    }
    if ((y->i > 0 || y->nbatch) && late(y, now_ms)) {  // more to download, no time left for it
        stop_now(y, MAIL_SYNC_DEADLINE_WHY);
        return;
    }
    if (y->nbatch && (y->i == 0 || y->nbatch >= MAIL_SYNC_BATCH ||
                      y->since_save + y->nbatch >= MAIL_SYNC_SAVE_EVERY)) {
        send_batch(y, now_ms);
        return;
    }
    if (y->i == 0) {
        // All downloaded: cur/ to its records, unless this listing can't be trusted to say
        // what's gone (then nothing is deleted this time).
        y->phase = y->stats.unreliable ? PH_SAVE : PH_RECONCILE;
        y->after_save = PH_DONE;
        return;
    }
    if (!y->nbatch && y->since_save >= MAIL_SYNC_SAVE_EVERY) {
        y->phase = PH_SAVE;                 // and back here
        y->after_save = PH_DOWNLOAD;
        return;
    }
    listed_t *l = &y->list[y->i - 1];
    const mail_rec_t *seen = mail_fstate_find(&y->st, l->uid);
    bool header = l->size > y->o.size_cap || (seen && header_due(seen));
    if (y->nbatch && header != y->dl_header) {
        send_batch(y, now_ms);              // the other kind starts the next batch
        return;
    }
    if (!seen && y->st.n + y->nbatch >= y->st.cap) {
        if (y->nbatch)
            send_batch(y, now_ms);
        else
            stop_now(y, "the folder's records are full");
        return;
    }
    // The most it may be: header only, the size cap; else its announced size and some slack (a
    // server may count line ends differently), never past the cap plus that slack.
    uint32_t slack = MAIL_SYNC_SLACK;
    uint32_t full = l->size + (l->size / 16 > slack ? l->size / 16 : slack);
    uint32_t limit = header ? y->o.size_cap
                            : (full < y->o.size_cap + slack ? full : y->o.size_cap + slack);
    // Answers come in the server's order, not newest first: a batch that could pass the per-sync
    // cap (P7) would keep its oldest. So it ends where its limits would pass what's left (one
    // message always goes, as before); the cap then stops a batch only for a server that lies.
    uint64_t left = y->o.bytes_cap - y->stats.bytes;
    if (y->nbatch && y->batch_limits + limit > left) {
        send_batch(y, now_ms);
        return;
    }
    char cur[MAIL_SYNC_PATH_MAX];
    if (!msg_path(y, cur, "/cur/", l->uid, named_by(y, l->uid, l->flags))) {
        fail(y, "a message's file name doesn't fit", NULL);
        return;
    }
    y->i--;
    // Already in cur/ under exactly this name (the state was lost after its download): taken as
    // it is, not downloaded again.
    if (there(y->o.who, cur)) {
        mail_rec_t r = {
            .uid = l->uid, .size = l->size, .flags = l->flags,
            .state = (uint8_t)(MAIL_REC_STORED | (header ? MAIL_REC_HEADER_ONLY : 0)),
        };
        if (!keep_record(y, &r)) {
            fail(y, "a message's record can't be added", NULL);
            return;
        }
        y->stats.adopted++;
        y->since_save++;
        return;
    }
    y->dl_header = header;
    y->batch[y->nbatch].uid = l->uid;
    y->batch[y->nbatch].size = l->size;
    y->batch[y->nbatch].flags = l->flags;
    y->batch[y->nbatch].taken = false;
    y->batch[y->nbatch].limit = limit;
    y->batch_limits += limit;
    y->nbatch++;
}

// Message k of the batch came larger than it was announced (#484): remembered by its UID so the
// next sync fetches only its header. A header that is itself over its limit (the size cap) is
// given up: HEADER_ONLY without STORED, never asked for again. False if the record can't be
// kept (the sync has failed).
static bool oversized(mail_sync_t *y, int k) {
    mail_rec_t *have = mail_fstate_find(&y->st, y->batch[k].uid);
    if (have) {
        have->state = (uint8_t)(have->state | MAIL_REC_OVERSIZED |
                                (y->dl_header ? MAIL_REC_HEADER_ONLY : 0));
    } else {
        mail_rec_t r = {
            .uid = y->batch[k].uid, .size = y->batch[k].size, .flags = y->batch[k].flags,
            .state = (uint8_t)(MAIL_REC_OVERSIZED | (y->dl_header ? MAIL_REC_HEADER_ONLY : 0)),
        };
        if (!mail_fstate_add(&y->st, &r)) {
            fail(y, "a message's record can't be added", NULL);
            return false;
        }
    }
    y->stats.oversized++;
    y->stats.oversized_uid = y->batch[k].uid;
    y->stats.oversized_size = y->batch[k].size;
    y->stats.oversized_seen = y->part_seen;
    y->stats.oversized_header = y->dl_header;
    y->since_save++;
    return true;
}

// The step after fetch() decided: tmp/batch.part closed, then renamed into cur/ as its message's
// file with its record added, or unlinked; opened again for the next answer; the session let go.
static void finish_part(mail_sync_t *y) {
    int to = y->part_to;
    bool had = y->f_open;
    bool keep = to >= 0 && had && !y->too_much && !y->write_failed;
    if (had) {
        if (keep)
            write_out(y);                   // its last bytes
        y->wlen = 0;
        fs_err_t err = file_shut(y);
        if (err != FS_OK && !y->write_failed) {
            y->write_failed = true;
            y->write_err = err;
        }
        keep = keep && !y->write_failed;
    }
    if (keep) {
        char cur[MAIL_SYNC_PATH_MAX];
        fs_err_t err = msg_path(y, cur, "/cur/", y->batch[to].uid,
                                named_by(y, y->batch[to].uid, y->batch[to].flags))
                           ? fs_rename(y->o.who, y->dl_tmp, cur, 0)
                           : FS_INVAL;
        if (err == FS_EXIST) {              // there already (a state lost after its download)
            (void)fs_remove(y->o.who, y->dl_tmp);
            err = FS_OK;
        }
        if (err != FS_OK) {
            (void)fs_remove(y->o.who, y->dl_tmp);
            fail(y, "a message can't be moved into cur/", err_text(err));
            mail_session_release(y->s);
            return;
        }
        mail_rec_t r = {
            .uid = y->batch[to].uid, .size = y->batch[to].size, .flags = y->batch[to].flags,
            .state = (uint8_t)(MAIL_REC_STORED | (y->dl_header ? MAIL_REC_HEADER_ONLY : 0)),
        };
        if (!keep_record(y, &r)) {
            fail(y, "a message's record can't be added", NULL);
            mail_session_release(y->s);
            return;
        }
        y->stats.downloaded++;
        const mail_rec_t *kept = mail_fstate_find(&y->st, y->batch[to].uid);
        if (y->dl_header && kept && (kept->state & MAIL_REC_OVERSIZED))
            y->stats.oversized_kept++;      // a liar's header (#484), not one over the size cap
        else if (y->dl_header)
            y->stats.header_only++;
        y->since_save++;
        // Its summary for the index (y->f is closed here; it opens again below).
        if (y->ix_on && ix_add(y, y->batch[to].uid)) {
            unsigned n = y->ix_pend;
            if (ix_flush(y, &y->f) != UINT32_MAX)
                y->stats.index_made += n;
        }
    } else if (had) {
        (void)fs_remove(y->o.who, y->dl_tmp);
    }
    if (y->part_over_k >= 0 && !oversized(y, y->part_over_k)) {
        mail_session_release(y->s);
        return;
    }
    y->part_got = y->part_done = false;
    y->part_seq = y->part_bytes = 0;
    y->part_over = false;
    y->part_seen = 0;
    y->part_over_k = -1;
    y->part_to = PART_NONE;
    mail_hdr_scan_init(&y->scan);
    // Ready for the next answer, unless nothing more of this batch can be kept.
    bool more = false;
    for (unsigned k = 0; k < y->nbatch; k++)
        more = more || !y->batch[k].taken;
    if (more && !y->too_much && !y->write_failed) {
        fs_err_t err = fs_open(&y->f, y->o.who, y->dl_tmp,
                               FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC | FS_O_PRIVATE);
        if (err == FS_OK) {
            file_opened(y);
        } else {
            y->write_failed = true;
            y->write_err = err;
        }
    }
    mail_session_release(y->s);
}

// Nothing more of the batch can be kept (Ctrl-C, the per-sync cap or time limit, a card error):
// rather than read the rest of its answers (up to 7 whole bodies) only to drop them, the
// session is ended at once, as a dropped connection would end it, and what was finished is
// saved. The message under way is dropped with tmp/batch.part (a step can't wait for it: a
// server trickling it out is what the time limit is for); the finished ones keep their files
// and records.
static void cut_batch(mail_sync_t *y) {
    if (y->f_open) {
        y->wlen = 0;
        file_shut(y);
        (void)fs_remove(y->o.who, y->dl_tmp);
    }
    if (y->o.clock_us)
        y->stats.dl_us += y->o.clock_us() - y->dl_t0;
    const char *why = y->write_failed
                          ? err_text(y->write_err)
                      : y->too_much
                          ? "the per-sync limit of downloads was reached; the next sync goes on"
                      : y->late && !y->stop
                          ? MAIL_SYNC_DEADLINE_WHY
                          : "stopped";
    y->nbatch = 0;
    y->batch_limits = 0;
    y->stats.stopped = y->stats.cut = true;
    if (!y->stats.stop_why)
        y->stats.stop_why = why;
    // Saved here, not in PH_SAVE: the UID FETCH is still out, so the session stays busy and the
    // step would never get there. Only then is the session ended: the caller (mail_cmd.c) stops
    // calling the sync once its session is over, so the save and the DONE come first (#450).
    if (save_state(y))
        y->phase = PH_DONE;
    mail_session_handler(y->s, NULL, NULL);
    mail_session_abort(y->s, "the download was cut short; the connection is dropped");
}

// The batch's UID FETCH has completed (a limit or card error set in the same read as its
// completion lands here rather than in cut_batch(): the answer is over, nothing to drop). A
// message it didn't bring (expunged meanwhile, or left out)
// gets no record: the next sync asks again.
static void downloaded(mail_sync_t *y) {
    if (y->f_open) {
        y->wlen = 0;
        file_shut(y);
        (void)fs_remove(y->o.who, y->dl_tmp);
    }
    if (y->o.clock_us)
        y->stats.dl_us += y->o.clock_us() - y->dl_t0;
    y->nbatch = 0;
    y->batch_limits = 0;
    if (y->write_failed) {
        stop_now(y, err_text(y->write_err));
        return;
    }
    if (y->too_much) {
        stop_now(y, "the per-sync limit of downloads was reached; the next sync goes on");
        return;
    }
    y->phase = PH_DOWNLOAD;
}

// --- the summary index's pass (#961) --------------------------------------------------------------

#define IX_STEP 32                          // record reads and writes in one step, at most

static mail_index_map_t *ix_map(mail_sync_t *y) {
    return (mail_index_map_t *)(void *)y->list;     // the listing is over
}

static bool ix_marked(const mail_sync_t *y, uint32_t i) {
    return y->rec_seen[i / 8] & (1u << (i % 8));
}

static void ix_mark(mail_sync_t *y, uint32_t i) {
    y->rec_seen[i / 8] = (uint8_t)(y->rec_seen[i / 8] | (1u << (i % 8)));
}

// The index of the record of uid that the index keeps, or UINT32_MAX: a STORED message's, and one
// whose delete or move still waits, as the mail reader shows its row until it is sent (its file is
// gone, so the backfill couldn't make the summary again).
static uint32_t ix_kept(mail_sync_t *y, uint32_t uid) {
    const mail_rec_t *r = mail_fstate_find(&y->st, uid);
    return r && (r->state & (MAIL_REC_STORED | MAIL_REC_DELETE | MAIL_REC_MOVE)) ? (uint32_t)(r - y->st.r) : UINT32_MAX;
}

static void ix_files_shut(mail_sync_t *y) {
    ix_close(&y->ix.fa, &y->ix_fa_open, y->ix_fa_hold);
    ix_close(&y->ix.fb, &y->ix_fb_open, y->ix_fb_hold);
    if (y->ix_stage_open) {
        y->ix_stage_open = false;
        stage_abort(&y->ix.stage);
    }
}

static void ix_end(mail_sync_t *y) {
    ix_files_shut(y);
    if (y->o.clock_us)
        y->stats.index_us += y->o.clock_us() - y->ix_t0;
    y->phase = PH_DONE;
}

// After the sync's last save: .idx's records first, if it is this folder's.
static void ix_begin(mail_sync_t *y) {
    y->ix_t0 = y->o.clock_us ? y->o.clock_us() : 0;
    y->wlen = 0;                            // wbuf's bytes are the pass's files now
    memset(y->rec_seen, 0, sizeof(y->rec_seen));
    y->ix_pend = 0;
    y->ix_map_n = 0;
    y->ix_map_cap = (uint32_t)(y->st.cap * sizeof(listed_t) / sizeof(mail_index_map_t));
    y->ix_idx_ok = false;
    y->ix_idx_n = y->ix_idx_kept = 0;
    y->ix_i = y->ix_n = y->ix_last = 0;
    y->phase = PH_IX_IDX;
    if (ix_open(y, &y->ix.fa, &y->ix_fa_open, &y->ix_fa_hold, false, FS_O_READ) != FS_OK)
        return;
    if (ix_header(y, &y->ix.fa, false, &y->ix_n)) {
        y->ix_idx_ok = true;
        y->ix_idx_n = y->ix_n;
    } else {
        ix_close(&y->ix.fa, &y->ix_fa_open, y->ix_fa_hold);
    }
}

// .idx, IX_STEP records a step: each of a message it keeps marked. Its UIDs must increase (the
// merge walks it in order): if they don't, it is no index after all.
static void ix_step_idx(mail_sync_t *y) {
    uint8_t rec[MAIL_INDEX_RECORD];
    bool bad = false;
    for (unsigned k = 0; y->ix_fa_open && k < IX_STEP && y->ix_i < y->ix_n; k++, y->ix_i++) {
        size_t got = 0;
        mail_index_rec_t r;
        if (fs_read(&y->ix.fa, rec, sizeof(rec), &got) != FS_OK || got != sizeof(rec)) {
            bad = true;
            break;
        }
        if (mail_index_rec_parse(rec, &r) != NULL)
            continue;                       // not shown from the index: the backfill makes it
        if (r.uid <= y->ix_last) {
            bad = true;
            break;
        }
        y->ix_last = r.uid;
        uint32_t i = ix_kept(y, r.uid);
        if (i != UINT32_MAX) {
            ix_mark(y, i);
            y->ix_idx_kept++;
        }
    }
    if (bad) {
        y->ix_idx_ok = false;
        y->ix_idx_kept = 0;
        memset(y->rec_seen, 0, sizeof(y->rec_seen));
        ix_close(&y->ix.fa, &y->ix_fa_open, y->ix_fa_hold);
    }
    if (y->ix_fa_open && y->ix_i < y->ix_n)
        return;
    ix_close(&y->ix.fa, &y->ix_fa_open, y->ix_fa_hold);
    // Then .idx.new's.
    y->phase = PH_IX_NEW;
    y->ix_i = y->ix_n = 0;
    if (ix_open(y, &y->ix.fa, &y->ix_fa_open, &y->ix_fa_hold, true, FS_O_READ) == FS_OK &&
        !ix_header(y, &y->ix.fa, true, &y->ix_n))
        ix_close(&y->ix.fa, &y->ix_fa_open, y->ix_fa_hold);
}

// .idx.new, IX_STEP records a step: each of a message it keeps mapped (UID -> position) and
// marked, as far as the map has room.
static void ix_step_new(mail_sync_t *y) {
    uint8_t rec[MAIL_INDEX_RECORD];
    mail_index_map_t *map = ix_map(y);
    for (unsigned k = 0; y->ix_fa_open && k < IX_STEP && y->ix_i < y->ix_n; k++, y->ix_i++) {
        size_t got = 0;
        mail_index_rec_t r;
        if (fs_read(&y->ix.fa, rec, sizeof(rec), &got) != FS_OK || got != sizeof(rec)) {
            y->ix_n = y->ix_i;              // what it has so far is kept
            break;
        }
        uint32_t i;
        if (mail_index_rec_parse(rec, &r) != NULL || (i = ix_kept(y, r.uid)) == UINT32_MAX ||
            y->ix_map_n >= y->ix_map_cap)
            continue;
        map[y->ix_map_n].uid = r.uid;
        map[y->ix_map_n].pos = y->ix_i;
        y->ix_map_n++;
        ix_mark(y, i);
    }
    if (y->ix_fa_open && y->ix_i < y->ix_n)
        return;
    ix_close(&y->ix.fa, &y->ix_fa_open, y->ix_fa_hold);
    y->phase = PH_IX_FILL;
    y->ix_i = y->st.n;
    y->ix_left = y->o.backfill ? y->o.backfill : UINT32_MAX;
    y->ix_fill_timed = false;
}

// The backfill's waiting records, appended to .idx.new; each one mapped and marked for the merge.
static void ix_fill_flush(mail_sync_t *y) {
    unsigned n = y->ix_pend;
    uint32_t base = ix_flush(y, &y->ix.fb);
    if (base == UINT32_MAX)
        return;
    mail_index_map_t *map = ix_map(y);
    for (unsigned k = 0; k < n; k++) {
        const uint8_t *p = y->file + (size_t)k * MAIL_INDEX_RECORD;
        uint32_t uid = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
                       (uint32_t)p[3] << 24;
        uint32_t i = ix_kept(y, uid);
        if (i == UINT32_MAX || y->ix_map_n >= y->ix_map_cap)
            continue;                       // in .idx.new, not in this merge
        y->stats.index_backfilled++;
        map[y->ix_map_n].uid = uid;
        map[y->ix_map_n].pos = base + k;
        y->ix_map_n++;
        ix_mark(y, i);
    }
}

static void ix_merge_begin(mail_sync_t *y);

// The backfill: newest first, a STORED record with no index record has its file's header read
// (one piece of ix.buf a step, as far as the scan needs) and its record made, until
// MAIL_SYNC_BACKFILL_MS have passed (or opts.backfill records, a test's limit), the sync is
// stopped, or it is past its time limit.
static void ix_step_fill(mail_sync_t *y, uint32_t now_ms) {
    if (y->ix_fa_open) {                    // st.r[ix_i]'s file
        size_t got = 0;
        fs_err_t err = fs_read(&y->ix.fa, y->ix.buf, sizeof(y->ix.buf), &got);
        if (err == FS_OK && got)
            mail_hdr_scan_feed(&y->scan, (const char *)y->ix.buf, got);
        if (err == FS_OK && got && !mail_hdr_scan_done(&y->scan))
            return;
        ix_close(&y->ix.fa, &y->ix_fa_open, y->ix_fa_hold);
        if (err == FS_OK && ix_add(y, y->st.r[y->ix_i].uid))
            ix_fill_flush(y);
        return;
    }
    while (y->ix_i > 0 && y->ix_left > 0 &&
           (!(y->st.r[y->ix_i - 1].state & MAIL_REC_STORED) || ix_marked(y, y->ix_i - 1)))
        y->ix_i--;
    // Past its own time (MAIL_SYNC_BACKFILL_MS) or the sync's time limit, the backfill waits for
    // the next sync (not late(): this folder's sync is complete, nothing of it was cut).
    if (!y->ix_fill_timed) {
        y->ix_fill_timed = true;
        y->ix_fill_end = now_ms + y->o.backfill_ms;
    }
    bool past = mail_sync_past(now_ms, y->ix_fill_end) ||
                (y->o.deadline && mail_sync_past(now_ms, y->o.deadline_ms));
    if (y->ix_i == 0 || y->ix_left == 0 || y->stop || past) {
        ix_fill_flush(y);                   // kept in .idx.new for the next merge
        if (y->stop)
            ix_end(y);                      // Ctrl-C: no merge begun only to be dropped
        else
            ix_merge_begin(y);
        return;
    }
    y->ix_i--;
    y->ix_left--;
    const mail_rec_t *r = &y->st.r[y->ix_i];
    char p[MAIL_SYNC_PATH_MAX];
    if (!msg_path(y, p, "/cur/", r->uid, mail_rec_name_flags(r)) ||
        fs_open(&y->ix.fa, y->o.who, p, FS_O_READ) != FS_OK)
        return;                             // gone meanwhile, or under a name the reconcile pass
                                            // has yet to put right: its list line says so
    y->ix_fa_open = true;
    y->ix_fa_hold = files_hold();
    mail_hdr_scan_init(&y->scan);
}

// The merge: a new .idx with a record for each marked record, in UID order, taken from .idx.new
// (the later) or else .idx. Nothing to change (no .idx.new record, and .idx has exactly the
// kept messages' records): .idx is kept as it is.
static void ix_merge_begin(mail_sync_t *y) {
    y->ix_map_n = mail_index_map_sort(ix_map(y), y->ix_map_n);
    uint32_t marked = 0;
    for (uint32_t i = 0; i < y->st.n; i++)
        marked += ix_marked(y, i);
    if (y->ix_map_n == 0 && y->ix_idx_ok && y->ix_idx_kept == y->ix_idx_n &&
        marked == y->ix_idx_n) {
        y->stats.index_records = y->ix_idx_n;
        ix_unlink(y, true);                 // one that held nothing of use, if any
        ix_end(y);
        return;
    }
    if (marked == 0) {                      // nothing to index (an empty folder): no files
        ix_unlink(y, false);
        ix_unlink(y, true);
        ix_end(y);
        return;
    }
    char p[MAIL_SYNC_PATH_MAX];
    uint8_t h[MAIL_INDEX_HEADER];
    size_t wrote = 0;
    if (!mail_index_path(y->o.state_file, false, p, sizeof(p)) ||
        stage_open(&y->ix.stage, y->o.who, p) != FS_OK) {
        ix_end(y);                          // .idx.new stays for the next sync's merge
        return;
    }
    y->ix_stage_open = true;
    mail_index_header_write(h, y->st.uidvalidity, 0);   // the count when it's known
    if (fs_write(&y->ix.stage.f, h, sizeof(h), &wrote) != FS_OK || wrote != sizeof(h)) {
        ix_end(y);
        return;
    }
    if (y->ix_idx_ok &&
        (ix_open(y, &y->ix.fa, &y->ix_fa_open, &y->ix_fa_hold, false, FS_O_READ) != FS_OK ||
         fs_seek(&y->ix.fa, MAIL_INDEX_HEADER) != FS_OK)) {
        ix_end(y);
        return;
    }
    if (y->ix_map_n &&
        ix_open(y, &y->ix.fb, &y->ix_fb_open, &y->ix_fb_hold, true, FS_O_READ) != FS_OK) {
        ix_end(y);
        return;
    }
    y->ix_i = y->ix_cur = y->ix_out = 0;
    y->phase = PH_IX_MERGE;
}

// st.r[ix_i]'s record into rec, from .idx.new (through the map) or else .idx (walked forward,
// in UID order as the state is). 1: found; 0: none; -1: the step's record reads and writes
// (*ops) are used up (go on next step).
static int ix_merge_find(mail_sync_t *y, uint8_t rec[MAIL_INDEX_RECORD], unsigned *ops) {
    uint32_t uid = y->st.r[y->ix_i].uid;
    mail_index_rec_t r;
    size_t got = 0;
    const mail_index_map_t *m = mail_index_map_find(ix_map(y), y->ix_map_n, uid);
    if (m && y->ix_fb_open) {
        ++*ops;
        if (fs_seek(&y->ix.fb, MAIL_INDEX_HEADER + (uint64_t)m->pos * MAIL_INDEX_RECORD) == FS_OK &&
            fs_read(&y->ix.fb, rec, MAIL_INDEX_RECORD, &got) == FS_OK && got == MAIL_INDEX_RECORD &&
            !mail_index_rec_parse(rec, &r) && r.uid == uid)
            return 1;
    }
    while (y->ix_fa_open && y->ix_cur < y->ix_idx_n) {
        if (*ops >= IX_STEP)
            return -1;
        ++*ops;
        if (fs_read(&y->ix.fa, rec, MAIL_INDEX_RECORD, &got) != FS_OK || got != MAIL_INDEX_RECORD) {
            ix_close(&y->ix.fa, &y->ix_fa_open, y->ix_fa_hold);     // the rest isn't read
            break;
        }
        y->ix_cur++;
        if (mail_index_rec_parse(rec, &r) != NULL || r.uid < uid)
            continue;
        if (r.uid == uid)
            return 1;
        // Past it: this record is a later one's; read again next time.
        y->ix_cur--;
        if (fs_seek(&y->ix.fa, MAIL_INDEX_HEADER + (uint64_t)y->ix_cur * MAIL_INDEX_RECORD) != FS_OK)
            ix_close(&y->ix.fa, &y->ix_fa_open, y->ix_fa_hold);
        break;
    }
    return 0;
}

static void ix_step_merge(mail_sync_t *y) {
    if (y->stop) {                          // .idx as it was; .idx.new stays for the next sync
        ix_end(y);
        return;
    }
    uint8_t rec[MAIL_INDEX_RECORD];
    unsigned ops = 0;                       // record reads and writes this step
    for (; y->ix_i < y->st.n && ops < IX_STEP; y->ix_i++) {
        if (!ix_marked(y, y->ix_i))
            continue;
        int found = ix_merge_find(y, rec, &ops);
        if (found < 0)
            return;
        if (!found)
            continue;
        size_t wrote = 0;
        ops++;
        if (fs_write(&y->ix.stage.f, rec, MAIL_INDEX_RECORD, &wrote) != FS_OK ||
            wrote != MAIL_INDEX_RECORD) {
            ix_end(y);
            return;
        }
        y->ix_out++;
    }
    if (y->ix_i < y->st.n)
        return;
    uint8_t h[MAIL_INDEX_HEADER];
    size_t wrote = 0;
    mail_index_header_write(h, y->st.uidvalidity, y->ix_out);
    fs_err_t err = fs_seek(&y->ix.stage.f, 0);
    if (err == FS_OK)
        err = fs_write(&y->ix.stage.f, h, sizeof(h), &wrote);
    if (err == FS_OK && wrote != sizeof(h))
        err = FS_NOSPC;
    if (err != FS_OK) {
        ix_end(y);
        return;
    }
    // The inputs closed first: the commit renames .idx, which an open file would lock.
    ix_close(&y->ix.fa, &y->ix_fa_open, y->ix_fa_hold);
    ix_close(&y->ix.fb, &y->ix_fb_open, y->ix_fb_hold);
    y->ix_stage_open = false;
    err = stage_commit(&y->ix.stage);
    if (err == FS_OK) {
        ix_unlink(y, true);                 // merged: a cut before this merges it again
        y->stats.index_records = y->ix_out;
    }
    ix_end(y);
}

// One step of the index pass. Errors only leave the index as it was: the sync is done either way.
static void ix_step(mail_sync_t *y, uint32_t now_ms) {
    switch (y->phase) {
    case PH_IX_IDX: ix_step_idx(y); break;
    case PH_IX_NEW: ix_step_new(y); break;
    case PH_IX_FILL: ix_step_fill(y, now_ms); break;
    case PH_IX_MERGE: ix_step_merge(y); break;
    default: break;
    }
}

static mail_sync_result_t sync_step(mail_sync_t *y, uint32_t now_ms) {
    if (y->phase == PH_DONE)
        return MAIL_SYNC_DONE;
    if (y->phase == PH_FAILED)
        return MAIL_SYNC_FAILED;
    // Before anything can touch the card (a download's data is written as the session reads it).
    if (!card_same(y)) {
        if (y->phase >= PH_IX_IDX && y->phase <= PH_IX_MERGE) {
            // The state is saved: only the index is left as it was (the index never fails a
            // sync). The next folder finds the change itself.
            y->stats.index_cut = true;
            ix_end(y);
            return MAIL_SYNC_DONE;
        }
        fail(y, "the card changed during the sync", "nothing more was written");
        return MAIL_SYNC_FAILED;
    }
    // The index pass: the server's part is over (its connection may even be gone).
    if (y->phase >= PH_IX_IDX && y->phase <= PH_IX_MERGE) {
        ix_step(y, now_ms);
        return y->phase == PH_DONE ? MAIL_SYNC_DONE : MAIL_SYNC_RUNNING;
    }
    // An answer fetch() has decided on: its card work, alone in this step (§5a). (The session is
    // held meanwhile: stepping it would read nothing.)
    if (y->phase == PH_DL_WAIT && y->part_to != PART_NONE) {
        finish_part(y);
        return y->phase == PH_FAILED ? MAIL_SYNC_FAILED : MAIL_SYNC_RUNNING;
    }
    if (y->phase == PH_DL_WAIT &&
        (y->stop || y->too_much || y->write_failed || late(y, now_ms))) {
        cut_batch(y);
        return y->phase == PH_DONE ? MAIL_SYNC_DONE : MAIL_SYNC_FAILED;
    }
    if (wait_over(y, now_ms)) {
        cut_wait(y);
        return y->phase == PH_DONE ? MAIL_SYNC_DONE : MAIL_SYNC_FAILED;
    }
    // The session moves on while a command is out.
    mail_state_t ss = mail_session_step(y->s, now_ms);
    if (ss == MAIL_S_FAILED || ss == MAIL_S_DONE) {
        fail(y, "the server connection ended", mail_session_error(y->s));
        return MAIL_SYNC_FAILED;
    }
    if (ss == MAIL_S_BUSY)
        return MAIL_SYNC_RUNNING;
    switch (y->phase) {
    case PH_LOAD: {
        bool none = false;
        if (load_state(y, &none))
            y->phase = none ? PH_LOOK : PH_DIRS;
        break;
    }
    case PH_LOOK: step_look(y); break;
    case PH_DIRS: step_dirs(y); break;
    case PH_CLEAN: step_clean(y); break;
    case PH_EXAMINE: step_examine(y, now_ms); break;
    case PH_EXAMINE_WAIT: examined(y); break;
    case PH_PUSH: step_push(y, now_ms); break;
    case PH_PUSH_WAIT: pushed(y); break;
    case PH_LIST: step_list(y, now_ms); break;
    case PH_LIST_WAIT: listed(y); break;
    case PH_PRUNE: step_prune(y, now_ms); break;
    case PH_DOWNLOAD: step_download(y, now_ms); break;
    case PH_DL_WAIT: downloaded(y); break;
    case PH_RECONCILE: step_reconcile(y); break;
    case PH_SAVE:
        if (save_state(y)) {
            y->phase = y->after_save;
            if (y->phase == PH_DONE)
                mail_session_handler(y->s, NULL, NULL);
            if (y->phase == PH_DONE && y->ix_on && !y->stats.stopped)
                ix_begin(y);                // DONE after it
        }
        break;
    case PH_IX_IDX:
    case PH_IX_NEW:
    case PH_IX_FILL:
    case PH_IX_MERGE:                       // stepped above
    case PH_DONE:
    case PH_FAILED:
        break;
    }
    return y->phase == PH_DONE ? MAIL_SYNC_DONE
         : y->phase == PH_FAILED ? MAIL_SYNC_FAILED : MAIL_SYNC_RUNNING;
}

// The sync's hold covers every step up to the last state save (the index pass after it works on
// a copy: a cut there loses nothing): taken before the first step, given back as the step that
// saved last returns, whether it ended the sync, failed it or went on to the index.
mail_sync_result_t mail_sync_step(mail_sync_t *y, uint32_t now_ms) {
    if (!y->sync_held && y->phase <= PH_SAVE && !y->card_changed &&
        (!y->o.card_gen || y->o.card_gen() == y->o.gen)) {
        y->sync_hold = files_hold();
        y->sync_held = true;
    }
    mail_sync_result_t r = sync_step(y, now_ms);
    // A step that failed with files renamed and their records unsaved (fail()): the state is
    // saved here, from this frame and not from under the step's. Its files are closed and the
    // error is said; a save that fails changes neither.
    if (r == MAIL_SYNC_FAILED && y->names_unsaved)
        (void)save_state(y);
    if (y->phase >= PH_IX_IDX)
        hold_drop(y);
    return r;
}

bool mail_sync_save_now(mail_sync_t *y) {
    if (!y->s)
        return false;                       // never started (Ctrl-C while logging in): no session
    if (!card_same(y))
        return false;                       // nowhere of its own to write
    y->wlen = 0;                            // the message being downloaded is dropped
    y->part_to = PART_NONE;
    mail_session_release(y->s);
    if (y->f_open) {
        file_shut(y);
        (void)fs_remove(y->o.who, y->dl_tmp);
    }
    dir_shut(y);                            // the reconcile walk's: its hold ends with the save
    if (y->phase >= PH_IX_IDX && y->phase <= PH_IX_MERGE) {
        ix_end(y);                          // the state is saved: only the index's pass is left
        return true;
    }
    // The state is worth writing once the folder has been opened and its UIDVALIDITY checked.
    bool valid = y->phase >= PH_PUSH && y->phase <= PH_SAVE;
    if (!valid)
        return false;
    y->stats.stopped = true;
    if (!y->stats.stop_why)
        y->stats.stop_why = "stopped";
    if (!save_state(y))
        return false;
    hold_drop(y);
    y->phase = PH_DONE;
    return true;
}

const mail_sync_stats_t *mail_sync_stats(const mail_sync_t *y) {
    return &y->stats;
}

const char *mail_sync_error(const mail_sync_t *y) {
    return y->error;
}

void mail_sync_end(mail_sync_t *y) {
    card_same(y);                           // another card's files are left alone
    hold_drop(y);
    y->wlen = 0;
    if (y->f_open) {
        file_shut(y);
        (void)fs_remove(y->o.who, y->dl_tmp);
    }
    dir_shut(y);
    ix_files_shut(y);
    if (y->s) {
        mail_session_handler(y->s, NULL, NULL);
        mail_session_release(y->s);         // a decided answer never finished: let the rest go
    }
}
