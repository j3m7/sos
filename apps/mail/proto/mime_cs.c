// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Charsets to UTF-8, and the safe-output step (see mime.h, docs/design/email-mime.md §4, §5).
//
// UTF-8 is checked as Unicode recommends (the "maximal subpart" practice, as WHATWG and
// Python do): overlongs, surrogates and code points over U+10FFFF are refused at the byte that
// makes them so, a lead byte waits only for bytes that can still give a valid character, and
// each maximal invalid piece (a bad byte, or a lead byte and the continuations that were good
// so far) becomes one U+FFFD; the byte that broke a sequence is then read afresh.

#include <string.h>

#include "proto/mime.h"

#define REPLACEMENT 0xfffdu

// Output gathered into small runs, so the sink isn't called once a byte.
typedef struct {
    uint8_t b[64];
    size_t n;
    mime_sink_t out;
    void *arg;
} obuf_t;

static void flush(obuf_t *o) {
    if (o->n) {
        o->out(o->arg, o->b, o->n);
        o->n = 0;
    }
}

static void put(obuf_t *o, uint8_t c) {
    o->b[o->n++] = c;
    if (o->n == sizeof(o->b))
        flush(o);
}

// A code point under U+10000 (all the tables hold) as UTF-8.
static void put_cp(obuf_t *o, unsigned cp) {
    if (cp < 0x80) {
        put(o, (uint8_t)cp);
    } else if (cp < 0x800) {
        put(o, (uint8_t)(0xc0 | cp >> 6));
        put(o, (uint8_t)(0x80 | (cp & 0x3f)));
    } else {
        put(o, (uint8_t)(0xe0 | cp >> 12));
        put(o, (uint8_t)(0x80 | (cp >> 6 & 0x3f)));
        put(o, (uint8_t)(0x80 | (cp & 0x3f)));
    }
}

// --- the tables ---

// Windows-1252's 0x80-0x9F (as Python's cp1252; its five undefined bytes are U+FFFD).
static const uint16_t cp1252_c1[32] = {
    0x20ac, 0xfffd, 0x201a, 0x0192, 0x201e, 0x2026, 0x2020, 0x2021,
    0x02c6, 0x2030, 0x0160, 0x2039, 0x0152, 0xfffd, 0x017d, 0xfffd,
    0xfffd, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014,
    0x02dc, 0x2122, 0x0161, 0x203a, 0x0153, 0xfffd, 0x017e, 0x0178,
};

static unsigned latin9(uint8_t c) {
    switch (c) {
    case 0xa4: return 0x20ac;
    case 0xa6: return 0x0160;
    case 0xa8: return 0x0161;
    case 0xb4: return 0x017d;
    case 0xb8: return 0x017e;
    case 0xbc: return 0x0152;
    case 0xbd: return 0x0153;
    case 0xbe: return 0x0178;
    default: return c;
    }
}

// A byte of a one-byte charset as a code point (NONE and UTF8: as Windows-1252).
static unsigned single(mime_cs_id_t id, uint8_t c) {
    if (c < 0x80)
        return c;
    switch (id) {
    case MIME_CS_ASCII:
    case MIME_CS_UNKNOWN:
        return '?';
    case MIME_CS_LATIN9:
        return latin9(c);
    default:
        return c < 0xa0 ? cp1252_c1[c - 0x80] : c;
    }
}

static const struct {
    const char *name;
    mime_cs_id_t id;
} names[] = {
    {"utf-8", MIME_CS_UTF8}, {"utf8", MIME_CS_UTF8},
    {"us-ascii", MIME_CS_ASCII}, {"ascii", MIME_CS_ASCII}, {"us", MIME_CS_ASCII},
    {"ansi_x3.4-1968", MIME_CS_ASCII}, {"iso646-us", MIME_CS_ASCII},
    {"iso-ir-6", MIME_CS_ASCII}, {"cp367", MIME_CS_ASCII}, {"ibm367", MIME_CS_ASCII},
    {"csascii", MIME_CS_ASCII},
    {"iso-8859-1", MIME_CS_LATIN1}, {"iso_8859-1", MIME_CS_LATIN1},
    {"iso8859-1", MIME_CS_LATIN1}, {"iso_8859-1:1987", MIME_CS_LATIN1},
    {"latin1", MIME_CS_LATIN1}, {"latin-1", MIME_CS_LATIN1}, {"l1", MIME_CS_LATIN1},
    {"iso-ir-100", MIME_CS_LATIN1}, {"cp819", MIME_CS_LATIN1}, {"ibm819", MIME_CS_LATIN1},
    {"csisolatin1", MIME_CS_LATIN1},
    {"iso-8859-15", MIME_CS_LATIN9}, {"iso_8859-15", MIME_CS_LATIN9},
    {"iso8859-15", MIME_CS_LATIN9}, {"iso_8859-15:1998", MIME_CS_LATIN9},
    {"latin-9", MIME_CS_LATIN9}, {"latin9", MIME_CS_LATIN9}, {"l9", MIME_CS_LATIN9},
    {"csisolatin9", MIME_CS_LATIN9},
    {"windows-1252", MIME_CS_CP1252}, {"cp1252", MIME_CS_CP1252},
    {"x-cp1252", MIME_CS_CP1252}, {"cswindows1252", MIME_CS_CP1252},
};

static char lower(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

mime_cs_id_t mime_cs_lookup(const char *name) {
    if (!name || !*name)
        return MIME_CS_NONE;
    char low[24];
    size_t k = 0;
    while (name[k]) {
        if (k + 1 == sizeof(low))
            return MIME_CS_UNKNOWN;                 // longer than any name known
        low[k] = lower(name[k]);
        k++;
    }
    low[k] = '\0';
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (!strcmp(low, names[i].name))
            return names[i].id;
    }
    return MIME_CS_UNKNOWN;
}

// --- UTF-8 checking, shared by the charset step and the safe step ---

// The continuation bytes a lead byte needs, or 0 if it can't start a sequence (0x80-0xC1:
// continuations and overlong 2-byte leads; 0xF5-0xFF: over U+10FFFF).
static uint8_t utf8_need(uint8_t lead) {
    if (lead >= 0xc2 && lead <= 0xdf)
        return 1;
    if (lead >= 0xe0 && lead <= 0xef)
        return 2;
    if (lead >= 0xf0 && lead <= 0xf4)
        return 3;
    return 0;
}

// Whether c can follow `lead` and the n - 1 continuations after it: the second byte's range
// rules out overlongs (E0, F0), surrogates (ED) and code points over U+10FFFF (F4).
static bool utf8_next_ok(uint8_t lead, uint8_t n, uint8_t c) {
    uint8_t lo = 0x80, hi = 0xbf;
    if (n == 1) {
        if (lead == 0xe0)
            lo = 0xa0;
        else if (lead == 0xed)
            hi = 0x9f;
        else if (lead == 0xf0)
            lo = 0x90;
        else if (lead == 0xf4)
            hi = 0x8f;
    }
    return c >= lo && c <= hi;
}

// --- charsets ---

void mime_cs_init(mime_cs_t *c, mime_cs_id_t id) {
    memset(c, 0, sizeof(*c));
    c->id = id;
}

// An unfinished or broken UTF-8 sequence: one U+FFFD, or for NONE its bytes as Windows-1252
// (they're a lead byte and continuations: none of them could start a sequence of its own).
static void cs_bad(mime_cs_t *c, obuf_t *o) {
    if (c->id == MIME_CS_NONE) {
        for (uint8_t i = 0; i < c->n; i++)
            put_cp(o, single(MIME_CS_CP1252, c->held[i]));
    } else {
        put_cp(o, REPLACEMENT);
    }
    c->n = c->need = 0;
}

void mime_cs_feed(mime_cs_t *c, const uint8_t *in, size_t n, mime_sink_t out, void *arg) {
    obuf_t o = {.out = out, .arg = arg};
    bool utf8 = c->id == MIME_CS_UTF8 || c->id == MIME_CS_NONE;
    size_t i = 0;
    while (i < n) {
        uint8_t b = in[i];
        if (!utf8) {
            put_cp(&o, single(c->id, b));
        } else if (c->n) {
            if (!utf8_next_ok(c->held[0], c->n, b)) {
                cs_bad(c, &o);                      // then the byte is read afresh
                continue;
            }
            c->held[c->n++] = b;
            if (c->n == c->need + 1) {
                for (uint8_t k = 0; k < c->n; k++)
                    put(&o, c->held[k]);
                c->n = c->need = 0;
            }
        } else if (b < 0x80) {
            put(&o, b);
        } else if (utf8_need(b)) {
            c->held[0] = b;
            c->n = 1;
            c->need = utf8_need(b);
        } else {
            put_cp(&o, c->id == MIME_CS_NONE ? single(MIME_CS_CP1252, b) : REPLACEMENT);
        }
        i++;
    }
    flush(&o);
}

void mime_cs_end(mime_cs_t *c, mime_sink_t out, void *arg) {
    obuf_t o = {.out = out, .arg = arg};
    if (c->n)
        cs_bad(c, &o);
    flush(&o);
}

// --- safe output ---

void mime_safe_init(mime_safe_t *s) {
    memset(s, 0, sizeof(*s));
}

static void safe_bad(mime_safe_t *s, obuf_t *o) {
    put_cp(o, REPLACEMENT);
    s->n = s->need = 0;
}

void mime_safe_feed(mime_safe_t *s, const uint8_t *in, size_t n, mime_sink_t out, void *arg) {
    obuf_t o = {.out = out, .arg = arg};
    size_t i = 0;
    while (i < n) {
        uint8_t b = in[i];
        if (s->n) {
            if (!utf8_next_ok(s->held[0], s->n, b)) {
                safe_bad(s, &o);                    // then the byte is read afresh
                continue;
            }
            s->held[s->n++] = b;
            if (s->n == s->need + 1) {
                if (s->held[0] == 0xc2 && s->held[1] < 0xa0) {
                    put(&o, '.');                   // a C1 control
                } else {
                    for (uint8_t k = 0; k < s->n; k++)
                        put(&o, s->held[k]);
                }
                s->n = s->need = 0;
            }
            s->cr = false;
            i++;
            continue;
        }
        bool after_cr = s->cr;
        s->cr = b == '\r';
        if (b == '\r') {
            put(&o, '\n');
        } else if (b == '\n') {
            if (!after_cr)
                put(&o, '\n');
        } else if (b == '\t' || (b >= 0x20 && b < 0x7f)) {
            put(&o, b);
        } else if (b < 0x80) {
            put(&o, '.');                           // C0 control or DEL
        } else if (utf8_need(b)) {
            s->held[0] = b;
            s->n = 1;
            s->need = utf8_need(b);
        } else {
            put_cp(&o, REPLACEMENT);
        }
        i++;
    }
    flush(&o);
}

void mime_safe_end(mime_safe_t *s, mime_sink_t out, void *arg) {
    obuf_t o = {.out = out, .arg = arg};
    if (s->n)
        safe_bad(s, &o);
    s->cr = false;
    flush(&o);
}
