// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/summary.c and index.c (#961): the streaming header scan against mail_header_field()
// on the same bytes, cut into pieces every way; the summary `mail list` shows; the index file's
// header, records, sizes and the .idx.new merge map.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "proto/header.h"
#include "proto/index.h"
#include "proto/summary.h"

#include "test.h"

static const char *const field_names[MAIL_HDR_N] = {"Date", "From", "Subject"};

// The scan of buf[0, n), fed in pieces of the given sizes (cycled; 0 = all at once), against
// mail_header_field() on the window `mail list` reads.
static bool scan_matches(const char *buf, size_t n, const size_t *pieces, size_t npieces) {
    mail_hdr_scan_t s;
    mail_hdr_scan_init(&s);
    size_t at = 0, k = 0;
    while (at < n) {
        size_t want = npieces && pieces[k % npieces] ? pieces[k % npieces] : n - at;
        if (want > n - at)
            want = n - at;
        mail_hdr_scan_feed(&s, buf + at, want);
        at += want;
        k++;
    }
    mail_hdr_scan_finish(&s);
    size_t window = n < MAIL_HDR_WINDOW ? n : MAIL_HDR_WINDOW;
    bool ok = true;
    for (int f = 0; f < MAIL_HDR_N; f++) {
        char want[MAIL_HDR_FIELD];
        bool got = mail_header_field(buf, window, field_names[f], want, sizeof(want));
        if (got != s.got[f] || (got && strcmp(want, s.field[f]))) {
            printf("  %s: want %d \"%s\", scan %d \"%s\"\n", field_names[f], got,
                   got ? want : "", s.got[f], s.got[f] ? s.field[f] : "");
            ok = false;
        }
    }
    return ok;
}

// Every way of cutting buf into two pieces, and byte by byte.
static bool scan_matches_all_cuts(const char *buf, size_t n) {
    bool ok = scan_matches(buf, n, NULL, 0);
    size_t one = 1;
    ok = ok && scan_matches(buf, n, &one, 1);
    for (size_t cut = 1; ok && cut < n; cut++) {
        size_t pieces[2] = {cut, n};
        ok = scan_matches(buf, n, pieces, 2);
    }
    return ok;
}

#define CUTS(lit) CHECK(scan_matches_all_cuts(lit, sizeof(lit) - 1))

TEST(scan_follows_mail_header_field) {
    CUTS("Return-Path: <a@example.com>\r\n"
         "Subject: a long subject\r\n"
         " that goes on\r\n"
         "\tand on\r\n"
         "from:   Ann <ann@example.com>  \r\n"
         "Date: Tue, 29 Nov 2026 12:34:56 -0800\r\n"
         "\r\n"
         "Subject: not a header field: the body\r\n");
    CUTS("Subject: plain\nFrom: x\n\nbody");                // LF only
    CUTS("Subject:");                                       // no value, no line end
    CUTS("Subject");                                        // no colon
    CUTS("Subject: a \0 \0b \0");                           // NULs dropped, then trimmed
    CUTS("\r\nSubject: after an empty first line\r\n");
    CUTS("\nSubject: after an empty first line\n");
    CUTS("\rSubject: a lone CR first\r\nFrom: f\r\n");
    CUTS("Subject: one\rFrom: same line after a lone CR\r\n");
    CUTS("Subject: one\r folded by a lone CR\r\n");
    CUTS("Subject: one\n\tfolded by LF\nDate: 1 Mar 2026 00:00:00 +0000\n");
    CUTS("Subject: first\r\nSubject: second\r\nFrom: a\r\nFrom: b\r\n");
    CUTS("SUBJECT: upper\r\nfRoM: mixed\r\nDATE: 1 Mar 2026 00:00:00 +0000\r\n");
    CUTS("Subj: short\r\nSubjects: long\r\nX-Subject: other\r\n Subject: folded name\r\n");
    CUTS("Subject : space before the colon\r\nFrom:no space\r\n");
    CUTS("Subject: ends in CR LF at the end\r\n");
    CUTS("Subject: ends in CR\r");
    CUTS("Subject: ends in LF\n");
    CUTS("Subject: x\r\r\nFrom: after CR CR LF\r\n");
    CUTS("Subject: x\r\n\r\nFrom: in the body\r\n");
    CUTS("Subject: x\n\r\nFrom: in the body\r\n");
    CUTS("Da\nte: split name\r\nDate:\r\n folded empty start\r\n");
    CUTS("From: \t \r\n \t \r\nSubject: blanks only\r\n");
}

// A long value is cut at MAIL_HDR_FIELD - 1 bytes, as mail_header_field() cuts it.
TEST(scan_cuts_long_fields) {
    static char buf[2048];
    size_t n = (size_t)snprintf(buf, sizeof(buf), "Subject: ");
    for (int i = 0; i < 300; i++)
        buf[n++] = (char)('a' + i % 26);
    n += (size_t)snprintf(buf + n, sizeof(buf) - n, "  \r\n \r\nFrom: x\r\n\r\n");
    CHECK(scan_matches_all_cuts(buf, n));
}

// Only the first MAIL_HDR_WINDOW bytes count, as `mail list` reads no more: a field just inside,
// one whose name crosses the end, one after it.
TEST(scan_stops_at_the_window) {
    static char buf[MAIL_HDR_WINDOW + 64];
    for (size_t at = MAIL_HDR_WINDOW - 12; at <= MAIL_HDR_WINDOW + 2; at++) {
        // One long line up to `at`, then "Subject:" starting exactly there.
        size_t n = (size_t)snprintf(buf, sizeof(buf), "X-Long: ");
        while (n < at - 1)
            buf[n++] = 'a';
        buf[n++] = '\n';
        n += (size_t)snprintf(buf + n, sizeof(buf) - n, "Subject: near the end\r\n");
        size_t pieces[3] = {4096, 2048, 1};
        CHECK(scan_matches(buf, n, NULL, 0));
        CHECK(scan_matches(buf, n, pieces, 3));
    }
}

// Pseudo-random headers made of the bytes that matter, in random pieces.
static uint32_t rng = 961;
static uint32_t next(void) {
    rng = rng * 1664525u + 1013904223u;
    return rng >> 8;
}

TEST(scan_matches_on_random_headers) {
    static const char *const bits[] = {
        "Subject:", "subject:", "From:", "FROM:", "Date:", "date:", "Subj", "X-", ": ", " ",
        "\t", "\r", "\n", "\r\n", "\r\n ", "\n\t", "a", "<b@c>", "\"", "=?utf-8?q?x?=",
        "\0", "\r\n\r\n", "1 Mar 2026 00:00:00 +0000",
    };
    static char buf[4096];
    int failed = 0;
    for (int round = 0; round < 3000 && failed < 3; round++) {
        size_t n = 0, parts = 1 + next() % 60;
        for (size_t p = 0; p < parts; p++) {
            const char *b = bits[next() % (sizeof(bits) / sizeof(bits[0]))];
            size_t len = *b ? strlen(b) : 1;        // "\0": one NUL byte
            if (n + len > sizeof(buf))
                break;
            memcpy(buf + n, b, len);
            n += len;
        }
        size_t pieces[4] = {1 + next() % 7, 1 + next() % 13, 1 + next() % 3, 1 + next() % 40};
        if (!scan_matches(buf, n, pieces, 4)) {
            failed++;
            printf("  round %d failed\n", round);
        }
    }
    CHECK_EQ(failed, 0);
}

static void summary_of(const char *hdr, mail_summary_t *out) {
    mail_hdr_scan_t s;
    mail_hdr_scan_init(&s);
    mail_hdr_scan_feed(&s, hdr, strlen(hdr));
    mail_hdr_scan_finish(&s);
    mail_summary_make(&s, out);
}

TEST(summary_is_what_mail_list_shows) {
    mail_summary_t m;
    summary_of("From: \"Ann Smith\" <ann@example.com>\r\nSubject: hello\r\n"
               "Date: Sun, 1 Mar 2026 00:00:00 +0000\r\n\r\n", &m);
    CHECK(!strcmp(m.from, "Ann Smith"));
    CHECK(!strcmp(m.subject, "hello"));
    CHECK(m.has_date);
    CHECK_EQ(m.date, 1772323200);
    summary_of("From: ann@example.com\r\nSubject: =?UTF-8?Q?Jos=C3=A9?=\r\nDate: never\r\n", &m);
    CHECK(!strcmp(m.from, "ann@example.com"));              // a bare address as it is
    CHECK(!strcmp(m.subject, "Jos\xc3\xa9"));               // decoded (RFC 2047)
    CHECK(!m.has_date);
    summary_of("X: nothing\r\n\r\n", &m);
    CHECK(!m.from[0] && !m.subject[0] && !m.has_date);
    // A long subject: cut to fit at a UTF-8 boundary, NUL-terminated within its field.
    static char hdr[512];
    size_t n = (size_t)snprintf(hdr, sizeof(hdr), "Subject: ");
    for (int i = 0; i < 70; i++)
        n += (size_t)snprintf(hdr + n, sizeof(hdr) - n, "\xc3\xa9");
    snprintf(hdr + n, sizeof(hdr) - n, "\r\n\r\n");
    summary_of(hdr, &m);
    CHECK(strlen(m.subject) < MAIL_SUMMARY_SUBJ);
    CHECK(((unsigned char)m.subject[strlen(m.subject) - 1] & 0xc0) != 0xc0);  // no lead byte last
}

TEST(index_header) {
    uint8_t h[MAIL_INDEX_HEADER];
    uint32_t uv, n;
    mail_index_header_write(h, 1733500000, 42);
    CHECK(!memcmp(h, "SOSMIX\n\x01", 8));
    CHECK(mail_index_header_parse(h, &uv, &n) == NULL);
    CHECK_EQ(uv, 1733500000u);
    CHECK_EQ(n, 42u);
    h[7] = 2;
    CHECK(mail_index_header_parse(h, &uv, &n) != NULL);     // another version
    mail_index_header_write(h, 0, 0);
    CHECK(mail_index_header_parse(h, &uv, &n) != NULL);     // no UIDVALIDITY
    mail_index_header_write(h, 7, 0);
    h[31] = 1;
    CHECK(mail_index_header_parse(h, &uv, &n) != NULL);     // spare not 0
    mail_index_header_write(h, 7, 0);
    h[0] = 'X';
    CHECK(mail_index_header_parse(h, &uv, &n) != NULL);     // magic
}

TEST(index_sizes) {
    CHECK(mail_index_size_ok(32, 0));
    CHECK(mail_index_size_ok(32 + 176 * 3, 3));
    CHECK(!mail_index_size_ok(32 + 176 * 3 + 1, 3));
    CHECK(!mail_index_size_ok(32 + 176 * 2, 3));
    CHECK(mail_index_size_ok(32 + 176 * 2000ull, 2000));
    CHECK(!mail_index_size_ok(32 + 176 * 2001ull, 2001));   // over the cap
    CHECK_EQ(mail_index_new_count(0), 0u);
    CHECK_EQ(mail_index_new_count(31), 0u);
    CHECK_EQ(mail_index_new_count(32 + 175), 0u);           // a partial record: dropped
    CHECK_EQ(mail_index_new_count(32 + 176 * 5 + 100), 5u);
    CHECK_EQ(mail_index_new_count(32 + 176 * 3000ull), 2000u);
}

TEST(index_records) {
    mail_index_rec_t r = {.uid = 1999};
    r.s.has_date = true;
    r.s.date = -86400;                                      // before 1970: still a date
    strcpy(r.s.from, "Jos\xc3\xa9 P\xc3\xa9rez");
    memset(r.s.subject, 'x', MAIL_SUMMARY_SUBJ - 1);        // a full field
    uint8_t b[MAIL_INDEX_RECORD];
    mail_index_rec_write(&r, b);
    mail_index_rec_t back;
    CHECK(mail_index_rec_parse(b, &back) == NULL);
    CHECK_EQ(back.uid, 1999u);
    CHECK(back.s.has_date && back.s.date == -86400);
    CHECK(!strcmp(back.s.from, r.s.from));
    CHECK(!strcmp(back.s.subject, r.s.subject));
    uint8_t again[MAIL_INDEX_RECORD];
    mail_index_rec_write(&back, again);
    CHECK(!memcmp(b, again, sizeof(b)));                    // what parses writes back the same

    mail_index_rec_t none = {.uid = 3};
    mail_index_rec_write(&none, b);
    CHECK(mail_index_rec_parse(b, &back) == NULL && !back.s.has_date && back.s.date == 0);

    uint8_t bad[MAIL_INDEX_RECORD];
    memcpy(bad, b, sizeof(bad));
    bad[0] = bad[1] = bad[2] = bad[3] = 0;
    CHECK(mail_index_rec_parse(bad, &back) != NULL);        // UID 0
    memcpy(bad, b, sizeof(bad));
    bad[12] = 2;
    CHECK(mail_index_rec_parse(bad, &back) != NULL);        // unknown flag
    memcpy(bad, b, sizeof(bad));
    bad[14] = 1;
    CHECK(mail_index_rec_parse(bad, &back) != NULL);        // spare
    memcpy(bad, b, sizeof(bad));
    bad[4] = 1;
    CHECK(mail_index_rec_parse(bad, &back) != NULL);        // a date without its flag
    memcpy(bad, b, sizeof(bad));
    memset(bad + 16, 'a', MAIL_SUMMARY_FROM);
    CHECK(mail_index_rec_parse(bad, &back) != NULL);        // a sender without its NUL
    memcpy(bad, b, sizeof(bad));
    memset(bad + 16 + MAIL_SUMMARY_FROM, 'a', MAIL_SUMMARY_SUBJ);
    CHECK(mail_index_rec_parse(bad, &back) != NULL);        // a subject without its NUL
}

// A record of summary m: parses, and writes back as the same bytes.
static bool round_trips(const mail_summary_t *m) {
    mail_index_rec_t r = {.uid = 7, .s = *m}, back;
    uint8_t b[MAIL_INDEX_RECORD], again[MAIL_INDEX_RECORD];
    mail_index_rec_write(&r, b);
    if (mail_index_rec_parse(b, &back) != NULL)
        return false;
    mail_index_rec_write(&back, again);
    return !memcmp(b, again, sizeof(b));
}

// A record with sender `from` (its bytes as given, then 0s).
static const char *from_parses(const char *from, size_t n) {
    mail_index_rec_t r = {.uid = 7}, back;
    uint8_t b[MAIL_INDEX_RECORD];
    mail_index_rec_write(&r, b);
    memcpy(b + 16, from, n);
    return mail_index_rec_parse(b, &back);
}

// The file can be written from any shell (#1094 review): a date a reader's zone offset would
// overflow, terminal escapes and bytes that aren't UTF-8 don't parse; whatever the summary
// makes does.
TEST(index_records_from_any_shell) {
    mail_index_rec_t r = {.uid = 9}, back;
    uint8_t b[MAIL_INDEX_RECORD];
    r.s.has_date = true;
    int64_t lo = 0, hi = 0;
    // The bounds are exactly the dates furthest out that Date can give.
    CHECK(mail_date_parse("1 Jan 1000 00:00:00 +9959", &lo));
    CHECK(mail_date_parse("31 Dec 9999 23:59:59 -9959", &hi));
    const int64_t dates[] = {lo, hi, 0, -1, 1772323200};
    for (size_t i = 0; i < sizeof(dates) / sizeof(dates[0]); i++) {
        r.s.date = dates[i];
        mail_index_rec_write(&r, b);
        CHECK(mail_index_rec_parse(b, &back) == NULL && back.s.date == dates[i]);
    }
    const int64_t wild[] = {lo - 1, hi + 1, INT64_MAX, INT64_MIN};
    for (size_t i = 0; i < sizeof(wild) / sizeof(wild[0]); i++) {
        r.s.date = wild[i];
        mail_index_rec_write(&r, b);
        CHECK(mail_index_rec_parse(b, &back) != NULL);
    }

    CHECK(from_parses("Ann", 3) == NULL);
    CHECK(from_parses("Jos\xc3\xa9 \xef\xbf\xbd \xf0\x9f\x98\x80 \xf4\x8f\xbf\xbf", 19) == NULL);
    static const struct {
        const char *b;
        size_t n;
    } bad[] = {
        {"\x1b]0;x\x07\x1b[2J", 10},     // escapes
        {"a\tb", 3}, {"a\nb", 3}, {"a\rb", 3}, {"\x7f", 1},
        {"\xc2\x85", 2},                  // C1 (NEL)
        {"\xc2\x9b", 2},                  // C1 (CSI)
        {"\xc3\x28", 2},                  // a lead byte without its continuation
        {"\x80", 1}, {"\xbf", 1},           // a lone continuation
        {"\xc0\xaf", 2}, {"\xc1\xbf", 2},   // overlong 2-byte
        {"\xe0\x80\xaf", 3},               // overlong 3-byte
        {"\xed\xa0\x80", 3},               // a surrogate
        {"\xf0\x80\x80\xaf", 4},           // overlong 4-byte
        {"\xf4\x90\x80\x80", 4},           // past U+10FFFF
        {"\xf5\x80\x80\x80", 4}, {"\xff", 1},
        {"\xe2\x82", 2},                  // cut short by the NUL
        {"a\0b", 3},                       // something after the NUL
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(from_parses(bad[i].b, bad[i].n) != NULL);
    // A lead byte in the field's last places, with no room for its NUL.
    char full[MAIL_SUMMARY_FROM];
    memset(full, 'a', sizeof(full));
    memcpy(full + MAIL_SUMMARY_FROM - 3, "\xe2\x82\xac", 3);
    CHECK(from_parses(full, sizeof(full)) != NULL);
    memcpy(full + MAIL_SUMMARY_FROM - 4, "\xe2\x82\xac", 4);  // ...and with it
    CHECK(from_parses(full, sizeof(full)) == NULL);

    // What the summary makes of hostile headers parses: escapes, C1, bytes that aren't UTF-8,
    // a cut multi-byte character, a Date at its extremes.
    mail_summary_t m;
    summary_of("From: \x1b]0;x\x07 <a@b>\r\nSubject: \x1b[2J\xc2\x9b\x7f\xc3\x28\xed\xa0\x80\r\n"
               "Date: 31 Dec 9999 23:59:59 -9959\r\n\r\n", &m);
    CHECK(m.has_date && m.date == hi);
    CHECK(round_trips(&m));
    summary_of("From: =?UTF-8?B?G10wO3gHG1sySg==?=\r\nSubject: =?ISO-8859-1?Q?=85=9B?=\r\n"
               "Date: 1 Jan 1000 00:00:00 +9959\r\n\r\n", &m);
    CHECK(m.has_date && m.date == lo);
    CHECK(round_trips(&m));
    static char hdr[600];
    size_t n = (size_t)snprintf(hdr, sizeof(hdr), "From: ");
    for (int i = 0; i < 40; i++)
        n += (size_t)snprintf(hdr + n, sizeof(hdr) - n, "\xe2\x82\xac");
    snprintf(hdr + n, sizeof(hdr) - n, "\r\n\r\n");
    summary_of(hdr, &m);
    CHECK(round_trips(&m));
}

TEST(index_map) {
    // A .idx.new comes newest first; a UID downloaded twice keeps its later position.
    mail_index_map_t m[8] = {{50, 0}, {40, 1}, {30, 2}, {50, 3}, {10, 4}, {20, 5}, {30, 6},
                             {5, 7}};
    uint32_t n = mail_index_map_sort(m, 8);
    CHECK_EQ(n, 6u);
    static const uint32_t uids[6] = {5, 10, 20, 30, 40, 50};
    for (uint32_t i = 0; i < n; i++)
        CHECK_EQ(m[i].uid, uids[i]);
    CHECK_EQ(mail_index_map_find(m, n, 50)->pos, 3u);
    CHECK_EQ(mail_index_map_find(m, n, 30)->pos, 6u);
    CHECK_EQ(mail_index_map_find(m, n, 5)->pos, 7u);
    CHECK(mail_index_map_find(m, n, 25) == NULL);
    CHECK(mail_index_map_find(m, n, 99) == NULL);
    CHECK(mail_index_map_find(m, 0, 5) == NULL);
    CHECK_EQ(mail_index_map_sort(m, 0), 0u);
    // 2,000 in reverse order, as a first sync appends them.
    static mail_index_map_t big[2000];
    for (uint32_t i = 0; i < 2000; i++)
        big[i] = (mail_index_map_t){2000 - i, i};
    CHECK_EQ(mail_index_map_sort(big, 2000), 2000u);
    bool sorted = true;
    for (uint32_t i = 0; i < 2000; i++)
        sorted = sorted && big[i].uid == i + 1 && big[i].pos == 1999 - i;
    CHECK(sorted);
}

int main(void) {
    RUN(scan_follows_mail_header_field);
    RUN(scan_cuts_long_fields);
    RUN(scan_stops_at_the_window);
    RUN(scan_matches_on_random_headers);
    RUN(summary_is_what_mail_list_shows);
    RUN(index_header);
    RUN(index_sizes);
    RUN(index_records);
    RUN(index_records_from_any_shell);
    RUN(index_map);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
