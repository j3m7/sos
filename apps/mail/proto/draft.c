// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Drafts (see draft.h).

#include "proto/draft.h"

#include <stdio.h>
#include <string.h>

enum {
    SEEN_TO = 1u << 0,
    SEEN_CC = 1u << 1,
    SEEN_BCC = 1u << 2,
    SEEN_SUBJECT = 1u << 3,
    SEEN_IRT = 1u << 4,
    SEEN_REFS = 1u << 5,
};

static bool fail(draft_t *d, unsigned line, const char *why) {
    if (!d->failed) {
        d->failed = true;
        d->error_line = line;
        snprintf(d->error, sizeof(d->error), "%s", why);
    }
    return false;
}

// --- UTF-8 ---------------------------------------------------------------------------------------

typedef struct {
    uint8_t left, lead, pos;
} utf8_t;

// One byte of UTF-8 text: false if it breaks the encoding, or is a control character (C0 other
// than tab, DEL, C1). Tab is the caller's call.
static bool utf8_byte(utf8_t *u, uint8_t c) {
    if (u->left) {
        uint8_t lo = 0x80, hi = 0xbf;
        if (u->pos == 1) {                  // the second byte's range depends on the first
            switch (u->lead) {
            case 0xe0: lo = 0xa0; break;    // no overlong forms
            case 0xed: hi = 0x9f; break;    // no surrogates
            case 0xf0: lo = 0x90; break;
            case 0xf4: hi = 0x8f; break;    // nothing past U+10FFFF
            case 0xc2: lo = 0xa0; break;    // U+0080-009F: the C1 controls
            default: break;
            }
        }
        if (c < lo || c > hi)
            return false;
        u->left--;
        u->pos++;
        return true;
    }
    if (c < 0x80)
        return c >= 0x20 ? c != 0x7f : c == '\t';
    u->lead = c;
    u->pos = 1;
    if (c >= 0xc2 && c <= 0xdf)
        u->left = 1;
    else if (c >= 0xe0 && c <= 0xef)
        u->left = 2;
    else if (c >= 0xf0 && c <= 0xf4)
        u->left = 3;
    else
        return false;
    return true;
}

// A header value: whole UTF-8 sequences, no control character, no tab.
static bool text_ok(const char *s, size_t n) {
    utf8_t u = {0};
    for (size_t i = 0; i < n; i++)
        if (s[i] == '\t' || !utf8_byte(&u, (uint8_t)s[i]))
            return false;
    return u.left == 0;
}

// --- addresses -----------------------------------------------------------------------------------

static bool atext(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           (c && strchr("!#$%&'*+-/=?^_`{|}~", c) != NULL);
}

bool draft_addr_ok(const char *a, size_t n) {
    if (n < 3 || n > DRAFT_ADDR_MAX)
        return false;
    const char *at = memchr(a, '@', n);
    if (!at)
        return false;
    size_t local = (size_t)(at - a), dom = n - local - 1;
    if (local == 0 || local > DRAFT_LOCAL_MAX || dom == 0)
        return false;
    for (size_t i = 0; i < local; i++) {
        char c = a[i];
        if (c == '.') {
            if (i == 0 || i + 1 == local || a[i - 1] == '.')
                return false;               // a dot-atom: no empty atom
        } else if (!atext(c)) {
            return false;
        }
    }
    const char *d = at + 1;
    bool dot = false;
    char prev = '.';
    for (size_t i = 0; i < dom; i++) {
        char c = d[i];
        bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (c == '.') {
            if (prev == '.' || prev == '-')
                return false;
            dot = true;
        } else if (c == '-') {
            if (prev == '.')
                return false;
        } else if (!alnum) {
            return false;
        }
        prev = c;
    }
    return dot && prev != '.' && prev != '-';
}

static void trim(const char **s, size_t *n) {
    while (*n && (**s == ' ' || **s == '\t')) {
        (*s)++;
        (*n)--;
    }
    while (*n && ((*s)[*n - 1] == ' ' || (*s)[*n - 1] == '\t'))
        (*n)--;
}

// One item of an address list: "local@domain", "<local@domain>" or "Name <local@domain>".
static bool one_address(draft_t *d, unsigned line, const char *s, size_t n, draft_kind_t kind) {
    trim(&s, &n);
    if (n == 0)
        return fail(d, line, "an empty address (two commas, or one at the end)");
    if (d->nrcpt >= DRAFT_RCPT_MAX)
        return fail(d, line, "more than 20 recipients");
    draft_rcpt_t *r = &d->rcpt[d->nrcpt < d->slots ? d->nrcpt : d->slots - 1];
    const char *lt = memchr(s, '<', n);
    const char *addr = s;
    size_t alen = n;
    r->name[0] = '\0';
    if (lt) {
        if (s[n - 1] != '>')
            return fail(d, line, "an address in <...> with something after the '>'");
        addr = lt + 1;
        alen = (size_t)(s + n - 1 - addr);
        const char *name = s;
        size_t nlen = (size_t)(lt - s);
        trim(&name, &nlen);
        if (nlen > DRAFT_NAME_MAX)
            return fail(d, line, "a display name longer than 128 bytes");
        for (size_t i = 0; i < nlen; i++)
            if (strchr("<>\",;\\", name[i]))
                return fail(d, line, "a display name with one of < > \" , ; \\ in it");
        if (!text_ok(name, nlen))
            return fail(d, line, "a display name that isn't printable UTF-8");
        memcpy(r->name, name, nlen);
        r->name[nlen] = '\0';
    }
    if (!draft_addr_ok(addr, alen))
        return fail(d, line, "not an address this sends to (local@domain.tld: no quotes, spaces "
                             "or address literals)");
    memcpy(r->addr, addr, alen);
    r->addr[alen] = '\0';
    r->kind = kind;
    d->nrcpt++;
    return true;
}

static bool address_list(draft_t *d, unsigned line, const char *v, size_t n, draft_kind_t kind) {
    if (n == 0)
        return true;                        // "Cc:" left empty
    while (true) {
        const char *comma = memchr(v, ',', n);
        size_t k = comma ? (size_t)(comma - v) : n;
        if (!one_address(d, line, v, k, kind))
            return false;
        if (!comma)
            return true;
        v += k + 1;
        n -= k + 1;
    }
}

bool draft_ids_ok(const char *v, size_t n) {
    size_t i = 0, count = 0;
    while (i < n) {
        if (v[i] == ' ') {
            i++;
            continue;
        }
        if (v[i] != '<')
            return false;
        size_t start = ++i, ats = 0;
        while (i < n && v[i] != '>') {
            char c = v[i];
            if (c <= ' ' || c > '~' || c == '<')
                return false;
            ats += c == '@';
            i++;
        }
        // The builder writes each id on a line of its own after "In-Reply-To: " (13): that line
        // must stay within RFC 5322's 998.
        if (i >= n || ats != 1 || i - start < 3 || i - start + 2 > DRAFT_ID_MAX)
            return false;
        i++;                                // the '>'
        count++;
    }
    return count > 0;
}

// --- the header block ----------------------------------------------------------------------------

static bool name_is(const char *s, size_t n, const char *name) {
    if (n != strlen(name))
        return false;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
        if (c != name[i])
            return false;
    }
    return true;
}

static bool field(draft_t *d) {
    unsigned line = d->line_no;
    const char *l = d->line;
    size_t n = d->len;
    if (l[0] == ' ' || l[0] == '\t')
        return fail(d, line, "a continuation line (header fields are one line each here)");
    const char *colon = memchr(l, ':', n);
    if (!colon)
        return fail(d, line, "not a header field (and no empty line before the body?)");
    size_t nlen = (size_t)(colon - l);
    const char *v = colon + 1;
    size_t vlen = n - nlen - 1;
    trim(&v, &vlen);
    static const struct {
        const char *name;
        unsigned bit;
    } fields[] = {
        {"to", SEEN_TO}, {"cc", SEEN_CC}, {"bcc", SEEN_BCC}, {"subject", SEEN_SUBJECT},
        {"in-reply-to", SEEN_IRT}, {"references", SEEN_REFS},
    };
    unsigned bit = 0;
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]) && !bit; i++)
        if (name_is(l, nlen, fields[i].name))
            bit = fields[i].bit;
    if (!bit)
        return fail(d, line, "a field a draft can't have (only To, Cc, Bcc, Subject, In-Reply-To, "
                             "References)");
    if (d->seen & bit)
        return fail(d, line, "a field given twice");
    d->seen |= bit;
    if (!text_ok(v, vlen))
        return fail(d, line, "a control character or broken UTF-8 in the field");
    switch (bit) {
    case SEEN_TO: return address_list(d, line, v, vlen, DRAFT_TO);
    case SEEN_CC: return address_list(d, line, v, vlen, DRAFT_CC);
    case SEEN_BCC: return address_list(d, line, v, vlen, DRAFT_BCC);
    case SEEN_SUBJECT:
        if (vlen > DRAFT_SUBJECT_MAX)
            return fail(d, line, "a subject longer than 200 bytes");
        memcpy(d->subject, v, vlen);
        d->subject[vlen] = '\0';
        return true;
    default: {
        char *out = bit == SEEN_IRT ? d->in_reply_to : d->references;
        if (vlen > DRAFT_IDS_MAX || !draft_ids_ok(v, vlen))
            return fail(d, line, "not a list of message ids (<id@host> ..., each at most 985 bytes)");
        memcpy(out, v, vlen);
        out[vlen] = '\0';
        return true;
    }
    }
}

// --- feeding -------------------------------------------------------------------------------------

void draft_init(draft_t *d, draft_rcpt_t *rcpt, unsigned slots, draft_body_fn fn, void *ctx) {
    memset(d, 0, sizeof(*d));
    d->rcpt = rcpt;
    d->slots = slots;
    d->body_fn = fn;
    d->body_ctx = ctx;
    d->line_no = 1;
    d->body_ascii = true;
}

static void emit(draft_t *d, const char *p, size_t n, bool eol) {
    if (d->body_fn && (n || eol))
        d->body_fn(d->body_ctx, p, n, eol);
}

// Body bytes [i, n) of data; false on a bad byte.
static bool body(draft_t *d, const char *data, size_t n) {
    utf8_t u = {d->utf8_left, d->utf8_lead, d->utf8_pos};
    size_t run = 0;                         // the start of the bytes not yet handed on
    for (size_t i = 0; i < n; i++) {
        uint8_t c = (uint8_t)data[i];
        if (d->cr) {
            d->cr = false;
            if (c != '\n')
                return fail(d, d->line_no, "a carriage return alone in the body");
        }
        if (c == '\r') {
            emit(d, data + run, i - run, false);
            run = i + 1;
            d->cr = true;
            continue;
        }
        if (c == '\n') {
            if (u.left)
                return fail(d, d->line_no, "a line ending inside a UTF-8 character");
            emit(d, data + run, i - run, true);
            run = i + 1;
            d->line_no++;
            d->line_len = 0;
            if (++d->body_len > DRAFT_BODY_MAX)
                return fail(d, 0, "a body longer than 256 KB");
            continue;
        }
        if (!utf8_byte(&u, c))
            return fail(d, d->line_no, "a control character or broken UTF-8 in the body");
        if (c >= 0x80)
            d->body_ascii = false;
        if (++d->line_len > d->longest_line)
            d->longest_line = d->line_len;
        if (++d->body_len > DRAFT_BODY_MAX)
            return fail(d, 0, "a body longer than 256 KB");
    }
    emit(d, data + run, n - run, false);
    d->utf8_left = u.left;
    d->utf8_lead = u.lead;
    d->utf8_pos = u.pos;
    return true;
}

bool draft_feed(draft_t *d, const char *data, size_t n) {
    size_t i = 0;
    while (i < n && !d->failed && !d->in_body) {
        char c = data[i++];
        if (++d->header_bytes > DRAFT_HEADER_MAX)
            return fail(d, d->line_no, "a header block longer than 4 KB");
        if (c != '\n') {
            d->line[d->len++] = c;          // fits: the block's cap is the buffer's size
            continue;
        }
        if (d->len && d->line[d->len - 1] == '\r')
            d->len--;
        if (d->len == 0)
            d->in_body = true;              // the empty line
        else if (!field(d))
            return false;
        d->len = 0;
        d->line_no++;
    }
    if (d->failed)
        return false;
    if (i < n)
        return body(d, data + i, n - i);
    return true;
}

bool draft_end(draft_t *d) {
    if (d->failed)
        return false;
    if (!d->in_body)
        return fail(d, d->line_no, "no empty line after the header fields");
    if (d->cr)
        return fail(d, d->line_no, "a carriage return alone in the body");
    if (d->utf8_left)
        return fail(d, d->line_no, "the body ends inside a UTF-8 character");
    if (d->nrcpt == 0)
        return fail(d, 0, "no recipient (To, Cc or Bcc)");
    d->done = true;
    return true;
}
