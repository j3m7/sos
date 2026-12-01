// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Header values: RFC 2047 encoded-words, Content-Type and Content-Disposition parameters (with
// RFC 2231), and the name a part is saved under (see mime.h; docs/design/email-mime.md §3, §7).
// Everything is decoded into the caller's buffer, through the charset step and mime_safe: no
// state outlives a call.

#include "mail/mime.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "files/path.h"
#include "shell/termtext.h"

#define WORD_MAX    200         // an encoded-word, "=?" to "?=" (D9; RFC 2047 says 75)
#define CS_NAME_MAX 40          // a charset's name in an encoded-word or a 2231 value
#define PIECES_MAX  16          // RFC 2231 continuations
#define PLAIN_MAX   512         // a plain parameter value, unescaped before 2047 decoding
#define EXT_MAX     16          // a kept extension, the dot included

// --- the output chain: a charset to UTF-8, then mime_safe, then the caller's buffer -------------

typedef struct {
    char *out;
    size_t cap, n;
    bool cut;                   // something didn't fit
} hdr_out_t;

typedef struct {
    mime_cs_t cs;
    bool cs_open;
    mime_safe_t safe;
    hdr_out_t w;
} chain_t;

// The last step. Line breaks and tabs become blanks: a header value shows on one line.
static void out_sink(void *arg, const uint8_t *bytes, size_t n) {
    hdr_out_t *w = arg;
    for (size_t i = 0; i < n && !w->cut; i++) {
        if (w->n + 1 >= w->cap) {
            w->cut = true;
            break;
        }
        uint8_t c = bytes[i];
        w->out[w->n++] = (char)(c == '\n' || c == '\t' ? ' ' : c);
    }
}

static void cs_sink(void *arg, const uint8_t *bytes, size_t n) {
    chain_t *c = arg;
    mime_safe_feed(&c->safe, bytes, n, out_sink, &c->w);
}

static void chain_init(chain_t *c, char *out, size_t cap) {
    memset(c, 0, sizeof(*c));
    mime_safe_init(&c->safe);
    c->w.out = out;
    c->w.cap = cap;
}

// Start a run in charset `id`; with `join`, a run in the same charset goes on (RFC 2047 §6.2).
static void chain_charset(chain_t *c, mime_cs_id_t id, bool join) {
    if (c->cs_open && join && c->cs.id == id)
        return;
    if (c->cs_open)
        mime_cs_end(&c->cs, cs_sink, c);
    mime_cs_init(&c->cs, id);
    c->cs_open = true;
}

static void chain_put(chain_t *c, const uint8_t *bytes, size_t n) {
    if (n)
        mime_cs_feed(&c->cs, bytes, n, cs_sink, c);
}

// Ends the chain and terminates the output: when it was cut, on a UTF-8 boundary with "...".
static size_t chain_end(chain_t *c) {
    if (c->cs_open)
        mime_cs_end(&c->cs, cs_sink, c);
    mime_safe_end(&c->safe, out_sink, &c->w);
    hdr_out_t *w = &c->w;
    if (w->cut) {
        size_t dots = w->cap - 1 < 3 ? w->cap - 1 : 3;
        size_t n = w->cap - 1 - dots;
        while (n > 0 && ((uint8_t)w->out[n] & 0xc0) == 0x80)
            n--;
        memcpy(w->out + n, "...", dots);
        w->n = n + dots;
    }
    w->out[w->n] = '\0';
    return w->n;
}

// --- RFC 2047 -----------------------------------------------------------------------------------

static bool lwsp(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static bool all_lwsp(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (!lwsp(s[i]))
            return false;
    return true;
}

static int hex(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

typedef struct {
    char cs[CS_NAME_MAX + 1];
    char enc;                   // 'B' or 'Q'
    const char *text;
    size_t text_n;
} word_t;

// An encoded-word "=?charset?E?text?=" at s (n bytes left): its length, or 0 if it isn't one.
// The charset may carry an RFC 2231 language ("utf-8*en"), dropped.
static size_t word_parse(const char *s, size_t n, word_t *w) {
    size_t lim = n < WORD_MAX ? n : WORD_MAX;
    size_t i = 2, k = 0;
    while (i < lim && s[i] != '?') {
        unsigned char c = (unsigned char)s[i];
        if (c <= ' ' || c >= 0x7f || k == CS_NAME_MAX)
            return 0;
        w->cs[k++] = (char)c;
        i++;
    }
    w->cs[k] = '\0';
    char *star = strchr(w->cs, '*');
    if (star)
        *star = '\0';
    if (!w->cs[0] || i + 3 > lim || s[i] != '?' || s[i + 2] != '?')
        return 0;
    char e = s[i + 1];
    if (e == 'b' || e == 'q')
        e = (char)(e - 'a' + 'A');
    if (e != 'B' && e != 'Q')
        return 0;
    w->enc = e;
    i += 3;
    w->text = s + i;
    while (i < lim && s[i] != '?') {
        unsigned char c = (unsigned char)s[i];
        if (c <= ' ' || c >= 0x7f)
            return 0;
        i++;
    }
    if (i + 1 >= lim || s[i] != '?' || s[i + 1] != '=')
        return 0;
    w->text_n = (size_t)(s + i - w->text);
    return i + 2;
}

typedef struct {
    uint8_t b[WORD_MAX];
    size_t n;
} wordbuf_t;

static void wordbuf_sink(void *arg, const uint8_t *bytes, size_t n) {
    wordbuf_t *wb = arg;
    for (size_t i = 0; i < n && wb->n < sizeof(wb->b); i++)
        wb->b[wb->n++] = bytes[i];
}

// The word's bytes into the chain, in its charset (joined with the word before when `join`).
static void put_word(chain_t *c, const word_t *w, bool join) {
    wordbuf_t wb = {.n = 0};
    if (w->enc == 'B') {
        mime_b64_t b;
        mime_b64_init(&b);
        mime_b64_feed(&b, (const uint8_t *)w->text, w->text_n, wordbuf_sink, &wb);
        mime_b64_end(&b, wordbuf_sink, &wb);
    } else {
        // RFC 2047 §4.2: "_" is a space, "=XX" a byte; a bad "=" stays as written.
        for (size_t i = 0; i < w->text_n && wb.n < sizeof(wb.b); i++) {
            char ch = w->text[i];
            int hi = ch == '=' && i + 2 < w->text_n ? hex(w->text[i + 1]) : -1;
            int lo = hi >= 0 ? hex(w->text[i + 2]) : -1;
            if (ch == '_') {
                wb.b[wb.n++] = ' ';
            } else if (ch == '=' && hi >= 0 && lo >= 0) {
                wb.b[wb.n++] = (uint8_t)(hi << 4 | lo);
                i += 2;
            } else {
                wb.b[wb.n++] = (uint8_t)ch;
            }
        }
    }
    chain_charset(c, mime_cs_lookup(w->cs), join);
    chain_put(c, wb.b, wb.n);
}

static void put_plain(chain_t *c, const char *s, size_t n) {
    chain_charset(c, MIME_CS_NONE, false);
    chain_put(c, (const uint8_t *)s, n);
}

// Text with encoded-words into the chain: the blank between two words dropped, the rest as
// MIME_CS_NONE.
static void decode_into(chain_t *c, const char *s, size_t len) {
    bool after_word = false;
    size_t i = 0, plain = 0;    // plain: where the text since the last word starts
    while (i < len) {
        word_t w;
        size_t wl = s[i] == '=' && i + 1 < len && s[i + 1] == '?' ? word_parse(s + i, len - i, &w)
                                                                  : 0;
        if (!wl) {
            i++;
            continue;
        }
        bool between = after_word && all_lwsp(s + plain, i - plain);
        if (i > plain && !between)
            put_plain(c, s + plain, i - plain);
        put_word(c, &w, between);
        i += wl;
        plain = i;
        after_word = true;
    }
    if (len > plain)
        put_plain(c, s + plain, len - plain);
}

size_t mime_hdr_decode(const char *in, char *out, size_t cap) {
    if (!cap)
        return 0;
    chain_t c;
    chain_init(&c, out, cap);
    if (in)
        decode_into(&c, in, strlen(in));
    return chain_end(&c);
}

// --- parameters ---------------------------------------------------------------------------------

typedef struct {
    const char *v;              // after the opening quote when quoted
    size_t n;                   // up to the closing quote (escapes still in)
    bool quoted;
} pval_t;

static bool blank(char c) {
    return c == ' ' || c == '\t';
}

// Past a comment "(...)" at s (nested, with escapes), or to the end.
static const char *skip_comment(const char *s) {
    int level = 0;
    for (; *s; s++) {
        if (*s == '\\' && s[1])
            s++;
        else if (*s == '(')
            level++;
        else if (*s == ')' && --level == 0)
            return s + 1;
    }
    return s;
}

// To the next ';' outside a quoted string, or the end.
static const char *skip_to_semi(const char *s) {
    while (*s && *s != ';') {
        if (*s == '"') {
            for (s++; *s && *s != '"'; s++)
                if (*s == '\\' && s[1])
                    s++;
            if (!*s)
                break;
        }
        s++;
    }
    return s;
}

// The next "attribute=value" from *sp; false at the end. Lenient: a value that isn't a token
// or a quoted string runs to the next ';' (some mailers don't quote names with blanks).
static bool next_param(const char **sp, const char **attr, size_t *an, pval_t *val) {
    const char *s = *sp;
    for (;;) {
        while (*s == ';' || lwsp(*s))
            s++;
        if (*s == '(') {
            s = skip_comment(s);
            continue;
        }
        if (!*s)
            return false;
        const char *a = s;
        while (*s && *s != '=' && *s != ';' && *s != '"' && !lwsp(*s))
            s++;
        size_t n = (size_t)(s - a);
        while (blank(*s))
            s++;
        if (*s != '=' || !n) {
            const char *t = skip_to_semi(s);
            s = t == a ? t + 1 : t;         // always moves on
            continue;
        }
        s++;
        while (lwsp(*s))
            s++;
        if (*s == '"') {
            val->v = ++s;
            while (*s && *s != '"') {
                if (*s == '\\' && s[1])
                    s++;
                s++;
            }
            val->n = (size_t)(s - val->v);
            val->quoted = true;
            if (*s == '"')
                s++;
        } else {
            val->v = s;
            while (*s && *s != ';')
                s++;
            val->n = (size_t)(s - val->v);
            while (val->n && lwsp(val->v[val->n - 1]))
                val->n--;
            val->quoted = false;
        }
        *sp = skip_to_semi(s);
        *attr = a;
        *an = n;
        return true;
    }
}

enum { ATTR_NO, ATTR_PLAIN, ATTR_EXT, ATTR_PIECE, ATTR_PIECE_EXT };

// What `attr` is for `name`: "name", "name*", "name*N" or "name*N*" (N in *idx).
static int attr_kind(const char *a, size_t an, const char *name, unsigned *idx) {
    size_t nl = strlen(name);
    if (an < nl || strncasecmp(a, name, nl))
        return ATTR_NO;
    a += nl;
    an -= nl;
    if (!an)
        return ATTR_PLAIN;
    if (a[0] != '*')
        return ATTR_NO;
    if (an == 1)
        return ATTR_EXT;
    size_t i = 1;
    unsigned v = 0;
    while (i < an && i <= 3 && a[i] >= '0' && a[i] <= '9')
        v = v * 10 + (unsigned)(a[i++] - '0');
    if (i == 1 || (i > 2 && a[1] == '0'))
        return ATTR_NO;                 // no number, or a leading zero (RFC 2231 §3)
    *idx = v;
    if (i == an)
        return ATTR_PIECE;
    if (i + 1 == an && a[i] == '*')
        return ATTR_PIECE_EXT;
    return ATTR_NO;
}

// Feeds v's bytes from `from` on: quoted-string escapes undone, %XX decoded when `pct`.
static void put_value(chain_t *c, const pval_t *v, size_t from, bool pct) {
    uint8_t buf[64];
    size_t n = 0;
    for (size_t i = from; i < v->n; i++) {
        char ch = v->v[i];
        uint8_t b = (uint8_t)ch;
        if (v->quoted && ch == '\\' && i + 1 < v->n) {
            b = (uint8_t)v->v[++i];
        } else if (pct && ch == '%' && i + 2 < v->n && hex(v->v[i + 1]) >= 0
                   && hex(v->v[i + 2]) >= 0) {
            b = (uint8_t)(hex(v->v[i + 1]) << 4 | hex(v->v[i + 2]));
            i += 2;
        }
        buf[n++] = b;
        if (n == sizeof(buf)) {
            chain_put(c, buf, n);
            n = 0;
        }
    }
    chain_put(c, buf, n);
}

// An RFC 2231 first value "charset'language'text": its charset, and where the text starts.
static mime_cs_id_t ext_charset(const pval_t *v, size_t *from) {
    const char *q1 = memchr(v->v, '\'', v->n);
    *from = 0;
    if (!q1)
        return MIME_CS_NONE;
    size_t k = (size_t)(q1 - v->v);
    const char *q2 = memchr(q1 + 1, '\'', v->n - k - 1);
    *from = q2 ? (size_t)(q2 - v->v) + 1 : k + 1;
    char cs[CS_NAME_MAX + 1];
    if (k > CS_NAME_MAX)
        return MIME_CS_UNKNOWN;
    memcpy(cs, v->v, k);
    cs[k] = '\0';
    return mime_cs_lookup(cs);
}

bool mime_hdr_param(const char *value, const char *name, char *out, size_t cap) {
    if (!cap)
        return false;
    out[0] = '\0';
    const char *s = value ? strchr(value, ';') : NULL;
    if (!s || !name || !*name)
        return false;
    pval_t plain = {0}, ext = {0}, piece[PIECES_MAX] = {{0}};
    bool have_plain = false, have_ext = false;
    unsigned have_piece = 0, piece_ext = 0;     // bit k: piece k seen, and in extended form
    const char *attr;
    size_t an;
    pval_t v;
    while (next_param(&s, &attr, &an, &v)) {
        unsigned k = 0;
        int kind = attr_kind(attr, an, name, &k);
        switch (kind) {
        case ATTR_NO:
            break;
        case ATTR_PLAIN:
            if (!have_plain)
                plain = v;
            have_plain = true;
            break;
        case ATTR_EXT:
            if (!have_ext)
                ext = v;
            have_ext = true;
            break;
        case ATTR_PIECE:
        case ATTR_PIECE_EXT:
            if (k < PIECES_MAX && !(have_piece & 1u << k)) {
                piece[k] = v;
                have_piece |= 1u << k;
                if (kind == ATTR_PIECE_EXT)
                    piece_ext |= 1u << k;
            }
            break;
        }
    }
    chain_t c;
    chain_init(&c, out, cap);
    if (have_ext) {
        size_t from;
        chain_charset(&c, ext_charset(&ext, &from), false);
        put_value(&c, &ext, from, true);
    } else if (have_piece & 1u) {
        // Pieces in order from 0, up to the first missing one; one charset run across them.
        size_t from = 0;
        chain_charset(&c, piece_ext & 1u ? ext_charset(&piece[0], &from) : MIME_CS_NONE, false);
        for (unsigned k = 0; k < PIECES_MAX && have_piece & 1u << k; k++)
            put_value(&c, &piece[k], k ? 0 : from, piece_ext & 1u << k);
    } else if (have_plain) {
        char buf[PLAIN_MAX];
        size_t n = 0;
        for (size_t i = 0; i < plain.n && n < sizeof(buf); i++) {
            if (plain.quoted && plain.v[i] == '\\' && i + 1 < plain.n)
                i++;
            buf[n++] = plain.v[i];
        }
        decode_into(&c, buf, n);
    } else {
        return false;
    }
    chain_end(&c);
    return true;
}

bool mime_hdr_param_raw(const char *value, const char *name, char *out, size_t cap) {
    if (!cap)
        return false;
    out[0] = '\0';
    const char *s = value ? strchr(value, ';') : NULL;
    if (!s || !name || !*name)
        return false;
    const char *attr;
    size_t an;
    pval_t v;
    while (next_param(&s, &attr, &an, &v)) {
        unsigned k = 0;
        if (attr_kind(attr, an, name, &k) != ATTR_PLAIN)
            continue;
        size_t n = 0;
        for (size_t i = 0; i < v.n; i++) {
            if (v.quoted && v.v[i] == '\\' && i + 1 < v.n)
                i++;
            if (n + 1 >= cap) {
                out[0] = '\0';
                return false;               // doesn't fit: no partial value
            }
            out[n++] = v.v[i];
        }
        out[n] = '\0';
        return true;                        // the first one counts
    }
    return false;
}

size_t mime_hdr_token(const char *value, char *out, size_t cap) {
    if (!cap)
        return 0;
    size_t n = 0;
    const char *s = value ? value : "";
    while (lwsp(*s))
        s++;
    for (; *s && n + 1 < cap; s++) {
        unsigned char c = (unsigned char)*s;
        if (c <= ' ' || c >= 0x7f || strchr(";,()<>@\"[]?=:\\", c))
            break;
        out[n++] = (char)(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    }
    out[n] = '\0';
    return n;
}

// --- the name a part is saved under (§7) --------------------------------------------------------

// The length of the UTF-8 sequence at s (n bytes left) if path_name_check() takes it as a
// character (valid, not overlong, no surrogate, not a C1 control), else 0; its code point in *cp.
static size_t good_seq(const uint8_t *s, size_t n, uint32_t *out) {
    uint8_t c = s[0];
    *out = c;
    if (c < 0x80)
        return 1;
    size_t len = (c & 0xe0) == 0xc0 ? 2 : (c & 0xf0) == 0xe0 ? 3 : (c & 0xf8) == 0xf0 ? 4 : 0;
    if (!len || len > n)
        return 0;
    uint32_t cp = len == 2 ? c & 0x1fu : len == 3 ? c & 0x0fu : c & 0x07u;
    for (size_t k = 1; k < len; k++) {
        if ((s[k] & 0xc0) != 0x80)
            return 0;
        cp = cp << 6 | (s[k] & 0x3fu);
    }
    static const uint32_t min[5] = {0, 0, 0x80, 0x800, 0x10000};
    if (cp < min[len] || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff) || cp < 0xa0)
        return 0;
    *out = cp;
    return len;
}

// src's n bytes into dst, made safe byte for byte (a control, DEL, a FAT-invalid character or a
// byte of a bad sequence becomes '_'), whole characters only, at most `lim` bytes. A character
// the terminal shows as '.' and the line editor won't take (bidi controls, zero-width ones:
// termtext_hidden()) becomes one '_' (#529): "invoice<U+202E>fdp.exe" can't pass for another
// name, and the saved name can be typed. Returns the length written.
static size_t map_name(const char *src, size_t n, char *dst, size_t lim) {
    const uint8_t *s = (const uint8_t *)src;
    size_t i = 0, o = 0;
    while (i < n) {
        uint32_t cp;
        size_t len = good_seq(s + i, n - i, &cp);
        if (len > 1 && termtext_hidden(cp)) {
            if (o + 1 > lim)
                break;
            dst[o++] = '_';
            i += len;
            continue;
        }
        if (len == 1 && (s[i] < 0x20 || s[i] == 0x7f || strchr("\"*:<>?|", s[i])))
            len = 0;
        size_t take = len ? len : 1;
        if (o + take > lim)
            break;
        if (len)
            memcpy(dst + o, s + i, len);
        else
            dst[o] = '_';
        o += take;
        i += take;
    }
    return o;
}

static bool trim_char(char c) {
    return c == '.' || c == ' ';
}

static bool clean_name(const char *raw, char *out) {
    const char *b = raw;
    for (const char *s = raw; *s; s++)
        if (*s == '/' || *s == '\\')
            b = s + 1;
    size_t a = 0, end = strlen(b);
    while (a < end && trim_char(b[a]))
        a++;
    while (end > a && trim_char(b[end - 1]))
        end--;
    if (a == end)
        return false;
    size_t dot = end;                       // the extension: from the last dot, when short
    for (size_t i = end; i > a; i--) {
        if (b[i - 1] == '.') {
            dot = i - 1;
            break;
        }
    }
    if (end - dot > EXT_MAX)
        dot = end;
    size_t ext = end - dot;                 // mapping keeps lengths: the extension fits whole
    size_t n = map_name(b + a, dot - a, out, MIME_SAVE_NAME_MAX - ext);
    n += map_name(b + dot, ext, out + n, ext);
    while (n && trim_char(out[n - 1]))      // a cut may end the name in one
        n--;
    out[n] = '\0';
    return n > 0;
}

static const struct {
    const char *type, *ext;
} exts[] = {
    {"text/plain", "txt"},          {"text/html", "html"},          {"text/csv", "csv"},
    {"text/calendar", "ics"},       {"text/xml", "xml"},            {"application/xml", "xml"},
    {"application/pdf", "pdf"},     {"application/zip", "zip"},     {"application/gzip", "gz"},
    {"application/x-gzip", "gz"},   {"application/json", "json"},   {"application/msword", "doc"},
    {"image/jpeg", "jpg"},          {"image/jpg", "jpg"},           {"image/png", "png"},
    {"image/gif", "gif"},           {"image/webp", "webp"},         {"image/svg+xml", "svg"},
    {"audio/mpeg", "mp3"},          {"video/mp4", "mp4"},           {"message/rfc822", "eml"},
    {"message/global", "eml"},      {"application/pgp-signature", "asc"},
    {"application/pkcs7-signature", "p7s"},
};

void mime_save_name(const char *raw, const char *part, const char *type, char *out) {
    if (raw && *raw && clean_name(raw, out) && !path_name_check(out))
        return;
    const char *ext = "bin";
    for (size_t i = 0; type && i < sizeof(exts) / sizeof(exts[0]); i++) {
        if (!strcasecmp(type, exts[i].type)) {
            ext = exts[i].ext;
            break;
        }
    }
    char num[MIME_PART_NUM_MAX];                // the part number's digits, '.' made '-'
    size_t n = 0;
    for (const char *s = part ? part : ""; *s && n + 1 < sizeof(num); s++) {
        if (*s >= '0' && *s <= '9')
            num[n++] = *s;
        else if (*s == '.')
            num[n++] = '-';
    }
    num[n] = '\0';
    snprintf(out, MIME_SAVE_NAME_MAX + 1, "part%s%s.%s", n ? "-" : "", num, ext);
}
