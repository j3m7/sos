// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Mail account files (see account.h).

#include "mail/account.h"

#include "mail/draft.h"

#include <stdio.h>
#include <string.h>

bool mail_name_ok(const char *name) {
    size_t n = strlen(name);
    if (n == 0 || n > MAIL_NAME_MAX)
        return false;
    for (size_t i = 0; i < n; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
            return false;
    }
    return true;
}

bool mail_host_ok(const char *host) {
    size_t n = strlen(host);
    if (n == 0 || n > MAIL_HOST_MAX)
        return false;
    char prev = '.';                            // as if after a dot: no leading '.' or '-'
    for (size_t i = 0; i < n; i++) {
        char c = host[i];
        bool alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (c == '.') {
            if (prev == '.' || prev == '-')
                return false;                   // an empty label, or one ending in '-'
        } else if (c == '-') {
            if (prev == '.')
                return false;                   // a label starting with '-'
        } else if (!alnum) {
            return false;
        }
        prev = c;
    }
    return prev != '.' && prev != '-';
}

// Printable ASCII without spaces, 1..max.
static bool word_ok(const char *s, size_t max) {
    size_t n = strlen(s);
    if (n == 0 || n > max)
        return false;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)s[i] < 0x21 || (unsigned char)s[i] > 0x7e)
            return false;
    return true;
}

bool mail_account_from_ok(const char *from) {
    return draft_addr_ok(from, strlen(from));
}

const char *mail_account_check(const mail_account_t *a) {
    if (!mail_name_ok(a->name))
        return "the account name isn't 1-16 of a-z, 0-9 and '-'";
    if (!mail_host_ok(a->host))
        return "the host isn't a host name";
    if (a->port == 0)
        return "the port isn't 1-65535";
    if (!mail_host_ok(a->smtp))
        return "the SMTP server isn't a host name";
    if (a->smtp_port == 0)
        return "the SMTP port isn't 1-65535";
    if (!word_ok(a->user, MAIL_USER_MAX))
        return "the user name isn't 1-128 printable characters without spaces";
    if (!word_ok(a->from, MAIL_FROM_MAX))
        return "the From address isn't 1-200 printable characters without spaces";
    if (a->cap == 0 || a->cap > MAIL_CAP_MAX)
        return "the cap isn't 1-2000";
    if (a->sealed_len && (a->sealed_len <= SEALER_OVERHEAD || a->sealed_len > MAIL_SEALED_MAX))
        return "the secret isn't a sealed password";
    return NULL;
}

// --- parsing -------------------------------------------------------------------------------------

typedef struct {
    const char *p, *end;
} cursor_t;

// The next line "key=..." with this key: where its value is (up to the '\n') and its length,
// below cap. False if the line isn't there, the value has a NUL, or it is cap bytes or more.
static bool line_at(cursor_t *c, const char *key, size_t cap, const char **value, size_t *len) {
    size_t k = strlen(key);
    if ((size_t)(c->end - c->p) < k + 1 || memcmp(c->p, key, k) != 0 || c->p[k] != '=')
        return false;
    const char *v = c->p + k + 1;
    const char *nl = memchr(v, '\n', (size_t)(c->end - v));
    if (!nl || (size_t)(nl - v) >= cap || memchr(v, '\0', (size_t)(nl - v)))
        return false;
    *value = v;
    *len = (size_t)(nl - v);
    c->p = nl + 1;
    return true;
}

// The same, the value copied into out (cap bytes, NUL-terminated).
static bool line(cursor_t *c, const char *key, char *out, size_t cap) {
    const char *v;
    size_t n;
    if (!line_at(c, key, cap, &v, &n))
        return false;
    memcpy(out, v, n);
    out[n] = '\0';
    return true;
}

// A decimal number 1..max without leading zeros.
static bool number(const char *s, unsigned max, unsigned *out) {
    size_t n = strlen(s);
    if (n == 0 || n > 5 || s[0] == '0')
        return false;
    unsigned v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9')
            return false;
        v = v * 10 + (unsigned)(s[i] - '0');
    }
    if (v > max)
        return false;
    *out = v;
    return true;
}

static int hex_value(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;                                  // upper case isn't the file's spelling
}

const char *mail_account_parse(uint16_t owner, const char *name, const char *text, size_t n,
                               mail_account_t *a) {
    memset(a, 0, sizeof(*a));
    a->owner = owner;
    if (!mail_name_ok(name))
        return "the account name isn't 1-16 of a-z, 0-9 and '-'";
    memcpy(a->name, name, strlen(name) + 1);
    if (n > MAIL_ACCOUNT_FILE_MAX)
        return "larger than an account file";
    cursor_t c = {text, text + n};
    char v[8] = "", num[8], sent[8], tls[12];
    unsigned port, smtp_port, cap;
    if (!line(&c, "v", v, sizeof(v)) || (strcmp(v, "3") != 0 && strcmp(v, "4") != 0))
        return strcmp(v, "1") == 0 || strcmp(v, "2") == 0
                   ? "made before accounts were per user: remove the account and add it again"
                   : "not a version 3 or 4 account file";
    if (!line(&c, "host", a->host, sizeof(a->host)) ||
        !line(&c, "port", num, sizeof(num)) || !number(num, 65535, &port) ||
        !line(&c, "smtp", a->smtp, sizeof(a->smtp)) ||
        !line(&c, "smtp_port", num, sizeof(num)) || !number(num, 65535, &smtp_port) ||
        (v[0] == '4' && (!line(&c, "smtp_tls", tls, sizeof(tls)) || strcmp(tls, "starttls") != 0)) ||
        !line(&c, "user", a->user, sizeof(a->user)) ||
        !line(&c, "from", a->from, sizeof(a->from)) ||
        !line(&c, "sent", sent, sizeof(sent)) ||
        (strcmp(sent, "server") != 0 && strcmp(sent, "append") != 0))
        return "a line is missing, out of order or not in its one spelling";
    a->port = (uint16_t)port;
    a->smtp_port = (uint16_t)smtp_port;
    a->smtp_starttls = v[0] == '4';
    a->sent_append = sent[0] == 'a';
    if (!line(&c, "cap", num, sizeof(num)) || !number(num, MAIL_CAP_MAX, &cap))
        return "a line is missing, out of order or not in its one spelling";
    a->cap = cap;
    const char *hex;                            // read where it is: no copy of the secret
    size_t h;
    if (!line_at(&c, "secret", 2 * MAIL_SEALED_MAX + 2, &hex, &h))
        return "the secret line is missing or too long";
    if (h % 2 || h / 2 <= SEALER_OVERHEAD || h / 2 > MAIL_SEALED_MAX)
        return "the secret isn't a sealed password";
    for (size_t i = 0; i < h / 2; i++) {
        int hi = hex_value(hex[2 * i]), lo = hex_value(hex[2 * i + 1]);
        if (hi < 0 || lo < 0)
            return "the secret isn't lower-case hex";
        a->sealed[i] = (uint8_t)(hi << 4 | lo);
    }
    a->sealed_len = h / 2;
    if (c.p != c.end)
        return "more after the secret line";
    return mail_account_check(a);
}

// --- writing -------------------------------------------------------------------------------------

typedef struct {
    char *out;
    size_t cap, len;
    bool full;
} out_t;

static void put(out_t *o, const char *s) {
    size_t n = strlen(s);
    if (o->full || n > o->cap - o->len) {
        o->full = true;
        return;
    }
    memcpy(o->out + o->len, s, n);
    o->len += n;
}

static void put_line(out_t *o, const char *key, const char *value) {
    put(o, key);
    put(o, "=");
    put(o, value);
    put(o, "\n");
}

// The bound lines: v, owner and name (only in the associated data), host, port, smtp, smtp_port,
// smtp_tls (only with STARTTLS), user, from.
static void bound(out_t *o, const mail_account_t *a, bool with_name) {
    char port[8], smtp_port[8];
    snprintf(port, sizeof(port), "%u", (unsigned)a->port);
    snprintf(smtp_port, sizeof(smtp_port), "%u", (unsigned)a->smtp_port);
    put_line(o, "v", a->smtp_starttls ? "4" : "3");
    if (with_name) {
        char owner[8];
        snprintf(owner, sizeof(owner), "%u", (unsigned)a->owner);
        put_line(o, "owner", owner);
        put_line(o, "name", a->name);
    }
    put_line(o, "host", a->host);
    put_line(o, "port", port);
    put_line(o, "smtp", a->smtp);
    put_line(o, "smtp_port", smtp_port);
    if (a->smtp_starttls)
        put_line(o, "smtp_tls", "starttls");
    put_line(o, "user", a->user);
    put_line(o, "from", a->from);
}

size_t mail_account_format(const mail_account_t *a, char *out, size_t cap) {
    if (mail_account_check(a) || a->sealed_len == 0)
        return 0;
    out_t o = {out, cap, 0, false};
    char num[8];
    bound(&o, a, false);
    put_line(&o, "sent", a->sent_append ? "append" : "server");
    snprintf(num, sizeof(num), "%u", a->cap);
    put_line(&o, "cap", num);
    put(&o, "secret=");
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < a->sealed_len; i++) {
        char two[3] = {digits[a->sealed[i] >> 4], digits[a->sealed[i] & 15], '\0'};
        put(&o, two);
    }
    put(&o, "\n");
    return o.full ? 0 : o.len;
}

size_t mail_account_aad(const mail_account_t *a, char *out, size_t cap) {
    if (mail_account_check(a))
        return 0;
    out_t o = {out, cap, 0, false};
    bound(&o, a, true);
    return o.full ? 0 : o.len;
}
