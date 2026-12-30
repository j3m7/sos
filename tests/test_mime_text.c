// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/mime_text.c: a stored message as text, with the fixtures of tests/data/mime/ and
// messages made here: the header block, the part chosen (D3), the part list, TEXT_ONLY and
// HEADER_ONLY. Every message is fed as apps/mail/render.c feeds it, once in 4 KB pieces and once
// a byte at a time, and the two texts must be the same.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "proto/mime_text.h"
#include "test.h"

// --- a render -------------------------------------------------------------------------------------

typedef struct {
    char *b;                            // NUL-terminated
    size_t n, cap;
    bool wrote;                         // mime_text_wrote()
} out_t;

static void sink(void *arg, const uint8_t *b, size_t n) {
    out_t *o = arg;
    CHECK(n >= 1);
    while (o->n + n + 1 > o->cap)
        o->b = realloc(o->b, o->cap = o->cap ? 2 * o->cap : 4096);
    memcpy(o->b + o->n, b, n);
    o->n += n;
    o->b[o->n] = '\0';
}

static out_t render_pieces(const uint8_t *m, size_t n, unsigned flags, size_t piece) {
    out_t o = {0};
    o.b = calloc(1, o.cap = 4096);
    mime_text_t *t = malloc(mime_text_size());
    mime_text_init(t, flags, sink, &o);
    for (size_t at = 0; at < n; at += piece)
        mime_text_scan(t, m + at, n - at < piece ? n - at : piece);
    uint64_t pos = 0, end = 0;
    if (mime_text_start(t, &pos, &end)) {
        CHECK(pos <= end && end <= n);
        for (; pos < end && end <= n; pos += piece)
            mime_text_body(t, m + pos, end - pos < piece ? (size_t)(end - pos) : piece);
        mime_text_body_end(t);
    }
    mime_text_list(t);
    o.wrote = mime_text_wrote(t);
    free(t);
    return o;
}

static char *view;              // the text of the last render (freed by the next)

// Render `data` as the stored message: the text in `view`; true if it had text to show.
static bool render(const void *data, size_t n, unsigned flags) {
    out_t whole = render_pieces(data, n, flags, 4096);
    out_t bytes = render_pieces(data, n, flags, 1);
    CHECK(whole.n == bytes.n && !memcmp(whole.b, bytes.b, whole.n));
    CHECK(whole.wrote == bytes.wrote);
    free(bytes.b);
    free(view);
    view = whole.b;
    if (getenv("MIME_TEXT_DUMP"))
        fprintf(stderr, "----- wrote %d\n%s", whole.wrote, view);
    return whole.wrote;
}

static char *host_file(const char *name, size_t *len) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", MIME_FIXTURES_DIR, name);
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1);
    CHECK(fread(b, 1, (size_t)n, f) == (size_t)n);
    fclose(f);
    b[n] = '\0';
    *len = (size_t)n;
    return b;
}

static bool render_fixture(const char *name, unsigned flags) {
    size_t n;
    char *m = host_file(name, &n);
    bool wrote = m && render(m, n, flags);
    free(m);
    return wrote;
}

#define HAS(s) do {                                                                          \
        bool has_ = view && strstr(view, (s));                                               \
        CHECK(has_);                                                                         \
        if (!has_)                                                                           \
            fprintf(stderr, "  view:\n%s\n  wanted: \"%s\"\n", view ? view : "(none)", (s)); \
    } while (0)
#define LACKS(s) do {                                                                        \
        bool has_ = view && strstr(view, (s));                                               \
        CHECK(!has_);                                                                        \
        if (has_)                                                                            \
            fprintf(stderr, "  view:\n%s\n  not wanted: \"%s\"\n", view, (s));               \
    } while (0)

// Nothing in the view file that would act on a terminal.
static void check_clean(void) {
    for (const unsigned char *p = (const unsigned char *)view; p && *p; p++)
        CHECK(*p >= 0x20 || *p == '\n' || *p == '\t');
}

// --- tests ------------------------------------------------------------------------------------------

TEST(plain) {
    CHECK(render_fixture("plain.eml", 0));
    HAS("From: Ann Example <ann@example.com>\n");
    HAS("Subject: plain\n");
    LACKS("Content-Type");
    LACKS("\r");
    LACKS("-----");                     // one part: no list
    check_clean();
}

TEST(alternative_shows_the_plain_text) {
    CHECK(render_fixture("alternative.eml", 0));
    LACKS("HTML");                      // not the HTML alternative ("<p>HTML <b>body</b>.</p>")
    HAS("\nPlain body.\n");
    LACKS("(HTML, shown as text)");
    HAS("\n2     -");                   // the HTML alternative listed as part 2
    HAS("text/html");
    check_clean();
}

TEST(html_only) {
    CHECK(render_fixture("html-only.eml", 0));
    HAS("(HTML, shown as text)\n");
    LACKS("<p>");
    check_clean();
}

TEST(mixed_lists_the_attachments) {
    CHECK(render_fixture("mixed.eml", 0));
    HAS("\n2     report.pdf");
    HAS("application/pdf");
    HAS("\n3     photo.png");
    HAS("image/png");
    LACKS("mail save");                 // the program can't save a part
    check_clean();
}

TEST(nested_picks_through_alternative) {
    CHECK(render_fixture("nested.eml", 0));
    LACKS("(HTML, shown as text)");
    HAS("text/html");                   // the other alternative, listed
    HAS("image/png");
    check_clean();
}

TEST(rfc2231_and_encoded_subject) {
    CHECK(render_fixture("rfc2231.eml", 0));
    HAS("Subject: caf\xc3\xa9 \xe2\x82\xac\n");
    HAS("\xe2\x82\xac uro.pdf");
    check_clean();
}

TEST(rfc822_listed_not_opened) {
    CHECK(render_fixture("rfc822.eml", 0));
    HAS("forwarded.eml");
    HAS("message/rfc822");
    LACKS("\n2.1");                     // its parts aren't lines of the list
    CHECK(render_fixture("rfc822-single.eml", 0));
    HAS("message/rfc822");
    LACKS("\n2.1");
}

TEST(other_fixtures) {
    static const char *const names[] = {"base64.eml", "qp.eml", "deep.eml", "not-mime.eml",
                                        "missing-boundary.eml"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        bool deep = !strcmp(names[i], "deep.eml");      // text below the depth the walker opens
        CHECK_EQ(render_fixture(names[i], 0), !deep);
        if (deep)
            HAS("(no text part to show)");
        check_clean();
        CHECK(view && strstr(view, "Subject: "));
    }
}

TEST(decodes_qp_base64_charsets) {
    static const char qp[] =
        "Subject: q\r\nContent-Type: text/plain; charset=iso-8859-1\r\n"
        "Content-Transfer-Encoding: quoted-printable\r\n\r\ncaf=E9 =\r\nsoft\r\n";
    CHECK(render(qp, sizeof(qp) - 1, MIME_TEXT_ONLY));
    CHECK(view && !strcmp(view, "caf\xc3\xa9 soft\n"));
    static const char b64[] =
        "Subject: b\r\nContent-Type: text/plain; charset=utf-8\r\n"
        "Content-Transfer-Encoding: base64\r\n\r\naMOpbGxvCg==\r\n";
    CHECK(render(b64, sizeof(b64) - 1, MIME_TEXT_ONLY));
    CHECK(view && !strcmp(view, "h\xc3\xa9llo\n"));
}

TEST(hostile_bytes_are_made_safe) {
    static const char m[] =
        "Subject: =?utf-8?q?x=1B[2Jy?=\r\nFrom: a\x1b]0;t\x07 <a@b>\r\n\r\n"
        "line\x1b[31m red\r\nbell\x07\r\nlone\rcr\x9b\r\n";
    CHECK(render(m, sizeof(m) - 1, 0));
    check_clean();
    LACKS("\x1b");
    HAS("line.[31m red\n");
    HAS("lone\ncr");
}

TEST(text_only) {
    CHECK(render_fixture("mixed.eml", MIME_TEXT_ONLY));
    LACKS("Subject:");
    LACKS("report.pdf");
    LACKS("-----");
    CHECK(view && view[0] && view[strlen(view) - 1] == '\n');
    static const char img[] =
        "Subject: i\r\nContent-Type: image/png\r\nContent-Transfer-Encoding: base64\r\n\r\n"
        "iVBORw0KGgo=\r\n";
    CHECK(!render(img, sizeof(img) - 1, MIME_TEXT_ONLY));
    CHECK(view && !view[0]);
    CHECK(!render(img, sizeof(img) - 1, 0));
    HAS("(no text part to show)");
    HAS("\n1     -");                   // the image, listed
    HAS("image/png");
}

TEST(header_only) {
    static const char h[] = "Subject: big\r\nFrom: a@b\r\nContent-Type: text/plain\r\n";
    CHECK(!render(h, sizeof(h) - 1, MIME_TEXT_HEADER_ONLY));
    HAS("Subject: big\n");
    HAS("(stored as its header only: over 1 MB)\n");
    CHECK(!render(h, sizeof(h) - 1, MIME_TEXT_HEADER_ONLY | MIME_TEXT_ONLY));
    CHECK(view && !view[0]);
}

TEST(folded_and_long_header_fields) {
    char m[4096];
    int n = snprintf(m, sizeof(m), "Subject: one\r\n two\r\n\tthree\r\nTo: ");
    for (int i = 0; i < 1500; i++)
        m[n++] = 'x';
    n += snprintf(m + n, sizeof(m) - (size_t)n, "\r\nCc: c@d\r\n\r\nbody\r\n");
    CHECK(render(m, (size_t)n, 0));
    HAS("Subject: one two three\n");    // RFC 2047's decoder makes the tab a blank
    HAS("xxx ...\n");                   // cut at 1 KB
    HAS("Cc: c@d\n");
    HAS("\nbody\n");
}

TEST(large_message_is_decoded_exactly) {
    // 300 KB of text, base64: decoded exactly.
    size_t raw_n = 300 * 1024;
    char *raw = malloc(raw_n);
    for (size_t i = 0; i < raw_n; i++)
        raw[i] = (i % 61 == 60) ? '\n' : (char)('a' + i % 26);
    static const char hdr[] = "Subject: big\r\nContent-Type: text/plain; charset=us-ascii\r\n"
                              "Content-Transfer-Encoding: base64\r\n\r\n";
    static const char al[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t cap = sizeof(hdr) + raw_n * 2;
    char *m = malloc(cap);
    size_t k = sizeof(hdr) - 1, col = 0;
    memcpy(m, hdr, k);
    for (size_t i = 0; i < raw_n; i += 3) {
        uint32_t v = (uint32_t)(uint8_t)raw[i] << 16 |
                     (uint32_t)(uint8_t)(i + 1 < raw_n ? raw[i + 1] : 0) << 8 |
                     (uint8_t)(i + 2 < raw_n ? raw[i + 2] : 0);
        m[k++] = al[v >> 18 & 63];
        m[k++] = al[v >> 12 & 63];
        m[k++] = i + 1 < raw_n ? al[v >> 6 & 63] : '=';
        m[k++] = i + 2 < raw_n ? al[v & 63] : '=';
        if ((col += 4) == 76) {
            m[k++] = '\r';
            m[k++] = '\n';
            col = 0;
        }
    }
    CHECK(render(m, k, MIME_TEXT_ONLY));
    size_t want = raw_n + (raw[raw_n - 1] != '\n');
    CHECK(view && strlen(view) == want && !memcmp(view, raw, raw_n));
    free(raw);
    free(m);
}

// #530 (F055): a multipart marked as an attachment is listed, never the text shown or quoted.
TEST(an_attached_multipart_is_not_the_text) {
    static const char attached[] =
        "Subject: a\r\nMIME-Version: 1.0\r\nContent-Type: multipart/mixed; boundary=\"o\"\r\n\r\n"
        "--o\r\nContent-Type: multipart/alternative; boundary=\"i\"\r\n"
        "Content-Disposition: attachment; filename=\"inner.txt\"\r\n\r\n"
        "--i\r\nContent-Type: text/plain\r\n\r\nAttached text\r\n--i--\r\n--o--\r\n";
    CHECK(!render(attached, sizeof(attached) - 1, MIME_TEXT_ONLY));
    LACKS("Attached text");
    static const char with_text[] =
        "Subject: b\r\nMIME-Version: 1.0\r\nContent-Type: multipart/mixed; boundary=\"o\"\r\n\r\n"
        "--o\r\nContent-Type: multipart/alternative; boundary=\"i\"\r\n"
        "Content-Disposition: attachment\r\n\r\n"
        "--i\r\nContent-Type: text/plain\r\n\r\nAttached text\r\n--i--\r\n"
        "--o\r\nContent-Type: text/plain\r\n\r\nSibling text\r\n--o--\r\n";
    CHECK(render(with_text, sizeof(with_text) - 1, MIME_TEXT_ONLY));
    HAS("Sibling text");
    LACKS("Attached text");
}

TEST_MAIN(
    RUN(plain);
    RUN(alternative_shows_the_plain_text);
    RUN(html_only);
    RUN(mixed_lists_the_attachments);
    RUN(nested_picks_through_alternative);
    RUN(rfc2231_and_encoded_subject);
    RUN(rfc822_listed_not_opened);
    RUN(other_fixtures);
    RUN(decodes_qp_base64_charsets);
    RUN(hostile_bytes_are_made_safe);
    RUN(text_only);
    RUN(header_only);
    RUN(folded_and_long_header_fields);
    RUN(large_message_is_decoded_exactly);
    RUN(an_attached_multipart_is_not_the_text);
    free(view);
)
