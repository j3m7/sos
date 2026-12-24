// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// An interactive session's terminal (see sshc_term.h).

#include "ssh/sshc_term.h"

#include <stdio.h>
#include <string.h>

enum {
    TEXT,
    ESC,                        // after ESC
    CHARSET,                    // after ESC ( or ESC )
    SKIP_ONE,                   // after ESC and an intermediate that isn't on the list: to its end
    CSI,
    CSI_DROP,                   // too long, or a byte that has no place in one: to its end
    STRING,                     // OSC, DCS, SOS, PM, APC: dropped, to its end
};

#define PARAM_MAX 9999          // a larger number has no use, and may keep a terminal busy
#define FAR       999           // a row and column no window has: its last ones are meant

void sshc_term_init(sshc_term_t *t) {
    *t = (sshc_term_t){.state = TEXT, .line_start = true};
}

// The private modes ("CSI ? n h") that pass, but for the alternate screen's: cursor keys, reverse
// screen, wrapping, the cursor's visibility, bracketed paste.
static const struct {
    uint16_t n;
    bool on;                    // as a session finds it, and sshc_term_reset() leaves it
} plain[] = {{1, false}, {5, false}, {7, true}, {25, true}, {2004, false}};
#define PLAIN (sizeof(plain) / sizeof(plain[0]))

static bool alt_mode(unsigned n) {
    return n == 47 || n == 1047 || n == 1049;
}

static bool mode_ok(unsigned n) {
    for (size_t i = 0; i < PLAIN; i++)
        if (n == plain[i].n)
            return true;
    return alt_mode(n) || n == 1048;
}

static void mode_set(sshc_term_t *t, unsigned n, bool on) {
    if (alt_mode(n))
        t->alt = on;
    for (size_t i = 0; i < PLAIN; i++)
        if (n == plain[i].n)
            t->modes = (uint8_t)((t->modes & ~(1u << i)) | (unsigned)(on != plain[i].on) << i);
}

// "CSI ? n ; n h": those on the list, the others taken out. 0: none left.
static size_t modes(sshc_term_t *t, char final, char *out) {
    size_t n = 0;
    const char *p = t->seq + 3, *end = t->seq + t->len - 1;
    for (const char *q = p; q < end; q++)
        if ((*q < '0' || *q > '9') && *q != ';')
            return 0;
    while (p < end) {
        unsigned v = 0;
        const char *from = p;
        for (; p < end && *p >= '0' && *p <= '9'; p++)
            v = v > PARAM_MAX ? v : v * 10 + (unsigned)(*p - '0');
        if (mode_ok(v)) {
            if (!n) {
                memcpy(out, "\x1b[?", 3);
                n = 3;
            } else
                out[n++] = ';';
            memcpy(out + n, from, (size_t)(p - from));
            n += (size_t)(p - from);
            mode_set(t, v, final == 'h');
        }
        p++;
    }
    if (n)
        out[n++] = final;
    return n;
}

// The whole CSI sequence in t->seq: what of it passes.
static size_t csi(sshc_term_t *t, char *out) {
    char final = t->seq[t->len - 1];
    bool corner = t->corner, far_row = false;
    t->corner = false;
    if (t->len > 3 && t->seq[2] == '?')
        return final == 'h' || final == 'l' ? modes(t, final, out) : 0;
    unsigned v = 0, count = 1;
    bool three = false;
    for (const char *p = t->seq + 2; p < t->seq + t->len - 1; p++) {
        if (*p >= '0' && *p <= '9') {
            if ((v = v * 10 + (unsigned)(*p - '0')) > PARAM_MAX)
                return 0;
        } else if (*p == ';' || (*p == ':' && final == 'm')) {
            three |= v == 3;
            far_row = count == 1 && v >= FAR;
            v = 0;
            count++;
        } else
            return 0;                           // a private marker, or an intermediate
    }
    if (final == 'n' && count == 1 && v == 6)
        t->size_asked |= corner;
    if (!strchr("ABCDEFGHIZ`adefJKX@LMPSTbmrsu", final)) {
        // Insert mode is the only one of its kind.
        if ((final != 'h' && final != 'l') || t->len != 4 || t->seq[2] != '4')
            return 0;
        t->insert = final == 'h';
    }
    if (final == 'J' && (three || v == 3))      // what was on this terminal before the session
        return 0;
    if (final == 'T' && count > 1)              // mouse tracking, in xterm
        return 0;
    t->corner = (final == 'H' || final == 'f') && count == 2 && far_row && v >= FAR;
    if (final == 'r')
        t->margins = true;
    memcpy(out, t->seq, t->len);
    return t->len;
}

static void hold(sshc_term_t *t, char c) {
    if (t->len < sizeof(t->seq))
        t->seq[t->len++] = c;
    else
        t->state = CSI_DROP;
}

// A control character, wherever it stands: terminals act on it inside a sequence too.
static size_t control(sshc_term_t *t, char c, char *out) {
    if (c == 0x18 || c == 0x1a) {               // CAN, SUB: the sequence is off
        t->state = TEXT;
        return 0;
    }
    if (t->state == STRING) {
        if (c == '\a')
            t->state = TEXT;
        return 0;
    }
    if (!memchr("\a\b\t\n\v\f\r\x0e\x0f", c, 9))
        return 0;
    t->corner = false;
    if (c != '\a')
        t->line_start = c == '\n' || (c == '\r' && t->line_start);
    *out = c;
    return 1;
}

size_t sshc_term_filter(sshc_term_t *t, const uint8_t *in, size_t len, char *out) {
    size_t n = 0;
    for (size_t i = 0; i < len; i++) {
        char c = (char)in[i];
        if (in[i] < 0x20 || in[i] == 0x7f) {
            n += termtext_flush(&t->text, out + n);
            if (c == 0x1b) {                    // starts anew, whatever was open
                t->state = ESC;
                t->seq[0] = c;
                t->len = 1;
            } else
                n += control(t, c, out + n);
            continue;
        }
        switch (t->state) {
        case TEXT: {
            t->corner = false;
            size_t to = i + 1;
            while (to < len && in[to] >= 0x20 && in[to] != 0x7f)
                to++;
            size_t got = termtext_filter(&t->text, in + i, to - i, out + n);
            if (got)
                t->line_start = false;
            n += got;
            i = to - 1;
            break;
        }
        case ESC:
            t->state = TEXT;
            if (c == '[') {
                hold(t, c);
                t->state = CSI;
                break;
            }
            t->corner = false;
            if (c == '(' || c == ')') {
                hold(t, c);
                t->state = CHARSET;
            } else if (strchr("]PX^_", c))
                t->state = STRING;
            else if (in[i] < 0x30)
                t->state = SKIP_ONE;
            else if (strchr("78DEM=>", c)) {
                if (c == '=' || c == '>')
                    t->keypad = c == '=';
                out[n++] = 0x1b;
                out[n++] = c;
            }
            break;
        case CHARSET:
            t->state = TEXT;
            if (c == 'B' || c == '0' || c == 'A') {
                memcpy(out + n, t->seq, 2);
                n += 2;
                out[n++] = c;
            }
            break;
        case SKIP_ONE:
            if (in[i] >= 0x30)
                t->state = TEXT;
            break;
        case CSI:
            if (in[i] >= 0x80) {
                t->state = CSI_DROP;
                break;
            }
            hold(t, c);
            if (in[i] >= 0x40) {
                if (t->state == CSI)
                    n += csi(t, out + n);
                t->state = TEXT;
            }
            break;
        case CSI_DROP:
            if (in[i] >= 0x40 && in[i] < 0x80)
                t->state = TEXT;
            break;
        case STRING:
            break;
        }
    }
    return n;
}

size_t sshc_term_reset(const sshc_term_t *t, char out[SSHC_TERM_RESET]) {
    // Leaving the alternate screen, and setting the margins, move the cursor: only if need be. Both
    // also restore a cursor, and with it the colours and character set of the time it was saved:
    // those come last.
    int n = snprintf(out, SSHC_TERM_RESET, "%s%s"
                     "\x1b[?1l\x1b>\x1b[?5l\x1b[?7h\x1b[?25h\x1b[?2004l\x1b[4l\x0f\x1b(B\x1b)B\x1b[0m%s",
                     t->alt ? "\x1b[?1049l" : "", t->margins ? "\x1b" "7\x1b[r\x1b" "8" : "",
                     t->line_start || t->alt ? "" : "\r\n");
    return (size_t)n;
}

size_t sshc_term_again(const sshc_term_t *t, char out[SSHC_TERM_RESET]) {
    int n = snprintf(out, SSHC_TERM_RESET, "%s%s%s", t->alt ? "\x1b[?1049h" : "",
                     t->keypad ? "\x1b=" : "", t->insert ? "\x1b[4h" : "");
    for (size_t i = 0; i < PLAIN; i++)
        if (t->modes & 1u << i)
            n += snprintf(out + n, SSHC_TERM_RESET - (size_t)n, "\x1b[?%u%c", plain[i].n,
                          plain[i].on ? 'l' : 'h');
    return (size_t)n;
}

// --- the keyboard ----------------------------------------------------------------------------------

sshc_key_action_t sshc_esc_feed(sshc_esc_t *e, char c, char out[2], size_t *n) {
    *n = 0;
    if (e->tilde) {
        e->tilde = false;
        if (c == '.')
            return SSHC_KEY_LEAVE;
        if (c == '?')
            return SSHC_KEY_HELP;
        if (c != '~')
            out[(*n)++] = '~';
    } else if (c == '~' && !e->mid_line) {
        e->tilde = true;
        return SSHC_KEY_SEND;
    }
    out[(*n)++] = c;
    e->mid_line = c != '\r' && c != '\n';
    return SSHC_KEY_SEND;
}

bool sshc_size_feed(sshc_size_t *s, char c, char out[SSHC_SIZE_MAX], size_t *n, unsigned *rows,
                    unsigned *cols) {
    // Is what is held, with c, still the beginning of an answer?
    unsigned v[2] = {0, 0}, at = 0, digits = 0;
    bool good = true, whole = false;
    *n = 0;
    s->held[s->len++] = c;
    for (unsigned i = 0; i < s->len && good; i++) {
        char b = s->held[i];
        if (i < 2)
            good = b == "\x1b["[i];
        else if (b >= '0' && b <= '9')
            good = ++digits <= 4, v[at] = v[at] * 10 + (unsigned)(b - '0');
        else {
            good = digits && ((b == ';' && !at) || (b == 'R' && at));
            whole = good && b == 'R';
            at = 1;
            digits = 0;
        }
    }
    if (whole) {
        *rows = v[0];
        *cols = v[1];
        s->len = 0;
        return true;
    }
    if (!good) {
        // c may begin the answer that a key was held in front of.
        unsigned keep = c == 0x1b && s->len > 1;
        *n = s->len - keep;
        memcpy(out, s->held, *n);
        s->held[0] = c;
        s->len = (uint8_t)keep;
    }
    return false;
}
