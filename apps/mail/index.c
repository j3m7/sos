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

// Up to n bytes, fewer only at the file's end; -1: errno.
static ssize_t read_all(int fd, uint8_t *to, size_t n) {
    size_t at = 0;
    ssize_t k = 0;
    while (at < n && (k = read(fd, to + at, n - at)) > 0)
        at += (size_t)k;
    return k < 0 ? -1 : (ssize_t)at;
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

// The block of the index or of <index>.new; one that isn't in memory takes the place of the one that wasn't used for longest.
static index_block_t *block_for(index_t *x, unsigned at, bool made) {
    index_block_t *b = &x->block[0];
    for (int i = 0; i < INDEX_BLOCKS; i++) {
        index_block_t *k = &x->block[i];
        if (k->at == (int)at && k->made == made) {
            b = k;
            break;
        }
        if (k->used < b->used)
            b = k;
    }
    if (b->at != (int)at || b->made != made)
        b->at = -1;
    b->used = ++x->clock;
    return b;
}

static bool header_of(const uint8_t head[MAIL_INDEX_HEADER], uint32_t uidvalidity, uint32_t *count) {
    uint8_t h[MAIL_INDEX_HEADER];
    uint32_t uv;
    memcpy(h, head, sizeof h);
    if (h[VERSION_AT] != VERSION)
        return false;
    h[VERSION_AT] = MAIL_INDEX_VERSION;
    return !mail_index_header_parse(h, &uv, count) && uv == uidvalidity;
}

// The entry's record, in memory until the next call. NULL: it can't be read, or (*other) there is another index now or none.
static const uint8_t *record(index_t *x, const index_entry_t *e, bool *other) {
    unsigned at = e->at / INDEX_BLOCK, in = e->at % INDEX_BLOCK * MAIL_INDEX_RECORD;
    *other = false;
    if (e->made && at == x->made / INDEX_BLOCK)
        return x->fresh + in;
    if (!e->made && x->all) {
        *other = e->at >= x->all_n;
        return *other ? NULL : x->all + (size_t)e->at * MAIL_INDEX_RECORD;
    }
    index_block_t *b = block_for(x, at, e->made);
    if (b->at < 0) {
        char made[STORE_PATH + 8];
        uint8_t head[MAIL_INDEX_HEADER];
        uint32_t count;
        off_t from = (off_t)(e->made ? 0 : MAIL_INDEX_HEADER) + (off_t)at * BLOCK_BYTES;
        int fd = open(!e->made ? x->path : beside(x->path, ".new", made) ? made : "", O_RDONLY);
        if (fd < 0) {
            *other = errno == ENOENT;
            return NULL;
        }
        // Its numbers may be the same and mean other messages: they do with another uidvalidity.
        ssize_t n = e->made ? 0 : read_all(fd, head, sizeof head);
        *other = !e->made && n >= 0 && (n < (ssize_t)sizeof head || !header_of(head, x->uidvalidity, &count));
        if (n >= 0 && !*other)
            n = lseek(fd, from, SEEK_SET) == from ? read_all(fd, b->b, sizeof b->b) : -1;
        close(fd);
        if (n < 0 || *other)
            return NULL;
        memset(b->b + n, 0, sizeof b->b - (size_t)n);   // no record has UID 0
        b->at = (int)at;
        b->made = e->made;
    }
    return b->b + in;
}

// --- reading it ----------------------------------------------------------------------------------------

static void no_blocks(index_t *x) {
    x->clock = 0;
    for (int i = 0; i < INDEX_BLOCKS; i++) {
        x->block[i].at = -1;
        x->block[i].used = 0;
    }
}

void index_none(index_t *x) {
    x->n = x->sorted = x->made = 0;
    x->changed = x->unread = x->failed = false;
    x->uidvalidity = 0;
    x->tries = 0;
    x->all = NULL;
    x->path[0] = '\0';
    no_blocks(x);
}

void index_let_go(index_t *x) {
    free(x->all);
    x->all = NULL;
}

// Memory for all records, if INDEX_SPARE is left then.
static void room_for(index_t *x, uint32_t count) {
    void *spare = malloc(INDEX_SPARE);
    x->all = spare && count ? malloc(count * (size_t)MAIL_INDEX_RECORD) : NULL;
    x->all_n = count;
    free(spare);
}

// The records of an open index, which stay in memory with `all`; false: it is none of this uidvalidity.
static bool take(index_t *x, int fd, bool all) {
    uint8_t head[MAIL_INDEX_HEADER], more;
    uint32_t count, last = 0;
    index_block_t *b = NULL;
    ssize_t got = read_all(fd, head, sizeof head);
    x->unread = got < 0;
    if (got < (ssize_t)sizeof head || !header_of(head, x->uidvalidity, &count) || count > STORE_MAX)
        return false;
    if (all)
        room_for(x, count);
    for (unsigned i = 0; i < count; i++) {
        if (i % INDEX_BLOCK == 0) {
            size_t n = (count - i < INDEX_BLOCK ? count - i : INDEX_BLOCK) * (size_t)MAIL_INDEX_RECORD;
            b = block_for(x, i / INDEX_BLOCK, false);
            b->at = -1;
            got = read_all(fd, b->b, n);
            x->unread = got < 0;
            if (got < (ssize_t)n)
                return false;
            memset(b->b + n, 0, sizeof b->b - n);
            if (x->all)
                memcpy(x->all + i * (size_t)MAIL_INDEX_RECORD, b->b, n);
            b->made = false;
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
    got = read(fd, &more, 1);
    x->unread = got < 0;
    return got == 0;
}

// Closes fd; below 0: there is no file.
static void load(const char *path, uint32_t uidvalidity, index_t *x, int fd, bool all) {
    char of[STORE_PATH];                // path may be x's own
    snprintf(of, sizeof of, "%s", path);
    index_none(x);
    memcpy(x->path, of, sizeof of);
    x->uidvalidity = uidvalidity;
    if (fd < 0)
        return;
    if (!take(x, fd, all)) {
        index_let_go(x);
        x->n = 0;
        x->changed = true;              // what isn't taken as it is gets written anew
    }
    close(fd);
    x->sorted = x->n;
}

static void open_and_load(const char *path, uint32_t uidvalidity, index_t *x, bool all) {
    int fd = open(path, O_RDONLY), e = errno;
    load(path, uidvalidity, x, fd, all);
    x->unread |= fd < 0 && e != ENOENT;
}

void index_load(const char *path, uint32_t uidvalidity, index_t *x) { open_and_load(path, uidvalidity, x, false); }
void index_load_all(const char *path, uint32_t uidvalidity, index_t *x) { open_and_load(path, uidvalidity, x, true); }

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

void index_hold(index_t *x) {
    uint8_t head[MAIL_INDEX_HEADER];
    uint32_t count;
    int fd = x->n && !x->all ? open(x->path, O_RDONLY) : -1;
    if (fd < 0)
        return;
    if (read_all(fd, head, sizeof head) == (ssize_t)sizeof head && header_of(head, x->uidvalidity, &count) && count <= STORE_MAX) {
        size_t n = count * (size_t)MAIL_INDEX_RECORD;
        room_for(x, count);
        if (x->all && read_all(fd, x->all, n) != (ssize_t)n)
            index_let_go(x);
    }
    close(fd);
}

// As it is now, or as x has it if it can't be opened.
static bool again(index_t *x) {
    bool all = x->all != NULL;
    int fd = open(x->path, O_RDONLY);
    if (fd < 0 && errno != ENOENT)
        return false;
    index_let_go(x);
    load(x->path, x->uidvalidity, x, fd, all);
    return true;
}

bool index_get(index_t *x, uint32_t uid, mail_index_rec_t *r, bool *header_only) {
    if (x->unread && !x->made && x->tries < INDEX_TRIES) {
        unsigned tries = x->tries + 1;
        again(x);
        x->tries = tries;
    }
    for (int look = 0; look < 2; look++) {
        const index_entry_t *e = find(x, uid);
        if (!e)
            return false;
        bool only, other;
        const uint8_t *b = record(x, e, &other);
        if (b && parse(b, r, &only) && r->uid == uid) {
            *header_only = e->header_only;
            return true;
        }
        // A sync has written another; or else it is the card's error, and perhaps not the next time.
        if (x->made || look || (!b && !other) || !again(x))
            break;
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
        bool only, other;
        const uint8_t *b = record(x, &x->e[i], &other);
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
        x->changed = x->unread = false;
        x->uidvalidity = uidvalidity;
        no_blocks(x);
        if (path != x->path)
            snprintf(x->path, sizeof x->path, "%s", path);
    }
    errno = e;
    return ok;
}
