// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `mail list` and `mail read` (see mail_read.h), through the file layer (src/fs) as the shell
// that runs the command (files_cred()): the folder's state, its index and its messages are mail
// data in /var/mail, the shell's own to read.

#include "mail/mail_read.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "core/heap.h"
#include "core/heaptag.h"
#include "files/files.h"
#include "files/holds.h"
#include "files/sdcard.h"
#include "files/stage.h"
#include "fs/fs.h"
#include "mail/account.h"
#include "mail/folder.h"
#include "mail/folderlist.h"
#include "mail/change.h"
#include "mail/imap.h"
#include "mail/index.h"
#include "mail/mail_cmd.h"
#include "mail/maildir.h"
#include "mail/mime.h"
#include "mail/mime_view.h"
#include "mail/mutf7.h"
#include "mail/state.h"
#include "mail/store.h"
#include "mail/sync.h"
#include "shell/termtext.h"
#include "time/timeconv.h"
#include "time/tzshow.h"
#include "edit/edit.h"

// What `mail list` shows of a message (mail/summary.h): from the folder's summary index (#961,
// mail/index.h) when it has the message, else from the message's file: its first
// MAIL_HDR_WINDOW bytes (Gmail puts ~10 KB of ARC, DKIM and Received fields before Date, From and
// Subject, #573) through the header scan, HEADER_PIECE at a time, stopping once the header has
// ended, so a short header costs one piece. Either way the same summary, so the same line.
#define HEADER_PIECE 2048
#define INDEX_READS  32                     // index records looked at in one step, at most

static void put_out(shell_t *sh, const char *s) {
    termtext_t t = TERMTEXT_INIT;
    char out[128 + 3];
    size_t len = strlen(s);
    while (len) {
        size_t n = len < 128 ? len : 128;
        shell_write(sh, out, termtext_filter(&t, (const uint8_t *)s, n, out));
        s += n;
        len -= n;
    }
    shell_write(sh, out, termtext_flush(&t, out));
}

// Whether `path` is there. The stat on its own frame (noinline), off load()'s, which the
// deepest mail chains pass through.
static __attribute__((noinline)) bool there(const fs_cred_t *who, const char *path) {
    fs_stat_t st;
    return fs_stat(who, path, &st) == FS_OK;
}

// No list, for an open's error: a directory in its place is none either (no retry would help).
static bool absent(fs_err_t err) {
    return err == FS_NOENT || err == FS_NOPATH || err == FS_ISDIR;
}

mail_flist_t *mail_flist_load(const fs_cred_t *who, const mail_ref_t *ref, bool *failed) {
    char path[MAIL_SYNC_PATH_MAX];
    fs_stat_t st;
    *failed = false;
    if (!mail_path(MAIL_P_STATE, ref, MAIL_FLIST_NAME, path, sizeof(path)) ||
        absent(fs_stat(who, path, &st)))
        return NULL;                            // the usual case until a sync has run: no block
    mail_flist_t *l = heap_alloc_or_reclaim_in(HEAP_MAIL, FS_HEAP_FILES, sizeof(*l));
    fs_err_t err = l ? fs_open(&l->f, who, path, FS_O_READ) : FS_OK;
    *failed = !l || (err != FS_OK && !absent(err));
    if (!l || err != FS_OK) {
        heap_release(HEAP_MAIL, l);
        return NULL;
    }
    size_t got = 0;
    uint64_t size = fs_size(&l->f);
    bool fits = size <= sizeof(l->text);
    *failed = fits && (fs_read(&l->f, l->text, (size_t)size, &got) != FS_OK || got != size);
    fs_close(&l->f);
    l->n = fits && !*failed ? mail_flist_parse(l->text, got, l->item, &l->more) : -1;
    if (l->n < 0) {
        heap_release(HEAP_MAIL, l);
        return NULL;
    }
    return l;
}

// A walk through the saved list a line at a time, for one folder. The commands that look a folder
// up may be short of memory (a move has its connection open), so it takes 3 KB and keeps no
// reserve, and what it couldn't read is never taken for an absent list.
typedef struct {
    fs_file_t f;
    mail_flist_scan_t scan;
    size_t have, at;                            // buf[]'s bytes, and how many were used
    char buf[1024];                             // a line is at most MAIL_FLIST_LINE_MAX
    char shown[IMAP_TOKEN_MAX * 3 + 1];
    char mapped[MAIL_FOLDER_MAX + 1];
} walk_t;

typedef enum {
    WALK_LINE,                                  // a folder: *name (it->len bytes) and *it
    WALK_END,                                   // the whole list was read, and is one
    WALK_NONE,                                  // it isn't a list
    WALK_FAILED,                                // it couldn't be read
} walk_step_t;

static walk_step_t walk_next(walk_t *w, const char **name, mail_flist_item_t *it) {
    for (;;) {
        char *line = w->buf + w->at, *end = memchr(line, '\n', w->have - w->at);
        if (end) {
            w->at += (size_t)(end - line) + 1;
            if (!mail_flist_scan(&w->scan, line, (size_t)(end - line), it))
                return WALK_NONE;
            if (!it->len)
                continue;
            *name = line + it->off;
            return WALK_LINE;
        }
        memmove(w->buf, line, w->have - w->at);
        w->have -= w->at;
        w->at = 0;
        size_t got = 0;
        if (w->have == sizeof(w->buf))
            return WALK_NONE;                   // no line is that long
        if (fs_read(&w->f, w->buf + w->have, sizeof(w->buf) - w->have, &got) != FS_OK)
            return WALK_FAILED;
        if (!got)
            return w->have || !w->scan.header ? WALK_NONE : WALK_END;
        w->have += got;
    }
}

// NULL with *failed, or without (there is no list).
static walk_t *walk_open(const fs_cred_t *who, const mail_ref_t *ref, bool *failed) {
    char path[MAIL_SYNC_PATH_MAX];
    *failed = false;
    if (!mail_path(MAIL_P_STATE, ref, MAIL_FLIST_NAME, path, sizeof(path)))
        return NULL;
    walk_t *w = heap_alloc_in(HEAP_MAIL, HEAP_FAST, sizeof(*w));
    if (!w) {
        *failed = true;
        return NULL;
    }
    memset(w, 0, sizeof(*w));
    fs_err_t err = fs_open(&w->f, who, path, FS_O_READ);
    if (err == FS_OK)
        return w;
    *failed = !absent(err);
    heap_release(HEAP_MAIL, w);
    return NULL;
}

static void walk_close(walk_t *w) {
    fs_close(&w->f);
    heap_release(HEAP_MAIL, w);
}

__attribute__((noinline)) mail_standing_t mail_folder_standing(const fs_cred_t *who,
                                                               const mail_ref_t *ref,
                                                               const char *mapped, char *name,
                                                               size_t cap) {
    if (!mapped[0])
        return MAIL_FOLDER_LISTED;
    bool failed;
    walk_t *w = walk_open(who, ref, &failed);
    if (!w)
        return failed ? MAIL_FOLDER_UNREAD : MAIL_FOLDER_UNKNOWN;
    const char *at;
    mail_flist_item_t it;
    walk_step_t step;
    char found[IMAP_TOKEN_MAX + 1] = "";
    while ((step = walk_next(w, &at, &it)) == WALK_LINE)
        if (!found[0] && !(it.attrs & (IMAP_LIST_NOSELECT | IMAP_LIST_NONEXISTENT)) &&
            !mail_folder_map(at, it.len, it.delim, w->mapped, sizeof(w->mapped)) &&
            !strcmp(w->mapped, mapped))
            snprintf(found, sizeof(found), "%.*s", it.len, at);
    bool more = w->scan.more;
    walk_close(w);
    if (step != WALK_END)
        return step == WALK_FAILED ? MAIL_FOLDER_UNREAD : MAIL_FOLDER_UNKNOWN;
    if (!found[0])
        return more ? MAIL_FOLDER_UNKNOWN : MAIL_FOLDER_GONE;
    snprintf(name, cap, "%s", found);
    return MAIL_FOLDER_LISTED;
}

// The card name of the folder the server's saved list calls `folder`, or shows so: the one place
// the server's own delimiter is known. The server's name wins, as a shown one may be another's.
// WALK_LINE: it is there, `mapped` "" if the card can't keep its name. Else how the list ended.
static __attribute__((noinline)) walk_step_t listed(const fs_cred_t *who, const mail_ref_t *ref,
                                                    const char *folder, char *mapped, size_t cap) {
    bool failed, named = false, seen = false;
    walk_t *w = walk_open(who, ref, &failed);
    if (!w)
        return failed ? WALK_FAILED : WALK_NONE;
    const char *at;
    mail_flist_item_t it;
    walk_step_t step;
    size_t len = strlen(folder);
    while ((step = walk_next(w, &at, &it)) == WALK_LINE) {
        bool exact = !named && it.len == len && !memcmp(at, folder, len);
        if (exact || (!seen && !named &&
                      mail_folder_display(at, it.len, w->shown, sizeof(w->shown)) &&
                      !strcmp(w->shown, folder))) {
            if (mail_folder_map(at, it.len, it.delim, mapped, cap))
                mapped[0] = '\0';               // a name the card can't keep: never synced
            named = exact;
            seen = true;
        }
    }
    walk_close(w);
    return step == WALK_END && seen ? WALK_LINE : step;
}

// The folder's card name ("" for INBOX) from what the user typed: INBOX, a name as the server has
// it (modified UTF-7) or as shown (UTF-8), its levels as the saved folder list says, else with '/'
// or '.' between them, the first whose state file exists. On its own frame (noinline): its encoded name is
// off load()'s, which holds the state file's handle. Declared in mail_read.h for the reader.
__attribute__((noinline)) mail_find_t mail_folder_resolve(const fs_cred_t *who,
                                                          const mail_ref_t *ref, const char *folder,
                                                          char *mapped, size_t cap, char *state,
                                                          size_t state_cap) {
    if (!folder || !strcasecmp(folder, "INBOX")) {
        mapped[0] = '\0';
        return mail_path_folder(ref, "", NULL, 0, state, state_cap) && there(who, state)
                   ? MAIL_FIND_OK
                   : MAIL_FIND_NOT_SYNCED;
    }
    // A folder the list has is that one, synced or not: guessing on would find another ("a.b" not
    // synced yet, taken for "a/b").
    walk_step_t found = listed(who, ref, folder, mapped, cap);
    if (found == WALK_LINE)
        return mapped[0] && mail_path_folder(ref, mapped, NULL, 0, state, state_cap) &&
                       there(who, state)
                   ? MAIL_FIND_OK
                   : MAIL_FIND_NOT_SYNCED;
    if (found == WALK_FAILED) {
        mapped[0] = '\0';
        return MAIL_FIND_LIST_UNREAD;
    }
    char enc[IMAP_TOKEN_MAX + 1];
    const char *forms[2] = {folder, NULL};
    if (mutf7_encode(folder, strlen(folder), enc, sizeof(enc)) && strcmp(enc, folder))
        forms[1] = enc;
    static const char delims[] = {'/', '.'};
    for (size_t f = 0; f < 2 && forms[f]; f++)
        for (size_t d = 0; d < sizeof(delims); d++) {
            if (mail_folder_map(forms[f], strlen(forms[f]), delims[d], mapped, cap) || !mapped[0])
                continue;
            if (mail_path_folder(ref, mapped, NULL, 0, state, state_cap) && there(who, state))
                return MAIL_FIND_OK;
        }
    mapped[0] = '\0';
    return MAIL_FIND_NOT_SYNCED;
}

bool mail_folder_maildir(const mail_ref_t *ref, const char *mapped, char *out, size_t cap) {
    return mail_path(MAIL_P_MAILDIR, ref, mapped, out, cap);
}

typedef struct {
    const fs_cred_t *who;               // the account's owner's (mail_ref_t), for every read
    char account[MAIL_SPEC_MAX];        // as the shell typed it
    char maildir[MAIL_SYNC_PATH_MAX];
    char state[MAIL_SYNC_PATH_MAX];     // the state file (2d: what the changes work on)
    tzrule_t tz;
    uint32_t i;                         // records left to show (newest first)
    // `mail list` only (#961): <folder>.idx, open while the list walks it from its end (its UIDs
    // strictly increase, the list's decrease, so one pass serves the whole list), and the scan
    // of a message the index doesn't have.
    fs_file_t ix;
    bool ix_open;
    files_hold_t ix_hold;
    uint32_t ix_pos;                    // the next record to look at is ix_pos - 1
    uint32_t ix_last;                   // the last UID read (0: none yet)
    mail_hdr_scan_t scan;
    char piece[HEADER_PIECE];
    mail_fstate_t st;
    mail_rec_t recs[];
} list_job_t;

// Read and parse the folder's state into a new job (or a record for `mail read`). NULL after
// saying why.
static list_job_t *load(shell_t *sh, const char *cmd, const char *account, const char *folder) {
    mail_ref_t ref;
    if (!mail_ref_for(sh, cmd, account, &ref))
        return NULL;
    if (!sdcard_mount(sh)) {
        shell_job_failed(sh);
        return NULL;
    }
    const fs_cred_t *who = ref.who;
    char mapped[MAIL_FOLDER_MAX + 1], state[MAIL_SYNC_PATH_MAX];
    mail_find_t found = mail_folder_resolve(who, &ref, folder, mapped, sizeof(mapped), state,
                                            sizeof(state));
    if (found == MAIL_FIND_LIST_UNREAD) {
        shell_eprintf(sh, "%s: %s: %s\n", cmd, account, MAIL_LIST_UNREAD);
        shell_job_failed(sh);
        return NULL;
    }
    if (found != MAIL_FIND_OK) {
        shell_eprintf(sh, "%s: %s: %s hasn't been synced (mail sync %s%s%s)\n", cmd, account,
                      folder ? "that folder" : "INBOX", account, folder ? " " : "",
                      folder ? folder : "");
        shell_job_failed(sh);
        return NULL;
    }
    fs_file_t f;                            // where the FIL was
    fs_err_t err = fs_open(&f, who, state, FS_O_READ);
    if (err != FS_OK) {
        shell_eprintf(sh, "%s: the folder's state can't be read: %s\n", cmd, fs_strerror(err));
        shell_job_failed(sh);
        return NULL;
    }
    uint64_t size = fs_size(&f);
    // The directory is writable from any shell: a state file larger than any real one is refused
    // before anything is allocated for it.
    if (size > MAIL_STATE_FILE_MAX) {
        fs_close(&f);
        shell_eprintf(sh, "%s: the folder's state isn't valid (too large); sync it again\n", cmd);
        shell_job_failed(sh);
        return NULL;
    }
    uint32_t n = size >= MAIL_STATE_HEADER ? (uint32_t)((size - MAIL_STATE_HEADER) / 16) : 0;
    if (n > MAIL_STATE_MAX)
        n = MAIL_STATE_MAX;
    // Up to 67 KB at the largest cap, held while the listing drains: it leaves HEAP_RESERVE
    // free for SSH logins and TLS (#764).
    size_t need = sizeof(list_job_t) + n * sizeof(mail_rec_t) + (size_t)size;
    // Embeds a file handle, and the state file is read into it: FS_HEAP_FILES (#1166)
    list_job_t *j = heap_alloc_or_reclaim_in(HEAP_MAIL, FS_HEAP_FILES, need);
    if (j)
        memset(j, 0, need);
    else {
        fs_close(&f);
        shell_eprintf(sh, "%s: not enough free memory for the folder's state (%u KB needed, "
                          "%u KB free)\n", cmd,
                      (unsigned)((need + heap_reserve() + 1023) / 1024),   // the block takes both
                      (unsigned)(heap_free() / 1024));
        shell_job_failed(sh);
        return NULL;
    }
    uint8_t *raw = (uint8_t *)&j->recs[n];
    size_t got = 0;
    err = fs_read(&f, raw, (size_t)size, &got);
    fs_close(&f);
    if (err != FS_OK) {
        heap_release(HEAP_MAIL, j);
        shell_eprintf(sh, "%s: the folder's state can't be read: %s\n", cmd, fs_strerror(err));
        shell_job_failed(sh);
        return NULL;
    }
    j->st.cap = n;
    j->st.r = j->recs;
    if (mail_fstate_parse(raw, got, &j->st) != NULL) {
        // Another version of SOS's: a sync can't help, and its words say what does.
        const char *other = mail_fstate_refused(raw, got);
        heap_release(HEAP_MAIL, j);
        shell_eprintf(sh, "%s: %s\n", cmd,
                      other ? other : "the folder's state isn't valid; sync it again");
        shell_job_failed(sh);
        return NULL;
    }
    j->who = who;
    snprintf(j->account, sizeof(j->account), "%s", account);
    snprintf(j->state, sizeof(j->state), "%s", state);
    mail_folder_maildir(&ref, mapped, j->maildir, sizeof(j->maildir));
    j->tz = *tzshow_rule();     // the saved zone as the listing starts (UTC if none, #672)
    j->i = j->st.n;
    return j;
}

static bool msg_file(const list_job_t *j, const mail_rec_t *r, char *out, size_t cap) {
    return mail_rec_file(j->who, j->maildir, j->st.uidvalidity, r, out, cap);
}

// Cut s to at most `max` bytes on a UTF-8 character boundary.
static void cut(char *s, size_t max) {
    size_t n = strlen(s);
    if (n <= max)
        return;
    while (max > 0 && ((unsigned char)s[max] & 0xc0) == 0x80)
        max--;
    s[max] = '\0';
}

// The flags as the owner sees them: the server's, with a local change not yet pushed applied.
static unsigned seen_flags(const mail_rec_t *r) {
    return mail_change_seen_flags(r->flags, r->pending);
}

// Message n of the list (1 = the newest STORED one), or NULL.
static mail_rec_t *nth(list_job_t *j, unsigned long n) {
    for (uint32_t i = j->st.n; i-- > 0;)
        if ((j->st.r[i].state & MAIL_REC_STORED) && --n == 0)
            return &j->st.r[i];
    return NULL;
}

static uint32_t visible(const list_job_t *j) {
    uint32_t k = 0;
    for (uint32_t i = 0; i < j->st.n; i++)
        k += (j->st.r[i].state & MAIL_REC_STORED) != 0;
    return k;
}

static void index_close(list_job_t *j) {
    if (!j->ix_open)
        return;
    if (!files_card_changed(j->ix_hold))
        fs_close(&j->ix);                   // (another card's handle is just forgotten)
    j->ix_open = false;
    files_release(j->ix_hold);
}

// The folder's index for the list, if it is this folder's (its UIDVALIDITY, a size that matches
// its count). Without one every line comes from the message's file.
static void index_open(list_job_t *j) {
    char path[MAIL_SYNC_PATH_MAX];
    uint8_t h[MAIL_INDEX_HEADER];
    uint32_t uv = 0, n = 0;
    size_t got = 0;
    if (!mail_index_path(j->state, false, path, sizeof(path)) ||
        fs_open(&j->ix, j->who, path, FS_O_READ) != FS_OK)
        return;
    j->ix_open = true;
    j->ix_hold = files_hold();
    if (fs_read(&j->ix, h, sizeof(h), &got) != FS_OK || got != sizeof(h) ||
        mail_index_header_parse(h, &uv, &n) != NULL || uv != j->st.uidvalidity ||
        !mail_index_size_ok(fs_size(&j->ix), n)) {
        index_close(j);
        return;
    }
    j->ix_pos = n;
}


// Record r's summary from the index: 1 found, 0 not there, -1 not known yet (this step's reads
// are used up: ask again next step). A record that doesn't parse is skipped (its message is read
// from its file); UIDs that don't strictly increase end the index's use for the rest of the list.
static int index_find(list_job_t *j, const mail_rec_t *r, mail_summary_t *out) {
    if (j->ix_open && files_card_changed(j->ix_hold))
        index_close(j);
    for (unsigned reads = 0; j->ix_open && j->ix_pos > 0; reads++) {
        if (reads == INDEX_READS)
            return -1;
        uint8_t rec[MAIL_INDEX_RECORD];
        mail_index_rec_t x;
        size_t got = 0;
        if (fs_seek(&j->ix, MAIL_INDEX_HEADER + (uint64_t)(j->ix_pos - 1) * MAIL_INDEX_RECORD) !=
                FS_OK ||
            fs_read(&j->ix, rec, sizeof(rec), &got) != FS_OK || got != sizeof(rec)) {
            index_close(j);
            break;
        }
        if (mail_index_rec_parse(rec, &x) != NULL) {
            j->ix_pos--;
            continue;
        }
        if (j->ix_last && x.uid >= j->ix_last) {
            index_close(j);                 // not in order: not an index after all
            break;
        }
        if (x.uid < r->uid)
            return 0;                       // r has none; this one is a later line's
        j->ix_last = x.uid;
        j->ix_pos--;
        if (x.uid == r->uid) {
            *out = x.s;
            return 1;
        }
    }
    return 0;
}

// Record r's summary from its file, through the scan. False if it isn't on the card (or is
// empty): the list says so.
// The path and the file handle on their own frame (noinline), apart from list_line's fields
// (#500).
static __attribute__((noinline)) bool file_summary(list_job_t *j, const mail_rec_t *r,
                                                   mail_summary_t *out) {
    char path[MAIL_SYNC_PATH_MAX];
    fs_file_t f;                            // where the FIL was
    size_t total = 0;
    // Under its record's name, with no look at the card first (a list without an index does this
    // for every message); only when it isn't there, wherever a rename left undone has it.
    if (!mail_rec_path(j->maildir, j->st.uidvalidity, r, path, sizeof(path)))
        return false;
    fs_err_t err = fs_open(&f, j->who, path, FS_O_READ);
    if (err == FS_NOENT && msg_file(j, r, path, sizeof(path)))
        err = fs_open(&f, j->who, path, FS_O_READ);
    if (err != FS_OK)
        return false;
    mail_hdr_scan_init(&j->scan);
    while (!mail_hdr_scan_done(&j->scan)) {
        size_t n = 0;
        if (fs_read(&f, j->piece, sizeof(j->piece), &n) != FS_OK || n == 0)
            break;
        mail_hdr_scan_feed(&j->scan, j->piece, n);
        total += n;
    }
    fs_close(&f);
    if (!total)
        return false;
    mail_hdr_scan_finish(&j->scan);
    mail_summary_make(&j->scan, out);
    return true;
}

// One line of `mail list`: message `num`, from its summary (NULL: not on the card).
static __attribute__((noinline)) void list_line(shell_t *sh, const list_job_t *j,
                                                const mail_rec_t *r, unsigned long num,
                                                const mail_summary_t *s) {
    char date[16 + TZRULE_ABBR_MAX] = "-", from[MAIL_SUMMARY_FROM] = "",
         subject[MAIL_SUMMARY_SUBJ] = "";
    if (s && s->has_date) {
        static const char *const mon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                          "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
        timeconv_cal_t c;
        tzrule_local_t l = tzrule_at(&j->tz, s->date);
        timeconv_to_cal(s->date + l.offset, &c);
        snprintf(date, sizeof(date), "%s %2d %02d:%02d %s", mon[(c.month - 1) % 12],
                 c.day % 100, c.hour % 100, c.min % 100, l.abbr);   // named zone (#672)
    }
    if (s) {
        memcpy(from, s->from, sizeof(from));
        cut(from, 20);
        memcpy(subject, s->subject, sizeof(subject));
        cut(subject, 60);
    }
    unsigned fl = seen_flags(r);
    shell_printf(sh, "%4lu %c%c%c  %-19s  ", num, fl & IMAP_FLAG_SEEN ? ' ' : 'N',
                 fl & IMAP_FLAG_FLAGGED ? 'F' : ' ', fl & IMAP_FLAG_ANSWERED ? 'A' : ' ', date);
    put_out(sh, s ? from : "(not on the card)");
    size_t cols = 0;                    // characters, not bytes: a decoded name is UTF-8
    for (const char *c = from; *c; c++)
        cols += ((unsigned char)*c & 0xc0) != 0x80;
    shell_printf(sh, "%*s", (int)(22 - (cols < 22 ? cols : 22)), "");
    put_out(sh, subject);
    if (r->state & MAIL_REC_HEADER_ONLY)
        shell_printf(sh, "  [header only]");
    shell_printf(sh, "\n");
}

// One list line's bytes at most: number, flags and date (TZRULE_ABBR_MAX), the sender cut at 20
// bytes and the subject at 60 (termtext_filter() adds at most 3 to each), the padding, the
// header-only mark: under 200.
#define LIST_LINE_MAX 256

static bool list_step(shell_t *sh, void *arg, bool cancel) {
    list_job_t *j = arg;
    // A line at most: waits while there's no room for one (a slow client, a full ring into the
    // next command, a background job's held output), so nothing is cut or pushed out, and a
    // step that waits never hurries the main loop (#1079).
    if (!cancel && !shell_job_room(sh, LIST_LINE_MAX))
        return true;
    while (!cancel && j->i > 0 && !(j->st.r[j->i - 1].state & MAIL_REC_STORED))
        j->i--;                             // deleted or moved here: not listed
    if (cancel || j->i == 0) {
        if (!cancel && visible(j) == 0)
            shell_printf(sh, "no messages\n");
        index_close(j);
        heap_release(HEAP_MAIL, j);
        return false;
    }
    mail_rec_t *r = &j->st.r[j->i - 1];
    mail_summary_t s;
    int found = index_find(j, r, &s);
    if (found < 0) {
        shell_job_ready(sh);                // the index's reads go on next step
        return true;
    }
    j->i--;
    unsigned long num = 0;
    for (uint32_t i = j->i; i < j->st.n; i++)
        num += (j->st.r[i].state & MAIL_REC_STORED) != 0;
    bool have = found || file_summary(j, r, &s);
    list_line(sh, j, r, num, have ? &s : NULL);
    shell_job_ready(sh);                    // the next message is ready: no sleep (#1079)
    return true;
}

void mail_list_cmd(shell_t *sh, const char *account, const char *folder) {
    list_job_t *j = load(sh, "mail list", account, folder);
    if (!j)
        return;
    index_open(j);
    shell_run_job(sh, list_step, j);
}

// --- changes made here (2d, email-sync.md §6a): mail/change.c, with the lock ------------------------

// As the account's owner (j->who), for the folder as it was loaded: a folder
// another shell's sync resets between the load and the change refuses it, rather than the number
// resolved here naming another message.
// change.c loads the state itself, so *job gives back its records and the file's bytes first: one
// copy at a time (#1370). A record of it is gone from here on (copy what is needed before); its
// head stays, with the paths the change points to, until the caller releases *job.
static mail_change_t change_of(list_job_t **job) {
    list_job_t *j = *job;
    j->st.n = j->st.cap = 0;
    j->st.r = NULL;
    list_job_t *head = heap_realloc(HEAP_MAIL, j, sizeof(*j));
    if (head)                               // (never refused to a smaller block; else kept whole)
        *job = j = head;
    mail_change_t c = {.who = j->who, .maildir = j->maildir, .state_file = j->state,
                       .uidvalidity = j->st.uidvalidity};
    return c;
}

// Number argument to a message of the folder; NULL after saying why.
static mail_rec_t *message(shell_t *sh, const char *cmd, list_job_t *j, const char *number) {
    char *end;
    unsigned long n = strtoul(number, &end, 10);
    mail_rec_t *r = (*end || n == 0) ? NULL : nth(j, n);
    if (!r) {
        shell_eprintf(sh, "%s: no message %s (mail list shows them; the folder has %u)\n", cmd,
                      number, (unsigned)visible(j));
        shell_job_failed(sh);
    }
    return r;
}

static bool take_lock(shell_t *sh, const char *cmd) {
    if (mail_lock_take())
        return true;
    shell_eprintf(sh, "%s: busy: a mail command is running in another shell\n", cmd);
    shell_job_failed(sh);
    return false;
}

static bool said(shell_t *sh, const char *cmd, const char *why) {
    if (!why)
        return true;
    shell_eprintf(sh, "%s: %s\n", cmd, why);
    shell_job_failed(sh);
    return false;
}

// r's file into out, and whether only its header is stored. False after saying why.
static bool path_of(shell_t *sh, const char *cmd, const list_job_t *j, const mail_rec_t *r,
                    char *out, size_t cap, bool *header_only) {
    bool ok = msg_file(j, r, out, cap);
    if (!ok)
        said(sh, cmd, "the message's file name is too long");
    if (ok && header_only)
        *header_only = (r->state & MAIL_REC_HEADER_ONLY) != 0;
    return ok;
}

bool mail_msg_path(shell_t *sh, const char *cmd, const char *account, const char *number,
                   const char *folder, char *out, size_t cap, bool *header_only) {
    list_job_t *j = load(sh, cmd, account, folder);
    mail_rec_t *r = j ? message(sh, cmd, j, number) : NULL;
    bool ok = r && path_of(sh, cmd, j, r, out, cap, header_only);
    heap_release(HEAP_MAIL, j);                             // not kept under a render
    return ok;
}

bool mail_msg_path_uid(shell_t *sh, const char *cmd, const char *account, uint32_t uid,
                       const char *folder, char *out, size_t cap, bool *header_only) {
    list_job_t *j = load(sh, cmd, account, folder);
    mail_rec_t *r = j ? mail_fstate_find(&j->st, uid) : NULL;
    if (j && (!r || !(r->state & MAIL_REC_STORED))) {       // gone, deleted or moved: not on the card
        shell_eprintf(sh, "%s: no message with UID %lu on the card\n", cmd, (unsigned long)uid);
        shell_job_failed(sh);
        r = NULL;
    }
    bool ok = r && path_of(sh, cmd, j, r, out, cap, header_only);
    heap_release(HEAP_MAIL, j);
    return ok;
}

bool mail_msg_uid(shell_t *sh, const char *cmd, const char *account, const char *number,
                  const char *folder, uint32_t *uid, uint32_t *uidvalidity) {
    list_job_t *j = load(sh, cmd, account, folder);
    mail_rec_t *r = j ? message(sh, cmd, j, number) : NULL;
    if (r) {
        *uid = r->uid;
        *uidvalidity = j->st.uidvalidity;
    }
    heap_release(HEAP_MAIL, j);
    return r != NULL;
}

// Room to read a message, before the lock and the seen mark: the render's block, given back before
// the pager takes its own (mime_view.c), so the larger of the two. Each large block that is SRAM's
// keeps the reserve; with both in the PSRAM pool only the pager's state is asked for.
static const char *read_admission(bool render, bool pager, char *why, size_t cap) {
    size_t view = render ? mail_files_sram(mime_view_size()) : 0, state = 0, window = 0;
    if (pager)
        edit_view_file_need(&state, &window);
    size_t need = view ? view + heap_reserve() : 0;
    size_t after = state + (window ? window + heap_reserve() : 0);
    if (after > need)
        need = after;
    return need ? mail_admission(need, view > window ? view : window, "to read this message", why,
                                 cap) : NULL;
}

const char *mail_read_admission(char *why, size_t cap) {
    return read_admission(true, true, why, cap);
}

// The command's: with -r no render, in a line with stages no pager. The words on their own frame
// (noinline), off the command's.
static __attribute__((noinline)) bool read_admitted(shell_t *sh, bool raw) {
    bool line = shell_output_piped(sh) || sh->job.chain;
    char why[128];
    return said(sh, "mail read", read_admission(!raw, !line, why, sizeof(why)));
}

void mail_read_cmd(shell_t *sh, const char *account, const char *number, const char *folder,
                   bool raw) {
    // It shows the message in the pager, and its view file is the shell's (mime_view.c): not
    // two at once in one shell (docs/design/jobs.md).
    if (shell_in_background(sh)) {
        shell_eprintf(sh, "mail read: runs only in the foreground\n");
        shell_job_failed(sh);
        return;
    }
    if (!read_admitted(sh, raw) || !take_lock(sh, "mail read"))
        return;
    list_job_t *j = load(sh, "mail read", account, folder);
    mail_rec_t *r = j ? message(sh, "mail read", j, number) : NULL;
    char path[MAIL_SYNC_PATH_MAX];
    bool ok = r != NULL, header_only = false;
    if (ok) {
        mail_rec_t was = *r, now = was;                     // change_of() gives r back
        header_only = (was.state & MAIL_REC_HEADER_ONLY) != 0;
        if (!header_only && !(seen_flags(&was) & IMAP_FLAG_SEEN)) {     // read: \Seen
            // As the change marks it.
            now.pending = (uint16_t)(now.pending | IMAP_FLAG_SEEN | IMAP_FLAG_SEEN << 8);
            mail_change_t c = change_of(&j);
            const char *why = mail_change_flag(&c, was.uid, IMAP_FLAG_SEEN, true);
            // The message is shown all the same. Said before the pager takes the alternate
            // screen: the line is there when it closes (and at once in a line with stages).
            if (why)
                shell_eprintf(sh, "mail read: not marked seen: %s\n", why);
        }
        // Its file: under its new name, or the old one if the change didn't get as far as the
        // rename (mail_rec_file() looks for both).
        ok = msg_file(j, &now, path, sizeof(path));
    }
    heap_release(HEAP_MAIL, j);
    if (!ok) {
        mail_lock_release();
        return;
    }
    if (!raw) {
        mail_view_open(sh, path, header_only);              // takes the lock over (mime_view.h)
        return;
    }
    mail_lock_release();
    if (shell_output_piped(sh) || sh->job.chain) {  // -r in a line with stages: the text
        files_cat(sh, "mail read", path);
        return;
    }
    edit_view_file(sh, path, "mail read");                  // -r: as stored
}

void mail_flag_cmd(shell_t *sh, const char *account, const char *number, const char *what,
                   const char *folder) {
    static const struct {
        const char *word;
        unsigned flag;
        bool value;
    } words[] = {{"seen", IMAP_FLAG_SEEN, true}, {"unseen", IMAP_FLAG_SEEN, false},
                 {"flagged", IMAP_FLAG_FLAGGED, true}, {"unflagged", IMAP_FLAG_FLAGGED, false}};
    size_t w = 0;
    while (w < sizeof(words) / sizeof(words[0]) && strcmp(words[w].word, what) != 0)
        w++;
    if (w == sizeof(words) / sizeof(words[0])) {
        said(sh, "mail flag", "say seen, unseen, flagged or unflagged");
        return;
    }
    if (!take_lock(sh, "mail flag"))
        return;
    list_job_t *j = load(sh, "mail flag", account, folder);
    mail_rec_t *r = j ? message(sh, "mail flag", j, number) : NULL;
    if (r) {
        uint32_t uid = r->uid;
        mail_change_t c = change_of(&j);
        if (said(sh, "mail flag", mail_change_flag(&c, uid, words[w].flag, words[w].value)))
            shell_printf(sh, "mail: message %s %s; sent at the next sync\n", number, what);
    }
    heap_release(HEAP_MAIL, j);
    mail_lock_release();
}

// D-2d-1 asks first in Trash. What each shell's question is about: the message by its UID and
// the folder's UIDVALIDITY, not its number (another shell or a sync may renumber the list before
// the answer). One slot for a shell and the user it acts as: a question replaces only the last one of
// both, and one dropped without an answer leaves nothing held.
#define ASK_SLOTS (3 + SOS_SSH_MAX_SHELLS)      // the console, the SSH shells, 2 detached ones
static struct {
    const shell_t *sh;
    uint16_t asker;                             // as whom it asked: root's isn't the login's
    char account[MAIL_SPEC_MAX], folder[IMAP_TOKEN_MAX + 1];
    bool has_folder;
    uint32_t uid, uidvalidity;
} asks[ASK_SLOTS];

static int ask_slot(const shell_t *sh, bool take) {
    for (int i = 0; i < ASK_SLOTS; i++)
        if (asks[i].sh == sh && asks[i].asker == shell_uid(sh))
            return i;
    if (!take)
        return -1;
    for (int i = 0; i < ASK_SLOTS; i++)
        if (!asks[i].sh)
            return i;
    return 0;                               // all taken: the first one's question deletes nothing
}

static void delete_answer(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    int k = ask_slot(sh, false);
    bool yes = answer && (!strcmp(answer, "y") || !strcmp(answer, "yes"));
    if (k < 0 || !yes) {
        if (k >= 0)
            asks[k].sh = NULL;
        shell_printf(sh, "mail delete: nothing deleted\n");
        return;
    }
    asks[k].sh = NULL;
    if (!take_lock(sh, "mail delete"))
        return;
    list_job_t *j = load(sh, "mail delete", asks[k].account,
                         asks[k].has_folder ? asks[k].folder : NULL);
    if (j) {
        mail_change_t c = change_of(&j);
        if (said(sh, "mail delete",
                 mail_change_delete_permanent(&c, asks[k].uid, asks[k].uidvalidity)))
            shell_printf(sh, "mail: deleted here; deleted for good on the server at the next "
                             "sync\n");
    }
    heap_release(HEAP_MAIL, j);
    mail_lock_release();
}

static void delete_now(shell_t *sh, const char *account, const char *number, const char *folder) {
    if (!take_lock(sh, "mail delete"))
        return;
    list_job_t *j = load(sh, "mail delete", account, folder);
    mail_rec_t *r = j ? message(sh, "mail delete", j, number) : NULL;
    if (r && j->st.trash) {
        int k = ask_slot(sh, true);
        asks[k].sh = sh;
        asks[k].asker = shell_uid(sh);
        snprintf(asks[k].account, sizeof(asks[k].account), "%s", account);
        asks[k].has_folder = folder != NULL;
        snprintf(asks[k].folder, sizeof(asks[k].folder), "%s", folder ? folder : "");
        asks[k].uid = r->uid;
        asks[k].uidvalidity = j->st.uidvalidity;
        heap_release(HEAP_MAIL, j);
        mail_lock_release();
        shell_ask(sh, "This is the Trash: delete permanently (it can't be undone)? [y/N] ",
                  false, delete_answer, NULL);
        return;
    }
    if (r) {
        uint32_t uid = r->uid;
        mail_change_t c = change_of(&j);
        if (said(sh, "mail delete", mail_change_delete(&c, uid)))
            shell_printf(sh, "mail: message %s deleted here; moved to Trash at the next sync\n",
                         number);
    }
    heap_release(HEAP_MAIL, j);
    mail_lock_release();
}

void mail_delete_cmd(shell_t *sh, const char *account, const char *number, const char *folder) {
    delete_now(sh, account, number, folder);
}

// The folder's state with message `uid` in it, or NULL after saying why.
static list_job_t *move_load(shell_t *sh, const char *account, const char *folder, uint32_t uid,
                             uint32_t uidvalidity) {
    list_job_t *j = load(sh, "mail move", account, folder);
    if (j && !said(sh, "mail move", mail_change_refused(&j->st, uid, uidvalidity))) {
        heap_release(HEAP_MAIL, j);
        j = NULL;
    }
    return j;
}

bool mail_move_check(shell_t *sh, const char *account, const char *folder, uint32_t uid,
                     uint32_t uidvalidity) {
    list_job_t *j = move_load(sh, account, folder, uid, uidvalidity);
    heap_release(HEAP_MAIL, j);
    return j != NULL;
}

// `name`'s index in the account's targets file (mail/change.h), appended if new. False after saying
// why.
static __attribute__((noinline)) bool target_index(shell_t *sh, const char *account,
                                                   const char *name, unsigned *index) {
    mail_ref_t ref;
    char path[MAIL_SYNC_PATH_MAX];
    int at = -1;
    if (!mail_ref_for(sh, "mail move", account, &ref))
        return false;
    if (!said(sh, "mail move", mail_path(MAIL_P_STATE, &ref, "folders", path, sizeof(path))
                                   ? mail_targets_add(ref.who, path, name, &at, NULL, NULL)
                                   : "the path is too long"))
        return false;
    *index = (unsigned)at;
    return true;
}

bool mail_move_local(shell_t *sh, const char *account, const char *folder, uint32_t uid,
                     uint32_t uidvalidity, const char *target) {
    list_job_t *j = move_load(sh, account, folder, uid, uidvalidity);
    bool ok = false;
    if (j) {
        mail_change_t c = change_of(&j);    // the state given back: the change reads it again
        c.uidvalidity = uidvalidity;        // the folder as it was when the message was chosen
        unsigned index;
        ok = target_index(sh, account, target, &index) &&
             said(sh, "mail move", mail_change_move(&c, uid, index));
    }
    heap_release(HEAP_MAIL, j);
    return ok;
}
