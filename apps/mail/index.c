// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "index.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define VERSION_AT  7                   // in the header
#define VERSION     2
#define FLAGS_AT    12                  // in a record
#define HEADER_ONLY 2u

static uint8_t *rec(const index_t *x, unsigned i) { return (uint8_t *)(uintptr_t)x->b + MAIL_INDEX_HEADER + (size_t)i * MAIL_INDEX_RECORD; }

static uint32_t uid_at(const uint8_t *r) {
    return r[0] | (uint32_t)r[1] << 8 | (uint32_t)r[2] << 16 | (uint32_t)r[3] << 24;
}

static bool parse(const uint8_t *b, mail_index_rec_t *r, bool *header_only) {
    uint8_t one[MAIL_INDEX_RECORD];
    memcpy(one, b, sizeof one);
    *header_only = one[FLAGS_AT] & HEADER_ONLY;
    one[FLAGS_AT] &= (uint8_t)~HEADER_ONLY;
    return !mail_index_rec_parse(one, r);
}

void index_load(const char *path, uint32_t uidvalidity, index_t *x) {
    x->n = x->sorted = 0;
    x->changed = false;
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return;
    size_t n = 0;
    ssize_t k;
    while (n < sizeof x->b && (k = read(fd, x->b + n, sizeof x->b - n)) > 0)
        n += (size_t)k;
    uint8_t more;
    bool whole = n >= MAIL_INDEX_HEADER && read(fd, &more, 1) == 0;
    close(fd);
    x->changed = true;                  // what isn't taken as it is gets written anew
    uint32_t uv, count;
    if (!whole || x->b[VERSION_AT] != VERSION)
        return;
    x->b[VERSION_AT] = MAIL_INDEX_VERSION;
    if (mail_index_header_parse(x->b, &uv, &count) || uv != uidvalidity || count > STORE_MAX ||
        n != MAIL_INDEX_HEADER + (size_t)count * MAIL_INDEX_RECORD)
        return;
    uint32_t last = 0;
    for (unsigned i = 0; i < count; i++) {
        mail_index_rec_t r;
        bool header_only;
        if (!parse(rec(x, i), &r, &header_only) || r.uid <= last)
            continue;
        last = r.uid;
        if (x->n != i)
            memcpy(rec(x, x->n), rec(x, i), MAIL_INDEX_RECORD);
        x->n++;
    }
    x->sorted = x->n;
    x->changed = x->n != count;
}

static int by_uid(const void *a, const void *b) {
    uint32_t x = uid_at(a), y = uid_at(b);
    return (x > y) - (x < y);
}

void index_sort(index_t *x) {
    if (x->sorted < x->n)
        qsort(rec(x, 0), x->n, MAIL_INDEX_RECORD, by_uid);
    x->sorted = x->n;
}

bool index_save(const char *path, uint32_t uidvalidity, index_t *x) {
    index_sort(x);
    mail_index_header_write(x->b, uidvalidity, x->n);
    x->b[VERSION_AT] = VERSION;
    if (!store_write(path, x->b, MAIL_INDEX_HEADER + (size_t)x->n * MAIL_INDEX_RECORD))
        return false;
    x->changed = false;
    return true;
}

static uint8_t *find(const index_t *x, uint32_t uid) {
    uint8_t key[4] = { (uint8_t)uid, (uint8_t)(uid >> 8), (uint8_t)(uid >> 16), (uint8_t)(uid >> 24) };
    return x->sorted ? bsearch(key, rec(x, 0), x->sorted, MAIL_INDEX_RECORD, by_uid) : NULL;
}

bool index_has(const index_t *x, uint32_t uid) { return find(x, uid) != NULL; }

bool index_get(const index_t *x, uint32_t uid, mail_index_rec_t *r, bool *header_only) {
    const uint8_t *b = find(x, uid);
    return b && parse(b, r, header_only);
}

void index_keep(index_t *x, const store_state_t *st) {
    unsigned k = 0, j = 0;
    index_sort(x);
    for (unsigned i = 0; i < x->n; i++) {
        uint8_t *b = rec(x, i);
        uint32_t uid = uid_at(b);
        while (j < st->n && st->r[j].uid < uid)
            j++;
        if (j == st->n || st->r[j].uid != uid || !(st->r[j].state & STORE_HERE))
            continue;
        uint8_t flags = (uint8_t)((b[FLAGS_AT] & ~HEADER_ONLY) | (st->r[j].state & STORE_HEADER ? HEADER_ONLY : 0));
        x->changed |= flags != b[FLAGS_AT];
        b[FLAGS_AT] = flags;
        if (k != i)
            memcpy(rec(x, k), b, MAIL_INDEX_RECORD);
        k++;
    }
    x->changed |= k != x->n;
    x->n = x->sorted = k;
}

void index_put(index_t *x, uint32_t uid, bool header_only, const uint8_t *text, size_t n) {
    uint8_t *b = find(x, uid);
    if (!b && x->n == STORE_MAX)
        return;                         // the next sync makes it
    mail_hdr_scan_t scan;
    mail_index_rec_t r = { .uid = uid };
    mail_hdr_scan_init(&scan);
    mail_hdr_scan_feed(&scan, (const char *)text, n);
    mail_hdr_scan_finish(&scan);
    mail_summary_make(&scan, &r.s);
    if (!b)
        b = rec(x, x->n++);
    mail_index_rec_write(&r, b);
    if (header_only)
        b[FLAGS_AT] |= HEADER_ONLY;
    x->changed = true;
}
