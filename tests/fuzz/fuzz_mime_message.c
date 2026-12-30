// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Email phase 3a's MIME layer on whole messages (apps/mail/proto/mime_*.c, docs/design/email-mime.md):
// the walker, then for every part the decoder chain a reader runs (transfer encoding, charset,
// HTML for text/html, the safe step), and the header and file-name helpers. The per-module
// fuzzers (fuzz_mime_*) take one decoder at a time; this one takes what a message puts together.
//
// The first byte picks the message: below 0xC0 it is generated from the input (nested
// multiparts and message/rfc822 parts, boundaries that are prefixes of each other or hold quotes
// or trail blanks, RFC 2231 continuations out of order, RFC 2047 words split inside a UTF-8
// character, QP and base64 bodies with junk, HTML parts, hostile file names); otherwise the rest
// of the input is the message as it is. The second byte seeds the piece sizes (1 to 7 bytes).
//
// abort() unless:
// - the walker gives the same parts whole and in pieces, every body within the message, depth at
//   most MIME_DEPTH_MAX, the message record last;
// - each leaf part's text (cte -> charset -> HTML -> safe) is the same whole and in pieces, and
//   is valid UTF-8 with no byte below 0x20 but LF and TAB, no DEL, no C1 control (U+0080..9F);
// - a part's type, charset and name, and mime_hdr_decode()/mime_hdr_param() results for the
//   message's header lines, are valid UTF-8 with no control at all;
// - mime_save_name() gives one path component that passes path_remote_name_check(), at most
//   MIME_SAVE_NAME_MAX bytes;
// - nothing reads past the message (ASan: it sits in a buffer of exactly its size).
//
// FMM_DEBUG=1 prints the parts the walker found.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "files/path.h"
#include "proto/mime.h"

#include "fuzz.h"

#define FAIL(why)                                                                         \
    do {                                                                                  \
        fprintf(stderr, "fuzz_mime_message: %s (line %d)\n", why, __LINE__);             \
        abort();                                                                          \
    } while (0)

#define MSG_MAX   (48 * 1024)       // a generated message, at most
#define PARTS_MAX 512               // parts kept per walk (more: the rest only counted)
#define TEXT_MAX  (MSG_MAX * 3 + 64)    // a part's text: U+FFFD for every byte, at most

static const uint8_t *in;
static size_t in_left;

static uint8_t byte(void) {
    return fuzz_byte(&in, &in_left);
}

// --- the generated message ----------------------------------------------------------------------

static char msg[MSG_MAX];
static size_t msg_len;

static void put(const char *s, size_t n) {
    if (n > MSG_MAX - msg_len)
        n = MSG_MAX - msg_len;
    memcpy(msg + msg_len, s, n);
    msg_len += n;
}

static void puts_(const char *s) {
    put(s, strlen(s));
}

static void put_raw(size_t n) {             // n bytes straight from the input
    for (size_t i = 0; i < n && in_left; i++) {
        char c = (char)byte();
        put(&c, 1);
    }
}

static const char *const boundaries[] = {
    "b",            // a prefix of the next ones
    "b1",
    "b1x",
    "=_Part_0_1.2", // looks like an encoded-word start
    "a\"q",         // needs quoting: written as a quoted string with an escape
    "sp ace",       // a blank inside
    "----=_NextPart_000_0001_01DA0000.12345678",
    "0123456789012345678901234567890123456789012345678901234567890123456789",   // 70
};
#define NBOUND (sizeof(boundaries) / sizeof(boundaries[0]))

static const char *const charsets[] = {
    "utf-8", "UTF8", "iso-8859-1", "windows-1252", "us-ascii", "iso-8859-15", "koi8-r", "",
};
static const char *const ctes[] = {"7bit", "8bit", "quoted-printable", "base64", "binary",
                                   "x-uuencode", "BASE64", "Quoted-Printable"};

// Text whose bytes come from the input, with some fixed troublemakers mixed in.
static void put_text(size_t n) {
    static const char *const bits[] = {
        "\xe2\x82\xac", "\xc3", "\x1b[31m", "\r\n", "\r", "\x7f", "\xc2\x9b", "=", "=3D",
        "=\r\n", "=4", "<b>", "&amp;", "&#x1F600;", "\xed\xa0\x80", "\xf4\x90\x80\x80",
        "\xc0\xaf", "\t", "\x00", "--b\r\n",
    };
    for (size_t i = 0; i < n && in_left; i++) {
        uint8_t b = byte();
        if (b < 200) {
            char c = (char)(b < 96 ? ' ' + b : b);
            put(&c, 1);
        } else {
            const char *s = bits[b % (sizeof(bits) / sizeof(bits[0]))];
            put(s, b % 20 == 18 ? 1 : strlen(s));   // "\x00" is one NUL byte
        }
    }
}

static void put_b64(size_t n) {             // base64 of input bytes, lines of 76, now and then junk
    static const char a[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    unsigned col = 0;
    for (size_t i = 0; i < n && in_left; i++) {
        uint8_t b = byte();
        if (b >= 250) {
            puts_(b == 255 ? "=" : b == 254 ? "!*" : "\r\n");
            continue;
        }
        put(&a[b & 63], 1);
        if (++col == 76) {
            puts_("\r\n");
            col = 0;
        }
    }
}

static void put_qp(size_t n) {              // QP of text, with soft breaks and bad escapes
    static const char *const bits[] = {"=E2=82=AC", "=C3", "=\r\n", "=  \r\n", "=G1", "=1",
                                       "=3d", "= ", "=\n", "=C3=A9"};
    for (size_t i = 0; i < n && in_left; i++) {
        uint8_t b = byte();
        if (b < 180) {
            char c = (char)(' ' + b % 95);
            put(&c, 1);
        } else {
            puts_(bits[b % (sizeof(bits) / sizeof(bits[0]))]);
        }
    }
}

// A filename parameter in one of the forms mailers use, some of them hostile.
static void put_name_param(uint8_t how) {
    static const char *const names[] = {
        "report.pdf", "../../etc/passwd", "a/b\\c.txt", "CON", "  .hidden. ", "x\x01y\x1b.txt",
        ("\xe2\x80\xae" "fdp.exe"),         // RIGHT-TO-LEFT OVERRIDE
        "con.txt", "na:me*?.txt", "....", "",
    };
    switch (how % 7) {
    case 0:
        puts_("; filename=");
        puts_(names[(how / 7) % (sizeof(names) / sizeof(names[0]))]);
        break;
    case 1:
        puts_("; filename=\"q\\\"uo\\\\te.txt\"");
        break;
    case 2:                                 // 2231 continuations, out of order, split in a char
        puts_("; filename*1*=%AC%20end.txt; filename*0*=utf-8''euro%E2%82");
        break;
    case 3:                                 // 2047 in a quoted value
        puts_("; name=\"=?utf-8?B?4oKs?= =?utf-8?Q?=C3=A9t=C3=A9?=.txt\"");
        break;
    case 4: {                               // very long
        puts_("; filename=\"");
        for (int i = 0; i < 300; i++)
            put(i % 2 ? "a" : "\xc3\xa9", i % 2 ? 1 : 2);
        puts_("\"");
        break;
    }
    case 5:
        puts_("; filename*=iso-8859-1'en'%E9t%E9%00%2F%5C.txt");
        break;
    default:
        puts_("; filename=\"");
        put_raw(how % 24);
        puts_("\"");
        break;
    }
}

// A header field value with encoded-words, some split inside a UTF-8 character.
static void put_subject(void) {
    static const char *const subj[] = {
        "=?utf-8?B?4oI=?= =?utf-8?B?rA==?= split euro",
        "=?utf-8?Q?caf=C3?=\r\n =?utf-8?Q?=A9?=",
        "=?iso-8859-1?Q?=E9t=E9?= and =?koi8-r?B?8NLJ18XU?=",
        "=?utf-8?B?G1szMW0=?= escape inside",
        "=?utf-8?q?a_b?==?utf-8?q?c?=",
        "=?x?y?z?= =? broken",
        "plain \x1b[2J text\x7f",
    };
    puts_("Subject: ");
    uint8_t b = byte();
    if (b < 224)
        puts_(subj[b % (sizeof(subj) / sizeof(subj[0]))]);
    else
        put_raw(b % 32);
    puts_("\r\n");
}

static void gen_entity(unsigned depth);

static void gen_multipart(unsigned depth) {
    uint8_t b = byte();
    const char *bound = boundaries[b % NBOUND];
    static const char *const sub[] = {"mixed", "alternative", "related", "digest"};
    puts_("Content-Type: multipart/");
    puts_(sub[(b / NBOUND) % 4]);
    if (b % 13 == 7) {                      // past the 1 KB line cut: the boundary must not appear
        puts_("; x-pad=\"");
        for (int i = 0; i < 1100; i++)
            puts_(i % 64 ? "p" : "\r\n ");    // folded, so it's one unfolded line
        puts_("\"");
    }
    puts_("; boundary=");
    if (strchr(bound, '"')) {
        puts_("\"a\\\"q\"");
    } else if (strchr(bound, ' ') || (b & 0x80)) {
        puts_("\"");
        puts_(bound);
        puts_("\"");
    } else {
        puts_(bound);
    }
    puts_("\r\n\r\npreamble ");
    put_text(byte() % 16);
    puts_("\r\n");
    unsigned n = byte() % 5;
    for (unsigned i = 0; i < n && msg_len < MSG_MAX - 256; i++) {
        uint8_t how = byte();
        puts_("--");
        // Now and then a near miss: a longer boundary, or the line without its CRLF break.
        puts_(bound);
        if (how % 11 == 3)
            puts_("x");                     // not this boundary (a prefix match)
        puts_(how % 5 == 1 ? "   \t" : "");  // trailing blanks are allowed
        puts_("\r\n");
        gen_entity(depth + 1);
        puts_("\r\n");
    }
    uint8_t end = byte();
    if (end % 4 != 0) {                     // a missing close ends at the end of the input
        puts_("--");
        puts_(bound);
        puts_("--");
        puts_(end % 3 == 1 ? "  \r\n" : "\r\n");
    }
    puts_("epilogue ");
    put_text(byte() % 8);
}

static void gen_entity(unsigned depth) {
    uint8_t kind = byte();
    if (depth < MIME_DEPTH_MAX + 2 && kind % 8 < 3) {
        gen_multipart(depth);
        return;
    }
    if (depth < MIME_DEPTH_MAX + 2 && kind % 8 == 3) {
        puts_("Content-Type: message/rfc822\r\n\r\n");
        put_subject();
        gen_entity(depth + 1);
        return;
    }
    uint8_t h = byte();
    static const char *const types[] = {"text/plain", "text/html", "application/octet-stream",
                                        "TEXT/PLAIN", "image/png", "text/x-weird", ""};
    const char *type = types[h % 7];
    unsigned cte = (h / 7) % 8;
    puts_("Content-Type: ");
    puts_(type[0] ? type : "text/plain");
    const char *cs = charsets[byte() % 8];
    if (cs[0]) {
        puts_("; charset=");
        puts_(cs);
    }
    uint8_t how = byte();
    if (how & 1)
        put_name_param(how >> 1);
    puts_("\r\nContent-Transfer-Encoding: ");
    puts_(ctes[cte]);
    if (how & 2) {
        puts_("\r\nContent-Disposition: attachment");
        put_name_param(byte());
    }
    puts_("\r\n\r\n");
    size_t n = byte() % 200 + (kind & 0x80 ? 300u : 0u);
    if (!strcmp(type, "text/html")) {
        puts_("<html><head><style>x{}</style></head><body><p>");
        put_text(n / 2);
        puts_("<a href=\"http://e.x/\x1b[1m\">l&amp;nk</a><script>bad()</script><pre> a  b</pre>");
        put_text(n / 2);
    } else if (cte == 3 || cte == 6) {
        put_b64(n);
    } else if (cte == 2 || cte == 7) {
        put_qp(n);
    } else {
        put_text(n);
    }
}

static void gen_message(void) {
    msg_len = 0;
    puts_("From: =?utf-8?Q?J=C3=BCrgen?= <j@example.com>\r\n");
    put_subject();
    puts_("MIME-Version: 1.0\r\n");
    gen_entity(0);
}

// --- checks -------------------------------------------------------------------------------------

// Valid UTF-8 (no overlongs, surrogates or past U+10FFFF); in text, LF and TAB the only C0 bytes;
// in a field, no control at all. Never DEL or a C1 control.
static bool clean(const uint8_t *s, size_t n, bool text) {
    for (size_t i = 0; i < n;) {
        uint8_t c = s[i];
        if (c < 0x80) {
            if (c == 0x7f || (c < 0x20 && !(text && (c == '\n' || c == '\t'))))
                return false;
            i++;
            continue;
        }
        size_t len = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc0 ? 2 : 0;
        if (!len || c > 0xf4 || i + len > n)
            return false;
        uint32_t cp = c & (0x7f >> len);
        for (size_t k = 1; k < len; k++) {
            if ((s[i + k] & 0xc0) != 0x80)
                return false;
            cp = cp << 6 | (s[i + k] & 0x3f);
        }
        static const uint32_t min[] = {0, 0, 0x80, 0x800, 0x10000};
        if (cp < min[len] || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff) ||
            (cp >= 0x80 && cp <= 0x9f))
            return false;
        i += len;
    }
    return true;
}

static bool clean_str(const char *s, size_t cap) {
    const char *z = memchr(s, '\0', cap);
    return z && clean((const uint8_t *)s, (size_t)(z - s), false);
}

// --- walking ------------------------------------------------------------------------------------

typedef struct {
    mime_part_t parts[PARTS_MAX];
    size_t n, total;
    size_t len;
} walk_t;

static walk_t whole, pieces;

static void on_part(void *arg, const mime_part_t *p) {
    walk_t *w = arg;
    if (p->body_start > p->body_end || p->body_end > w->len)
        FAIL("a part's body lies outside the message");
    if (p->depth > MIME_DEPTH_MAX)
        FAIL("deeper than MIME_DEPTH_MAX");
    if (w->total && w->n && w->parts[w->n - 1].depth == 0)
        FAIL("a part after the message record");
    if (!clean_str(p->type, sizeof(p->type)) || !clean_str(p->charset, sizeof(p->charset)) ||
        !clean_str(p->name, sizeof(p->name)) || !memchr(p->num, '\0', sizeof(p->num)))
        FAIL("a part's type, charset or name isn't clean UTF-8");
    if (w == &whole && getenv("FMM_DEBUG"))
        fprintf(stderr, "  part %-8s d%u %-24s cs=%s cte=%d mp=%d op=%d att=%d name=%s [%llu,%llu)\n",
                p->num, p->depth, p->type, p->charset, (int)p->cte, p->multipart, p->opaque,
                p->attachment, p->name, (unsigned long long)p->body_start,
                (unsigned long long)p->body_end);
    w->total++;
    if (w->n < PARTS_MAX)
        w->parts[w->n++] = *p;
}

static size_t piece_seed;

static size_t next_piece(void) {
    piece_seed = piece_seed * 1103515245u + 12345u;
    return 1 + (piece_seed >> 16) % 7;
}

static void walk(walk_t *w, const uint8_t *m, size_t n, bool in_pieces) {
    static uint8_t room[8192];
    if (mime_parse_size() > sizeof(room))
        FAIL("mime_parse_size() grew past this harness's room");
    mime_parse_t *p = (mime_parse_t *)(void *)room;
    w->n = w->total = 0;
    w->len = n;
    mime_parse_init(p, on_part, w);
    for (size_t at = 0; at < n;) {
        size_t k = in_pieces ? next_piece() : n - at;
        if (k > n - at)
            k = n - at;
        mime_parse_feed(p, m + at, k);
        at += k;
    }
    mime_parse_end(p);
}

static bool same_part(const mime_part_t *a, const mime_part_t *b) {
    return !strcmp(a->num, b->num) && !strcmp(a->type, b->type) &&
           !strcmp(a->charset, b->charset) && !strcmp(a->name, b->name) && a->cte == b->cte &&
           a->attachment == b->attachment && a->multipart == b->multipart &&
           a->opaque == b->opaque && a->depth == b->depth && a->body_start == b->body_start &&
           a->body_end == b->body_end;
}

// --- the decoder chain --------------------------------------------------------------------------

typedef struct {
    mime_qp_t qp;
    mime_b64_t b64;
    mime_cs_t cs;
    mime_html_t html;
    mime_safe_t safe;
    bool is_html;
    mime_cte_t cte;
    uint8_t *out;
    size_t len;
} chain_t;

static void to_out(void *arg, const uint8_t *b, size_t n) {
    chain_t *c = arg;
    if (n == 0)
        FAIL("a sink called with nothing");
    if (n > TEXT_MAX - c->len)
        FAIL("a part's text outgrew three bytes per input byte");
    memcpy(c->out + c->len, b, n);
    c->len += n;
}

static void to_safe(void *arg, const uint8_t *b, size_t n) {
    chain_t *c = arg;
    mime_safe_feed(&c->safe, b, n, to_out, c);
}

static void to_html(void *arg, const uint8_t *b, size_t n) {
    chain_t *c = arg;
    if (c->is_html)
        mime_html_feed(&c->html, b, n, to_safe, c);
    else
        to_safe(arg, b, n);
}

static void to_cs(void *arg, const uint8_t *b, size_t n) {
    chain_t *c = arg;
    mime_cs_feed(&c->cs, b, n, to_html, c);
}

static void chain_feed(chain_t *c, const uint8_t *b, size_t n) {
    if (c->cte == MIME_CTE_QP)
        mime_qp_feed(&c->qp, b, n, to_cs, c);
    else if (c->cte == MIME_CTE_BASE64)
        mime_b64_feed(&c->b64, b, n, to_cs, c);
    else
        to_cs(c, b, n);
}

static void chain_end(chain_t *c) {
    if (c->cte == MIME_CTE_QP)
        mime_qp_end(&c->qp, to_cs, c);
    else if (c->cte == MIME_CTE_BASE64)
        mime_b64_end(&c->b64, to_cs, c);
    mime_cs_end(&c->cs, to_html, c);
    if (c->is_html)
        mime_html_end(&c->html, to_safe, c);
    mime_safe_end(&c->safe, to_out, c);
}

static uint8_t text_whole[TEXT_MAX], text_pieces[TEXT_MAX];

static size_t decode(const mime_part_t *p, const uint8_t *m, uint8_t *out, bool in_pieces) {
    static chain_t c;
    memset(&c, 0, sizeof(c));
    c.cte = p->cte;
    c.is_html = !strcmp(p->type, "text/html");
    c.out = out;
    mime_qp_init(&c.qp);
    mime_b64_init(&c.b64);
    mime_cs_init(&c.cs, mime_cs_lookup(p->charset));
    mime_html_init(&c.html);
    mime_safe_init(&c.safe);
    size_t n = (size_t)(p->body_end - p->body_start);
    const uint8_t *b = m + p->body_start;
    for (size_t at = 0; at < n;) {
        size_t k = in_pieces ? next_piece() : n - at;
        if (k > n - at)
            k = n - at;
        chain_feed(&c, b + at, k);
        at += k;
    }
    chain_end(&c);
    return c.len;
}

// --- the part tree (FS Layout's list for 3a) ----------------------------------------------------

static bool is_container_type(const char *t) {
    return !strncmp(t, "multipart/", 10) || !strcmp(t, "message/rfc822") ||
           !strcmp(t, "message/global");
}

// Reports are post-order: a container comes right after its subtree. For each report, its
// children are the reports just before it that are one level deeper, found by walking back over
// whole subtrees.
static void check_structure(const uint8_t *m, size_t n) {
    if (whole.total != whole.n || whole.n == 0)
        return;                             // not all kept (or nothing): skip the tree checks
    const mime_part_t *ps = whole.parts;
    size_t cnt = whole.n;
    // 1. Exactly one message record (depth 0, num ""), last.
    for (size_t i = 0; i + 1 < cnt; i++)
        if (ps[i].depth == 0 || ps[i].num[0] == '\0')
            FAIL("a record at depth 0 or with no number before the end");
    const mime_part_t *msgp = &ps[cnt - 1];
    if (msgp->depth != 0 || msgp->num[0] != '\0')
        FAIL("the last report isn't the message record");
    if (!msgp->multipart) {
        if (cnt != 2 || strcmp(ps[0].num, "1") || ps[0].depth != 1 ||
            ps[0].body_start != msgp->body_start || ps[0].body_end != msgp->body_end)
            FAIL("a non-multipart message isn't reported as \"1\" then the message");
    }
    for (size_t i = 0; i < cnt; i++) {
        const mime_part_t *p = &ps[i];
        // 3. Flags.
        if (p->multipart && !is_container_type(p->type))
            FAIL("multipart set on a type that isn't a container");
        if (p->opaque && p->multipart)
            FAIL("opaque and multipart both set");
        // (A non-multipart message's "1" comes before its record: checked above, not a child.)
        bool has_children = i > 0 && ps[i - 1].depth > p->depth && (p->depth || p->multipart);
        if (has_children && !p->multipart)
            FAIL("children reported under a part that isn't a container");
        if (!has_children)
            continue;
        // 2. Children: inside, in order, not overlapping, numbered under it.
        size_t plen = strlen(p->num);
        uint64_t next_end = p->body_end;    // a child's end is at most the next one's start
        size_t j = i;
        while (j > 0 && ps[j - 1].depth > p->depth) {
            size_t c = j - 1;               // the last report of a child's subtree: the child
            if (ps[c].depth != p->depth + 1)
                FAIL("a container's last report is more than one level deeper");
            const mime_part_t *ch = &ps[c];
            if (ch->body_start < p->body_start || ch->body_end > next_end)
                FAIL("a child's body outside its container, or overlapping the next one");
            if (p->num[0] && (strncmp(ch->num, p->num, plen) || ch->num[plen] != '.'))
                FAIL("a child's number doesn't start with its container's and a dot");
            // The CRLF before a boundary line belongs to the boundary (multiparts only).
            // (An empty body right after the header's blank line has no CRLF of its own.)
            // A container that ends where its own last child ends leaves the check to that
            // child (whose empty body may have taken the CRLF as its header's end).
            bool ends_with_child = ch->multipart && c > 0 && ps[c - 1].depth > ch->depth &&
                                   ps[c - 1].body_end == ch->body_end;
            if (!ends_with_child && !strncmp(p->type, "multipart/", 10) &&
                ch->body_end + 2 <= n && ch->body_end > ch->body_start &&
                m[ch->body_end - 1] == '\n' && m[ch->body_end] == '-' &&
                m[ch->body_end + 1] == '-') {
                size_t from = ch->body_end > 60 ? (size_t)ch->body_end - 60 : 0;
                size_t to = n - ch->body_end < 30 ? n : (size_t)ch->body_end + 30;
                fprintf(stderr, "  part %s [%llu,%llu) in \"%s\": ", ch->num,
                        (unsigned long long)ch->body_start, (unsigned long long)ch->body_end,
                        p->num);
                for (size_t k = from; k < to; k++)
                    fprintf(stderr, k == ch->body_end ? "|%s" : "%s",
                            m[k] == '\r' ? "\\r" : m[k] == '\n' ? "\\n" : "");
                fprintf(stderr, "\n");
                for (size_t k = from; k < to; k++)
                    fputc(m[k] >= 0x20 && m[k] < 0x7f ? m[k] : '.', stderr);
                fprintf(stderr, "\n");
                FAIL("a part's body ends with the line break before a boundary line");
            }
            next_end = ch->body_start;
            // Skip over this child's subtree.
            j = c;
            while (j > 0 && ps[j - 1].depth > ch->depth)
                j--;
        }
    }
}

// --- header lines and file names ------------------------------------------------------------------

static void check_headers(const uint8_t *m, size_t n) {
    static char line[MIME_HDR_LINE_MAX + 1], out[1100];
    size_t at = 0;
    while (at < n) {
        const uint8_t *nl = memchr(m + at, '\n', n - at);
        size_t len = nl ? (size_t)(nl - (m + at)) : n - at;
        if (len == 0 || (len == 1 && m[at] == '\r'))
            break;                          // the header block ends
        size_t k = len < MIME_HDR_LINE_MAX ? len : MIME_HDR_LINE_MAX;
        memcpy(line, m + at, k);
        line[k] = '\0';
        const char *colon = strchr(line, ':');
        const char *value = colon ? colon + 1 : line;
        size_t got = mime_hdr_decode(value, out, sizeof(out));
        if (got >= sizeof(out) || out[got] != '\0' || !clean((const uint8_t *)out, got, false))
            FAIL("mime_hdr_decode() gave something not clean");
        static const char *const params[] = {"name", "filename", "charset", "boundary"};
        for (unsigned i = 0; i < 4; i++) {
            if (mime_hdr_param(value, params[i], out, sizeof(out)) &&
                !clean_str(out, sizeof(out)))
                FAIL("mime_hdr_param() gave something not clean");
            // No safety promise (the boundary is matched byte for byte): only bounds, and all or
            // nothing (false leaves "", never part of a value).
            memset(out, 'Z', sizeof(out));
            bool got_raw = mime_hdr_param_raw(value, params[i], out, sizeof(out));
            if (got_raw ? !memchr(out, '\0', sizeof(out)) : out[0] != '\0')
                FAIL("mime_hdr_param_raw() unterminated, or a partial value on false");
        }
        if (mime_hdr_token(value, out, sizeof(out)) >= sizeof(out))
            FAIL("mime_hdr_token() past its room");
        at += len + (nl ? 1 : 0);
    }
}

static void check_save_name(const mime_part_t *p) {
    char out[MIME_SAVE_NAME_MAX + 1 + 16];
    memset(out, 'Z', sizeof(out));
    mime_save_name(p->name, p->num[0] ? p->num : "1", p->type, out);
    const char *z = memchr(out, '\0', MIME_SAVE_NAME_MAX + 1);
    if (!z)
        FAIL("mime_save_name() longer than MIME_SAVE_NAME_MAX");
    if (out[0] == '\0' || strchr(out, '/') || strchr(out, '\\'))
        FAIL("mime_save_name() not one path component");
    if (path_remote_name_check(out))
        FAIL("mime_save_name() fails path_remote_name_check()");
    if (!clean((const uint8_t *)out, (size_t)(z - out), false))
        FAIL("mime_save_name() not clean UTF-8");
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    in = data;
    in_left = size;
    uint8_t mode = byte();
    size_t seed = byte();
    const uint8_t *m;
    size_t n;
    if (mode < 0xc0) {
        gen_message();
        m = (const uint8_t *)msg;
        n = msg_len;
    } else {
        m = in;
        n = in_left > MSG_MAX ? MSG_MAX : in_left;
    }
    // Exactly the message's size, so a read past it is ASan's to see.
    uint8_t *copy = malloc(n ? n : 1);
    if (!copy)
        FAIL("out of memory");
    memcpy(copy, m, n);

    walk(&whole, copy, n, false);
    piece_seed = seed;
    walk(&pieces, copy, n, true);
    if (whole.total != pieces.total || whole.n != pieces.n)
        FAIL("the walker found other parts in pieces");
    for (size_t i = 0; i < whole.n; i++)
        if (!same_part(&whole.parts[i], &pieces.parts[i]))
            FAIL("a part differs whole and in pieces");
    if (whole.total && (whole.n < PARTS_MAX) && whole.parts[whole.n - 1].depth != 0)
        FAIL("the message record isn't last");

    check_structure(copy, n);
    check_headers(copy, n);
    for (size_t i = 0; i < whole.n; i++) {
        const mime_part_t *p = &whole.parts[i];
        check_save_name(p);
        if (p->multipart || p->depth == 0)
            continue;                       // containers and the message: their leaves suffice
        size_t a = decode(p, copy, text_whole, false);
        piece_seed = seed + i;
        size_t b = decode(p, copy, text_pieces, true);
        if (a != b || memcmp(text_whole, text_pieces, a) != 0)
            FAIL("a part's text differs whole and in pieces");
        if (!clean(text_whole, a, true))
            FAIL("a part's text isn't clean (UTF-8, controls)");
    }
    free(copy);
    return 0;
}
