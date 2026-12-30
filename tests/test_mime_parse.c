// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/mime_parse.c: the part structure of a stored message. Every message is walked whole,
// a byte at a time and in random pieces, and the three part lists must be the same.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "proto/mime.h"

#include "test.h"

// The fixtures tools/make-mime-fixtures.py writes. CMake may name the directory; else it's
// found from this file's path.
#ifdef MIME_FIXTURES_DIR
static const char *const fixtures_dir = MIME_FIXTURES_DIR;
#else
static const char *const fixtures_dir = NULL;
#endif

#define PARTS_MAX 64

typedef struct {
    mime_part_t p[PARTS_MAX];
    size_t n, calls;
} list_t;

static void collect(void *arg, const mime_part_t *part) {
    list_t *l = arg;
    if (l->n < PARTS_MAX)
        l->p[l->n++] = *part;
    l->calls++;
}

static mime_parse_t *walker;

static unsigned rnd_state = 1;

static unsigned rnd(void) {
    rnd_state = rnd_state * 1103515245u + 12345u;
    return rnd_state >> 16;
}

// piece 0: random pieces (1 to 64 bytes); SIZE_MAX: all at once.
static void walk_pieces(const char *msg, size_t len, size_t piece, list_t *l) {
    memset(l, 0, sizeof(*l));
    mime_parse_init(walker, collect, l);
    for (size_t at = 0; at < len;) {
        size_t n = piece ? piece : 1 + rnd() % 64;
        if (n > len - at)
            n = len - at;
        mime_parse_feed(walker, (const uint8_t *)msg + at, n);
        at += n;
    }
    mime_parse_end(walker);
    mime_parse_feed(walker, (const uint8_t *)"--x\r\n", 5);  // after the end: ignored
    mime_parse_end(walker);
}

static bool same_part(const mime_part_t *a, const mime_part_t *b) {
    return !strcmp(a->num, b->num) && !strcmp(a->type, b->type)
        && !strcmp(a->charset, b->charset) && !strcmp(a->name, b->name) && a->cte == b->cte
        && a->attachment == b->attachment && a->multipart == b->multipart
        && a->opaque == b->opaque && a->depth == b->depth && a->body_start == b->body_start
        && a->body_end == b->body_end;
}

static bool same_list(const list_t *a, const list_t *b) {
    if (a->n != b->n || a->calls != b->calls)
        return false;
    for (size_t i = 0; i < a->n; i++)
        if (!same_part(&a->p[i], &b->p[i]))
            return false;
    return true;
}

static list_t whole, other;

// Walks msg whole, a byte at a time and in random pieces: the same parts every time. Checks
// what holds for any message, and returns the whole walk's list.
static const list_t *walk_n(const char *msg, size_t len) {
    walk_pieces(msg, len, SIZE_MAX, &whole);
    walk_pieces(msg, len, 1, &other);
    CHECK(same_list(&whole, &other));
    for (int k = 0; k < 4; k++) {
        walk_pieces(msg, len, 0, &other);
        CHECK(same_list(&whole, &other));
    }
    CHECK(whole.n >= 1 && whole.n == whole.calls);
    if (whole.n) {
        const mime_part_t *m = &whole.p[whole.n - 1];
        CHECK(m->depth == 0 && !m->num[0]);         // the message itself, last
        for (size_t i = 0; i + 1 < whole.n; i++)
            CHECK(whole.p[i].depth >= 1 && whole.p[i].num[0]);
    }
    for (size_t i = 0; i < whole.n; i++) {
        const mime_part_t *p = &whole.p[i];
        CHECK(p->body_start <= p->body_end && p->body_end <= len);
        CHECK(p->depth <= MIME_DEPTH_MAX);
    }
    return &whole;
}

static const list_t *walk(const char *msg) {
    return walk_n(msg, strlen(msg));
}

// "num:type" for each part, blank-separated, with '*' after an opaque one.
static const char *shape(const list_t *l) {
    static char s[1024];
    s[0] = '\0';
    for (size_t i = 0; i < l->n; i++) {
        snprintf(s + strlen(s), sizeof(s) - strlen(s), "%s%s:%s%s", i ? " " : "", l->p[i].num,
                 l->p[i].type, l->p[i].opaque ? "*" : "");
    }
    return s;
}

static char body_buf[4096];

static const char *body(const char *msg, const mime_part_t *p) {
    size_t n = (size_t)(p->body_end - p->body_start);
    if (n >= sizeof(body_buf))
        n = sizeof(body_buf) - 1;
    memcpy(body_buf, msg + p->body_start, n);
    body_buf[n] = '\0';
    return body_buf;
}

static int str_eq(const char *a, const char *b) {
    if (strcmp(a, b))
        fprintf(stderr, "  got \"%s\"\n  not \"%s\"\n", a, b);
    return !strcmp(a, b);
}

#define SHAPE(l, s) CHECK(str_eq(shape(l), (s)))
#define BODY(msg, part, s) CHECK(str_eq(body((msg), (part)), (s)))

TEST(not_mime) {
    static const char m[] = "From: a@example.com\r\nSubject: hi\r\n\r\nhello\r\nthere\r\n";
    const list_t *l = walk(m);
    SHAPE(l, "1:text/plain :text/plain");
    BODY(m, &l->p[0], "hello\r\nthere\r\n");
    BODY(m, &l->p[1], "hello\r\nthere\r\n");
    CHECK_EQ(l->p[0].depth, 1);
    CHECK(!l->p[0].charset[0] && l->p[0].cte == MIME_CTE_7BIT && !l->p[1].multipart);
    // LF only, and MIME-Version without a Content-Type.
    static const char lf[] = "MIME-Version: 1.0\nSubject: x\n\nbody\n";
    l = walk(lf);
    SHAPE(l, "1:text/plain :text/plain");
    BODY(lf, &l->p[0], "body\n");
}

TEST(single_part) {
    static const char m[] =
        "Subject: x\r\n"
        "Content-Type: TEXT/Plain;\r\n"
        "\tcharset=\"ISO-8859-1\"; name=x.txt\r\n"
        "Content-Transfer-Encoding: Quoted-Printable\r\n"
        "\r\n"
        "caf=E9\r\n";
    const list_t *l = walk(m);
    SHAPE(l, "1:text/plain :text/plain");
    CHECK(!strcmp(l->p[0].charset, "ISO-8859-1") && !strcmp(l->p[0].name, "x.txt"));
    CHECK_EQ(l->p[0].cte, MIME_CTE_QP);
    CHECK(!strcmp(l->p[1].charset, "ISO-8859-1") && l->p[1].cte == MIME_CTE_QP);
    BODY(m, &l->p[0], "caf=E9\r\n");
    // Not a type: the default stands.
    l = walk("Content-Type: text\r\nContent-Transfer-Encoding: x-uuencode\r\n\r\nb");
    SHAPE(l, "1:text/plain :text/plain");
    CHECK_EQ(l->p[0].cte, MIME_CTE_OTHER);
    l = walk("Content-Type: /x\r\nContent-Transfer-Encoding: base64\r\n\r\nb");
    SHAPE(l, "1:text/plain :text/plain");
    CHECK_EQ(l->p[0].cte, MIME_CTE_BASE64);
    // The first Content-Type counts.
    l = walk("Content-Type: text/html\r\nContent-Type: image/png\r\n\r\n<p>");
    SHAPE(l, "1:text/html :text/html");
    // An unknown charset is kept as named.
    l = walk("Content-Type: text/plain; charset=koi8-r\r\n\r\nb");
    CHECK(!strcmp(l->p[0].charset, "koi8-r"));
}

static const char alt[] =
    "Content-Type: multipart/alternative; boundary=\"b1\"\r\n"
    "MIME-Version: 1.0\r\n"
    "\r\n"
    "preamble\r\n"
    "--b1\r\n"
    "Content-Type: text/plain; charset=utf-8\r\n"
    "\r\n"
    "plain\r\n"
    "--b1\r\n"
    "Content-Type: text/html\r\n"
    "\r\n"
    "<p>html</p>\r\n"
    "\r\n"
    "--b1--\r\n"
    "epilogue\r\n";

TEST(alternative) {
    const list_t *l = walk(alt);
    SHAPE(l, "1:text/plain 2:text/html :multipart/alternative");
    BODY(alt, &l->p[0], "plain");
    BODY(alt, &l->p[1], "<p>html</p>\r\n");
    CHECK(l->p[2].multipart && !l->p[0].multipart);
    CHECK(!strncmp(body(alt, &l->p[2]), "preamble\r\n--b1", 14));
    CHECK_EQ(l->p[0].depth, 1);
    CHECK(!strcmp(l->p[0].charset, "utf-8"));
}

TEST(nested) {
    static const char m[] =
        "Content-Type: multipart/mixed; boundary=outer\r\n"
        "\r\n"
        "--outer\r\n"
        "Content-Type: multipart/alternative; boundary=inner\r\n"
        "\r\n"
        "--inner\r\n"
        "\r\n"
        "a\r\n"
        "--inner\r\n"
        "Content-Type: text/html\r\n"
        "\r\n"
        "b\r\n"
        "--inner--\r\n"
        "inner epilogue\r\n"
        "--outer\r\n"
        "Content-Type: application/pdf; name=\"n.pdf\"\r\n"
        "Content-Disposition: attachment; filename*=utf-8''%E2%82%AC.pdf\r\n"
        "Content-Transfer-Encoding: base64\r\n"
        "\r\n"
        "JVBE\r\n"
        "--outer--\r\n";
    const list_t *l = walk(m);
    SHAPE(l, "1.1:text/plain 1.2:text/html 1:multipart/alternative 2:application/pdf "
             ":multipart/mixed");
    BODY(m, &l->p[0], "a");
    BODY(m, &l->p[1], "b");
    // A multipart's body runs to its parent's next boundary, its epilogue included.
    CHECK(str_eq(body(m, &l->p[2]) + strlen(body(m, &l->p[2])) - 14, "inner epilogue"));
    CHECK_EQ(l->p[2].depth, 1);
    CHECK_EQ(l->p[0].depth, 2);
    CHECK(l->p[3].attachment && l->p[3].cte == MIME_CTE_BASE64);
    CHECK(!strcmp(l->p[3].name, "\xe2\x82\xac.pdf"));      // filename wins over name
    BODY(m, &l->p[3], "JVBE");
}

TEST(names) {
    // Content-Disposition's filename wins over Content-Type's name, whatever the order.
    const list_t *l = walk("Content-Disposition: inline; filename=a.txt\r\n"
                           "Content-Type: text/plain; name=b.txt\r\n\r\nx");
    CHECK(!strcmp(l->p[0].name, "a.txt") && !l->p[0].attachment);
    l = walk("Content-Type: text/plain; name=\"=?utf-8?q?caf=C3=A9?=.txt\"\r\n\r\nx");
    CHECK(!strcmp(l->p[0].name, "caf\xc3\xa9.txt"));
    l = walk("Content-Disposition: ATTACHMENT\r\n\r\nx");
    CHECK(l->p[0].attachment && !l->p[0].name[0]);
}

TEST(rfc822) {
    static const char m[] =
        "Content-Type: multipart/mixed; boundary=o\r\n"
        "\r\n"
        "--o\r\n"
        "\r\n"
        "text\r\n"
        "--o\r\n"
        "Content-Type: message/rfc822\r\n"
        "Content-Disposition: attachment; filename=fwd.eml\r\n"
        "\r\n"
        "Subject: inner\r\n"
        "Content-Type: multipart/alternative; boundary=i\r\n"
        "\r\n"
        "--i\r\n"
        "\r\n"
        "ia\r\n"
        "--i\r\n"
        "Content-Type: text/html\r\n"
        "\r\n"
        "ib\r\n"
        "--i--\r\n"
        "--o\r\n"
        "Content-Type: message/rfc822\r\n"
        "\r\n"
        "Subject: single\r\n"
        "\r\n"
        "sb\r\n"
        "--o--\r\n";
    const list_t *l = walk(m);
    SHAPE(l, "1:text/plain 2.1:text/plain 2.2:text/html 2:message/rfc822 3.1:text/plain "
             "3:message/rfc822 :multipart/mixed");
    BODY(m, &l->p[1], "ia");
    BODY(m, &l->p[2], "ib");
    CHECK(!strncmp(body(m, &l->p[3]), "Subject: inner\r\n", 16));
    CHECK(l->p[3].multipart && l->p[3].attachment && !strcmp(l->p[3].name, "fwd.eml"));
    CHECK_EQ(l->p[3].depth, 1);
    CHECK_EQ(l->p[1].depth, 2);
    BODY(m, &l->p[4], "sb");
    CHECK_EQ(l->p[4].depth, 2);
    CHECK(!strncmp(body(m, &l->p[5]), "Subject: single\r\n", 17));
}

TEST(digest) {
    // In multipart/digest a part with no Content-Type is a message/rfc822.
    static const char m[] =
        "Content-Type: multipart/digest; boundary=d\r\n"
        "\r\n"
        "--d\r\n"
        "\r\n"
        "Subject: one\r\n"
        "\r\n"
        "body one\r\n"
        "--d\r\n"
        "Content-Type: text/plain\r\n"
        "\r\n"
        "two\r\n"
        "--d--\r\n";
    const list_t *l = walk(m);
    SHAPE(l, "1.1:text/plain 1:message/rfc822 2:text/plain :multipart/digest");
    BODY(m, &l->p[0], "body one");
}

TEST(missing_close) {
    // §9: a missing closing boundary: the last part runs to the end of the file.
    static const char m[] =
        "Content-Type: multipart/mixed; boundary=b\r\n\r\n--b\r\n\r\none\r\n--b\r\n\r\ntwo\r\n";
    const list_t *l = walk(m);
    SHAPE(l, "1:text/plain 2:text/plain :multipart/mixed");
    BODY(m, &l->p[1], "two\r\n");
    // Nested: the outer close ends the inner multipart too.
    static const char n[] =
        "Content-Type: multipart/mixed; boundary=o\r\n\r\n--o\r\n"
        "Content-Type: multipart/mixed; boundary=i\r\n\r\n--i\r\n\r\nin\r\n--o--\r\n";
    l = walk(n);
    SHAPE(l, "1.1:text/plain 1:multipart/mixed :multipart/mixed");
    BODY(n, &l->p[0], "in");
    // No boundary line at all: the multipart has no parts.
    l = walk("Content-Type: multipart/mixed; boundary=b\r\n\r\njust text\r\n");
    SHAPE(l, ":multipart/mixed");
    CHECK(l->p[0].multipart);
    // The close line with no line break at the end of the input.
    static const char e[] =
        "Content-Type: multipart/mixed; boundary=b\r\n\r\n--b\r\n\r\nx\r\n--b--";
    l = walk(e);
    SHAPE(l, "1:text/plain :multipart/mixed");
    BODY(e, &l->p[0], "x");
}

TEST(boundary_lines) {
    // §9: a boundary that is a prefix of another's is matched only as a whole line.
    static const char m[] =
        "Content-Type: multipart/mixed; boundary=\"a\"\r\n\r\n"
        "--a\r\n"
        "Content-Type: multipart/mixed; boundary=\"ab\"\r\n\r\n"
        "--ab\r\n\r\n"
        "x\r\n--a b\r\n--ab-\r\n--abc\r\n- -ab\r\n"
        "--ab  \t\r\n\r\n"                     // trailing blanks are allowed
        "y\r\n"
        "--ab--\r\n"
        "--a--\r\n";
    const list_t *l = walk(m);
    SHAPE(l, "1.1:text/plain 1.2:text/plain 1:multipart/mixed :multipart/mixed");
    BODY(m, &l->p[0], "x\r\n--a b\r\n--ab-\r\n--abc\r\n- -ab");
    BODY(m, &l->p[1], "y");
    // A boundary with a blank inside; LF line ends; an empty body.
    static const char n[] =
        "Content-Type: multipart/mixed; boundary=\"x y\"\n\n--x y\n\n--x y\nA: b\n\nz\n--x y--\n";
    l = walk(n);
    SHAPE(l, "1:text/plain 2:text/plain :multipart/mixed");
    BODY(n, &l->p[0], "");
    BODY(n, &l->p[1], "z");
    // A boundary line in a part's header ends the part (it has no body).
    static const char h[] =
        "Content-Type: multipart/mixed; boundary=b\r\n\r\n--b\r\nContent-Type: image/png\r\n"
        "--b\r\n\r\nok\r\n--b--\r\n";
    l = walk(h);
    SHAPE(l, "1:image/png 2:text/plain :multipart/mixed");
    CHECK_EQ(l->p[0].body_start, l->p[0].body_end);
    BODY(h, &l->p[1], "ok");
    // Lines after the close are the epilogue, even the boundary again.
    l = walk("Content-Type: multipart/mixed; boundary=b\r\n\r\n--b\r\n\r\n1\r\n--b--\r\n--b\r\n");
    SHAPE(l, "1:text/plain :multipart/mixed");
    // Boundaries: 70 bytes at most.
    char m70[512];
    char b70[72];
    memset(b70, 'q', 70);
    b70[70] = '\0';
    snprintf(m70, sizeof(m70), "Content-Type: multipart/mixed; boundary=%s\r\n\r\n--%s   \r\n"
             "\r\nx\r\n--%s--\r\n", b70, b70, b70);
    l = walk(m70);
    SHAPE(l, "1:text/plain :multipart/mixed");
    snprintf(m70, sizeof(m70), "Content-Type: multipart/mixed; boundary=%sq\r\n\r\n--%sq\r\n"
             "\r\nx\r\n--%sq--\r\n", b70, b70, b70);
    l = walk(m70);
    SHAPE(l, "1:multipart/mixed :multipart/mixed"); // 71: not a boundary, one part
    CHECK(!l->p[0].multipart && !l->p[0].opaque);
    // A boundary that looks like an encoded-word is used as written, not decoded.
    static const char e[] =
        "Content-Type: multipart/mixed; boundary=\"=?x?q?a?=\"\r\n\r\n--=?x?q?a?=\r\n\r\n"
        "w\r\n--=?x?q?a?=--\r\n";
    l = walk(e);
    SHAPE(l, "1:text/plain :multipart/mixed");
    BODY(e, &l->p[0], "w");
    // A boundary with a trailing blank (forbidden) still matches its trimmed lines.
    static const char t[] =
        "Content-Type: multipart/mixed; boundary=\"ab \"\r\n\r\n--ab\r\n\r\nv\r\n--ab--\r\n";
    l = walk(t);
    SHAPE(l, "1:text/plain :multipart/mixed");
    BODY(t, &l->p[0], "v");
    // No usable boundary: a leaf with a container type, neither multipart nor opaque.
    l = walk("Content-Type: multipart/mixed; boundary=\"  \"\r\n\r\n--\r\nx\r\n");
    SHAPE(l, "1:multipart/mixed :multipart/mixed");
    CHECK(!l->p[0].multipart && !l->p[0].opaque && !l->p[1].multipart);
}

// n multiparts, one inside the other, the innermost holding a text part.
static size_t deep_message(char *m, size_t cap, int n) {
    size_t k = 0;
    for (int i = 0; i < n; i++)
        k += (size_t)snprintf(m + k, cap - k, "Content-Type: multipart/mixed; boundary=d%d\r\n"
                              "\r\n--d%d\r\n", i, i);
    k += (size_t)snprintf(m + k, cap - k, "\r\ndeepest\r\n");
    for (int i = n - 1; i >= 0; i--)
        k += (size_t)snprintf(m + k, cap - k, "--d%d--\r\n", i);
    return k;
}

TEST(deep) {
    // §9: multiparts nested deeper than 8: the deeper ones are one opaque part.
    static char m[4096];
    deep_message(m, sizeof(m), 8);
    const list_t *l = walk(m);
    SHAPE(l, "1.1.1.1.1.1.1.1:text/plain 1.1.1.1.1.1.1:multipart/mixed "
             "1.1.1.1.1.1:multipart/mixed 1.1.1.1.1:multipart/mixed 1.1.1.1:multipart/mixed "
             "1.1.1:multipart/mixed 1.1:multipart/mixed 1:multipart/mixed :multipart/mixed");
    CHECK_EQ(l->p[0].depth, 8);
    deep_message(m, sizeof(m), 9);
    l = walk(m);
    SHAPE(l, "1.1.1.1.1.1.1.1:multipart/mixed* 1.1.1.1.1.1.1:multipart/mixed "
             "1.1.1.1.1.1:multipart/mixed 1.1.1.1.1:multipart/mixed 1.1.1.1:multipart/mixed "
             "1.1.1:multipart/mixed 1.1:multipart/mixed 1:multipart/mixed :multipart/mixed");
    CHECK(l->p[0].opaque && !l->p[0].multipart && l->p[0].depth == 8);
    CHECK(strstr(body(m, &l->p[0]), "deepest") != NULL);
    deep_message(m, sizeof(m), 40);
    l = walk(m);
    CHECK_EQ(l->n, 9);
    // message/rfc822 parts count as levels too.
    size_t k = 0;
    for (int i = 0; i < 12; i++)
        k += (size_t)snprintf(m + k, sizeof(m) - k, "Content-Type: message/rfc822\r\n\r\n");
    snprintf(m + k, sizeof(m) - k, "x\r\n");
    l = walk(m);
    for (size_t i = 0; i < l->n; i++)
        CHECK(l->p[i].depth <= MIME_DEPTH_MAX);
}

TEST(long_header) {
    // §9: a header line longer than 1 KB is cut; the part is still found.
    static char m[8192];
    size_t k = (size_t)snprintf(m, sizeof(m), "X-Long: ");
    memset(m + k, 'x', 5000);
    k += 5000;
    k += (size_t)snprintf(m + k, sizeof(m) - k, "\r\nContent-Type: text/html\r\n\r\nbody\r\n");
    const list_t *l = walk(m);
    SHAPE(l, "1:text/html :text/html");
    BODY(m, &l->p[0], "body\r\n");
    // Its parameters past the cut are lost: here the boundary, so the multipart is one part.
    k = (size_t)snprintf(m, sizeof(m), "Content-Type: multipart/mixed; x=\"");
    memset(m + k, 'y', 1100);
    k += 1100;
    snprintf(m + k, sizeof(m) - k, "\"; boundary=b\r\n\r\n--b\r\n\r\nx\r\n--b--\r\n");
    l = walk(m);
    SHAPE(l, "1:multipart/mixed :multipart/mixed");
    // Folded, with the boundary within 1 KB.
    l = walk("Content-Type: multipart/mixed;\r\n boundary=b\r\n\r\n--b\r\n\r\nx\r\n--b--\r\n");
    SHAPE(l, "1:text/plain :multipart/mixed");
}

TEST(many_empty_lines) {
    // §9: a part with 10 000 empty lines after its header: the first ends it.
    static char m[32768];
    size_t k = (size_t)snprintf(m, sizeof(m), "Content-Type: multipart/mixed; boundary=b\r\n\r\n"
                                "--b\r\nContent-Type: text/html\r\n");
    for (int i = 0; i < 10000; i++)
        k += (size_t)snprintf(m + k, sizeof(m) - k, "\r\n");
    k += (size_t)snprintf(m + k, sizeof(m) - k, "x\r\n--b--\r\n");
    const list_t *l = walk_n(m, k);
    SHAPE(l, "1:text/html :multipart/mixed");
    CHECK_EQ(l->p[0].body_end - l->p[0].body_start, 2 * 9999 + 1);
}

TEST(header_only) {
    // §9: a message that is only a header.
    static const char m[] = "Subject: x\r\nContent-Type: text/html\r\n";
    const list_t *l = walk(m);
    SHAPE(l, "1:text/html :text/html");
    CHECK_EQ(l->p[0].body_start, strlen(m));
    CHECK_EQ(l->p[0].body_end, strlen(m));
    l = walk("Subject: x");
    SHAPE(l, "1:text/plain :text/plain");
    l = walk_n("", 0);
    SHAPE(l, "1:text/plain :text/plain");
    l = walk("Content-Type: multipart/mixed; boundary=b\r\n");
    SHAPE(l, ":multipart/mixed");
    l = walk("Content-Type: message/rfc822\r\n");
    SHAPE(l, "1:message/rfc822 :message/rfc822");  // the message itself isn't opened
}

TEST(odd_bytes) {
    // NULs, lone CRs, a header line with no colon, a first line that is a continuation.
    static const char m[] = " folded first\r\nno colon here\r\nContent-Type: text/html\0x\r\n"
                            "\r\nb\rc\0d\r\n";
    const list_t *l = walk_n(m, sizeof(m) - 1);
    SHAPE(l, "1:text/htmlx :text/htmlx");          // the NUL dropped
    CHECK_EQ(l->p[0].body_end - l->p[0].body_start, 7);
}

// --- the fixtures ----------------------------------------------------------------------------

static char *fixture(const char *name, size_t *len) {
    char path[1024];
    if (fixtures_dir) {
        snprintf(path, sizeof(path), "%s/%s", fixtures_dir, name);
    } else {
        const char *slash = strrchr(__FILE__, '/');
        int dir = slash ? (int)(slash - __FILE__) : 1;
        snprintf(path, sizeof(path), "%.*s/data/mime/%s", dir, slash ? __FILE__ : ".", name);
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "can't open %s\n", path);
        return NULL;
    }
    static char buf[16384];
    *len = fread(buf, 1, sizeof(buf) - 1, f);
    buf[*len] = '\0';
    fclose(f);
    return buf;
}

TEST(fixtures) {
    static const struct {
        const char *file, *shape;
    } want[] = {
        {"plain.eml", "1:text/plain :text/plain"},
        {"qp.eml", "1:text/plain :text/plain"},
        {"base64.eml", "1:text/plain :text/plain"},
        {"html-only.eml", "1:text/html :text/html"},
        {"alternative.eml", "1:text/plain 2:text/html :multipart/alternative"},
        {"mixed.eml", "1:text/plain 2:application/pdf 3:image/png :multipart/mixed"},
        {"nested.eml", "1.1:text/plain 1.2.1:text/html 1.2.2:image/png 1.2:multipart/related "
                       "1:multipart/alternative 2:application/pdf :multipart/mixed"},
        {"rfc2231.eml", "1:text/plain 2:application/pdf 3:application/pdf :multipart/mixed"},
        {"missing-boundary.eml", "1:text/plain 2:text/plain :multipart/mixed"},
        {"rfc822.eml", "1:text/plain 2.1:text/plain 2.2:text/html 2:message/rfc822 "
                       ":multipart/mixed"},
        {"rfc822-single.eml", "1:text/plain 2.1:text/plain 2:message/rfc822 :multipart/mixed"},
        {"deep.eml", "1.1.1.1.1.1.1.1:multipart/mixed* 1.1.1.1.1.1.1:multipart/mixed "
                     "1.1.1.1.1.1:multipart/mixed 1.1.1.1.1:multipart/mixed "
                     "1.1.1.1:multipart/mixed 1.1.1:multipart/mixed 1.1:multipart/mixed "
                     "1:multipart/mixed :multipart/mixed"},
        {"not-mime.eml", "1:text/plain :text/plain"},
    };
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        size_t len = 0;
        const char *m = fixture(want[i].file, &len);
        CHECK(m != NULL);
        if (!m)
            continue;
        const list_t *l = walk_n(m, len);
        if (strcmp(shape(l), want[i].shape))
            fprintf(stderr, "%s:\n", want[i].file);
        SHAPE(l, want[i].shape);
        if (!strcmp(want[i].file, "rfc2231.eml")) {
            CHECK(!strcmp(l->p[1].name, "\xe2\x82\xac uro.pdf") && l->p[1].attachment);
            CHECK(!strncmp(l->p[2].name, "r\xc3\xa9sum\xc3\xa9 tr\xc3\xa8s long", 17));
            CHECK(!strcmp(l->p[2].name + strlen(l->p[2].name) - 5, " .pdf"));
        }
        if (!strcmp(want[i].file, "mixed.eml")) {
            CHECK(!strcmp(l->p[1].name, "report.pdf") && l->p[1].cte == MIME_CTE_BASE64);
            CHECK(!strcmp(body(m, &l->p[1]) + strlen(body(m, &l->p[1])) - 10, "JUVPRgo=\r\n"));
        }
        if (!strcmp(want[i].file, "missing-boundary.eml"))
            CHECK_EQ(l->p[1].body_end, len);
        if (!strcmp(want[i].file, "rfc822.eml"))
            CHECK(!strcmp(l->p[3].name, "forwarded.eml"));
    }
}

TEST_MAIN(
    walker = malloc(mime_parse_size());
    printf("mime_parse_size() = %zu\n", mime_parse_size());
    RUN(not_mime);
    RUN(single_part);
    RUN(alternative);
    RUN(nested);
    RUN(names);
    RUN(rfc822);
    RUN(digest);
    RUN(missing_close);
    RUN(boundary_lines);
    RUN(deep);
    RUN(long_header);
    RUN(many_empty_lines);
    RUN(header_only);
    RUN(odd_bytes);
    RUN(fixtures);
)
