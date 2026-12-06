// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/index.c with any bytes as an index file (the state directory is writable from any
// shell, #961). Checked: a header that parses writes back byte for byte; a record that parses
// writes back as one that parses to the same record, its fields ending within their buffers;
// the merge map, built from the input, comes out sorted by UID with no UID twice, each keeping
// its later position.

#include <stdlib.h>
#include <string.h>

#include "mail/index.h"

#include "fuzz.h"

static int same_rec(const mail_index_rec_t *a, const mail_index_rec_t *b) {
    return a->uid == b->uid && a->s.has_date == b->s.has_date && a->s.date == b->s.date &&
           !strcmp(a->s.from, b->s.from) && !strcmp(a->s.subject, b->s.subject);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size >= MAIL_INDEX_HEADER) {
        uint32_t uv, count;
        if (!mail_index_header_parse(data, &uv, &count)) {
            uint8_t back[MAIL_INDEX_HEADER];
            mail_index_header_write(back, uv, count);
            if (memcmp(back, data, MAIL_INDEX_HEADER))
                abort();
        }
        (void)mail_index_size_ok(size, count);
        (void)mail_index_new_count(size);
    }
    for (size_t at = 0; at + MAIL_INDEX_RECORD <= size; at += MAIL_INDEX_RECORD) {
        mail_index_rec_t r, again;
        if (mail_index_rec_parse(data + at, &r))
            continue;
        if (strnlen(r.s.from, sizeof(r.s.from)) >= sizeof(r.s.from) ||
            strnlen(r.s.subject, sizeof(r.s.subject)) >= sizeof(r.s.subject))
            abort();
        uint8_t back[MAIL_INDEX_RECORD];
        mail_index_rec_write(&r, back);
        if (mail_index_rec_parse(back, &again) || !same_rec(&r, &again))
            abort();
    }
    // The map: (uid, pos) pairs from the input's 4-byte words, uid from 1 to 32 so some repeat.
    static mail_index_map_t m[512];
    uint32_t n = 0;
    for (size_t at = 0; at + 1 <= size && n < 512; at++)
        m[n] = (mail_index_map_t){1u + data[at] % 32u, n}, n++;
    uint32_t last[33] = {0};
    for (uint32_t i = 0; i < n; i++)
        last[m[i].uid] = m[i].pos;
    uint32_t k = mail_index_map_sort(m, n);
    for (uint32_t i = 0; i < k; i++) {
        if ((i && m[i - 1].uid >= m[i].uid) || m[i].pos != last[m[i].uid])
            abort();
        if (mail_index_map_find(m, k, m[i].uid) != &m[i])
            abort();
    }
    return 0;
}
