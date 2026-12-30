// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Modified UTF-7 (see mutf7.h).

#include "proto/mutf7.h"

#include <stdint.h>

#include "shell/termtext.h"

static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+,";

static int b64_value(char c) {
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+')
        return 62;
    if (c == ',')
        return 63;
    return -1;
}

typedef struct {
    char *out;
    size_t cap, len;
    bool full;
} sink_t;

static void put(sink_t *s, char c) {
    if (s->len + 1 >= s->cap) {         // room for the NUL
        s->full = true;
        return;
    }
    s->out[s->len++] = c;
}

// One UTF-8 character at in[*i]: its code point, or -1 if invalid (overlong, surrogate, too
// large, cut short). Advances *i.
static int32_t utf8_next(const unsigned char *in, size_t n, size_t *i) {
    unsigned char c = in[*i];
    size_t len;
    int32_t cp, min;
    if (c < 0x80) {
        (*i)++;
        return c;
    } else if (c >= 0xc2 && c <= 0xdf) {
        len = 2, cp = c & 0x1f, min = 0x80;
    } else if (c >= 0xe0 && c <= 0xef) {
        len = 3, cp = c & 0x0f, min = 0x800;
    } else if (c >= 0xf0 && c <= 0xf4) {
        len = 4, cp = c & 0x07, min = 0x10000;
    } else {
        return -1;
    }
    if (*i + len > n)
        return -1;
    for (size_t k = 1; k < len; k++) {
        unsigned char d = in[*i + k];
        if ((d & 0xc0) != 0x80)
            return -1;
        cp = cp << 6 | (d & 0x3f);
    }
    if (cp < min || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
        return -1;
    *i += len;
    return cp;
}

static void utf8_put(sink_t *s, uint32_t cp) {
    if (cp < 0x80) {
        put(s, (char)cp);
    } else if (cp < 0x800) {
        put(s, (char)(0xc0 | cp >> 6));
        put(s, (char)(0x80 | (cp & 0x3f)));
    } else if (cp < 0x10000) {
        put(s, (char)(0xe0 | cp >> 12));
        put(s, (char)(0x80 | ((cp >> 6) & 0x3f)));
        put(s, (char)(0x80 | (cp & 0x3f)));
    } else {
        put(s, (char)(0xf0 | cp >> 18));
        put(s, (char)(0x80 | ((cp >> 12) & 0x3f)));
        put(s, (char)(0x80 | ((cp >> 6) & 0x3f)));
        put(s, (char)(0x80 | (cp & 0x3f)));
    }
}

static bool printable(int32_t cp) {
    return cp >= 0x20 && cp <= 0x7e;
}

size_t mutf7_encode(const char *in, size_t n, char *out, size_t cap) {
    const unsigned char *u = (const unsigned char *)in;
    sink_t s = {out, cap, 0, false};
    bool shifted = false;
    uint32_t bits = 0;
    unsigned nbits = 0;
    if (cap == 0)
        return 0;
    for (size_t i = 0; i < n;) {
        int32_t cp = utf8_next(u, n, &i);
        if (cp <= 0)                    // invalid, or a NUL
            return 0;
        if (printable(cp)) {
            if (shifted) {              // end the shift: the last bits, zero-padded
                if (nbits)
                    put(&s, b64[(bits << (6 - nbits)) & 0x3f]);
                put(&s, '-');
                shifted = false;
                nbits = 0;
            }
            put(&s, (char)cp);
            if (cp == '&')
                put(&s, '-');
            continue;
        }
        if (!shifted) {
            put(&s, '&');
            shifted = true;
            bits = 0;
            nbits = 0;
        }
        uint32_t units[2];
        int nu = 1;
        if (cp >= 0x10000) {
            uint32_t v = (uint32_t)cp - 0x10000;
            units[0] = 0xd800 | (v >> 10);
            units[1] = 0xdc00 | (v & 0x3ff);
            nu = 2;
        } else {
            units[0] = (uint32_t)cp;
        }
        for (int k = 0; k < nu; k++) {
            bits = (bits << 16) | units[k];
            nbits += 16;
            while (nbits >= 6) {
                nbits -= 6;
                put(&s, b64[(bits >> nbits) & 0x3f]);
            }
            bits &= (1u << nbits) - 1;
        }
    }
    if (shifted) {
        if (nbits)
            put(&s, b64[(bits << (6 - nbits)) & 0x3f]);
        put(&s, '-');
    }
    if (s.full)
        return 0;
    out[s.len] = '\0';
    return s.len;
}

size_t mutf7_decode(const char *in, size_t n, char *out, size_t cap) {
    sink_t s = {out, cap, 0, false};
    if (cap == 0)
        return 0;
    bool just_shifted = false;          // a shift ended at the last byte (adjacent shifts: no)
    for (size_t i = 0; i < n;) {
        char c = in[i];
        if (c != '&') {
            if (!printable((unsigned char)c))
                return 0;
            put(&s, c);
            i++;
            just_shifted = false;
            continue;
        }
        if (i + 1 < n && in[i + 1] == '-') {    // "&-" is '&'
            put(&s, '&');
            i += 2;
            just_shifted = false;
            continue;
        }
        if (just_shifted)
            return 0;                   // "&...-&...-" should have been one shift
        i++;
        uint32_t bits = 0, high = 0;
        unsigned nbits = 0, units = 0;
        bool ended = false;
        while (i < n) {
            char d = in[i++];
            if (d == '-') {
                ended = true;
                break;
            }
            int v = b64_value(d);
            if (v < 0)
                return 0;
            bits = (bits << 6) | (uint32_t)v;
            nbits += 6;
            if (nbits < 16)
                continue;
            nbits -= 16;
            uint32_t unit = (bits >> nbits) & 0xffff;
            bits &= (1u << nbits) - 1;
            units++;
            if (high) {
                if (unit < 0xdc00 || unit > 0xdfff)
                    return 0;           // a high surrogate without its low one
                uint32_t cp = 0x10000 + ((high - 0xd800) << 10) + (unit - 0xdc00);
                if (termtext_hidden(cp))
                    return 0;           // shown as '.', can't be typed (#529)
                utf8_put(&s, cp);
                high = 0;
            } else if (unit >= 0xd800 && unit <= 0xdbff) {
                high = unit;
            } else if (unit >= 0xdc00 && unit <= 0xdfff) {
                return 0;               // a low surrogate alone
            } else if (printable((int32_t)unit) || unit == 0) {
                return 0;               // printable ASCII must be itself; no NUL
            } else if (unit < 0x20 || unit == 0x7f || (unit >= 0x80 && unit <= 0x9f) ||
                       unit == 0x2028 || unit == 0x2029 || termtext_hidden(unit)) {
                // A control (a "\n" in a folder name prints as a second row), a line or
                // paragraph separator, or what the terminal hides: not decoded, so the name
                // is shown as the server's raw mUTF-7, which is ASCII (#529, F026).
                return 0;
            } else {
                utf8_put(&s, unit);
            }
        }
        // A shift ends with '-', holds at least one unit, no half surrogate, and its last
        // bits (fewer than 6) are zero: anything else isn't the one spelling.
        if (!ended || units == 0 || high || nbits >= 6 || bits != 0)
            return 0;
        just_shifted = true;
    }
    if (s.full || s.len == 0)
        return 0;
    out[s.len] = '\0';
    return s.len;
}
