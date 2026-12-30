// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/summary.c with any bytes as a message (anyone can send mail), cut into pieces the
// input chooses. Checked: the streaming scan captures exactly what mail_header_field() finds in
// the same window, whatever the cuts (`mail list` must show the same either way, #961); the
// summary's fields end within their buffers, and its index record parses and writes back as the
// same bytes (a record the index refuses would show differently from the file, #1094 review).

#include <stdlib.h>
#include <string.h>

#include "proto/header.h"
#include "proto/index.h"
#include "proto/summary.h"

#include "fuzz.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static const char *const names[MAIL_HDR_N] = {"Date", "From", "Subject"};
    if (size < 3)
        return 0;
    size_t cut[3] = {1u + data[0] % 64u, 1u + data[1], 1u + data[2] % 8u};   // piece sizes
    const char *msg = (const char *)data + 3;
    size_t n = size - 3;
    mail_hdr_scan_t s;
    mail_hdr_scan_init(&s);
    for (size_t at = 0, k = 0; at < n; k++) {
        size_t want = cut[k % 3] < n - at ? cut[k % 3] : n - at;
        mail_hdr_scan_feed(&s, msg + at, want);
        at += want;
    }
    mail_hdr_scan_finish(&s);
    size_t window = n < MAIL_HDR_WINDOW ? n : MAIL_HDR_WINDOW;
    for (int f = 0; f < MAIL_HDR_N; f++) {
        char want[MAIL_HDR_FIELD];
        bool got = mail_header_field(msg, window, names[f], want, sizeof(want));
        if (got != s.got[f] || (got && strcmp(want, s.field[f])))
            abort();
    }
    mail_summary_t m;
    mail_summary_make(&s, &m);
    if (strnlen(m.from, sizeof(m.from)) >= sizeof(m.from) ||
        strnlen(m.subject, sizeof(m.subject)) >= sizeof(m.subject))
        abort();
    mail_index_rec_t r = {.uid = 1, .s = m}, back;
    uint8_t rec[MAIL_INDEX_RECORD], again[MAIL_INDEX_RECORD];
    mail_index_rec_write(&r, rec);
    if (mail_index_rec_parse(rec, &back) != NULL)
        abort();
    mail_index_rec_write(&back, again);
    if (memcmp(rec, again, sizeof(rec)) != 0)
        abort();
    return 0;
}
