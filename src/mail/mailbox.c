// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The reader's view of a folder (see mailbox.h), through the file layer as the caller's cred.

#include "mail/mailbox.h"

#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "edit/list.h"
#include "fs/fs.h"
#include "mail/change.h"
#include "mail/imap.h"
#include "mail/index.h"
#include "mail/limit.h"
#include "mail/maildir.h"
#include "mail/state.h"
#include "mail/sync.h"
#include "time/timeconv.h"
#include "time/tzrule.h"
#include "time/tzshow.h"

#define PIECE 4096                  // the state file is read in pieces of this many bytes

_Static_assert(PIECE % MAIL_STATE_RECORD == 0, "a piece holds whole state records");
_Static_assert(MAILBOX_KEEP_MIN == LIST_SCAN_ROWS, "the fewest kept is what a search reads at once");
_Static_assert(MAILBOX_KEEP_MAX >= SCREEN_ROWS_MAX - 1 + MAILBOX_WINDOW_SLACK,
               "the most kept is every row of a frame and the rows around them");

// The summaries kept: one block, this at its start and then the three arrays, `keep` entries
// each (cache_bytes()).
typedef struct {
    mail_summary_t *s;
    uint32_t *uid;                          // descending, as the rows were
    uint8_t *found;                         // the index had a record (else s[] is blank)
} cache_t;

#define CACHE_HEAD ((sizeof(cache_t) + 7u) & ~(size_t)7)    // the summaries hold an int64_t

static size_t keep_of(size_t keep) {
    return keep < MAILBOX_KEEP_MIN ? MAILBOX_KEEP_MIN : keep > MAILBOX_KEEP_MAX ? MAILBOX_KEEP_MAX
                                                                                 : keep;
}

static size_t cache_bytes(size_t keep) {
    return CACHE_HEAD + keep * (sizeof(mail_summary_t) + sizeof(uint32_t) + sizeof(uint8_t));
}

struct mailbox {
    const fs_cred_t *who;
    char maildir[MAIL_SYNC_PATH_MAX];
    char state[MAIL_SYNC_PATH_MAX];
    mailbox_result_t status;
    tzrule_t tz;                            // the saved zone when the state was last read
    mail_fstate_t st;                       // st.r is recs
    uint32_t rows_n;
    uint32_t *tags;                         // UIDs, rising (MAIL_STATE_MAX at most); NULL: none
    uint32_t tags_n;
    uint32_t tags_uv;                       // the UIDVALIDITY they were made under
    uint32_t *match;                        // the limit's UIDs, falling (likewise); NULL: no limit
    uint32_t match_n;
    uint32_t match_uv;
    char limit[MAIL_LIMIT_MAX + 1];
    bool limit_reads;                       // it has words the summaries are read for
    bool looking;                           // match[] is being made: the rows don't go by it yet
    uint32_t look_i;                        // records still to look at: recs[0 .. look_i)
    uint32_t look_at, look_none;            // messages looked at; those without a summary
    uint32_t all_n;                         // the rows there would be without a limit
    uint32_t unread;                        // STORED records not seen (make_rows())
    uint32_t keep;                          // entries the cache has room for
    uint32_t cached;                        // entries of cache->uid in use
    uint32_t newmap_n;                      // pairs of newmap[] in use (when newmap_built)
    bool newmap_built;                      // the .idx.new has been read since the last drop
    mail_rec_t *recs;
    uint16_t *rows;                         // record indexes, newest first
    cache_t *cache;
    mail_index_map_t *newmap;               // the .idx.new's UIDs by position, sorted by UID
    fs_file_t f;                            // open only inside a call
    uint8_t piece[PIECE];
};

size_t mailbox_open_need(size_t keep) {
    size_t bulk = MAIL_STATE_MAX * (sizeof(mail_rec_t) + sizeof(uint16_t) + sizeof(mail_index_map_t)) +
                  cache_bytes(keep_of(keep));
    size_t sram = 0;
    if (FS_HEAP_FILES == HEAP_BULK)
        bulk += sizeof(mailbox_t);
    else
        sram += sizeof(mailbox_t);
    return sram + heap_bulk_sram(bulk) + heap_reserve();
}

// --- the state ---------------------------------------------------------------------------------

static bool is_row(const mail_rec_t *r) {
    return (r->state & (MAIL_REC_STORED | MAIL_REC_DELETE | MAIL_REC_MOVE)) || r->state == 0;
}

// Forget what was read from the index files: the summaries, and the .idx.new's map.
static void forget(mailbox_t *mb) {
    mb->cached = 0;
    mb->newmap_built = false;
    mb->newmap_n = 0;
}

static void tags_drop(mailbox_t *mb) {
    heap_release(HEAP_MAIL, mb->tags);
    mb->tags = NULL;
    mb->tags_n = 0;
}

static void limit_drop(mailbox_t *mb) {
    heap_release(HEAP_MAIL, mb->match);
    mb->match = NULL;
    mb->match_n = 0;
    mb->limit[0] = '\0';
    mb->looking = false;
}

// Empty the list (the blocks stay).
static void clear(mailbox_t *mb, mailbox_result_t why) {
    mb->st.n = 0;
    mb->st.uidvalidity = 0;
    mb->st.trash = false;
    mb->rows_n = 0;
    mb->all_n = 0;
    mb->unread = 0;
    forget(mb);
    mb->status = why;
}

static void make_rows(mailbox_t *mb) {
    uint32_t m = 0;                         // both fall: the matches are passed as the records are
    mb->rows_n = 0;
    mb->all_n = 0;
    mb->unread = 0;
    for (uint32_t i = mb->st.n; i-- > 0;) {
        const mail_rec_t *r = &mb->recs[i];
        while (m < mb->match_n && mb->match[m] > r->uid)
            m++;
        if (is_row(r)) {
            mb->all_n++;
            if (!mb->match || (m < mb->match_n && mb->match[m] == r->uid))
                mb->rows[mb->rows_n++] = (uint16_t)i;
        }
        if ((r->state & MAIL_REC_STORED) &&
            !(mail_change_seen_flags(r->flags, r->pending) & IMAP_FLAG_SEEN))
            mb->unread++;
    }
}

// The records, read in pieces into recs[] (no copy of the file's bytes).
static mailbox_result_t read_state(mailbox_t *mb) {
    uint32_t old_uv = mb->st.uidvalidity;
    if (mb->looking)
        limit_drop(mb);                     // it went by the records as they were
    mb->st.n = 0;
    mb->rows_n = 0;
    fs_err_t err = fs_open(&mb->f, mb->who, mb->state, FS_O_READ);
    if (err != FS_OK) {
        clear(mb, err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR ? MAILBOX_NOT_SYNCED
                                                                          : MAILBOX_UNREADABLE);
        return mb->status;
    }
    uint64_t size = fs_size(&mb->f);
    mailbox_result_t res = MAILBOX_OK;
    uint32_t count = 0;
    size_t got = 0;
    // The first bytes before the size is judged: another version's state may be of any size.
    if (size >= 8 && fs_read(&mb->f, mb->piece, MAIL_STATE_HEADER, &got) != FS_OK)
        res = MAILBOX_UNREADABLE;
    else if (mail_fstate_refused(mb->piece, got))
        res = MAILBOX_OTHER;
    else if (size < MAIL_STATE_HEADER || size > MAIL_STATE_FILE_MAX ||
             (size - MAIL_STATE_HEADER) % MAIL_STATE_RECORD != 0)
        res = MAILBOX_INVALID;
    else if (got != MAIL_STATE_HEADER)
        res = MAILBOX_UNREADABLE;
    else if (mail_fstate_header(mb->piece, &mb->st, &count) != NULL ||
             size != MAIL_STATE_HEADER + (uint64_t)count * MAIL_STATE_RECORD)
        res = MAILBOX_INVALID;
    uint32_t last = 0;
    while (res == MAILBOX_OK && mb->st.n < count) {
        uint32_t want = count - mb->st.n;
        if (want > PIECE / MAIL_STATE_RECORD)
            want = PIECE / MAIL_STATE_RECORD;
        if (fs_read(&mb->f, mb->piece, (size_t)want * MAIL_STATE_RECORD, &got) != FS_OK ||
            got != (size_t)want * MAIL_STATE_RECORD) {
            res = MAILBOX_UNREADABLE;
            break;
        }
        for (uint32_t k = 0; k < want; k++) {
            mail_rec_t *r = &mb->recs[mb->st.n];
            if (mail_fstate_record(mb->piece + (size_t)k * MAIL_STATE_RECORD, &mb->st, last, r)) {
                res = MAILBOX_INVALID;
                break;
            }
            last = r->uid;
            mb->st.n++;
        }
    }
    fs_close(&mb->f);
    if (res != MAILBOX_OK) {
        clear(mb, res);
        return res;
    }
    mb->status = MAILBOX_OK;
    if (mb->st.uidvalidity != old_uv) {
        forget(mb);                         // another folder's UIDs: its summaries are not these
        if (mb->tags_uv != mb->st.uidvalidity)
            tags_drop(mb);
        if (mb->match_uv != mb->st.uidvalidity)
            limit_drop(mb);
    }
    make_rows(mb);
    mb->tz = *tzshow_rule();
    return MAILBOX_OK;
}

mailbox_result_t mailbox_open(mailbox_t **out, const fs_cred_t *who, const char *maildir,
                              const char *state_file, size_t keep) {
    *out = NULL;
    keep = keep_of(keep);
    if (strlen(maildir) >= MAIL_SYNC_PATH_MAX || strlen(state_file) >= MAIL_SYNC_PATH_MAX)
        return MAILBOX_BAD_PATH;
    mailbox_t *mb = heap_alloc_or_reclaim_in(HEAP_MAIL, FS_HEAP_FILES, sizeof(*mb));
    mail_rec_t *recs = heap_alloc_or_reclaim_in(HEAP_MAIL, HEAP_BULK,
                                                MAIL_STATE_MAX * sizeof(mail_rec_t));
    uint16_t *rows = heap_alloc_or_reclaim_in(HEAP_MAIL, HEAP_BULK,
                                              MAIL_STATE_MAX * sizeof(uint16_t));
    cache_t *cache = heap_alloc_or_reclaim_in(HEAP_MAIL, HEAP_BULK, cache_bytes(keep));
    mail_index_map_t *newmap = heap_alloc_or_reclaim_in(HEAP_MAIL, HEAP_BULK,
                                                        MAIL_STATE_MAX * sizeof(*newmap));
    if (!mb || !recs || !rows || !cache || !newmap) {
        heap_release(HEAP_MAIL, newmap);
        heap_release(HEAP_MAIL, mb);
        heap_release(HEAP_MAIL, recs);
        heap_release(HEAP_MAIL, rows);
        heap_release(HEAP_MAIL, cache);
        return MAILBOX_NO_MEMORY;
    }
    memset(mb, 0, sizeof(*mb));
    mb->who = who;
    snprintf(mb->maildir, sizeof(mb->maildir), "%s", maildir);
    snprintf(mb->state, sizeof(mb->state), "%s", state_file);
    mb->recs = recs;
    mb->rows = rows;
    cache->s = (mail_summary_t *)(void *)((uint8_t *)cache + CACHE_HEAD);
    cache->uid = (uint32_t *)(void *)(cache->s + keep);
    cache->found = (uint8_t *)(cache->uid + keep);
    mb->cache = cache;
    mb->keep = (uint32_t)keep;
    mb->newmap = newmap;
    mb->st.r = recs;
    mb->st.cap = MAIL_STATE_MAX;
    *out = mb;
    return read_state(mb);
}

mailbox_result_t mailbox_reload(mailbox_t *mb) {
    return read_state(mb);
}

mailbox_result_t mailbox_retarget(mailbox_t *mb, const char *maildir, const char *state_file) {
    if (strlen(maildir) >= MAIL_SYNC_PATH_MAX || strlen(state_file) >= MAIL_SYNC_PATH_MAX)
        return MAILBOX_BAD_PATH;
    snprintf(mb->maildir, sizeof(mb->maildir), "%s", maildir);
    snprintf(mb->state, sizeof(mb->state), "%s", state_file);
    forget(mb);
    tags_drop(mb);
    limit_drop(mb);
    return read_state(mb);
}

void mailbox_close(mailbox_t *mb) {
    if (!mb)
        return;
    heap_release(HEAP_MAIL, mb->recs);
    heap_release(HEAP_MAIL, mb->rows);
    heap_release(HEAP_MAIL, mb->cache);
    heap_release(HEAP_MAIL, mb->newmap);
    heap_release(HEAP_MAIL, mb->tags);
    heap_release(HEAP_MAIL, mb->match);
    heap_release(HEAP_MAIL, mb);
}

mailbox_result_t mailbox_status(const mailbox_t *mb) {
    return mb->status;
}

uint32_t mailbox_uidvalidity(const mailbox_t *mb) {
    return mb->st.uidvalidity;
}

const char *mailbox_maildir(const mailbox_t *mb) {
    return mb->maildir;
}

const char *mailbox_state_file(const mailbox_t *mb) {
    return mb->state;
}

bool mailbox_is_trash(const mailbox_t *mb) {
    return mb->st.trash;
}

// --- rows ----------------------------------------------------------------------------------------

static const mail_rec_t *rec_of(const mailbox_t *mb, size_t row) {
    return row < mb->rows_n ? &mb->recs[mb->rows[row]] : NULL;
}

size_t mailbox_rows(const mailbox_t *mb) {
    return mb->rows_n;
}

uint32_t mailbox_uid(const mailbox_t *mb, size_t row) {
    const mail_rec_t *r = rec_of(mb, row);
    return r ? r->uid : 0;
}

// The first row whose UID is at most `uid` (mailbox_rows() if none).
static size_t row_at(const mailbox_t *mb, uint32_t uid) {
    size_t lo = 0, hi = mb->rows_n;                 // the UIDs fall from row 0
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (mb->recs[mb->rows[mid]].uid > uid)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

bool mailbox_find(const mailbox_t *mb, uint32_t uid, size_t *row) {
    size_t at = row_at(mb, uid);
    if (at >= mb->rows_n || mb->recs[mb->rows[at]].uid != uid)
        return false;
    *row = at;
    return true;
}

size_t mailbox_near(const mailbox_t *mb, uint32_t uid) {
    size_t at = row_at(mb, uid);
    return at < mb->rows_n ? at : mb->rows_n ? mb->rows_n - 1 : 0;
}

// The record of message `uid`, whether it is a row or not; NULL if there is none.
static const mail_rec_t *rec_find(const mailbox_t *mb, uint32_t uid) {
    uint32_t lo = 0, hi = mb->st.n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (mb->recs[mid].uid < uid)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < mb->st.n && mb->recs[lo].uid == uid ? &mb->recs[lo] : NULL;
}

size_t mailbox_all(const mailbox_t *mb) {
    return mb->all_n;
}

size_t mailbox_newer(const mailbox_t *mb, uint32_t uid) {
    size_t n = 0;
    for (uint32_t i = mb->st.n; i > 0 && mb->recs[i - 1].uid > uid; i--)
        n += is_row(&mb->recs[i - 1]);
    return n;
}

uint32_t mailbox_newest(const mailbox_t *mb) {
    for (uint32_t i = mb->st.n; i-- > 0;)
        if (is_row(&mb->recs[i]))
            return mb->recs[i].uid;
    return 0;
}

bool mailbox_here(const mailbox_t *mb, uint32_t uid, unsigned *flags) {
    const mail_rec_t *r = rec_find(mb, uid);
    if (!r || !(r->state & MAIL_REC_STORED))
        return false;
    *flags = mail_change_seen_flags(r->flags, r->pending);
    return true;
}

unsigned mailbox_flags(const mailbox_t *mb, size_t row) {
    const mail_rec_t *r = rec_of(mb, row);
    return r ? mail_change_seen_flags(r->flags, r->pending) : 0;
}

bool mailbox_deleted(const mailbox_t *mb, size_t row) {
    const mail_rec_t *r = rec_of(mb, row);
    return r && (r->state & MAIL_REC_DELETE);
}

bool mailbox_moved(const mailbox_t *mb, size_t row) {
    const mail_rec_t *r = rec_of(mb, row);
    return r && (r->state & MAIL_REC_MOVE);
}

bool mailbox_header_only(const mailbox_t *mb, size_t row) {
    const mail_rec_t *r = rec_of(mb, row);
    return r && (r->state & MAIL_REC_STORED) && (r->state & MAIL_REC_HEADER_ONLY);
}

bool mailbox_on_card(const mailbox_t *mb, size_t row) {
    const mail_rec_t *r = rec_of(mb, row);
    return r && (r->state & MAIL_REC_STORED);
}

size_t mailbox_first_unread(const mailbox_t *mb) {
    for (size_t i = 0; i < mb->rows_n; i++)
        if (!(mailbox_flags(mb, i) & IMAP_FLAG_SEEN) && !mailbox_deleted(mb, i) &&
            !mailbox_moved(mb, i))
            return i;
    return 0;
}

size_t mailbox_unread(const mailbox_t *mb) {
    return mb->unread;
}

unsigned mailbox_attr(const mailbox_t *mb, size_t row) {
    unsigned a = 0;
    if (!(mailbox_flags(mb, row) & IMAP_FLAG_SEEN))
        a |= LIST_BOLD;
    if (mailbox_deleted(mb, row) || mailbox_moved(mb, row))
        a |= LIST_DIM;
    return a;
}

// The place of `uid` among the tags: where it is, or where it goes.
static uint32_t tag_at(const mailbox_t *mb, uint32_t uid) {
    uint32_t lo = 0, hi = mb->tags_n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (mb->tags[mid] < uid)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

bool mailbox_tagged(const mailbox_t *mb, uint32_t uid) {
    uint32_t at = tag_at(mb, uid);
    return uid && at < mb->tags_n && mb->tags[at] == uid;
}

bool mailbox_tag(mailbox_t *mb, uint32_t uid, bool on) {
    uint32_t at = tag_at(mb, uid);
    bool is = at < mb->tags_n && mb->tags[at] == uid;
    if (!uid || is == on || (on && mb->tags_n == MAIL_STATE_MAX))
        return is == on;
    if (!mb->tags &&
        !(mb->tags = heap_alloc_or_reclaim_in(HEAP_MAIL, HEAP_BULK,
                                              MAIL_STATE_MAX * sizeof(uint32_t))))
        return false;
    mb->tags_uv = mb->st.uidvalidity;
    size_t after = (mb->tags_n - at - (on ? 0 : 1)) * sizeof(mb->tags[0]);
    if (on) {
        memmove(&mb->tags[at + 1], &mb->tags[at], after);
        mb->tags[at] = uid;
        mb->tags_n++;
    } else {
        memmove(&mb->tags[at], &mb->tags[at + 1], after);
        if (!--mb->tags_n)
            tags_drop(mb);
    }
    return true;
}

size_t mailbox_tags(const mailbox_t *mb, const uint32_t **uids) {
    if (uids)
        *uids = mb->tags;
    return mb->tags_n;
}

void mailbox_tags_clear(mailbox_t *mb) {
    tags_drop(mb);
}

void mailbox_tags_trim(mailbox_t *mb) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < mb->tags_n; i++) {
        const mail_rec_t *r = rec_find(mb, mb->tags[i]);
        if (r && is_row(r))
            mb->tags[n++] = mb->tags[i];
    }
    mb->tags_n = n;
    if (!n)
        tags_drop(mb);
}

bool mailbox_msg_path(const mailbox_t *mb, uint32_t uid, char *out, size_t cap) {
    const mail_rec_t *r = rec_find(mb, uid);
    return r && mail_rec_file(mb->who, mb->maildir, mb->st.uidvalidity, r, out, cap);
}

// --- summaries -----------------------------------------------------------------------------------

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

// Where UID uid is in the cache (it falls from entry 0), or -1.
static int cache_find(const mailbox_t *mb, uint32_t uid) {
    int lo = 0, hi = (int)mb->cached;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (mb->cache->uid[mid] > uid)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < (int)mb->cached && mb->cache->uid[lo] == uid ? lo : -1;
}

bool mailbox_row_cached(const mailbox_t *mb, size_t row) {
    return row < mb->rows_n && cache_find(mb, mailbox_uid(mb, row)) >= 0;
}

void mailbox_drop_summaries(mailbox_t *mb) {
    forget(mb);
}

typedef enum {
    IDX_OURS,
    IDX_NOT_OURS,                           // a header that isn't this folder's, or a size that
                                            // doesn't match: no index
    IDX_CARD,                               // the card couldn't be read
} idx_check_t;

// The index of the folder, opened in mb->f, as this folder's: its header and size. The count.
static idx_check_t index_check(mailbox_t *mb, uint32_t *count) {
    size_t got = 0;
    uint32_t uv = 0;
    if (fs_size(&mb->f) < MAIL_INDEX_HEADER)
        return IDX_NOT_OURS;
    if (fs_read(&mb->f, mb->piece, MAIL_INDEX_HEADER, &got) != FS_OK || got != MAIL_INDEX_HEADER)
        return IDX_CARD;
    return mail_index_header_parse(mb->piece, &uv, count) == NULL &&
                   uv == mb->st.uidvalidity && mail_index_size_ok(fs_size(&mb->f), *count)
               ? IDX_OURS
               : IDX_NOT_OURS;
}

// The index position of the first record whose UID is at least `uid` (the count if none): one
// 4-byte read per step. A record whose bytes don't parse is read as what it says; the pass that
// follows checks the order. False if the card can't be read.
static bool index_seek(mailbox_t *mb, uint32_t count, uint32_t uid, uint32_t *pos) {
    uint32_t lo = 0, hi = count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        size_t got = 0;
        if (fs_seek(&mb->f, MAIL_INDEX_HEADER + (uint64_t)mid * MAIL_INDEX_RECORD) != FS_OK ||
            fs_read(&mb->f, mb->piece, 4, &got) != FS_OK || got != 4)
            return false;
        if (get32(mb->piece) < uid)
            lo = mid + 1;
        else
            hi = mid;
    }
    *pos = lo;
    return true;
}

// Fill cache entries 0..n-1 (UIDs set, found cleared) from the index records from `pos` up to
// the newest UID: each record goes to the entry of its UID, if there is one. UIDs that don't
// strictly increase make the whole index void (all rows with no summary). False if the card
// can't be read.
static bool index_fill(mailbox_t *mb, uint32_t count, uint32_t pos, unsigned n) {
    cache_t *c = mb->cache;
    if (n == 0 || n > mb->keep)
        return true;
    uint32_t newest = c->uid[0], last = 0;
    int k = (int)n - 1;                     // the oldest entry not yet passed
    while (pos < count && k >= 0) {
        uint32_t want = count - pos;
        if (want > PIECE / MAIL_INDEX_RECORD)
            want = PIECE / MAIL_INDEX_RECORD;
        size_t got = 0;
        if (fs_seek(&mb->f, MAIL_INDEX_HEADER + (uint64_t)pos * MAIL_INDEX_RECORD) != FS_OK ||
            fs_read(&mb->f, mb->piece, (size_t)want * MAIL_INDEX_RECORD, &got) != FS_OK ||
            got != (size_t)want * MAIL_INDEX_RECORD)
            return false;
        for (uint32_t i = 0; i < want; i++) {
            const uint8_t *p = mb->piece + (size_t)i * MAIL_INDEX_RECORD;
            uint32_t uid = get32(p);
            if (uid <= last) {              // not in order: not an index after all
                memset(c->found, 0, mb->keep);
                return true;
            }
            last = uid;
            if (uid > newest)
                return true;
            while (k >= 0 && c->uid[k] < uid)
                k--;                        // no record for these
            mail_index_rec_t x;
            if (k >= 0 && c->uid[k] == uid && mail_index_rec_parse(p, &x) == NULL) {
                c->s[k] = x.s;
                c->found[k] = 1;
                k--;
            }
        }
        pos += want;
    }
    return true;
}

// What the .idx has for the cache's entries (their UIDs set, found cleared): the header and
// size are checked, then one binary search and a sequential read. Nothing it holds is trusted
// beyond that: a file that is not this folder's, or whose UIDs don't increase, gives no
// summaries, and a record is used only if it parses and names the entry's UID. False if the
// card couldn't be read.
static bool read_idx(mailbox_t *mb, unsigned cnt) {
    char path[MAIL_SYNC_PATH_MAX];
    if (cnt == 0 || cnt > mb->keep || !mail_index_path(mb->state, false, path, sizeof(path)))
        return true;
    fs_err_t err = fs_open(&mb->f, mb->who, path, FS_O_READ);
    if (err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR)
        return true;                        // no index: rows with no summary
    if (err != FS_OK)
        return false;
    uint32_t count = 0, pos = 0;
    bool ok = true;
    idx_check_t is = index_check(mb, &count);
    if (is == IDX_CARD)
        ok = false;
    else if (is == IDX_OURS)
        ok = index_seek(mb, count, mb->cache->uid[cnt - 1], &pos) &&
             index_fill(mb, count, pos, cnt);
    fs_close(&mb->f);
    return ok;
}

// The .idx.new a sync leaves when it stopped before its index pass (it is merged into the .idx
// only at the end of one): the records of the newest messages, newest first, not sorted, the last
// maybe cut short. Read once, whole, into a map of UIDs to positions (a UID that came twice keeps
// its later record); each record that parses goes in.
static bool new_map(mailbox_t *mb) {
    mb->newmap_n = 0;
    uint32_t uv = 0, count = 0;
    size_t got = 0;
    if (fs_size(&mb->f) < MAIL_INDEX_HEADER)
        return true;                        // not a file of ours: no records
    if (fs_read(&mb->f, mb->piece, MAIL_INDEX_HEADER, &got) != FS_OK ||
        got != MAIL_INDEX_HEADER)
        return false;
    // A .idx.new's count is 0 (index.h): another value is a file the sync discards, so it is not read.
    if (mail_index_header_parse(mb->piece, &uv, &count) != NULL || uv != mb->st.uidvalidity ||
        count != 0)
        return true;                        // not this folder's: no records
    uint32_t total = mail_index_new_count(fs_size(&mb->f)), n = 0;
    for (uint32_t pos = 0; pos < total;) {
        uint32_t want = total - pos;
        if (want > PIECE / MAIL_INDEX_RECORD)
            want = PIECE / MAIL_INDEX_RECORD;
        if (fs_seek(&mb->f, MAIL_INDEX_HEADER + (uint64_t)pos * MAIL_INDEX_RECORD) != FS_OK ||
            fs_read(&mb->f, mb->piece, (size_t)want * MAIL_INDEX_RECORD, &got) != FS_OK ||
            got != (size_t)want * MAIL_INDEX_RECORD)
            return false;
        for (uint32_t i = 0; i < want; i++) {
            mail_index_rec_t x;
            if (mail_index_rec_parse(mb->piece + (size_t)i * MAIL_INDEX_RECORD, &x) == NULL)
                mb->newmap[n++] = (mail_index_map_t){.uid = x.uid, .pos = pos + i};
        }
        pos += want;
    }
    mb->newmap_n = mail_index_map_sort(mb->newmap, n);
    return true;
}

// The entries still without a summary from the .idx.new. False if the card couldn't be read.
static bool read_new(mailbox_t *mb, unsigned cnt) {
    cache_t *c = mb->cache;
    if (cnt == 0 || cnt > mb->keep)
        return true;
    bool missing = false;
    for (unsigned k = 0; k < cnt && !missing; k++)
        missing = !c->found[k];
    if (!missing || (mb->newmap_built && mb->newmap_n == 0))
        return true;
    char path[MAIL_SYNC_PATH_MAX];
    if (!mail_index_path(mb->state, true, path, sizeof(path)))
        return true;
    fs_err_t err = fs_open(&mb->f, mb->who, path, FS_O_READ);
    if (err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR) {
        mb->newmap_built = true;            // none (a sync that finished merges and removes it)
        mb->newmap_n = 0;
        return true;
    }
    if (err != FS_OK)
        return false;
    bool ok = mb->newmap_built || new_map(mb);
    if (ok)
        mb->newmap_built = true;
    for (unsigned k = 0; ok && k < cnt; k++) {
        const mail_index_map_t *m = c->found[k] ? NULL
                                    : mail_index_map_find(mb->newmap, mb->newmap_n, c->uid[k]);
        size_t got = 0;
        mail_index_rec_t x;
        if (!m)
            continue;
        if (fs_seek(&mb->f, MAIL_INDEX_HEADER + (uint64_t)m->pos * MAIL_INDEX_RECORD) != FS_OK ||
            fs_read(&mb->f, mb->piece, MAIL_INDEX_RECORD, &got) != FS_OK ||
            got != MAIL_INDEX_RECORD) {
            ok = false;
        } else if (mail_index_rec_parse(mb->piece, &x) == NULL && x.uid == c->uid[k]) {
            c->s[k] = x.s;
            c->found[k] = 1;
        }
    }
    fs_close(&mb->f);
    return ok;
}

// The summaries of the first `cnt` UIDs of the cache, falling, read. False, with none cached, if the
// card couldn't be.
static bool fill_cache(mailbox_t *mb, size_t cnt) {
    memset(mb->cache->found, 0, cnt);
    mb->cached = (uint32_t)cnt;
    bool ok = read_idx(mb, (unsigned)cnt) && read_new(mb, (unsigned)cnt);
    if (!ok)
        mb->cached = 0;
    return ok;
}

bool mailbox_window(mailbox_t *mb, size_t first, size_t n) {
    if (first >= mb->rows_n)
        return true;
    if (n > mb->keep)
        n = mb->keep;                       // (a caller that kept its promise never asks for more)
    if (n > mb->rows_n - first)
        n = mb->rows_n - first;
    bool all = true;
    for (size_t i = 0; i < n && all; i++)
        all = cache_find(mb, mailbox_uid(mb, first + i)) >= 0;
    if (all)
        return true;
    // The cache takes the rows asked for and MAILBOX_WINDOW_SLACK more when there are that many
    // (and room for them), the ones asked for in the middle, so the next few rows of a scroll
    // are here too. Not for a search step's rows: a search moves on by whole steps, so the rows
    // around one would be read for nothing, and a step reads what it always did.
    size_t cnt = n == LIST_SCAN_ROWS ? n : n + MAILBOX_WINDOW_SLACK;
    if (cnt > mb->keep)
        cnt = mb->keep;
    if (cnt > mb->rows_n)
        cnt = mb->rows_n;
    size_t mid = first + n / 2, from = mid > cnt / 2 ? mid - cnt / 2 : 0;
    if (from + cnt > mb->rows_n)
        from = mb->rows_n - cnt;
    for (size_t i = 0; i < cnt; i++)
        mb->cache->uid[i] = mailbox_uid(mb, from + i);
    return fill_cache(mb, cnt);
}

// --- the limit -----------------------------------------------------------------------------------

const char *mailbox_limit_start(mailbox_t *mb, const char *text) {
    bool reads;
    const char *why = mail_limit_check(text, &reads);
    if (why)
        return why;
    if (!mb->match &&
        !(mb->match = heap_alloc_or_reclaim_in(HEAP_MAIL, HEAP_BULK,
                                               MAIL_STATE_MAX * sizeof(uint32_t))))
        return MAILBOX_LIMIT_NO_ROOM;
    if (text != mb->limit)
        snprintf(mb->limit, sizeof(mb->limit), "%s", text);
    mb->limit_reads = reads;
    mb->match_n = 0;
    mb->match_uv = mb->st.uidvalidity;
    mb->looking = true;
    mb->look_i = mb->st.n;
    mb->look_at = mb->look_none = 0;
    return NULL;
}

static mail_limit_match_t limit_match(const mailbox_t *mb, const mail_rec_t *r,
                                      const mail_summary_t *s) {
    mail_limit_msg_t m = {.flags = mail_change_seen_flags(r->flags, r->pending),
                          .deleted = r->state & MAIL_REC_DELETE,
                          .tagged = mailbox_tagged(mb, r->uid),
                          .s = s};
    return mail_limit_match(mb->limit, &m);
}

// Message `uid` among the matches too, if the folder has it.
static void match_add(mailbox_t *mb, uint32_t uid) {
    const mail_rec_t *r = uid ? rec_find(mb, uid) : NULL;
    uint32_t at = 0;
    while (at < mb->match_n && mb->match[at] > uid)
        at++;
    if (!r || !is_row(r) || (at < mb->match_n && mb->match[at] == uid))
        return;                                 // (so a match more has room: it is a record's)
    memmove(&mb->match[at + 1], &mb->match[at], (mb->match_n - at) * sizeof(mb->match[0]));
    mb->match[at] = uid;
    mb->match_n++;
}

mailbox_limit_t mailbox_limit_step(mailbox_t *mb, uint32_t keep) {
    uint16_t want[LIST_SCAN_ROWS];              // the records whose summaries are to be looked at
    unsigned n = 0;
    if (!mb->looking)
        return MAILBOX_LIMIT_FAILED;
    for (unsigned k = 0; mb->look_i && (k < LIST_SCAN_ROWS || !mb->limit_reads);) {
        const mail_rec_t *r = &mb->recs[--mb->look_i];
        if (!is_row(r))
            continue;
        k++;
        mb->look_at++;
        mail_limit_match_t is = limit_match(mb, r, NULL);
        if (is == MAIL_LIMIT_YES) {
            mb->match[mb->match_n++] = r->uid;
        } else if (is == MAIL_LIMIT_NO_SUMMARY) {
            mb->cache->uid[n] = r->uid;
            want[n++] = (uint16_t)mb->look_i;
        }
    }
    if (n && !fill_cache(mb, n)) {
        mailbox_limit_clear(mb);
        return MAILBOX_LIMIT_FAILED;
    }
    for (unsigned k = 0; k < n; k++) {
        const mail_rec_t *r = &mb->recs[want[k]];
        if (!mb->cache->found[k])
            mb->look_none += !(r->state & (MAIL_REC_DELETE | MAIL_REC_MOVE));
        else if (limit_match(mb, r, &mb->cache->s[k]) == MAIL_LIMIT_YES)
            mb->match[mb->match_n++] = r->uid;
    }
    if (mb->look_i)
        return MAILBOX_LIMIT_MORE;
    match_add(mb, keep);
    mb->looking = false;
    make_rows(mb);
    return MAILBOX_LIMIT_DONE;
}

void mailbox_limit_progress(const mailbox_t *mb, size_t *at, size_t *no_summary) {
    *at = mb->look_at;
    *no_summary = mb->look_none;
}

const char *mailbox_limit(const mailbox_t *mb) {
    return mb->limit;
}

void mailbox_limit_clear(mailbox_t *mb) {
    limit_drop(mb);
    make_rows(mb);
}

// --- layout and text -----------------------------------------------------------------------------

mailbox_layout_t mailbox_row_layout(unsigned cols) {
    mailbox_layout_t l = {0, MAILBOX_SENDER_MAX, 0};
    unsigned used = MAILBOX_FLAGS_W + 1;                // the flags and their space
    if (cols >= MAILBOX_DATE_FROM) {
        l.date = MAILBOX_DATE_W;
        used += MAILBOX_DATE_W + 1;
    } else {
        unsigned room = cols > used + 1 + MAILBOX_SUBJECT_MIN ? cols - used - 1 - MAILBOX_SUBJECT_MIN
                                                               : 0;
        l.sender = room > MAILBOX_SENDER_MAX ? MAILBOX_SENDER_MAX
                   : room < MAILBOX_SENDER_MIN ? MAILBOX_SENDER_MIN : room;
    }
    used += l.sender + 1;
    l.subject = cols > used ? cols - used : 0;
    return l;
}

static size_t put_cell(char *out, size_t cap, size_t n, const char *text, size_t width) {
    n = list_cell(out, cap, n, text, width);
    if (n + 1 < cap) {
        out[n++] = ' ';
        out[n] = '\0';
    }
    return n;
}

static void date_text(const mailbox_t *mb, int64_t t, char *out, size_t cap) {
    static const char *const mon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    timeconv_cal_t c;
    tzrule_local_t l = tzrule_at(&mb->tz, t);
    timeconv_to_cal(t + l.offset, &c);
    snprintf(out, cap, "%s %2d %02d:%02d", mon[(c.month - 1) % 12], c.day % 100, c.hour % 100,
             c.min % 100);
}

void mailbox_row_text(const mailbox_t *mb, size_t row, char *out, size_t cap, size_t cols) {
    if (!cap)
        return;
    out[0] = '\0';
    const mail_rec_t *r = rec_of(mb, row);
    if (!r)
        return;
    mailbox_layout_t lay = mailbox_row_layout((unsigned)cols);
    int k = cache_find(mb, r->uid);
    const mail_summary_t *s = k >= 0 && mb->cache->found[k] ? &mb->cache->s[k] : NULL;
    unsigned fl = mailbox_flags(mb, row);
    char flags[MAILBOX_FLAGS_W + 1] = {fl & IMAP_FLAG_SEEN ? ' ' : 'N',
                                       fl & IMAP_FLAG_FLAGGED ? 'F' : ' ',
                                       fl & IMAP_FLAG_ANSWERED ? 'A' : ' ',
                                       (r->state & MAIL_REC_DELETE) ? 'D'
                                       : (r->state & MAIL_REC_MOVE) ? 'M'
                                                                    : ' '};
    size_t n = put_cell(out, cap, 0, flags, MAILBOX_FLAGS_W);
    if (lay.date) {
        char date[16] = "-";
        if (s && s->has_date)
            date_text(mb, s->date, date, sizeof(date));
        n = put_cell(out, cap, n, date, lay.date);
    }
    if (n > MAILBOX_FLAGS_W && mailbox_tagged(mb, r->uid))
        out[MAILBOX_FLAGS_W] = '*';                 // the column between the flags and the rest
    n = put_cell(out, cap, n, s ? s->from : "", lay.sender);
    // Not cached is not "no summary": no window covered the row, or its read failed.
    const char *none = k < 0 ? "(summary not read)"
                       : r->state & (MAIL_REC_DELETE | MAIL_REC_MOVE)
                           ? "(no summary)"             // the file it would be made from has gone
                           : "(no summary: $ builds it)";
    list_cell(out, cap, n, s ? s->subject : none, lay.subject);
}
