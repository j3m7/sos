// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "mail/browse.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "core/heap.h"
#include "core/heaptag.h"
#include "edit/list.h"
#include "mail/change.h"
#include "mail/folder.h"
#include "mail/imap.h"
#include "mail/state.h"
#include "mail/sync.h"

#define PIECE     4096
#define POOL      8192                      // the card names of folders the list doesn't have
#define SHOWN_MAX (MAIL_FOLDER_MAX * 3 + 1)

typedef enum {
    COUNT_NONE,                             // no state file: not synced
    COUNT_DUE,                              // on the card, not counted yet
    COUNT_DONE,
    COUNT_BAD,                              // its state can't be read
} count_t;

typedef struct {
    int16_t item;                           // in the list, or -1: the name is in pool[]
    uint16_t off;
    uint16_t unread, total;                 // at most MAIL_STATE_MAX
    uint8_t count;                          // count_t
    bool inbox;
    uint32_t hash;                          // of the card name, to look one up
} row_t;

struct browse {
    fs_file_t f;                            // open only inside a call, as `d` is
    fs_dir_t d;
    fs_stat_t st;
    mail_ref_t ref;
    mail_flist_t *list;                     // NULL: none
    unsigned n;
    bool cut;
    size_t pooled;
    row_t row[BROWSE_MAX];
    char pool[POOL];
    char mapped[MAIL_FOLDER_MAX + 1];
    char path[MAIL_SYNC_PATH_MAX];
    char mine[SHOWN_MAX], other[SHOWN_MAX];  // names being compared: off the stack
    uint8_t piece[PIECE];
};

size_t browse_open_need(void) {
    size_t both = sizeof(browse_t) + sizeof(mail_flist_t);
    return (FS_HEAP_FILES == HEAP_BULK ? heap_bulk_sram(both) : both) + heap_reserve();
}

static uint32_t hash_of(const char *s) {
    uint32_t h = 2166136261u;
    for (; *s; s++)
        h = (h ^ (uint8_t)*s) * 16777619u;
    return h;
}

// Row r's card name; "" for INBOX and for a name the card can't keep.
static void mapped_of(const browse_t *b, const row_t *r, char *out, size_t cap) {
    out[0] = '\0';
    if (r->inbox)
        return;
    if (r->item < 0 || !b->list) {
        snprintf(out, cap, "%s", b->pool + r->off);
        return;
    }
    const mail_flist_item_t *it = &b->list->item[r->item];
    if (mail_folder_map(b->list->text + it->off, it->len, it->delim, out, cap))
        out[0] = '\0';
}

static void shown_of(const browse_t *b, const row_t *r, char *out, size_t cap) {
    if (r->inbox) {
        snprintf(out, cap, "INBOX");
    } else if (r->item < 0 || !b->list) {
        if (!mail_folder_unmap(b->pool + r->off, out, cap))
            snprintf(out, cap, "%s", b->pool + r->off);
    } else {
        const mail_flist_item_t *it = &b->list->item[r->item];
        mail_folder_display(b->list->text + it->off, it->len, out, cap);
    }
}

static int find_mapped(const browse_t *b, const char *mapped) {
    uint32_t h = hash_of(mapped);
    char have[MAIL_FOLDER_MAX + 1];
    for (unsigned i = 0; i < b->n; i++) {
        const row_t *r = &b->row[i];
        if (r->hash != h || r->inbox != !mapped[0])
            continue;
        mapped_of(b, r, have, sizeof(have));
        if (!strcmp(have, mapped))
            return (int)i;
    }
    return -1;
}

static row_t *add_row(browse_t *b, int item, const char *mapped, bool inbox) {
    if (b->n >= BROWSE_MAX) {
        b->cut = true;
        return NULL;
    }
    row_t *r = &b->row[b->n++];
    *r = (row_t){.item = (int16_t)item, .inbox = inbox, .hash = hash_of(mapped)};
    return r;
}

// The state directory's files: a row marked as on the card, or a new one.
static void scan_card(browse_t *b) {
    if (!mail_path(MAIL_P_STATE, &b->ref, NULL, b->path, sizeof(b->path)) ||
        fs_opendir(&b->d, b->ref.who, b->path) != FS_OK)
        return;
    while (fs_readdir(&b->d, &b->st) == FS_OK && b->st.name[0]) {
        char *name = b->st.name;
        size_t n = strlen(name);
        static const char end[] = ".state";
        if (n < sizeof(end) || strcmp(name + n - (sizeof(end) - 1), end) != 0)
            continue;
        n -= sizeof(end) - 1;
        name[n] = '\0';
        bool inbox = !strcmp(name, "INBOX");
        if (!inbox && !mail_folder_unmap(name, b->other, sizeof(b->other)))
            continue;                               // not a name a sync gives
        int at = find_mapped(b, inbox ? "" : name);
        row_t *r = at >= 0 ? &b->row[at] : NULL;
        if (!r) {
            if (n + 1 > POOL - b->pooled) {
                b->cut = true;
                continue;
            }
            r = add_row(b, -1, name, false);
            if (!r)
                break;
            r->off = (uint16_t)b->pooled;
            memcpy(b->pool + b->pooled, name, n + 1);
            b->pooled += n + 1;
        }
        r->count = COUNT_DUE;
    }
    fs_closedir(&b->d);
}

static int rank(const row_t *r) {
    return r->inbox ? 0 : r->count != COUNT_NONE ? 1 : 2;
}

// By insertion, each place found by halving: a name is worked out per comparison, not kept.
static void sort_rows(browse_t *b) {
    for (unsigned i = 1; i < b->n; i++) {
        row_t r = b->row[i];
        shown_of(b, &r, b->mine, sizeof(b->mine));
        unsigned lo = 0, hi = i;
        while (lo < hi) {
            unsigned mid = lo + (hi - lo) / 2;
            int c = rank(&b->row[mid]) - rank(&r);
            if (!c) {
                shown_of(b, &b->row[mid], b->other, sizeof(b->other));
                c = strcasecmp(b->other, b->mine);
                if (!c)
                    c = strcmp(b->other, b->mine);
            }
            if (c <= 0)
                lo = mid + 1;
            else
                hi = mid;
        }
        memmove(&b->row[lo + 1], &b->row[lo], (i - lo) * sizeof(r));
        b->row[lo] = r;
    }
}

browse_t *browse_open(const mail_ref_t *ref, const char **why) {
    bool failed;
    *why = "out of memory";
    browse_t *b = heap_alloc_or_reclaim_in(HEAP_MAIL, FS_HEAP_FILES, sizeof(*b));
    if (!b)
        return NULL;
    memset(b, 0, sizeof(*b));
    b->ref = *ref;
    b->list = mail_flist_load(ref->who, ref, &failed);
    if (failed) {                                   // not the same as none: nothing is guessed
        *why = MAIL_LIST_UNREAD;
        browse_close(b);
        return NULL;
    }
    add_row(b, -1, "", true);
    for (int i = 0; b->list && i < b->list->n; i++) {
        const mail_flist_item_t *it = &b->list->item[i];
        const char *name = b->list->text + it->off;
        if (it->len == 5 && !strncasecmp(name, "INBOX", 5)) {
            b->row[0].item = (int16_t)i;
        } else if (!(it->attrs & (IMAP_LIST_NOSELECT | IMAP_LIST_NONEXISTENT))) {
            if (mail_folder_map(name, it->len, it->delim, b->mapped, sizeof(b->mapped)))
                b->mapped[0] = '\0';                // listed all the same: it can't be opened
            add_row(b, i, b->mapped, false);
        }
    }
    scan_card(b);
    sort_rows(b);
    return b;
}

void browse_close(browse_t *b) {
    if (!b)
        return;
    heap_release(HEAP_MAIL, b->list);
    heap_release(HEAP_MAIL, b);
}

size_t browse_rows(const browse_t *b) {
    return b->n;
}

bool browse_cut(const browse_t *b) {
    return b->cut;
}

void browse_folder(const browse_t *b, size_t i, char *name, size_t cap, char *mapped,
                   size_t mapped_cap) {
    const row_t *r = &b->row[i];
    mapped_of(b, r, mapped, mapped_cap);
    if (r->inbox)
        name[0] = '\0';
    else if (r->item < 0)
        shown_of(b, r, name, cap);
    else
        snprintf(name, cap, "%.*s", b->list->item[r->item].len,
                 b->list->text + b->list->item[r->item].off);
}

void browse_shown(const browse_t *b, size_t i, char *out, size_t cap) {
    shown_of(b, &b->row[i], out, cap);
}

bool browse_listed(const browse_t *b, size_t i) {
    return b->row[i].inbox || b->row[i].item >= 0;
}

bool browse_have_list(const browse_t *b) {
    return b->list != NULL;
}

bool browse_server_name(const browse_t *b, size_t i, char *out, size_t cap) {
    const row_t *r = &b->row[i];
    if (r->item >= 0 && b->list)
        return (size_t)snprintf(out, cap, "%.*s", b->list->item[r->item].len,
                                b->list->text + b->list->item[r->item].off) < cap;
    return r->inbox && (size_t)snprintf(out, cap, "INBOX") < cap;
}

size_t browse_find(const browse_t *b, const char *mapped) {
    int at = find_mapped(b, mapped);
    return at < 0 ? 0 : (size_t)at;
}

// --- the counts --------------------------------------------------------------------------------

static count_t count_file(browse_t *b, row_t *r) {
    mapped_of(b, r, b->mapped, sizeof(b->mapped));
    if (!mail_path_folder(&b->ref, b->mapped, NULL, 0, b->path, sizeof(b->path)))
        return COUNT_BAD;
    fs_err_t err = fs_open(&b->f, b->ref.who, b->path, FS_O_READ);
    if (err != FS_OK)
        return err == FS_NOENT ? COUNT_NONE : COUNT_BAD;
    mail_fstate_t st = {0};
    uint32_t count = 0, done = 0, last = 0, unread = 0, total = 0;
    size_t got = 0;
    bool ok = fs_read(&b->f, b->piece, MAIL_STATE_HEADER, &got) == FS_OK &&
              got == MAIL_STATE_HEADER && !mail_fstate_header(b->piece, &st, &count) &&
              fs_size(&b->f) == MAIL_STATE_HEADER + (uint64_t)count * MAIL_STATE_RECORD;
    while (ok && done < count) {
        size_t want = count - done;
        if (want > PIECE / MAIL_STATE_RECORD)
            want = PIECE / MAIL_STATE_RECORD;
        ok = fs_read(&b->f, b->piece, want * MAIL_STATE_RECORD, &got) == FS_OK &&
             got == want * MAIL_STATE_RECORD;
        for (size_t k = 0; ok && k < want; k++) {
            mail_rec_t rec;
            ok = !mail_fstate_record(b->piece + k * MAIL_STATE_RECORD, &st, last, &rec);
            last = rec.uid;
            if (ok && (rec.state & MAIL_REC_STORED)) {
                total++;
                unread += !(mail_change_seen_flags(rec.flags, rec.pending) & IMAP_FLAG_SEEN);
            }
        }
        done += (uint32_t)want;
    }
    fs_close(&b->f);
    if (!ok)
        return COUNT_BAD;
    r->unread = (uint16_t)unread;
    r->total = (uint16_t)total;
    return COUNT_DONE;
}

bool browse_count(browse_t *b) {
    for (unsigned i = 0; i < b->n; i++)
        if (b->row[i].count == COUNT_DUE) {
            b->row[i].count = (uint8_t)count_file(b, &b->row[i]);
            return true;
        }
    return false;
}

static const char *use_of(unsigned attrs) {
    return attrs & IMAP_LIST_SENT      ? "sent"
           : attrs & IMAP_LIST_TRASH   ? "trash"
           : attrs & IMAP_LIST_DRAFTS  ? "drafts"
           : attrs & IMAP_LIST_JUNK    ? "junk"
           : attrs & IMAP_LIST_ARCHIVE ? "archive"
           : attrs & IMAP_LIST_ALL     ? "all mail"
           : attrs & IMAP_LIST_FLAGGED ? "flagged"
                                       : NULL;
}

void browse_text(const browse_t *b, size_t i, char *out, size_t cap, size_t cols) {
    const row_t *r = &b->row[i];
    char head[24], name[SHOWN_MAX + 40];
    (void)cols;
    switch (r->count) {
    case COUNT_NONE:
        snprintf(head, sizeof(head), "  not synced");
        break;
    case COUNT_DUE:
        snprintf(head, sizeof(head), "         ...");
        break;
    case COUNT_BAD:
        snprintf(head, sizeof(head), "  unreadable");
        break;
    default:
        if (r->unread)
            snprintf(head, sizeof(head), "%6u%6u", (unsigned)r->unread, (unsigned)r->total);
        else
            snprintf(head, sizeof(head), "%12u", (unsigned)r->total);
        break;
    }
    shown_of(b, r, name, SHOWN_MAX);
    const char *use = r->item >= 0 && !r->inbox ? use_of(b->list->item[r->item].attrs) : NULL;
    size_t n = strlen(name);
    if (use)
        snprintf(name + n, sizeof(name) - n, "  (%s)", use);
    else if (!browse_listed(b, i) && b->list)
        snprintf(name + n, sizeof(name) - n, "  (not in the server's list)");
    n = list_cell(out, cap, 0, head, 14);
    snprintf(out + n, cap - n, "%s", name);
}

bool browse_unread(const browse_t *b, size_t i) {
    return b->row[i].count == COUNT_DONE && b->row[i].unread;
}
