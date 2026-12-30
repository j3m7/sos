// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// HTML to text for display (docs/design/email-mime.md §6). See mime.h.
//
// One byte at a time through a small state machine, so the pieces input comes in never change
// the output. Nothing is written ahead: line breaks and a blank wait in the state until text
// follows them, which trims leading and trailing blank lines and collapses white space for free.
//
// Choices the note leaves open:
//   - p, h1-h6, blockquote and table (open or close) leave a blank line; div, li, tr, ul, ol, dl,
//     dt, dd, hr and pre a line break; br one line break each, never more than one blank line.
//   - head also ends at <body>, so a page that never closes its head still shows its body.
//   - A named entity needs its ';' (else it stays as written: "&copy=2" in a URL is not ©); a
//     numeric one doesn't ("&#65x" is "Ax"). &#128;-&#159; are read as Windows-1252, as browsers
//     do; nbsp and the other wide blanks collapse like a space; zwnj, zwj, shy, lrm and rlm
//     give nothing. An entity of more than 11 bytes after the '&' stays as written.
//   - Bytes below 0x20 and DEL are white space (never written); in pre a CR is dropped, and so
//     is a line break right after <pre> (as browsers do).
//   - An <a> with no href (or an empty one) is just its text; a link left open shows its URL at
//     the next <a> or at the end. Blanks and controls inside a URL are dropped.
//
// Output bound: out <= in, for any input and pieces (fuzz_mime_html checks it). Every byte written
// is paid for by input: a pending break by its tag ("<p>" for "\n\n"), "- " by "<li>", " <" ">"
// by "<a" and "</a>" (or "href=" for a link left open), U+FFFD by "&#0;" or longer.

#include "proto/mime.h"

#include <string.h>

enum {
    M_TEXT,
    M_LT,           // after '<'
    M_LT_SLASH,     // after "</"
    M_NAME,         // a tag's name
    M_ATTRS,        // between attributes
    M_ANAME,        // an attribute's name
    M_AFTER_ANAME,  // blanks after it: '=' or another attribute
    M_BEFORE_VAL,   // after '='
    M_VAL,          // an attribute's value
    M_ENT,          // after '&'
    M_BANG,         // "<!"
    M_BANG_DASH,    // "<!-"
    M_COMMENT,      // inside "<!-- ... -->"
    M_DECL,         // <!DOCTYPE ...>, <?xml ...?>: to the next '>'
    M_SKIP,         // inside script, style or head
};

enum { SKIP_NONE, SKIP_SCRIPT, SKIP_STYLE, SKIP_HEAD };

#define TAG_LONG 0xFF   // tag_n, attr_n: the name was too long to be one that matters

typedef struct {
    mime_sink_t fn;
    void *arg;
    size_t n;
    uint8_t buf[64];
} out_t;

static void flush(out_t *o) {
    if (o->n)
        o->fn(o->arg, o->buf, o->n);
    o->n = 0;
}

static void put(out_t *o, const void *bytes, size_t n) {
    const uint8_t *b = bytes;
    while (n) {
        size_t k = sizeof(o->buf) - o->n;
        if (k > n)
            k = n;
        memcpy(o->buf + o->n, b, k);
        o->n += k;
        b += k;
        n -= k;
        if (o->n == sizeof(o->buf))
            flush(o);
    }
}

static bool blank(uint8_t c) {
    return c <= ' ' || c == 0x7F;
}

static bool alpha(uint8_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static bool digit(uint8_t c) {
    return c >= '0' && c <= '9';
}

static bool xdigit(uint8_t c) {
    return digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static char lower(uint8_t c) {
    return (char)(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c);
}

// Text: what's pending (line breaks, else a blank) first, unless nothing has been written yet.
static void emit(mime_html_t *h, out_t *o, const void *bytes, size_t n) {
    if (!h->at_start) {
        if (h->newlines)
            put(o, "\n\n", h->newlines);
        else if (h->space)
            put(o, " ", 1);
    }
    h->newlines = 0;
    h->space = false;
    h->at_start = false;
    if (h->pre)
        h->pre = 1;
    put(o, bytes, n);
}

static void breaks(mime_html_t *h, uint8_t n) {
    if (h->newlines < n)
        h->newlines = n;
}

static void line_break(mime_html_t *h) {
    if (h->newlines < 2)
        h->newlines++;
}

static void white(mime_html_t *h, out_t *o, uint8_t c) {
    if (!h->pre)
        h->space = true;
    else if (c == '\n' && h->pre == 2)
        h->pre = 1;                     // a line break right after <pre> isn't content
    else if (c == '\n')
        line_break(h);
    else if (c != '\r')
        emit(h, o, " ", 1);
}

static void url_put(mime_html_t *h, uint8_t c) {
    if (blank(c))
        return;
    if (h->url_n < MIME_HTML_URL_MAX)
        h->url[h->url_n++] = (char)c;
    else
        h->url_cut = true;
}

// The open link's URL, " <URL>", after its text.
static void link_end(mime_html_t *h, out_t *o) {
    size_t n = h->in_link ? h->url_n : 0;
    if (n && h->url_cut) {
        // Not a character cut in two: back to the start of the last one if it's short.
        size_t i = n, cont = 0;
        while (i && cont < 3 && ((uint8_t)h->url[i - 1] & 0xC0) == 0x80) {
            i--;
            cont++;
        }
        uint8_t lead = i ? (uint8_t)h->url[i - 1] : 0;
        size_t need = lead >= 0xF0 ? 3 : lead >= 0xE0 ? 2 : lead >= 0xC0 ? 1 : 0;
        if (i && cont < need)
            n = i - 1;
    }
    if (n) {
        h->space = true;
        emit(h, o, "<", 1);
        put(o, h->url, n);
        put(o, ">", 1);
    }
    h->in_link = false;
    h->url_n = 0;
    h->url_cut = false;
}

// --- entities -------------------------------------------------------------------------------

#define ENT_NONE 0x0000     // gives nothing
#define ENT_BLANK 0x0020    // a blank, collapsed like one

// Sorted by strcmp() for the binary search.
static const struct {
    char name[7];
    uint16_t cp;
} entities[] = {
    {"AElig", 0x00C6}, {"Aacute", 0x00C1}, {"Acirc", 0x00C2}, {"Agrave", 0x00C0},
    {"Aring", 0x00C5}, {"Atilde", 0x00C3}, {"Auml", 0x00C4}, {"Ccedil", 0x00C7}, {"ETH", 0x00D0},
    {"Eacute", 0x00C9}, {"Ecirc", 0x00CA}, {"Egrave", 0x00C8}, {"Euml", 0x00CB},
    {"Iacute", 0x00CD}, {"Icirc", 0x00CE}, {"Igrave", 0x00CC}, {"Iuml", 0x00CF},
    {"Ntilde", 0x00D1}, {"OElig", 0x0152}, {"Oacute", 0x00D3}, {"Ocirc", 0x00D4},
    {"Ograve", 0x00D2}, {"Oslash", 0x00D8}, {"Otilde", 0x00D5}, {"Ouml", 0x00D6},
    {"Scaron", 0x0160}, {"THORN", 0x00DE}, {"Uacute", 0x00DA}, {"Ucirc", 0x00DB},
    {"Ugrave", 0x00D9}, {"Uuml", 0x00DC}, {"Yacute", 0x00DD}, {"Yuml", 0x0178}, {"aacute", 0x00E1},
    {"acirc", 0x00E2}, {"acute", 0x00B4}, {"aelig", 0x00E6}, {"agrave", 0x00E0}, {"amp", 0x0026},
    {"apos", 0x0027}, {"aring", 0x00E5}, {"atilde", 0x00E3}, {"auml", 0x00E4}, {"bdquo", 0x201E},
    {"brvbar", 0x00A6}, {"bull", 0x2022}, {"ccedil", 0x00E7}, {"cedil", 0x00B8}, {"cent", 0x00A2},
    {"copy", 0x00A9}, {"curren", 0x00A4}, {"dagger", 0x2020}, {"deg", 0x00B0}, {"divide", 0x00F7},
    {"eacute", 0x00E9}, {"ecirc", 0x00EA}, {"egrave", 0x00E8}, {"emsp", 0x0020}, {"ensp", 0x0020},
    {"eth", 0x00F0}, {"euml", 0x00EB}, {"euro", 0x20AC}, {"frac12", 0x00BD}, {"frac14", 0x00BC},
    {"frac34", 0x00BE}, {"gt", 0x003E}, {"hellip", 0x2026}, {"iacute", 0x00ED}, {"icirc", 0x00EE},
    {"iexcl", 0x00A1}, {"igrave", 0x00EC}, {"iquest", 0x00BF}, {"iuml", 0x00EF}, {"laquo", 0x00AB},
    {"ldquo", 0x201C}, {"lrm", 0x0000}, {"lsquo", 0x2018}, {"lt", 0x003C}, {"macr", 0x00AF},
    {"mdash", 0x2014}, {"micro", 0x00B5}, {"middot", 0x00B7}, {"nbsp", 0x0020}, {"ndash", 0x2013},
    {"not", 0x00AC}, {"ntilde", 0x00F1}, {"oacute", 0x00F3}, {"ocirc", 0x00F4}, {"oelig", 0x0153},
    {"ograve", 0x00F2}, {"ordf", 0x00AA}, {"ordm", 0x00BA}, {"oslash", 0x00F8}, {"otilde", 0x00F5},
    {"ouml", 0x00F6}, {"para", 0x00B6}, {"plusmn", 0x00B1}, {"pound", 0x00A3}, {"quot", 0x0022},
    {"raquo", 0x00BB}, {"rdquo", 0x201D}, {"reg", 0x00AE}, {"rlm", 0x0000}, {"rsquo", 0x2019},
    {"sbquo", 0x201A}, {"scaron", 0x0161}, {"sect", 0x00A7}, {"shy", 0x0000}, {"sup1", 0x00B9},
    {"sup2", 0x00B2}, {"sup3", 0x00B3}, {"szlig", 0x00DF}, {"thinsp", 0x0020}, {"thorn", 0x00FE},
    {"times", 0x00D7}, {"trade", 0x2122}, {"uacute", 0x00FA}, {"ucirc", 0x00FB},
    {"ugrave", 0x00F9}, {"uml", 0x00A8}, {"uuml", 0x00FC}, {"yacute", 0x00FD}, {"yen", 0x00A5},
    {"yuml", 0x00FF}, {"zwj", 0x0000}, {"zwnj", 0x0000},
};

// &#128;-&#159; as Windows-1252 (0: not a character there).
static const uint16_t cp1252[32] = {
    0x20AC, 0, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160, 0x2039,
    0x0152, 0, 0x017D, 0, 0, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0, 0x017E, 0x0178,
};

static int named(const char *name) {
    size_t lo = 0, hi = sizeof(entities) / sizeof(entities[0]);
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        int c = strcmp(name, entities[mid].name);
        if (!c)
            return entities[mid].cp;
        if (c < 0)
            hi = mid;
        else
            lo = mid + 1;
    }
    return -1;
}

// "#65", "#x41": false if there are no digits. Big values stop at 0x110000 (invalid anyway).
static bool numeric(const char *s, uint32_t *cp) {
    bool hex = *s == 'x' || *s == 'X';
    uint32_t v = 0;
    s += hex;
    if (!*s)
        return false;
    for (; *s; s++) {
        uint8_t c = (uint8_t)*s;
        uint32_t d = digit(c) ? (uint32_t)(c - '0') : (uint32_t)(lower(c) - 'a' + 10);
        v = v * (hex ? 16 : 10) + d;
        if (v > 0x10FFFF)
            v = 0x110000;
    }
    *cp = v;
    return true;
}

// Where an entity's bytes go: the text, or the URL being read.
static void ent_put(mime_html_t *h, out_t *o, const void *bytes, size_t n) {
    if (h->ret == M_VAL) {
        for (size_t i = 0; i < n; i++)
            url_put(h, ((const uint8_t *)bytes)[i]);
    } else {
        emit(h, o, bytes, n);
    }
}

static void ent_char(mime_html_t *h, out_t *o, uint32_t cp) {
    if (cp == ENT_NONE)
        return;
    if (cp == ENT_BLANK) {
        if (h->ret != M_VAL)
            white(h, o, ' ');
        return;
    }
    uint8_t u[4];
    size_t n;
    if (cp < 0x80) {
        u[0] = (uint8_t)cp;
        n = 1;
    } else if (cp < 0x800) {
        u[0] = (uint8_t)(0xC0 | cp >> 6);
        u[1] = (uint8_t)(0x80 | (cp & 0x3F));
        n = 2;
    } else if (cp < 0x10000) {
        u[0] = (uint8_t)(0xE0 | cp >> 12);
        u[1] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
        u[2] = (uint8_t)(0x80 | (cp & 0x3F));
        n = 3;
    } else {
        u[0] = (uint8_t)(0xF0 | cp >> 18);
        u[1] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
        u[2] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
        u[3] = (uint8_t)(0x80 | (cp & 0x3F));
        n = 4;
    }
    ent_put(h, o, u, n);
}

// A numeric reference's code point as shown: white space a blank, controls, surrogates and
// out-of-range values U+FFFD.
static uint32_t ent_fix(uint32_t cp) {
    if (cp == '\t' || cp == '\n' || cp == '\r' || cp == ' ')
        return ENT_BLANK;
    if (cp >= 0x80 && cp < 0xA0)
        return cp1252[cp - 0x80] ? cp1252[cp - 0x80] : 0xFFFD;
    if (cp < 0x20 || cp == 0x7F || (cp >= 0xD800 && cp < 0xE000) || cp > 0x10FFFF)
        return 0xFFFD;
    return cp;
}

static void ent_as_written(mime_html_t *h, out_t *o, bool semi) {
    ent_put(h, o, "&", 1);
    if (h->ent_n)
        ent_put(h, o, h->ent, h->ent_n);
    if (semi)
        ent_put(h, o, ";", 1);
}

// The entity ends (at ';' if `semi`): decoded, or as written.
static void ent_end(mime_html_t *h, out_t *o, bool semi) {
    h->ent[h->ent_n] = '\0';
    h->mode = h->ret;
    uint32_t cp;
    if (h->ent[0] == '#') {
        if (numeric(h->ent + 1, &cp)) {
            ent_char(h, o, ent_fix(cp));
            return;
        }
    } else if (semi && h->ent_n) {
        int v = named(h->ent);
        if (v >= 0) {
            ent_char(h, o, (uint32_t)v);
            return;
        }
    }
    ent_as_written(h, o, semi);
}

// Whether c goes on the entity being read: a name, or "#" digits, or "#x" hex digits.
static bool ent_takes(const mime_html_t *h, uint8_t c) {
    if (!h->ent_n)
        return c == '#' || alpha(c) || digit(c);
    if (h->ent[0] != '#')
        return alpha(c) || digit(c);
    if (h->ent_n == 1)
        return digit(c) || c == 'x' || c == 'X';
    return h->ent[1] == 'x' || h->ent[1] == 'X' ? xdigit(c) : digit(c);
}

// --- tags -------------------------------------------------------------------------------------

// Block tags and the line breaks they leave (open or close).
static const struct {
    char name[11];
    uint8_t breaks;
} blocks[] = {
    {"blockquote", 2}, {"dd", 1}, {"div", 1}, {"dl", 1}, {"dt", 1}, {"h1", 2}, {"h2", 2},
    {"h3", 2}, {"h4", 2}, {"h5", 2}, {"h6", 2}, {"hr", 1}, {"li", 1}, {"ol", 1}, {"p", 2},
    {"pre", 1}, {"table", 2}, {"tr", 1}, {"ul", 1},
};

static bool is(const mime_html_t *h, const char *name) {
    return !strcmp(h->tag, name);
}

// Whether the tag just named ends the content being dropped.
static bool skip_ends(const mime_html_t *h) {
    switch (h->skip) {
    case SKIP_SCRIPT:
        return h->closing && is(h, "script");
    case SKIP_STYLE:
        return h->closing && is(h, "style");
    default:
        return h->closing ? is(h, "head") : is(h, "body");
    }
}

// The tag's name has ended (at c, still to be read).
static void name_end(mime_html_t *h, out_t *o) {
    if (h->tag_n == TAG_LONG)
        h->tag[0] = '\0';
    else
        h->tag[h->tag_n] = '\0';
    if (h->skip) {
        if (!skip_ends(h)) {
            h->mode = M_SKIP;
            return;
        }
        h->skip = SKIP_NONE;
    } else if (!h->closing && is(h, "a")) {
        link_end(h, o);         // one left open
    }
    h->mode = M_ATTRS;
}

// At the tag's '>'.
static void tag_end(mime_html_t *h, out_t *o) {
    h->mode = M_TEXT;
    if (is(h, "br")) {
        line_break(h);
        return;
    }
    for (size_t i = 0; i < sizeof(blocks) / sizeof(blocks[0]); i++) {
        if (is(h, blocks[i].name))
            breaks(h, blocks[i].breaks);
    }
    if (is(h, "li") && !h->closing) {
        emit(h, o, "-", 1);
        h->space = true;
    } else if (is(h, "td") || is(h, "th")) {
        h->space = true;
    } else if (is(h, "pre")) {
        h->pre = h->closing ? 0 : 2;
    } else if (is(h, "a")) {
        if (h->closing)
            link_end(h, o);
        else
            h->in_link = h->url_n > 0;
    } else if (!h->closing) {
        h->skip = is(h, "script") ? SKIP_SCRIPT : is(h, "style") ? SKIP_STYLE
                : is(h, "head") ? SKIP_HEAD : SKIP_NONE;
        if (h->skip)
            h->mode = M_SKIP;
    }
}

static void value_byte(mime_html_t *h, uint8_t c) {
    if (!h->href)
        return;
    if (c == '&') {
        h->ret = M_VAL;
        h->ent_n = 0;
        h->mode = M_ENT;
    } else {
        url_put(h, c);
    }
}

// --- the machine --------------------------------------------------------------------------------

static void step(mime_html_t *h, out_t *o, uint8_t c) {
    for (;;) {                  // `continue`: c read again in the new mode
        switch (h->mode) {
        case M_TEXT:
            if (c == '<') {
                h->mode = M_LT;
            } else if (c == '&') {
                h->ret = M_TEXT;
                h->ent_n = 0;
                h->mode = M_ENT;
            } else if (blank(c)) {
                white(h, o, c);
            } else {
                emit(h, o, &c, 1);
            }
            return;
        case M_LT:
            if (alpha(c) || c == '/') {
                h->closing = c == '/';
                h->tag_n = 0;
                h->mode = c == '/' ? M_LT_SLASH : M_NAME;
                if (c == '/')
                    return;
                continue;
            }
            if (h->skip) {
                h->mode = M_SKIP;
            } else if (c == '!') {
                h->mode = M_BANG;
                return;
            } else if (c == '?') {
                h->mode = M_DECL;
                return;
            } else {
                emit(h, o, "<", 1);     // not a tag: "a < b"
                h->mode = M_TEXT;
            }
            continue;
        case M_LT_SLASH:
            if (alpha(c)) {
                h->mode = M_NAME;
                continue;
            }
            if (h->skip) {
                h->mode = M_SKIP;
                continue;
            }
            h->mode = M_TEXT;
            if (c == '>')               // "</>": nothing
                return;
            emit(h, o, "</", 2);
            continue;
        case M_NAME:
            if (blank(c) || c == '/' || c == '>') {
                name_end(h, o);
                continue;
            }
            if (h->tag_n < MIME_HTML_TAG_MAX)
                h->tag[h->tag_n++] = lower(c);
            else
                h->tag_n = TAG_LONG;
            return;
        case M_ATTRS:
            if (c == '>') {
                tag_end(h, o);
            } else if (!blank(c) && c != '/') {
                h->attr_n = 0;
                h->mode = M_ANAME;
                continue;
            }
            return;
        case M_ANAME:
            if (blank(c)) {
                h->mode = M_AFTER_ANAME;
            } else if (c == '=') {
                h->mode = M_BEFORE_VAL;
            } else if (c == '>') {
                tag_end(h, o);
            } else if (c == '/') {
                h->mode = M_ATTRS;
            } else if (h->attr_n < sizeof(h->attr) - 1) {
                h->attr[h->attr_n++] = lower(c);
            } else {
                h->attr_n = TAG_LONG;
            }
            return;
        case M_AFTER_ANAME:
            if (c == '=') {
                h->mode = M_BEFORE_VAL;
            } else if (c == '>') {
                tag_end(h, o);
            } else if (!blank(c)) {
                h->mode = M_ATTRS;
                continue;
            }
            return;
        case M_BEFORE_VAL:
            if (blank(c))
                return;
            if (c == '>') {
                tag_end(h, o);
                return;
            }
            h->href = !h->closing && is(h, "a") && h->attr_n == 4 && !memcmp(h->attr, "href", 4);
            if (h->href) {
                h->url_n = 0;
                h->url_cut = false;
            }
            h->mode = M_VAL;
            h->quote = (uint8_t)(c == '"' || c == '\'' ? c : 0);
            if (h->quote)
                return;
            continue;
        case M_VAL:
            if (h->quote ? c == h->quote : blank(c)) {
                h->mode = M_ATTRS;
            } else if (!h->quote && c == '>') {
                tag_end(h, o);
            } else {
                value_byte(h, c);
            }
            return;
        case M_ENT:
            if (c == ';') {
                ent_end(h, o, true);
                return;
            }
            if (!ent_takes(h, c)) {
                ent_end(h, o, false);
                continue;
            }
            if (h->ent_n < sizeof(h->ent) - 1) {
                h->ent[h->ent_n++] = (char)c;
                return;
            }
            ent_as_written(h, o, false);    // too long to be one
            h->mode = h->ret;
            continue;
        case M_BANG:
            h->mode = c == '-' ? M_BANG_DASH : M_DECL;
            if (c == '-')
                return;
            continue;
        case M_BANG_DASH:
            if (c == '-') {
                h->mode = M_COMMENT;
                h->dash = 0;
                return;
            }
            h->mode = M_DECL;
            continue;
        case M_COMMENT:
            if (c == '>' && h->dash >= 2)
                h->mode = M_TEXT;
            else if (c == '-')
                h->dash = (uint8_t)(h->dash < 2 ? h->dash + 1 : 2);
            else
                h->dash = 0;
            return;
        case M_DECL:
            if (c == '>')
                h->mode = M_TEXT;
            return;
        default:                        // M_SKIP
            if (c == '<')
                h->mode = M_LT;
            return;
        }
    }
}

void mime_html_init(mime_html_t *h) {
    memset(h, 0, sizeof(*h));
    h->mode = M_TEXT;
    h->at_start = true;
}

void mime_html_feed(mime_html_t *h, const uint8_t *in, size_t n, mime_sink_t out, void *arg) {
    out_t o = {.fn = out, .arg = arg};
    for (size_t i = 0; i < n; i++)
        step(h, &o, in[i]);
    flush(&o);
}

void mime_html_end(mime_html_t *h, mime_sink_t out, void *arg) {
    out_t o = {.fn = out, .arg = arg};
    if (h->mode == M_ENT)
        ent_end(h, &o, false);
    else if (h->mode == M_LT && !h->skip)
        emit(h, &o, "<", 1);
    else if (h->mode == M_LT_SLASH && !h->skip)
        emit(h, &o, "</", 2);
    link_end(h, &o);
    flush(&o);
    mime_html_init(h);
}
