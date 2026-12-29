// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "index.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define VERSION_AT  7                   // in the header
#define VERSION     2
#define FLAGS_AT    12                  // in a record
#define HEADER_ONLY 2u
#define BLOCK_BYTES (INDEX_BLOCK * MAIL_INDEX_RECORD)

static bool parse(const uint8_t *b, mail_index_rec_t *r, bool *header_only) {
    uint8_t one[MAIL_INDEX_RECORD];
    memcpy(one, b, sizeof one);
    *header_only = one[FLAGS_AT] & HEADER_ONLY;
    one[FLAGS_AT] &= (uint8_t)~HEADER_ONLY;
    return !mail_index_rec_parse(one, r);
}

// --- the files -----------------------------------------------------------------------------------------

// Up to n bytes, fewer only at the file's end or for an error.
static size_t read_all(int fd, uint8_t *to, size_t n) {
    size_t at = 0;
    ssize_t k;
    while (at < n && (k = read(fd, to + at, n - at)) > 0)
        at += (size_t)k;
    return at;
}

static bool write_all(int fd, const uint8_t *b, size_t n) {
    for (size_t at = 0; at < n;) {
        ssize_t k = write(fd, b + at, n - at);
        if (k <= 0) {
            if (!k)
                errno = ENOSPC;
            return false;
        }
        at += (size_t)k;
    }
    return true;
}

static bool beside(const char *path, const char *tail, char out[STORE_PATH + 8]) {
    if (path[0] && snprintf(out, STORE_PATH + 8, "%s%s", path, tail) < STORE_PATH + 8)
        return true;
    errno = ENAMETOOLONG;
    return false;
}

void index_tidy(const char *path) {
    char made[STORE_PATH + 8];
    if (beside(path, ".new", made))
        unlink(made);
}

// The entry's record, in memory until the next call. NULL: it can't be read.
static const uint8_t *record(index_t *x, const index_entry_t *e) {
    unsigned block = e->at / INDEX_BLOCK, in = e->at % INDEX_BLOCK * MAIL_INDEX_RECORD;
    if (e->made && block == x->made / INDEX_BLOCK)
        return x->fresh + in;
    index_block_t *b = e->made ? &x->spilt : &x->block[block % INDEX_BLOCKS];
    if (b->at != (int)block) {
        char made[STORE_PATH + 8];
        const char *path = e->made ? beside(x->path, ".new", made) ? made : "" : x->path;
        off_t from = (off_t)(e->made ? 0 : MAIL_INDEX_HEADER) + (off_t)block * BLOCK_BYTES;
        int fd = open(path, O_RDONLY);
        size_t n = 0;
        b->at = -1;
        if (fd < 0)
            return NULL;
        if (lseek(fd, from, SEEK_SET) == from)
            n = read_all(fd, b->b, sizeof b->b);
        close(fd);
        memset(b->b + n, 0, sizeof b->b - n);       // no record has UID 0
        b->at = (int)block;
    }
    return b->b + in;
}

// --- reading it ----------------------------------------------------------------------------------------

void index_none(index_t *x) {
    x->n = x->sorted = x->made = 0;
    x->changed = x->failed = false;
    x->uidvalidity = 0;
    x->path[0] = '\0';
    x->spilt.at = -1;
    for (int i = 0; i < INDEX_BLOCKS; i++)
        x->block[i].at = -1;
}

// The records of an open index; false: it is none of this uidvalidity.
static bool take(index_t *x, int fd) {
    uint8_t head[MAIL_INDEX_HEADER], more;
    uint32_t uv, count, last = 0;
    if (read_all(fd, head, sizeof head) < sizeof head || head[VERSION_AT] != VERSION)
        return false;
    head[VERSION_AT] = MAIL_INDEX_VERSION;
    if (mail_index_header_parse(head, &uv, &count) || uv != x->uidvalidity || count > STORE_MAX)
        return false;
    for (unsigned i = 0; i < count; i++) {
        index_block_t *b = &x->block[i / INDEX_BLOCK % INDEX_BLOCKS];
        if (i % INDEX_BLOCK == 0) {
            size_t n = (count - i < INDEX_BLOCK ? count - i : INDEX_BLOCK) * (size_t)MAIL_INDEX_RECORD;
            b->at = -1;
            if (read_all(fd, b->b, n) < n)
                return false;
            b->at = (int)(i / INDEX_BLOCK);         // the last ones stay: the newest messages, shown first
        }
        mail_index_rec_t r;
        bool header_only;
        if (!parse(b->b + i % INDEX_BLOCK * MAIL_INDEX_RECORD, &r, &header_only) || r.uid <= last)
            continue;
        last = r.uid;
        x->e[x->n++] = (index_entry_t){ .uid = r.uid, .at = (uint16_t)i, .header_only = header_only };
    }
    x->changed = x->n != count;
    return read(fd, &more, 1) == 0;
}

void index_load(const char *path, uint32_t uidvalidity, index_t *x) {
    char of[STORE_PATH];                // path may be x's own
    snprintf(of, sizeof of, "%s", path);
    index_none(x);
    memcpy(x->path, of, sizeof of);
    x->uidvalidity = uidvalidity;
    int fd = open(of, O_RDONLY);
    if (fd < 0)
        return;
    if (!take(x, fd)) {
        x->n = 0;
        x->changed = true;              // what isn't taken as it is gets written anew
    }
    close(fd);
    x->sorted = x->n;
}

static index_entry_t *find(const index_t *x, uint32_t uid) {
    unsigned lo = 0, hi = x->sorted;
    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2;
        if (x->e[mid].uid < uid)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < x->sorted && x->e[lo].uid == uid ? (index_entry_t *)(uintptr_t)&x->e[lo] : NULL;
}

bool index_has(const index_t *x, uint32_t uid) { return find(x, uid) != NULL; }

bool index_get(index_t *x, uint32_t uid, mail_index_rec_t *r, bool *header_only) {
    for (int look = 0; look < 2; look++) {
        const index_entry_t *e = find(x, uid);
        if (!e)
            return false;
        const uint8_t *b = record(x, e);
        bool only;
        if (b && parse(b, r, &only) && r->uid == uid) {
            *header_only = e->header_only;
            return true;
        }
        if (x->made || look)
            break;
        index_load(x->path, x->uidvalidity, x);     // a sync has written another
    }
    return false;
}

// --- changing it ---------------------------------------------------------------------------------------

static int by_uid(const void *a, const void *b) {
    const index_entry_t *x = a, *y = b;
    if (x->uid != y->uid)
        return x->uid < y->uid ? -1 : 1;
    if (x->made != y->made)
        return x->made ? 1 : -1;
    return (x->at > y->at) - (x->at < y->at);
}

// Of two for one message the later one stays.
void index_sort(index_t *x) {
    if (x->sorted < x->n) {
        unsigned k = 0;
        qsort(x->e, x->n, sizeof *x->e, by_uid);
        for (unsigned i = 0; i < x->n; i++)
            if (i + 1 == x->n || x->e[i + 1].uid != x->e[i].uid)
                x->e[k++] = x->e[i];
        x->n = k;
    }
    x->sorted = x->n;
}

void index_keep(index_t *x, const store_state_t *st) {
    unsigned k = 0, j = 0;
    index_sort(x);
    for (unsigned i = 0; i < x->n; i++) {
        index_entry_t e = x->e[i];
        while (j < st->n && st->r[j].uid < e.uid)
            j++;
        if (j == st->n || st->r[j].uid != e.uid || !(st->r[j].state & STORE_HERE))
            continue;
        bool only = st->r[j].state & STORE_HEADER;
        x->changed |= only != e.header_only;
        e.header_only = only;
        x->e[k++] = e;
    }
    x->changed |= k != x->n;
    x->n = x->sorted = k;
}

// `fresh` is full: to the end of <index>.new.
static bool spill(index_t *x) {
    char made[STORE_PATH + 8];
    if (!beside(x->path, ".new", made))
        return false;
    int fd = open(made, O_WRONLY | O_CREAT | (x->made == INDEX_BLOCK ? O_TRUNC : O_APPEND), 0600);
    if (fd < 0)
        return false;
    bool ok = write_all(fd, x->fresh, sizeof x->fresh);
    return close(fd) == 0 && ok;
}

void index_put(index_t *x, uint32_t uid, bool header_only, const uint8_t *text, size_t n) {
    index_entry_t *e = find(x, uid);
    if (x->failed || (!e && x->n == STORE_MAX) || x->made == UINT16_MAX)
        return;                         // the next sync makes it
    mail_hdr_scan_t scan;
    mail_index_rec_t r = { .uid = uid };
    mail_hdr_scan_init(&scan);
    mail_hdr_scan_feed(&scan, (const char *)text, n);
    mail_hdr_scan_finish(&scan);
    mail_summary_make(&scan, &r.s);
    if (!e)
        e = &x->e[x->n++];
    *e = (index_entry_t){ .uid = uid, .at = (uint16_t)x->made, .made = true, .header_only = header_only };
    mail_index_rec_write(&r, x->fresh + x->made % INDEX_BLOCK * MAIL_INDEX_RECORD);
    x->made++;
    x->changed = true;
    if (x->made % INDEX_BLOCK == 0 && !spill(x))
        x->failed = true;               // they are nowhere: index_save() says so
}

// All records by UID, each from where it is.
static bool put_together(index_t *x, int fd, uint32_t uidvalidity) {
    static uint8_t out[4096];
    size_t n = MAIL_INDEX_HEADER;
    mail_index_header_write(out, uidvalidity, x->n);
    out[VERSION_AT] = VERSION;
    for (unsigned i = 0; i < x->n; i++) {
        uint8_t one[MAIL_INDEX_RECORD];
        mail_index_rec_t r;
        bool only;
        const uint8_t *b = record(x, &x->e[i]);
        if (!b || !parse(b, &r, &only) || r.uid != x->e[i].uid) {
            errno = EIO;                // somebody else wrote there meanwhile
            return false;
        }
        memcpy(one, b, sizeof one);
        one[FLAGS_AT] = (uint8_t)((one[FLAGS_AT] & ~HEADER_ONLY) | (x->e[i].header_only ? HEADER_ONLY : 0));
        size_t k = sizeof out - n < sizeof one ? sizeof out - n : sizeof one;
        memcpy(out + n, one, k);
        n += k;
        if (n == sizeof out) {
            if (!write_all(fd, out, n))
                return false;
            n = sizeof one - k;
            memcpy(out, one + k, n);
        }
    }
    return write_all(fd, out, n);
}

bool index_save(const char *path, uint32_t uidvalidity, index_t *x) {
    char part[STORE_PATH + 8];
    bool ok = false;
    int e = EIO;
    index_sort(x);
    if (!x->failed) {
        int fd = beside(path, ".part", part) ? open(part, O_WRONLY | O_CREAT | O_TRUNC, 0600) : -1;
        e = errno;
        if (fd >= 0) {
            ok = put_together(x, fd, uidvalidity);
            e = errno;
            if (close(fd) < 0 && ok) {
                ok = false;
                e = errno;
            }
            if (ok && rename(part, path) < 0) {
                ok = false;
                e = errno;
            }
            if (!ok)
                unlink(part);
        }
    }
    if (x->made >= INDEX_BLOCK)
        index_tidy(x->path);
    if (ok) {
        // Now each is where its place among the others says.
        for (unsigned i = 0; i < x->n; i++) {
            x->e[i].at = (uint16_t)i;
            x->e[i].made = false;
        }
        x->made = 0;
        x->changed = false;
        x->uidvalidity = uidvalidity;
        x->spilt.at = -1;
        for (int i = 0; i < INDEX_BLOCKS; i++)
            x->block[i].at = -1;
        if (path != x->path)
            snprintf(x->path, sizeof x->path, "%s", path);
    }
    errno = e;
    return ok;
}
