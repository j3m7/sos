// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Syncing one folder to the card (see sync.h).

#include "mail/sync.h"

#include <stdio.h>
#include <string.h>

#include "files/stage.h"
#include "mail/maildir.h"

typedef enum {
    PH_DIRS, PH_CLEAN, PH_LOAD, PH_EXAMINE, PH_EXAMINE_WAIT, PH_LIST, PH_LIST_WAIT,
    PH_PRUNE, PH_DOWNLOAD, PH_DL_WAIT, PH_RECONCILE, PH_SAVE, PH_DONE, PH_FAILED,
} phase_t;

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
    // The state, and what the server says.
    mail_fstate_t st;
    uint32_t uidvalidity, uidnext;
    bool got_exists;
    uint32_t examined;                  // EXISTS as EXAMINE gave it
    uint32_t from, list_n;              // the listed range: sequence numbers from .. from+n-1
    listed_t *list;                     // by sequence number - from; then compacted by UID
    uint32_t i;                         // the phase's position (records, list)
    unsigned since_save;
    bool save_then_done;
    // The download under way.
    FIL f;
    bool f_open, discard, write_failed, got_body;
    bool body_done;                     // the requested section has ended: anything more is extra
    bool too_much;                      // more than the message may be (P5) or the sync (P7)
    bool over_sync;                     // ...because of the sync's cap
    uint32_t dl_seq;                    // the sequence number its data came with (0: none yet)
    uint32_t dl_bytes, dl_limit;        // this message's bytes so far, and the most it may have
    uint32_t dl_uid, dl_size;
    uint64_t dl_t0;                     // clock at the UID FETCH (opts.clock_us)
    uint16_t dl_flags;
    bool dl_header;
    char dl_tmp[MAIL_SYNC_PATH_MAX], dl_cur[MAIL_SYNC_PATH_MAX];
    // The download's data on its way to the card, in whole blocks (#433: one small f_write per
    // piece the parser hands on cost about half of each message's time on an encrypted card).
    uint8_t wbuf[MAIL_SYNC_WRITE_BUF];
    size_t wlen;
    // tmp/ cleanup
    DIR d;
    bool d_open;
    // Room: records, the list, the state file's bytes (sized by cap).
    size_t file_cap;
    uint8_t *file;
    _Alignas(8) uint8_t room[];
};

uint32_t mail_sync_bytes_left(uint64_t used) {
    return used >= MAIL_SYNC_BYTES_CAP ? 0 : (uint32_t)(MAIL_SYNC_BYTES_CAP - used);
}

size_t mail_sync_size(unsigned cap) {
    if (cap > MAIL_STATE_MAX)
        cap = MAIL_STATE_MAX;
    return sizeof(mail_sync_t) + cap * sizeof(mail_rec_t) + cap * sizeof(listed_t) +
           MAIL_STATE_HEADER + (size_t)MAIL_STATE_RECORD * cap;
}

static void fail(mail_sync_t *y, const char *what, const char *detail) {
    if (y->phase == PH_FAILED)
        return;
    if (detail && detail[0])
        snprintf(y->error, sizeof(y->error), "%s: %s", what, detail);
    else
        snprintf(y->error, sizeof(y->error), "%s", what);
    mail_sync_end(y);
    y->phase = PH_FAILED;
}

static const char *fr_text(FRESULT fr) {
    switch (fr) {
    case FR_DENIED: return "the card is full, or the file can't be written";
    case FR_NO_PATH: return "no such directory";
    case FR_NO_FILE: return "no such file";
    case FR_EXIST: return "it exists";
    case FR_DISK_ERR: return "card error";
    case FR_NOT_READY: return "no card";
    case FR_INVALID_NAME: return "not a valid name";
    case FR_LOCKED: return "the file is open";
    default: return "file system error";
    }
}

static bool path(char *out, const char *a, const char *b, const char *c) {
    int n = snprintf(out, MAIL_SYNC_PATH_MAX, "%s%s%s", a, b, c ? c : "");
    return n > 0 && n < MAIL_SYNC_PATH_MAX;
}

// Make each directory of `p` that isn't there.
static FRESULT make_dirs(const char *p) {
    char buf[MAIL_SYNC_PATH_MAX];
    size_t n = strlen(p);
    if (n >= sizeof(buf))
        return FR_INVALID_NAME;
    memcpy(buf, p, n + 1);
    for (size_t i = 1; i <= n; i++) {
        if (buf[i] != '/' && buf[i] != '\0')
            continue;
        char c = buf[i];
        buf[i] = '\0';
        FRESULT fr = f_mkdir(buf);
        buf[i] = c;
        if (fr != FR_OK && fr != FR_EXIST)
            return fr;
    }
    return FR_OK;
}

// The file of a record (or of a message about to be: flags as the name will hold them).
static bool msg_path(mail_sync_t *y, char *out, const char *sub, uint32_t uid, unsigned flags) {
    char name[MAIL_FILE_NAME_MAX + 1];
    return mail_maildir_name(uid, y->st.uidvalidity, flags & 0x1f, name, sizeof(name)) &&
           path(out, y->o.maildir, sub, name);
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
    }
}

static void on_fetch(void *ctx, const imap_fetch_t *f) {
    mail_sync_t *y = ctx;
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
    UINT wrote = 0;
    uint64_t t0 = y->o.clock_us ? y->o.clock_us() : 0;
    FRESULT fr = f_write(&y->f, y->wbuf, (UINT)y->wlen, &wrote);
    if (y->o.clock_us)
        y->stats.write_us += y->o.clock_us() - t0;
    if (fr != FR_OK || wrote != y->wlen)
        y->write_failed = true;
    y->wlen = 0;
}

// The data of the one UID FETCH out. Only its section (BODY[] or BODY[HEADER]) is taken, from
// the first message number it comes with, once: a server that sends another section, another
// message's data or the same section again is ignored. And never more than the message may be:
// its announced size (with slack) or, header only, the size cap (P5); nor past the per-sync cap
// (P7). Past either, the download is dropped and the sync stops.
static void on_body(void *ctx, uint32_t seq, const char *section, const uint8_t *data, size_t n,
                    bool done) {
    mail_sync_t *y = ctx;
    if (y->phase != PH_DL_WAIT || y->body_done)
        return;
    const char *want = y->dl_header ? "BODY[HEADER]" : "BODY[]";
    if (strcmp(section, want) != 0 || (y->dl_seq && seq != y->dl_seq))
        return;
    y->dl_seq = seq;
    y->got_body = true;
    if (done)
        y->body_done = true;
    if (!y->f_open || y->discard || y->write_failed || y->too_much || n == 0)
        return;
    uint64_t sync_left = y->stats.bytes < y->o.bytes_cap ? y->o.bytes_cap - y->stats.bytes : 0;
    if (n > y->dl_limit - y->dl_bytes || n > sync_left) {
        y->too_much = true;
        y->over_sync = n > sync_left;
        return;
    }
    y->dl_bytes += (uint32_t)n;
    y->stats.bytes += n;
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

static const imap_handler_t handler = {
    .status = on_status, .number = on_number, .fetch = on_fetch, .body = on_body,
};

// --- the state file ------------------------------------------------------------------------------

static void load_state(mail_sync_t *y) {
    FIL f;
    y->st.n = 0;
    y->st.uidvalidity = 0;
    FRESULT fr = f_open(&f, y->o.state_file, FA_READ);
    if (fr != FR_OK)
        return;
    UINT got = 0;
    fr = f_read(&f, y->file, (UINT)y->file_cap, &got);
    f_close(&f);
    if (fr != FR_OK || mail_fstate_parse(y->file, got, &y->st) != NULL)
        y->st.n = 0;                        // no usable state: the folder starts again
}

// Write the state through files/stage.h: staged in the tree's staging directory (/var/tmp for
// /var/mail), then moved into place, so a power cut leaves the old state or the new one, and the
// sweep at mount settles whatever a cut left.
static bool save_state(mail_sync_t *y) {
    // UIDNEXT: the server's, or past the highest record (on_fetch refuses UID 2^32-1, so this
    // fits; a state file can still hold it: then UIDNEXT is unknown, 0).
    uint64_t top = y->st.n ? (uint64_t)y->st.r[y->st.n - 1].uid + 1 : 0;
    uint64_t next = y->uidnext > top ? y->uidnext : top;
    y->st.uidnext = next > UINT32_MAX ? 0 : (uint32_t)next;
    size_t n = mail_fstate_write(&y->st, y->file, y->file_cap);
    if (n == 0) {
        fail(y, "the state can't be written", "internal");
        return false;
    }
    uint64_t t0 = y->o.clock_us ? y->o.clock_us() : 0;
    stage_t stage;
    FRESULT fr = stage_open(&stage, y->o.state_file);
    if (fr == FR_OK) {
        UINT wrote = 0;
        fr = f_write(&stage.f, y->file, (UINT)n, &wrote);
        if (fr == FR_OK && wrote != n)
            fr = FR_DENIED;
        if (fr == FR_OK)
            fr = stage_commit(&stage);
        else
            stage_abort(&stage);
    }
    if (fr != FR_OK) {
        fail(y, "the folder's state can't be saved", fr_text(fr));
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
    if (!y->o.size_cap)
        y->o.size_cap = MAIL_SIZE_CAP;
    if (!y->o.bytes_cap)
        y->o.bytes_cap = MAIL_SYNC_BYTES_CAP;
    y->st.r = (mail_rec_t *)(void *)y->room;
    y->st.cap = cap;
    y->list = (listed_t *)(void *)(y->room + cap * sizeof(mail_rec_t));
    y->file = y->room + cap * sizeof(mail_rec_t) + cap * sizeof(listed_t);
    y->file_cap = MAIL_STATE_HEADER + (size_t)MAIL_STATE_RECORD * cap;
    if (cap == 0 || !o->folder || !o->folder_len || !o->maildir || !o->state_file ||
        !stage_dir_for(o->state_file)) {
        fail(y, "the sync's options aren't valid", NULL);
        return false;
    }
    if (s->st != MAIL_S_READY) {
        fail(y, "the session isn't logged in", NULL);
        return false;
    }
    mail_session_handler(s, &handler, y);
    y->phase = PH_DIRS;
    return true;
}

void mail_sync_stop(mail_sync_t *y) {
    y->stop = true;
}

static void stop_now(mail_sync_t *y, const char *why) {
    y->stats.stopped = true;
    if (!y->stats.stop_why)
        y->stats.stop_why = why;
    y->phase = PH_SAVE;
    y->save_then_done = true;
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
    return true;
}

static void step_dirs(mail_sync_t *y) {
    char p[MAIL_SYNC_PATH_MAX];
    static const char *const subs[] = {"/tmp", "/new", "/cur"};
    FRESULT fr = make_dirs(y->o.maildir);
    for (size_t k = 0; fr == FR_OK && k < 3; k++)
        fr = path(p, y->o.maildir, subs[k], NULL) ? make_dirs(p) : FR_INVALID_NAME;
    if (fr == FR_OK) {
        // The state file's directory.
        size_t n = strlen(y->o.state_file);
        const char *slash = strrchr(y->o.state_file, '/');
        if (!slash || n >= sizeof(p))
            fr = FR_INVALID_NAME;
        else {
            memcpy(p, y->o.state_file, (size_t)(slash - y->o.state_file));
            p[slash - y->o.state_file] = '\0';
            fr = make_dirs(p);
        }
    }
    if (fr != FR_OK) {
        fail(y, "the folder's directories can't be made", fr_text(fr));
        return;
    }
    if (!path(p, y->o.maildir, "/tmp", NULL) || f_opendir(&y->d, p) != FR_OK) {
        fail(y, "the Maildir's tmp/ can't be read", NULL);
        return;
    }
    y->d_open = true;
    y->phase = PH_CLEAN;
}

// One leftover in tmp/ per step: a cut sync's download.
static void step_clean(mail_sync_t *y) {
    FILINFO fi;
    char p[MAIL_SYNC_PATH_MAX];
    if (f_readdir(&y->d, &fi) == FR_OK && fi.fname[0]) {
        if (!(fi.fattrib & AM_DIR) && path(p, y->o.maildir, "/tmp/", fi.fname))
            f_unlink(p);
        return;
    }
    f_closedir(&y->d);
    y->d_open = false;
    y->phase = PH_LOAD;
}

static void step_examine(mail_sync_t *y, uint32_t now_ms) {
    imap_cmd_t *c = mail_session_command(y->s, "EXAMINE");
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
        y->st.n = 0;
        y->since_save++;
    }
    y->st.uidvalidity = y->uidvalidity;
    y->phase = PH_LIST;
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
    uint32_t k = 0;
    for (uint32_t i = 0; i < y->list_n; i++)
        if (y->list[i].uid && (k == 0 || y->list[i].uid > y->list[k - 1].uid))
            y->list[k++] = y->list[i];
    y->list_n = k;
    y->stats.listed = k;
    y->i = y->st.n;
    y->phase = y->stats.unreliable ? PH_DOWNLOAD : PH_PRUNE;
    if (y->stats.unreliable)
        y->i = y->list_n;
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

// The records only: kept (flags updated) or removed. Their files are deleted later, by the
// reconcile pass, after the state without them has been saved: a cut anywhere leaves at most a
// file no record names (the next complete sync deletes it), never a record without its file.
static void step_prune(mail_sync_t *y) {
    while (y->i > 0) {
        mail_rec_t *r = &y->st.r[--y->i];
        listed_t *l = find_listed(y, r->uid);
        if (l) {
            r->flags = l->flags;
            continue;
        }
        mail_fstate_remove(&y->st, r->uid);
        y->stats.removed++;
        y->since_save++;
    }
    y->i = y->list_n;
    if (y->since_save) {                    // removed records (or a reset): saved first
        y->phase = PH_SAVE;
        y->save_then_done = false;
        return;
    }
    y->phase = PH_DOWNLOAD;
}

// After a complete download pass: one entry of cur/ per step. A file whose name is ours (it
// parses) is
//   - deleted when no record has its UID, or its UIDVALIDITY is an old one;
//   - kept when it is exactly its record's file;
//   - with another name (other flags): deleted when the record's own file is there too (a
//     message downloaded again after a lost state), else adopted: the record takes the name's
//     flags. A Maildir client renames to change flags (phase 2d will, and anyone over SFTP can),
//     so a file renamed before its state was saved is the only copy and must stay.
// Other names are left alone (someone's own files). Ctrl-C ends the pass at once.
static void step_reconcile(mail_sync_t *y) {
    char p[MAIL_SYNC_PATH_MAX];
    if (y->stop) {
        if (y->d_open) {
            f_closedir(&y->d);
            y->d_open = false;
        }
        stop_now(y, "stopped");
        return;
    }
    if (!y->d_open) {
        if (!path(p, y->o.maildir, "/cur", NULL) || f_opendir(&y->d, p) != FR_OK) {
            y->phase = PH_SAVE;             // nothing to reconcile with: done
            y->save_then_done = true;
            return;
        }
        y->d_open = true;
        return;
    }
    FILINFO fi;
    if (f_readdir(&y->d, &fi) == FR_OK && fi.fname[0]) {
        uint32_t uid, uv;
        if ((fi.fattrib & AM_DIR) || !mail_maildir_parse(fi.fname, &uid, &uv))
            return;
        mail_rec_t *r = mail_fstate_find(&y->st, uid);
        char own[MAIL_FILE_NAME_MAX + 1];
        bool ours = r && uv == y->st.uidvalidity &&
                    mail_maildir_name(uid, uv, r->name_flags, own, sizeof(own));
        if (ours && !strcmp(own, fi.fname))
            return;                         // its record's file
        if (ours) {
            FILINFO other;
            if (!path(p, y->o.maildir, "/cur/", own) || f_stat(p, &other) != FR_OK) {
                r->name_flags = (uint8_t)(mail_maildir_flags(fi.fname) & 0x1f);
                y->stats.adopted++;         // renamed (flags changed) before a save: kept
                y->since_save++;
                return;
            }
        }
        if (path(p, y->o.maildir, "/cur/", fi.fname) && f_unlink(p) == FR_OK)
            y->stats.cleaned++;
        return;
    }
    f_closedir(&y->d);
    y->d_open = false;
    y->phase = PH_SAVE;
    y->save_then_done = true;
}

static void step_download(mail_sync_t *y, uint32_t now_ms) {
    if (y->stop) {
        stop_now(y, "stopped");
        return;
    }
    if (y->stats.bytes >= y->o.bytes_cap) {
        stop_now(y, "the per-sync limit of downloads was reached; the next sync goes on");
        return;
    }
    while (y->i > 0 && mail_fstate_find(&y->st, y->list[y->i - 1].uid))
        y->i--;                             // already here
    if (y->i == 0) {
        // All downloaded: cur/ to its records, unless this listing can't be trusted to say
        // what's gone (then nothing is deleted this time).
        y->phase = y->stats.unreliable ? PH_SAVE : PH_RECONCILE;
        y->save_then_done = true;
        return;
    }
    if (y->since_save >= MAIL_SYNC_SAVE_EVERY) {
        y->phase = PH_SAVE;                 // and back here
        y->save_then_done = false;
        return;
    }
    if (y->st.n >= y->st.cap) {
        stop_now(y, "the folder's records are full");
        return;
    }
    listed_t *l = &y->list[--y->i];
    y->dl_uid = l->uid;
    y->dl_size = l->size;
    y->dl_flags = l->flags;
    y->dl_header = l->size > y->o.size_cap;
    y->discard = y->write_failed = y->got_body = y->body_done = y->too_much = false;
    y->over_sync = false;
    y->dl_seq = 0;
    y->dl_bytes = 0;
    // The most it may be: header only, the size cap; else its announced size and some slack (a
    // server may count line ends differently), never past the cap plus that slack.
    uint32_t slack = MAIL_SYNC_SLACK;
    uint32_t full = l->size + (l->size / 16 > slack ? l->size / 16 : slack);
    y->dl_limit = y->dl_header ? y->o.size_cap
                               : (full < y->o.size_cap + slack ? full : y->o.size_cap + slack);
    if (!msg_path(y, y->dl_tmp, "/tmp/", l->uid, l->flags) ||
        !msg_path(y, y->dl_cur, "/cur/", l->uid, l->flags)) {
        fail(y, "a message's file name doesn't fit", NULL);
        return;
    }
    // Already in cur/ under exactly this name (the state was lost after its download): taken as
    // it is, not downloaded again.
    FILINFO have;
    if (f_stat(y->dl_cur, &have) == FR_OK) {
        mail_rec_t r = {
            .uid = l->uid, .size = l->size, .flags = l->flags,
            .state = (uint8_t)(MAIL_REC_STORED | (y->dl_header ? MAIL_REC_HEADER_ONLY : 0)),
            .name_flags = (uint8_t)(l->flags & 0x1f),
        };
        if (!mail_fstate_add(&y->st, &r)) {
            fail(y, "a message's record can't be added", NULL);
            return;
        }
        y->stats.adopted++;
        y->since_save++;
        return;                             // the next one, next step
    }
    FRESULT fr = f_open(&y->f, y->dl_tmp, FA_WRITE | FA_CREATE_ALWAYS);
    if (fr != FR_OK) {
        stop_now(y, fr == FR_DENIED ? "the card is full" : fr_text(fr));
        return;
    }
    y->f_open = true;
    y->dl_t0 = y->o.clock_us ? y->o.clock_us() : 0;
    char uid[12];
    snprintf(uid, sizeof(uid), "%u", (unsigned)l->uid);
    imap_cmd_t *c = mail_session_command(y->s, "UID");
    if (c) {
        imap_cmd_raw(c, "FETCH");
        imap_cmd_raw(c, uid);
        imap_cmd_raw(c, y->dl_header ? "BODY.PEEK[HEADER]" : "BODY.PEEK[]");
    }
    if (send(y, c, now_ms))
        y->phase = PH_DL_WAIT;
}

static void close_download(mail_sync_t *y) {
    if (!y->f_open)
        return;
    if (!y->discard && !y->too_much)
        write_out(y);                       // the rest of a message that's kept
    y->wlen = 0;
    if (f_close(&y->f) != FR_OK)
        y->write_failed = true;
    y->f_open = false;
}

// The UID FETCH has completed.
static void downloaded(mail_sync_t *y) {
    close_download(y);
    bool ok = mail_session_result(y->s) == IMAP_OK && y->got_body && !y->write_failed &&
              !y->discard && !y->too_much;
    if (!ok) {
        f_unlink(y->dl_tmp);
        if (y->write_failed) {
            stop_now(y, "the card is full");
            return;
        }
        if (y->too_much) {
            stop_now(y, y->over_sync
                            ? "the per-sync limit of downloads was reached; the next sync goes on"
                            : "the server sent more for a message than it announced; stopped");
            return;
        }
        if (y->discard) {
            stop_now(y, "stopped");
            return;
        }
        y->phase = PH_DOWNLOAD;             // gone from the server meanwhile: next sync sees
        return;
    }
    FRESULT fr = f_rename(y->dl_tmp, y->dl_cur);
    if (fr == FR_EXIST) {                   // there already (a state lost after its download)
        f_unlink(y->dl_tmp);
        fr = FR_OK;
    }
    if (fr != FR_OK) {
        f_unlink(y->dl_tmp);
        fail(y, "a message can't be moved into cur/", fr_text(fr));
        return;
    }
    mail_rec_t r = {
        .uid = y->dl_uid, .size = y->dl_size, .flags = y->dl_flags,
        .state = (uint8_t)(MAIL_REC_STORED | (y->dl_header ? MAIL_REC_HEADER_ONLY : 0)),
        .name_flags = (uint8_t)(y->dl_flags & 0x1f),
    };
    if (!mail_fstate_add(&y->st, &r)) {
        fail(y, "a message's record can't be added", NULL);
        return;
    }
    y->stats.downloaded++;
    if (y->o.clock_us)
        y->stats.dl_us += y->o.clock_us() - y->dl_t0;
    if (y->dl_header)
        y->stats.header_only++;
    y->since_save++;
    y->phase = PH_DOWNLOAD;
}

mail_sync_result_t mail_sync_step(mail_sync_t *y, uint32_t now_ms) {
    if (y->phase == PH_DONE)
        return MAIL_SYNC_DONE;
    if (y->phase == PH_FAILED)
        return MAIL_SYNC_FAILED;
    // The session moves on while a command is out.
    mail_state_t ss = mail_session_step(y->s, now_ms);
    if (ss == MAIL_S_FAILED || ss == MAIL_S_DONE) {
        fail(y, "the server connection ended", mail_session_error(y->s));
        return MAIL_SYNC_FAILED;
    }
    if (y->stop && y->phase == PH_DL_WAIT && y->f_open) {
        y->discard = true;                  // nothing more of it is written
        close_download(y);                  // the rest of this message is read and dropped
        f_unlink(y->dl_tmp);
        y->discard = true;
    }
    if (ss == MAIL_S_BUSY)
        return MAIL_SYNC_RUNNING;
    switch (y->phase) {
    case PH_DIRS: step_dirs(y); break;
    case PH_CLEAN: step_clean(y); break;
    case PH_LOAD:
        load_state(y);
        y->phase = PH_EXAMINE;
        break;
    case PH_EXAMINE: step_examine(y, now_ms); break;
    case PH_EXAMINE_WAIT: examined(y); break;
    case PH_LIST: step_list(y, now_ms); break;
    case PH_LIST_WAIT: listed(y); break;
    case PH_PRUNE: step_prune(y); break;
    case PH_DOWNLOAD: step_download(y, now_ms); break;
    case PH_DL_WAIT: downloaded(y); break;
    case PH_RECONCILE: step_reconcile(y); break;
    case PH_SAVE:
        if (save_state(y)) {
            y->phase = y->save_then_done ? PH_DONE : PH_DOWNLOAD;
            if (y->phase == PH_DONE)
                mail_session_handler(y->s, NULL, NULL);
        }
        break;
    case PH_DONE:
    case PH_FAILED:
        break;
    }
    return y->phase == PH_DONE ? MAIL_SYNC_DONE
         : y->phase == PH_FAILED ? MAIL_SYNC_FAILED : MAIL_SYNC_RUNNING;
}

bool mail_sync_save_now(mail_sync_t *y) {
    y->wlen = 0;                            // the message being downloaded is dropped
    if (y->f_open) {
        f_close(&y->f);
        y->f_open = false;
        f_unlink(y->dl_tmp);
    }
    // The state is worth writing once the folder has been opened and its UIDVALIDITY checked.
    bool valid = y->phase >= PH_LIST && y->phase <= PH_SAVE;
    if (!valid)
        return false;
    y->stats.stopped = true;
    if (!y->stats.stop_why)
        y->stats.stop_why = "stopped";
    if (!save_state(y))
        return false;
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
    y->wlen = 0;
    if (y->f_open) {
        f_close(&y->f);
        y->f_open = false;
        f_unlink(y->dl_tmp);
    }
    if (y->d_open) {
        f_closedir(&y->d);
        y->d_open = false;
    }
    if (y->s)
        mail_session_handler(y->s, NULL, NULL);
}
