// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// IRC messages (see irc_msg.h).

#include "irc/irc_msg.h"

#include <string.h>

#include "core/utf8cut.h"
#include "shell/termtext.h"

// --- the stream's lines ---------------------------------------------------------------------------

void irc_reader_init(irc_reader_t *r) {
    memset(r, 0, sizeof(*r));
}

bool irc_reader_feed(irc_reader_t *r, const uint8_t *data, size_t n, size_t *used) {
    if (r->done) {
        r->done = false;
        r->len = 0;
        r->tags = r->cut = false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = (char)data[i];
        if (c == '\r' || c == '\n') {
            r->tags = false;            // a line of tags alone is no message
            if (r->len == 0)
                continue;
            r->line[r->len] = '\0';
            r->done = true;
            *used = i + 1;
            return true;
        }
        if (r->tags) {
            r->tags = c != ' ';
            continue;
        }
        if (r->len == 0 && c == '@') {
            r->tags = true;
            continue;
        }
        if (r->len == 0 && c == ' ')
            continue;                   // after the tags, or in front of anything
        if (r->len < IRC_LINE_MAX)
            r->line[r->len++] = c ? c : '?';
        else
            r->cut = true;
    }
    *used = n;
    return false;
}

// --- a line taken apart ----------------------------------------------------------------------------

// The word at *p: ended in place, *p moved to the next one's start.
static char *word(char **p) {
    char *w = *p, *end = w + strcspn(w, " ");
    *p = end + strspn(end, " ");
    *end = '\0';
    return w;
}

bool irc_parse(char *line, irc_msg_t *m) {
    memset(m, 0, sizeof(*m));
    m->source = m->userhost = m->cmd = "";
    for (unsigned i = 0; i < IRC_ARGS_MAX; i++)
        m->arg[i] = "";
    char *p = line + strspn(line, " ");
    if (*p == ':') {
        p++;
        char *src = word(&p);
        char *host = src + strcspn(src, "!@");
        if (*host) {
            *host = '\0';
            m->userhost = host + 1;
        }
        m->source = src;
    }
    char *cmd = word(&p);
    size_t n = strlen(cmd), digits = strspn(cmd, "0123456789");
    if (n == 3 && digits == 3) {
        m->num = (unsigned)((cmd[0] - '0') * 100 + (cmd[1] - '0') * 10 + (cmd[2] - '0'));
        if (m->num == 0)
            return false;
    } else {
        if (n == 0)
            return false;
        for (char *c = cmd; *c; c++) {
            if (*c >= 'a' && *c <= 'z')
                *c = (char)(*c - 'a' + 'A');
            else if (*c < 'A' || *c > 'Z')
                return false;
        }
    }
    m->cmd = cmd;
    while (*p && m->argc < IRC_ARGS_MAX) {
        if (*p == ':' || m->argc == IRC_ARGS_MAX - 1) {
            m->arg[m->argc++] = *p == ':' ? p + 1 : p;
            break;
        }
        m->arg[m->argc++] = word(&p);
    }
    return true;
}

// --- a line put together ---------------------------------------------------------------------------

size_t irc_build(char *out, size_t cap, const char *cmd, const char *const *args, unsigned n) {
    size_t at = strlen(cmd), limit = cap < 3 ? 0 : cap - 3;     // CR LF and the NUL
    if (limit > IRC_LINE_MAX)
        limit = IRC_LINE_MAX;
    if (cap)
        out[0] = '\0';
    if (!at || at > limit || strpbrk(cmd, " \r\n"))
        return 0;
    memcpy(out, cmd, at);
    for (unsigned i = 0; i < n; i++) {
        const char *a = args[i];
        size_t len = strlen(a);
        bool colon = !len || a[0] == ':' || strchr(a, ' ');
        if (strpbrk(a, "\r\n") || (colon && i + 1 < n) ||
            at + 1 + (colon ? 1 : 0) + len > limit) {
            out[0] = '\0';
            return 0;
        }
        out[at++] = ' ';
        if (colon)
            out[at++] = ':';
        memcpy(out + at, a, len);
        at += len;
    }
    memcpy(out + at, "\r\n", 3);
    return at + 2;
}

// --- text ------------------------------------------------------------------------------------------

static size_t digits_at(const char *s, size_t max) {
    size_t n = 0;
    while (n < max && s[n] >= '0' && s[n] <= '9')
        n++;
    return n;
}

static size_t hex_at(const char *s) {
    size_t n = strspn(s, "0123456789abcdefABCDEF");
    return n >= 6 ? 6 : 0;
}

// The bytes of a formatting code at s, 0 if there is none: a colour takes its numbers with it
// ("\x03" "4,12"), and a ',' only before a second one.
static size_t code_at(const char *s) {
    size_t n;
    switch (s[0]) {
    case 0x02: case 0x0f: case 0x11: case 0x12: case 0x16: case 0x1d: case 0x1e: case 0x1f:
        return 1;
    case 0x03:
        n = digits_at(s + 1, 2);
        if (n && s[1 + n] == ',' && digits_at(s + 2 + n, 2))
            n += 1 + digits_at(s + 2 + n, 2);
        return 1 + n;
    case 0x04:
        n = hex_at(s + 1);
        if (n && s[1 + n] == ',' && hex_at(s + 2 + n))
            n += 7;
        return 1 + n;
    default:
        return 0;
    }
}

size_t irc_plain(char *out, size_t cap, const char *in) {
    termtext_t t = TERMTEXT_INIT;
    size_t n = 0;
    char piece[4 + 3];                  // termtext_filter(): one byte in, up to 4 out
    while (n < cap) {
        size_t got;
        size_t code = code_at(in);
        if (code) {                     // a character it cuts in two is no character
            got = termtext_flush(&t, piece);
            in += code;
        } else if (!*in) {
            got = termtext_flush(&t, piece);
        } else {
            char c = *in == '\t' || *in == '\n' ? ' ' : *in;
            got = termtext_filter(&t, (const uint8_t *)&c, 1, piece);
        }
        if (n + got >= cap)
            break;                      // a piece is whole characters: none is cut
        memcpy(out + n, piece, got);
        n += got;
        if (!code && !*in++)
            break;
    }
    out[n] = '\0';
    return n;
}

// The bytes of the space at s, 0 if there is none: Unicode's (category Zs), which take a column or
// two and show nothing.
static size_t space_at(const char *s) {
    static const char wide[][4] = {"\xe1\x9a\x80", "\xe2\x80\xaf", "\xe2\x81\x9f", "\xe3\x80\x80"};
    if (s[0] == ' ')
        return 1;
    if (s[0] == '\xc2' && s[1] == '\xa0')
        return 2;
    for (size_t i = 0; i < sizeof(wide) / sizeof(wide[0]); i++)     // U+1680, 202F, 205F, 3000
        if (!strncmp(s, wide[i], 3))
            return 3;
    bool other = !strncmp(s, "\xe2\x80", 2) && (unsigned char)s[2] >= 0x80 &&
                 (unsigned char)s[2] <= 0x8a;                       // U+2000 to 200A
    return other ? 3 : 0;
}

size_t irc_plain_name(char *out, size_t cap, const char *in) {
    irc_plain(out, cap, in);
    size_t n = 0;
    for (const char *p = out; *p;) {
        size_t space = space_at(p);
        out[n++] = space ? '.' : *p;
        p += space ? space : 1;
    }
    out[n] = '\0';
    return n;
}

bool irc_ctcp(char *text, char *word_out, size_t cap, const char **rest) {
    if (text[0] != 0x01 || !text[1])
        return false;
    char *p = text + 1;
    size_t len = strlen(p);
    if (p[len - 1] == 0x01)
        p[--len] = '\0';
    size_t n = strcspn(p, " ");
    size_t keep = utf8_cut(p, n, cap - 1);
    for (size_t i = 0; i < keep; i++)
        word_out[i] = p[i] >= 'a' && p[i] <= 'z' ? (char)(p[i] - 'a' + 'A') : p[i];
    word_out[keep] = '\0';
    *rest = p[n] ? p + n + 1 : p + n;
    return keep > 0;
}

static unsigned char fold(unsigned char c, bool rfc1459) {
    if (c >= 'A' && c <= 'Z')
        return (unsigned char)(c - 'A' + 'a');
    if (rfc1459) {
        if (c >= '[' && c <= ']')
            return (unsigned char)(c - '[' + '{');
        if (c == '~')
            return '^';
    }
    return c;
}

bool irc_same(const char *a, const char *b, bool rfc1459) {
    while (*a && fold((unsigned char)*a, rfc1459) == fold((unsigned char)*b, rfc1459))
        a++, b++;
    return !*a && !*b;
}

bool irc_nick_ok(const char *s) {
    size_t n = strlen(s);
    if (n == 0 || n > IRC_NICK_MAX || (*s >= '0' && *s <= '9') || *s == '-')
        return false;
    for (; *s; s++) {
        bool ok = (*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') ||
                  (*s >= '0' && *s <= '9') || strchr("-[]\\`_^{|}", *s);
        if (!ok)
            return false;
    }
    return true;
}

bool irc_target_ok(const char *s) {
    size_t n = strlen(s);
    if (n == 0 || n >= IRC_NAME_MAX || s[0] == ':')
        return false;
    for (; *s; s++)
        if ((unsigned char)*s <= ' ' || *s == ',' || *s == 0x7f)
            return false;
    return true;
}

bool irc_is_channel(const char *s) {
    return (s[0] == '#' || s[0] == '&') && irc_target_ok(s);
}
