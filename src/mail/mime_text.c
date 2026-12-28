// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A stored message as text (mime_text.h).

#include "mail/mime_text.h"

#include <stdalign.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#define FIELD_MAX   MIME_HDR_LINE_MAX   // one top header field kept, raw (D9: 1 KB shown)
#define RULE "------------------------------------------------------------\n"

enum { F_DATE, F_FROM, F_TO, F_CC, F_SUBJECT, F_COUNT };
static const char *const field_names[F_COUNT] = {"Date", "From", "To", "Cc", "Subject"};

struct mime_text {
    unsigned flags;
    mime_sink_t out;
    void *arg;
    // The top header, collected in pass 1: logical (unfolded) lines, up to FIELD_MAX bytes each.
    bool hdr_done;
    bool line_cut;
    bool line_ended;                    // an LF came: the next byte says if the line is folded
    size_t line_n;
    char line[FIELD_MAX];
    char field[F_COUNT][FIELD_MAX];
    bool field_cut[F_COUNT];
    // The parts, in the walker's order (post-order: the message's own record last).
    mime_part_t parts[MIME_TEXT_PARTS_MAX];
    unsigned nparts;
    bool parts_cut;                     // more than MIME_TEXT_PARTS_MAX: the rest not listed
    int shown;                          // index of the part shown, or -1
    // The chain for the shown part.
    mime_cte_t cte;
    bool html;
    bool wrote_text, last_lf;
    mime_qp_t qp;
    mime_b64_t b64;
    mime_cs_t cs;
    mime_html_t ht;
    mime_safe_t safe;
    alignas(8) unsigned char walker[];  // mime_parse_size() bytes
};

static void put(mime_text_t *v, const void *data, size_t n) {
    if (n)
        v->out(v->arg, data, n);
}

static void puts_(mime_text_t *v, const char *s) {
    put(v, s, strlen(s));
}

// --- the decoder chain: cte -> charset -> (html) -> safe -> out ----------------------------------

static void to_file(void *arg, const uint8_t *b, size_t n) {
    mime_text_t *v = arg;               // n >= 1, as every sink's
    v->out(v->arg, b, n);
    v->wrote_text = true;
    v->last_lf = b[n - 1] == '\n';
}

static void after_html(void *arg, const uint8_t *b, size_t n) {
    mime_text_t *v = arg;
    mime_safe_feed(&v->safe, b, n, to_file, v);
}

static void after_cs(void *arg, const uint8_t *b, size_t n) {
    mime_text_t *v = arg;
    if (v->html)
        mime_html_feed(&v->ht, b, n, after_html, v);
    else
        mime_safe_feed(&v->safe, b, n, to_file, v);
}

static void after_cte(void *arg, const uint8_t *b, size_t n) {
    mime_text_t *v = arg;
    mime_cs_feed(&v->cs, b, n, after_cs, v);
}

static void chain_feed(mime_text_t *v, const uint8_t *b, size_t n) {
    if (v->cte == MIME_CTE_QP)
        mime_qp_feed(&v->qp, b, n, after_cte, v);
    else if (v->cte == MIME_CTE_BASE64)
        mime_b64_feed(&v->b64, b, n, after_cte, v);
    else
        after_cte(v, b, n);
}

static void chain_end(mime_text_t *v) {
    if (v->cte == MIME_CTE_QP)
        mime_qp_end(&v->qp, after_cte, v);
    else if (v->cte == MIME_CTE_BASE64)
        mime_b64_end(&v->b64, after_cte, v);
    mime_cs_end(&v->cs, after_cs, v);
    if (v->html)
        mime_html_end(&v->ht, after_html, v);
    mime_safe_end(&v->safe, to_file, v);
}

// --- pass 1: the top header's fields and the parts ------------------------------------------------

static void line_done(mime_text_t *v) {
    char *colon = memchr(v->line, ':', v->line_n);
    if (!colon)
        return;
    size_t nl = (size_t)(colon - v->line);
    for (int f = 0; f < F_COUNT; f++) {
        if (v->field[f][0] || strlen(field_names[f]) != nl ||
            strncasecmp(v->line, field_names[f], nl))
            continue;
        const char *s = colon + 1;
        size_t n = v->line_n - nl - 1;
        while (n && (*s == ' ' || *s == '\t')) {
            s++;
            n--;
        }
        while (n && (s[n - 1] == ' ' || s[n - 1] == '\t'))
            n--;
        if (n >= FIELD_MAX)
            n = FIELD_MAX - 1;
        memcpy(v->field[f], s, n);
        v->field[f][n] = '\0';
        for (size_t i = 0; i < n; i++)  // NUL bytes would end it early
            if (!v->field[f][i])
                v->field[f][i] = ' ';
        v->field_cut[f] = v->line_cut;
        return;
    }
}

// The top header, a byte at a time: lines unfolded (RFC 5322 §2.2.3: a line break before a blank
// is removed), ended by the empty line. CRs are dropped; LF ends a line.
static void header_feed(mime_text_t *v, const uint8_t *b, size_t n) {
    for (size_t i = 0; i < n && !v->hdr_done; i++) {
        uint8_t c = b[i];
        if (c == '\r')
            continue;
        if (c == '\n') {
            if (v->line_n == 0 && !v->line_ended) {
                v->hdr_done = true;     // the empty line
                return;
            }
            if (v->line_ended) {        // an empty line after a full one
                line_done(v);
                v->hdr_done = true;
                return;
            }
            v->line_ended = true;       // the next byte says whether the line is folded
            continue;
        }
        if (v->line_ended) {
            v->line_ended = false;
            if (c != ' ' && c != '\t') {
                line_done(v);
                v->line_n = 0;
                v->line_cut = false;
            }
        }
        if (v->line_n < FIELD_MAX - 1)
            v->line[v->line_n++] = (char)c;
        else
            v->line_cut = true;
    }
}

static void header_end(mime_text_t *v) {
    if (!v->hdr_done && v->line_n)
        line_done(v);
    v->hdr_done = true;
}

static void on_part(void *arg, const mime_part_t *p) {
    mime_text_t *v = arg;
    // The message's own record (depth 0, last) always has a place.
    if (v->nparts < MIME_TEXT_PARTS_MAX - (p->depth ? 1u : 0u))
        v->parts[v->nparts++] = *p;
    else if (p->depth)
        v->parts_cut = true;
}

// --- choosing the part (D3) -------------------------------------------------------------------------

static bool is_text(const mime_part_t *p) {
    return !p->multipart && !p->attachment &&
           (!strcmp(p->type, "text/plain") || !strcmp(p->type, "text/html"));
}

static bool inside(const mime_part_t *c, const mime_part_t *p) {
    return p->body_start >= c->body_start && p->body_end <= c->body_end;
}

static bool child_of(const mime_text_t *v, unsigned c, unsigned i) {
    return i < c && v->parts[i].depth == v->parts[c].depth + 1 && inside(&v->parts[c], &v->parts[i]);
}

// The part to show in container or leaf c, or -1.
static int pick(const mime_text_t *v, unsigned c, unsigned level) {
    const mime_part_t *p = &v->parts[c];
    if (!p->multipart)
        return is_text(p) ? (int)c : -1;
    if (!strncmp(p->type, "message/", 8) || level > MIME_DEPTH_MAX)
        return -1;                      // listed, not opened (D3)
    if (p->attachment)
        return -1;                      // an attachment, whatever is inside: listed, never the
                                        // text shown or quoted (#530, F055)
    bool alt = !strcmp(p->type, "multipart/alternative");
    int other = -1;
    for (unsigned i = 0; i < c; i++) {
        if (!child_of(v, c, i))
            continue;
        const mime_part_t *k = &v->parts[i];
        if (alt && !k->multipart && is_text(k) && !strcmp(k->type, "text/plain"))
            return (int)i;              // alternative: plain text first
        int r = pick(v, i, level + 1);
        if (r >= 0 && !alt)
            return r;                   // mixed, related, ...: the first that has text
        if (r >= 0 && other < 0)
            other = r;
    }
    return other;
}

// --- the header block and the part list -------------------------------------------------------------

static void header_block(mime_text_t *v) {
    char *out = v->line;                // pass 1 is over: its line buffer is free (stack, §2)
    for (int f = 0; f < F_COUNT; f++) {
        if (!v->field[f][0])
            continue;
        mime_hdr_decode(v->field[f], out, FIELD_MAX);
        puts_(v, field_names[f]);
        puts_(v, ": ");
        puts_(v, out);
        if (v->field_cut[f])
            puts_(v, " ...");
        puts_(v, "\n");
    }
    puts_(v, "\n");
}

// Inside a message/rfc822 part (listed as one, D3), or a container: not a line of the list.
static bool listed(const mime_text_t *v, unsigned i) {
    const mime_part_t *p = &v->parts[i];
    if (!p->depth)
        return false;
    if (p->multipart && strncmp(p->type, "message/", 8))
        return false;
    for (unsigned c = i + 1; c < v->nparts; c++) {
        const mime_part_t *q = &v->parts[c];
        if (q->depth && q->depth < p->depth && q->multipart && !strncmp(q->type, "message/", 8) &&
            inside(q, p))
            return false;
    }
    return true;
}

// s cut to `max` characters (UTF-8), control bytes made blanks, padded with blanks to `width`
// characters (at least one blank after it).
static void column(mime_text_t *v, const char *s, size_t max, size_t width) {
    char b[160];
    size_t n = 0, chars = 0;
    for (size_t i = 0; s[i] && n < sizeof(b) - 1; i++) {
        unsigned char c = (unsigned char)s[i];
        bool lead = (c & 0xc0) != 0x80;
        if (lead && chars == max)
            break;
        if (lead && c >= 0xc0) {        // a whole sequence must fit
            size_t len = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : 2;
            if (n + len > sizeof(b) - 1)
                break;
        }
        chars += lead;
        b[n++] = c < 0x20 ? ' ' : (char)c;
    }
    b[n] = '\0';
    puts_(v, b);
    for (size_t i = chars; i < width || i == chars; i++)
        put(v, " ", 1);
}

static void size_text(uint64_t n, char *out, size_t cap) {
    if (n < 1024)
        snprintf(out, cap, "%u B", (unsigned)n);
    else if (n < 1024 * 1024)
        snprintf(out, cap, "%u KB", (unsigned)((n + 1023) / 1024));
    else
        snprintf(out, cap, "%u.%u MB", (unsigned)(n / (1024 * 1024)),
                 (unsigned)(n % (1024 * 1024) * 10 / (1024 * 1024)));
}

static void part_list(mime_text_t *v) {
    bool any = false;
    size_t numw = 5;                    // the widest part number listed
    for (unsigned i = 0; i < v->nparts; i++)
        if ((int)i != v->shown && listed(v, i) && strlen(v->parts[i].num) > numw)
            numw = strlen(v->parts[i].num);
    for (unsigned i = 0; i < v->nparts; i++) {
        if ((int)i == v->shown || !listed(v, i))
            continue;
        const mime_part_t *p = &v->parts[i];
        if (!any) {
            if (v->last_lf || !v->wrote_text)
                puts_(v, "\n" RULE);
            else
                puts_(v, "\n\n" RULE);
            any = true;
        }
        uint64_t len = p->body_end - p->body_start;
        if (p->cte == MIME_CTE_BASE64)
            len = len * 3 / 4;
        char sz[24];
        size_text(len, sz, sizeof(sz));
        column(v, p->num, MIME_PART_NUM_MAX, numw + 1);
        column(v, p->name[0] ? p->name : "-", 28, 29);
        column(v, p->type, 40, 22);
        char right[48];
        snprintf(right, sizeof(right), "%9s%s\n", sz, p->opaque ? "  (not opened)" : "");
        puts_(v, right);
    }
    if (v->parts_cut)
        puts_(v, any ? "(more parts: not listed)\n" : "\n" RULE "(more parts: not listed)\n");
    if (any)
        puts_(v, "('mail save <account> <n> <part>' writes one to /var/mail/_saved/<account>/)\n");
}

// --- the calls ------------------------------------------------------------------------------------------

size_t mime_text_size(void) {
    return sizeof(mime_text_t) + mime_parse_size();
}

void mime_text_init(mime_text_t *v, unsigned flags, mime_sink_t out, void *arg) {
    memset(v, 0, mime_text_size());
    v->flags = flags;
    v->out = out;
    v->arg = arg;
    v->shown = -1;
    mime_parse_init((mime_parse_t *)v->walker, on_part, v);
}

void mime_text_scan(mime_text_t *v, const uint8_t *in, size_t n) {
    if (!v->hdr_done)
        header_feed(v, in, n);
    if (!(v->flags & MIME_TEXT_HEADER_ONLY))
        mime_parse_feed((mime_parse_t *)v->walker, in, n);
}

bool mime_text_start(mime_text_t *v, uint64_t *pos, uint64_t *end) {
    mime_parse_end((mime_parse_t *)v->walker);
    header_end(v);
    v->shown = -1;
    if (!(v->flags & MIME_TEXT_HEADER_ONLY) && v->nparts) {
        unsigned root = v->nparts - 1;
        if (!v->parts[root].multipart && root > 0)
            root--;                     // not multipart: its one part, "1", just before
        v->shown = pick(v, root, 0);
    }
    bool text_only = v->flags & MIME_TEXT_ONLY;
    if (!text_only)
        header_block(v);
    if (v->flags & MIME_TEXT_HEADER_ONLY) {
        if (!text_only)
            puts_(v, "(stored as its header only: over 1 MB)\n");
        return false;
    }
    if (v->shown < 0) {
        if (!text_only)
            puts_(v, "(no text part to show)\n");
        return false;
    }
    const mime_part_t *p = &v->parts[v->shown];
    v->cte = p->cte;
    v->html = !strcmp(p->type, "text/html");
    if (v->html && !text_only)
        puts_(v, "(HTML, shown as text)\n\n");
    mime_qp_init(&v->qp);
    mime_b64_init(&v->b64);
    mime_cs_init(&v->cs, mime_cs_lookup(p->charset));
    mime_html_init(&v->ht);
    mime_safe_init(&v->safe);
    *pos = p->body_start;
    *end = p->body_end;
    return true;
}

void mime_text_body(mime_text_t *v, const uint8_t *in, size_t n) {
    chain_feed(v, in, n);
}

void mime_text_body_end(mime_text_t *v) {
    chain_end(v);
    if (v->wrote_text && !v->last_lf)
        puts_(v, "\n");
}

void mime_text_list(mime_text_t *v) {
    if (!(v->flags & MIME_TEXT_ONLY))
        part_list(v);
}

bool mime_text_wrote(const mime_text_t *v) {
    return v->wrote_text;
}
