// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A folder's summary index (see index.h).

#include "mail/index.h"

#include <string.h>

#include "mail/state.h"

static const char magic[7] = {'S', 'O', 'S', 'M', 'I', 'X', '\n'};

_Static_assert(4 + 8 + 1 + 3 + MAIL_SUMMARY_FROM + MAIL_SUMMARY_SUBJ == MAIL_INDEX_RECORD,
               "an index record is 176 bytes, packed");
_Static_assert(7 + 1 + 4 + 4 + 16 == MAIL_INDEX_HEADER, "an index header is 32 bytes");

static void put32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool zeros(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (p[i])
            return false;
    return true;
}

void mail_index_header_write(uint8_t out[MAIL_INDEX_HEADER], uint32_t uidvalidity,
                             uint32_t count) {
    memset(out, 0, MAIL_INDEX_HEADER);
    memcpy(out, magic, sizeof(magic));
    out[7] = MAIL_INDEX_VERSION;
    put32(out + 8, uidvalidity);
    put32(out + 12, count);
}

const char *mail_index_header_parse(const uint8_t in[MAIL_INDEX_HEADER], uint32_t *uidvalidity,
                                    uint32_t *count) {
    if (memcmp(in, magic, sizeof(magic)))
        return "not an index";
    if (in[7] != MAIL_INDEX_VERSION)
        return "another version";
    *uidvalidity = get32(in + 8);
    *count = get32(in + 12);
    if (!*uidvalidity)
        return "no UIDVALIDITY";
    if (!zeros(in + 16, 16))
        return "spare bytes not 0";
    return NULL;
}

bool mail_index_size_ok(uint64_t size, uint32_t count) {
    return count <= MAIL_STATE_MAX &&
           size == MAIL_INDEX_HEADER + (uint64_t)MAIL_INDEX_RECORD * count;
}

uint32_t mail_index_new_count(uint64_t size) {
    if (size < MAIL_INDEX_HEADER)
        return 0;
    uint64_t n = (size - MAIL_INDEX_HEADER) / MAIL_INDEX_RECORD;
    return n > MAIL_STATE_MAX ? MAIL_STATE_MAX : (uint32_t)n;
}

void mail_index_rec_write(const mail_index_rec_t *r, uint8_t out[MAIL_INDEX_RECORD]) {
    memset(out, 0, MAIL_INDEX_RECORD);
    put32(out, r->uid);
    uint64_t d = r->s.has_date ? (uint64_t)r->s.date : 0;
    for (int i = 0; i < 8; i++)
        out[4 + i] = (uint8_t)(d >> (8 * i));
    out[12] = r->s.has_date ? 1 : 0;
    // strnlen: a field is NUL-terminated within its size (summary.h), but never read past it.
    memcpy(out + 16, r->s.from, strnlen(r->s.from, MAIL_SUMMARY_FROM - 1));
    memcpy(out + 16 + MAIL_SUMMARY_FROM, r->s.subject,
           strnlen(r->s.subject, MAIL_SUMMARY_SUBJ - 1));
}

const char *mail_index_rec_parse(const uint8_t in[MAIL_INDEX_RECORD], mail_index_rec_t *r) {
    memset(r, 0, sizeof(*r));
    r->uid = get32(in);
    if (!r->uid)
        return "UID 0";
    if (in[12] & ~1u)
        return "unknown flags";
    if (!zeros(in + 13, 3))
        return "spare bytes not 0";
    uint64_t d = 0;
    for (int i = 0; i < 8; i++)
        d |= (uint64_t)in[4 + i] << (8 * i);
    r->s.has_date = in[12] & 1u;
    if (!r->s.has_date && d)
        return "a date without its flag";
    r->s.date = (int64_t)d;
    const uint8_t *from = in + 16, *subj = in + 16 + MAIL_SUMMARY_FROM;
    if (!memchr(from, 0, MAIL_SUMMARY_FROM) || !memchr(subj, 0, MAIL_SUMMARY_SUBJ))
        return "a field without its end";
    memcpy(r->s.from, from, MAIL_SUMMARY_FROM);
    memcpy(r->s.subject, subj, MAIL_SUMMARY_SUBJ);
    return NULL;
}

// A heap sort on (uid, pos), no allocation and O(n log n) whatever the order: a .idx.new comes
// newest first, nearly reversed, which would make an insertion sort quadratic.
static void sift(mail_index_map_t *m, uint32_t root, uint32_t n) {
    for (;;) {
        uint32_t c = 2 * root + 1;
        if (c >= n)
            return;
        if (c + 1 < n && (m[c + 1].uid > m[c].uid ||
                          (m[c + 1].uid == m[c].uid && m[c + 1].pos > m[c].pos)))
            c++;
        if (m[root].uid > m[c].uid || (m[root].uid == m[c].uid && m[root].pos > m[c].pos))
            return;
        mail_index_map_t t = m[root];
        m[root] = m[c];
        m[c] = t;
        root = c;
    }
}

uint32_t mail_index_map_sort(mail_index_map_t *m, uint32_t n) {
    // Heap sort on (uid, pos): ties end ordered by position, so the later one is last.
    for (uint32_t i = n / 2; i-- > 0;)
        sift(m, i, n);
    for (uint32_t end = n; end > 1;) {
        end--;
        mail_index_map_t t = m[0];
        m[0] = m[end];
        m[end] = t;
        sift(m, 0, end);
    }
    // A UID twice: the later position stays.
    uint32_t out = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (i + 1 < n && m[i + 1].uid == m[i].uid)
            continue;
        m[out++] = m[i];
    }
    return out;
}

const mail_index_map_t *mail_index_map_find(const mail_index_map_t *m, uint32_t n, uint32_t uid) {
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (m[mid].uid < uid)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < n && m[lo].uid == uid ? &m[lo] : NULL;
}
