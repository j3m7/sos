// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See box.h.

#include "box.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "proto/imap.h"
#include "proto/maildir.h"

static const char gone[] = "that message is gone", twice[] = "that message has two files: a sync settles it";

// Its files and requests as they are now.
static bool list(box_t *b, bool *older) {
    index_let_go(&b->index);            // many requests may need the memory
    b->n = 0;
    store_files_t *files = malloc(sizeof *files);       // not for longer than this: a large draft needs the room
    if (!files || !store_list(b->at.maildir, b->uidvalidity, files)) {
        int e = errno;
        free(files);
        return errno = e, false;
    }
    *older = files->older;
    for (unsigned i = files->n; i-- > 0;) {             // by uid, so from the end: the newest first
        const store_file_t *f = &files->f[i];
        if (b->n && b->row[b->n - 1].uid == f->uid) {
            b->row[b->n - 1].is |= BOX_TWICE;
            continue;
        }
        b->row[b->n++] = (box_row_t){ .uid = f->uid, .flags = f->flags };
    }
    free(files);
    store_req_t *r;
    unsigned n, bad;
    if (!store_requests(b->at.requests, b->at.folder, b->uidvalidity, &r, &n, NULL, &bad))
        return b->n = 0, false;
    for (unsigned i = 0; i < n; i++) {
        unsigned k = box_find(b, r[i].uid);
        if (!r[i].purge && k < b->n)
            b->row[k].is |= BOX_MOVED;
    }
    free(r);
    return true;
}

box_status_t box_load(box_t *b, const box_place_t *at) {
    b->at = *at;
    b->n = 0;
    index_let_go(&b->index);
    index_none(&b->index);
    struct {
        store_state_t st;
        uint8_t buf[STATE_FILE_MAX];
    } *s = malloc(sizeof *s);
    if (!s)
        return b->status = BOX_ERROR;
    int is = store_state_load(at->state, &s->st, s->buf), e = errno;
    b->uidvalidity = is == STATE_OK ? s->st.uidvalidity : 0;
    free(s);
    errno = e;
    switch (is) {
    case STATE_OK:     break;
    case STATE_OTHER:  return b->status = BOX_OTHER;
    case STATE_ERROR:  return b->status = BOX_ERROR;
    default:           return b->status = BOX_NOT_SYNCED;
    }
    bool older;
    if (!list(b, &older))
        return b->status = BOX_ERROR;
    if (older)
        return b->n = 0, b->status = BOX_OTHER;
    char path[STORE_PATH];
    if (mail_index_path(at->state, false, path, sizeof path))
        (b->hold ? index_load_all : index_load)(path, b->uidvalidity, &b->index);
    return b->status = BOX_OK;
}

// The first row whose uid isn't above this one.
unsigned box_near(const box_t *b, uint32_t uid) {
    unsigned lo = 0, hi = b->n;
    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2;
        if (b->row[mid].uid > uid)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < b->n || !b->n ? lo : b->n - 1;
}

unsigned box_find(const box_t *b, uint32_t uid) {
    unsigned i = box_near(b, uid);
    return i < b->n && b->row[i].uid == uid ? i : b->n;
}

unsigned box_unread(const box_t *b) {
    unsigned n = 0;
    for (unsigned i = 0; i < b->n; i++)
        n += !(b->row[i].flags & (IMAP_FLAG_SEEN | IMAP_FLAG_DELETED)) && !(b->row[i].is & BOX_MOVED);
    return n;
}

bool box_path(const box_t *b, unsigned row, char *out, size_t cap) {
    return row < b->n && mail_maildir_path(b->at.maildir, b->row[row].uid, b->uidvalidity, b->row[row].flags, out, cap);
}

const char *box_flag(box_t *b, uint32_t uid, unsigned set, unsigned clear) {
    for (int look = 0; look < 2; look++) {
        unsigned i = box_find(b, uid);
        if (i == b->n)
            break;
        if (b->row[i].is & BOX_TWICE)
            return twice;
        unsigned flags = b->row[i].flags, to = (flags | set) & ~clear;
        char from_path[STORE_PATH + 64], to_path[STORE_PATH + 64];
        if (!box_path(b, i, from_path, sizeof from_path) ||
            !mail_maildir_path(b->at.maildir, uid, b->uidvalidity, to, to_path, sizeof to_path))
            return "its file's name is too long";
        if (to == flags || !rename(from_path, to_path)) {
            b->row[i].flags = (uint8_t)to;
            return NULL;
        }
        if (errno != ENOENT)
            return strerror(errno);
        bool older;
        if (!list(b, &older)) {
            b->status = BOX_ERROR;      // no rows, but the messages aren't gone
            return strerror(errno);
        }
    }
    return gone;
}

const char *box_delete(box_t *b, uint32_t uid) {
    unsigned i = box_find(b, uid);
    if (i == b->n)
        return gone;
    if (b->row[i].is & BOX_TWICE)       // or a yes would stay that nobody was told of
        return twice;
    // The yes first: without a T it asks for nothing.
    if (b->at.trash && !store_ask(b->at.requests, b->at.folder, b->uidvalidity, uid, NULL))
        return strerror(errno);
    return box_flag(b, uid, IMAP_FLAG_DELETED, 0);
}

const char *box_undelete(box_t *b, uint32_t uid) {
    const char *why = box_flag(b, uid, 0, IMAP_FLAG_DELETED);
    if (why)
        return why;
    if (b->at.trash && !store_unask(b->at.requests, b->at.folder, b->uidvalidity, uid, true))
        return strerror(errno);
    unsigned i = box_find(b, uid);
    if (i < b->n && b->row[i].is & BOX_MOVED) {
        if (!store_unask(b->at.requests, b->at.folder, b->uidvalidity, uid, false))
            return strerror(errno);
        b->row[i].is &= (uint8_t)~BOX_MOVED;
    }
    return NULL;
}

const char *box_move(box_t *b, uint32_t uid, const char *target) {
    unsigned i = box_find(b, uid);
    if (i == b->n)
        return gone;
    if (!store_ask(b->at.requests, b->at.folder, b->uidvalidity, uid, target))
        return strerror(errno);
    b->row[i].is |= BOX_MOVED;
    return NULL;
}
