// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Known hosts (see sshc_known.h).

#include "ssh/sshc_known.h"

#include <stdio.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/hmac.h>

static const struct {
    const char *name;
    unsigned type;
    size_t len;                         // of its key, as sent
} types[] = {
    {"ssh-ed25519", KNOWN_ED25519, 51},
    {"ecdsa-sha2-nistp256", KNOWN_P256, 104},
    {"ecdsa-sha2-nistp384", KNOWN_P384, 136},
    {"ecdsa-sha2-nistp521", KNOWN_P521, 172},
};
#define TYPES (sizeof(types) / sizeof(types[0]))

static char lower(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c + 'a' - 'A') : c;
}

void known_name(const char *host, uint16_t port, char out[KNOWN_NAME_MAX + 1]) {
    size_t n = strnlen(host, SSHC_HOST_MAX);
    if (n > 1 && host[n - 1] == '.')            // "nas.example.org." is the same host
        n--;
    if (port == SSHC_PORT)
        snprintf(out, KNOWN_NAME_MAX + 1, "%.*s", (int)n, host);
    else
        snprintf(out, KNOWN_NAME_MAX + 1, "[%.*s]:%u", (int)n, host, (unsigned)port);
    for (char *p = out; *p; p++)
        *p = lower(*p);
}

size_t known_b64(const uint8_t *in, size_t len, char *out) {
    static const char set[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t n = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < len ? (uint32_t)in[i + 1] << 8 : 0) |
                     (i + 2 < len ? in[i + 2] : 0);
        out[n++] = set[v >> 18];
        out[n++] = set[v >> 12 & 63];
        out[n++] = i + 1 < len ? set[v >> 6 & 63] : '=';
        out[n++] = i + 2 < len ? set[v & 63] : '=';
    }
    out[n] = '\0';
    return n;
}

// The bytes of `n` characters of base64, *len of them, of which the first `cap` go to `out`. False
// if it isn't base64, with its padding.
static bool unb64(const char *s, size_t n, uint8_t *out, size_t cap, size_t *len) {
    *len = 0;
    if (!n || n % 4)
        return false;
    size_t pads = s[n - 1] != '=' ? 0 : s[n - 2] != '=' ? 1 : 2;
    uint32_t v = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        unsigned d = c >= 'A' && c <= 'Z' ? (unsigned)(c - 'A')
                     : c >= 'a' && c <= 'z' ? (unsigned)(c - 'a' + 26)
                     : c >= '0' && c <= '9' ? (unsigned)(c - '0' + 52)
                     : c == '+' ? 62 : c == '/' ? 63 : 64;
        if (d == 64) {
            if (c != '=' || i < n - pads)
                return false;
            d = 0;
        }
        v = v << 6 | d;
        if (i % 4 == 3)
            for (int k = 16; k >= 0; k -= 8, ++*len)
                if (*len < cap)
                    out[*len] = (uint8_t)(v >> k);
    }
    *len -= pads;
    return true;
}

const char *known_blob_type(const uint8_t *blob, size_t len) {
    if (len < 4 || blob[0] || blob[1] || blob[2] || blob[3] > len - 4)
        return NULL;
    for (size_t i = 0; i < TYPES; i++)
        if (strlen(types[i].name) == blob[3] && !memcmp(blob + 4, types[i].name, blob[3]))
            return types[i].name;
    return NULL;
}

void known_algos(unsigned have, char out[KNOWN_ALGOS_MAX]) {
    size_t n = 0;
    bool all = !(have & (KNOWN_ED25519 | KNOWN_P256 | KNOWN_P384 | KNOWN_P521));
    out[0] = '\0';
    for (size_t i = 0; i < TYPES; i++)
        if (all || (have & types[i].type))
            n += (size_t)snprintf(out + n, KNOWN_ALGOS_MAX - n, "%s%s", n ? "," : "",
                                  types[i].name);
}

size_t known_new_line(const char *host, uint16_t port, const uint8_t *blob, size_t len,
                      char out[KNOWN_NEW_MAX]) {
    const char *type = known_blob_type(blob, len);
    if (!type || len > KNOWN_BLOB_MAX)
        return 0;
    char name[KNOWN_NAME_MAX + 1];
    known_name(host, port, name);
    size_t n = (size_t)snprintf(out, KNOWN_NEW_MAX, "%s %s ", name, type);
    n += known_b64(blob, len, out + n);
    out[n++] = '\n';
    out[n] = '\0';
    return n;
}

bool known_start(known_t *k, const char *host, uint16_t port, const uint8_t *blob, size_t len) {
    memset(k, 0, sizeof(*k));
    k->line = 1;
    known_name(host, port, k->name);
    if (!blob)
        return true;
    if (!len || len > KNOWN_BLOB_MAX)
        return false;
    known_b64(blob, len, k->b64);
    return true;
}

static bool blank(char c) {
    return c == ' ' || c == '\t' || c == '\r';
}

typedef struct {
    const char *s;
    size_t n;
} word_t;

// The next word of what is left of a line. An empty one at its end.
static word_t word(const char **p, const char *end) {
    while (*p < end && blank(**p))
        (*p)++;
    word_t w = {*p, 0};
    while (*p < end && !blank(**p))
        (*p)++;
    w.n = (size_t)(*p - w.s);
    return w;
}

static bool is(word_t w, const char *s) {
    return w.n == strlen(s) && !memcmp(w.s, s, w.n);
}

// Does `name` fit the pattern, where '*' is any characters and '?' is one? The host's last dot
// makes no difference.
static bool fits(const char *p, size_t n, const char *name) {
    size_t i = 0, star = 0;
    const char *from = NULL;                    // where what follows the last '*' was tried
    for (;;) {
        if (i < n && p[i] == '*') {
            star = ++i;
            from = name;
        } else if (i == n && !*name)
            return true;
        else if (i < n && p[i] == '.' && *name != '.' && (i + 1 == n || p[i + 1] == ']'))
            i++;
        else if (i < n && *name && (p[i] == '?' || lower(p[i]) == *name)) {
            i++;
            name++;
        } else if (from && *from) {
            i = star;
            name = ++from;
        } else
            return false;
    }
}

// "|1|<salt>|<HMAC-SHA1 of the name>", OpenSSH's hashed name. -1: not one that can be read.
static int hashed(word_t w, const char *name) {
    uint8_t salt[WC_SHA_DIGEST_SIZE], want[WC_SHA_DIGEST_SIZE], got[WC_SHA_DIGEST_SIZE];
    size_t n;
    const char *bar = w.n > 3 && !memcmp(w.s, "|1|", 3) ? memchr(w.s + 3, '|', w.n - 3) : NULL;
    if (!bar || !unb64(w.s + 3, (size_t)(bar - w.s) - 3, salt, sizeof(salt), &n) ||
        n != sizeof(salt) || !unb64(bar + 1, (size_t)(w.s + w.n - bar) - 1, want, sizeof(want), &n) ||
        n != sizeof(want))
        return -1;
    Hmac h;
    bool ok = !wc_HmacInit(&h, NULL, INVALID_DEVID);
    if (ok) {
        ok = !wc_HmacSetKey(&h, WC_SHA, salt, sizeof(salt)) &&
             !wc_HmacUpdate(&h, (const byte *)name, (word32)strlen(name)) &&
             !wc_HmacFinal(&h, got);
        wc_HmacFree(&h);
    }
    return !ok ? -1 : !memcmp(got, want, sizeof(got));
}

// Does the first word of a line name the host? 1: yes, 0: no, -1: it can't be told. One pattern of
// the list must fit, and none after a '!'.
static int lists(word_t names, const char *name) {
    if (names.n && names.s[0] == '|')
        return hashed(names, name);
    bool found = false;
    for (size_t i = 0; i < names.n;) {
        size_t e = i;
        while (e < names.n && names.s[e] != ',')
            e++;
        bool not = names.s[i] == '!';
        if (e > i + not && fits(names.s + i + not, e - i - not, name)) {
            if (not)
                return 0;
            found = true;
        }
        i = e + 1;
    }
    return found;
}

bool known_line_names(const char *line, size_t len, const char *name, bool *marked) {
    const char *p = line, *end = line + len;
    word_t w = word(&p, end);
    *marked = w.n && w.s[0] == '@';
    if (w.n && w.s[0] == '#')
        return false;
    if (*marked)
        w = word(&p, end);
    return lists(w, name) > 0;
}

// Is `key` a key of the type the line gives?
static bool whole(word_t type, word_t key) {
    uint8_t head[4 + 64];
    size_t len;
    if (!type.n || type.n > sizeof(head) - 4 || !unb64(key.s, key.n, head, sizeof(head), &len) ||
        len <= 4 + type.n || head[0] || head[1] || head[2] || head[3] != type.n ||
        memcmp(head + 4, type.s, type.n))
        return false;
    for (size_t i = 0; i < TYPES; i++)
        if (is(type, types[i].name))
            return len == types[i].len;
    return true;
}

static void line_done(known_t *k) {
    const char *p = k->buf, *end = k->buf + k->len;
    word_t w = word(&p, end);
    if (!w.n || w.s[0] == '#')
        return;
    bool revoked = false, marked = w.s[0] == '@';
    if (marked) {
        revoked = is(w, "@revoked");
        if (!revoked && !is(w, "@cert-authority")) {
            w = word(&p, end);
            if (lists(w, k->name) && !k->broken_line)   // a marker nobody knows: not to be ignored
                k->broken_line = k->line;
            return;
        }
        w = word(&p, end);
        if (!revoked) {                                 // certificates aren't taken
            k->unread += lists(w, k->name) > 0;
            return;
        }
    }
    int named = lists(w, k->name);
    bool ours = named > 0;
    bool names_cut = k->cut && p == end;                // the names themselves run past the buffer
    word_t type = word(&p, end), key = word(&p, end);
    if (k->cut && (ours || names_cut || revoked)) {
        if (!k->broken_line)
            k->broken_line = k->line;
        return;
    }
    // A key matches as a whole: its type is in the base64 too.
    bool same = k->b64[0] && is(key, k->b64);
    if (revoked && same) {
        if (!k->revoked_line)
            k->revoked_line = k->line;
        return;
    }
    if (named < 0 && !revoked)
        k->unread++;
    if ((ours || revoked) && !whole(type, key)) {       // the key it is about isn't known
        if (!k->broken_line)
            k->broken_line = k->line;
        return;
    }
    if (!ours || revoked)
        return;
    unsigned t = KNOWN_OTHER;
    for (size_t i = 0; i < TYPES; i++)
        if (is(type, types[i].name))
            t = types[i].type;
    k->types |= t;
    if (same) {
        if (!k->match_line)
            k->match_line = k->line;
    } else if (!k->other_line)
        k->other_line = k->line;
}

void known_feed(known_t *k, const char *data, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (data[i] == '\n') {
            line_done(k);
            k->line++;
            k->len = 0;
            k->cut = false;
        } else if (k->len < KNOWN_LINE_MAX)
            k->buf[k->len++] = data[i];
        else
            k->cut = true;
    }
}

known_verdict_t known_end(known_t *k) {
    if (k->len || k->cut) {
        line_done(k);
        k->len = 0;
        k->cut = false;
    }
    if (k->revoked_line)
        return KNOWN_REVOKED;
    if (k->broken_line)
        return KNOWN_BROKEN;
    if (k->match_line)
        return KNOWN_MATCH;
    return k->other_line ? KNOWN_CHANGED : KNOWN_NONE;
}

unsigned known_line(const known_t *k, known_verdict_t v) {
    switch (v) {
    case KNOWN_MATCH:   return k->match_line;
    case KNOWN_CHANGED: return k->other_line;
    case KNOWN_REVOKED: return k->revoked_line;
    case KNOWN_BROKEN:  return k->broken_line;
    case KNOWN_NONE:    break;
    }
    return 0;
}
