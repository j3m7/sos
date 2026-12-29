// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "settings.h"

#include <string.h>

#include "store.h"

bool settings_name_ok(const char *name) {
    size_t n = strspn(name, "abcdefghijklmnopqrstuvwxyz0123456789-");
    return n && n <= SETTINGS_NAME_MAX && !name[n];
}

static bool number(const char *s, unsigned most, unsigned *to) {
    unsigned v = 0;
    if (!*s)
        return false;
    for (; *s; s++) {
        if (*s < '0' || *s > '9' || (v = v * 10 + (unsigned)(*s - '0')) > most)
            return false;
    }
    *to = v;
    return v != 0;
}

static bool word(const char *s, char *to, size_t cap) {        // printable ASCII without spaces
    size_t n = strlen(s);
    if (!n || n >= cap)
        return false;
    for (size_t i = 0; i < n; i++)
        if (s[i] <= ' ' || s[i] > '~')
            return false;
    memcpy(to, s, n + 1);
    return true;
}

static bool server(char *s, char *host, size_t cap, uint16_t *port) {
    char *colon = strchr(s, ':');
    unsigned v = *port;
    if (colon) {
        *colon = '\0';
        if (!number(colon + 1, 65535, &v))
            return false;
    }
    for (char *p = s; *p; p++)
        if (*p >= 'A' && *p <= 'Z')
            *p = (char)(*p + ('a' - 'A'));
    size_t n = strspn(s, "abcdefghijklmnopqrstuvwxyz0123456789-.");       // core 0 looks closer
    if (!n || s[n] || n >= cap)
        return false;
    strcpy(host, s);
    *port = (uint16_t)v;
    return true;
}

static bool one_of(const char *s, const char *no, const char *yes, bool *to) {
    *to = !strcmp(s, yes);
    return *to || !strcmp(s, no);
}

static char *trim(char *s) {
    s += strspn(s, " \t");
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r'))
        s[--n] = '\0';
    return s;
}

const char *settings_parse(const char *account, const char *text, size_t n, settings_t *s, unsigned *line) {
    static const char *const keys[] = { "imap", "user", "secret", "cap", "smtp", "smtp-security", "from", "sent" };
    unsigned seen = 0;
    memset(s, 0, sizeof *s);
    s->imap_port = 993;
    s->cap = 500;
    *line = 0;
    if (n && memchr(text, '\0', n))
        return "it isn't a text";
    for (const char *at = text, *end = text + n; at < end;) {
        const char *nl = memchr(at, '\n', (size_t)(end - at)), *next = nl ? nl + 1 : end;
        char one[256];
        size_t len = (size_t)((nl ? nl : end) - at);
        ++*line;
        if (len >= sizeof one)
            return "the line is too long";
        memcpy(one, at, len);
        one[len] = '\0';
        at = next;
        char *key = trim(one);
        if (!*key || *key == '#')
            continue;
        char *is = strchr(key, '=');
        if (!is)
            return "it isn't \"key = value\"";
        *is = '\0';
        key = trim(key);
        char *value = trim(is + 1);
        unsigned k = 0;
        while (k < sizeof keys / sizeof *keys && strcmp(key, keys[k]))
            k++;
        if (k == sizeof keys / sizeof *keys)
            return "there is no such setting";
        if (seen & 1u << k)
            return "it is there twice";
        seen |= 1u << k;
        if (k == 0 && !server(value, s->imap, sizeof s->imap, &s->imap_port))
            return "that isn't a server: name:port";
        if (k == 1 && !word(value, s->user, sizeof s->user))
            return "that isn't a login name";
        if (k == 2 && !word(value, s->secret, sizeof s->secret))
            return "that isn't a secret's name";
        if (k == 3 && !number(value, STORE_MAX, &s->cap))
            return "that isn't a number from 1 to 2000";
        if (k == 4 && !server(value, s->smtp, sizeof s->smtp, &s->smtp_port))
            return "that isn't a server: name:port";
        if (k == 5 && !one_of(value, "tls", "starttls", &s->starttls))
            return "that isn't tls or starttls";
        if (k == 6 && (!draft_addr_ok(value, strlen(value)) || !word(value, s->from, sizeof s->from)))
            return "that isn't an address it can send from";
        if (k == 7 && !one_of(value, "server", "append", &s->append))
            return "that isn't server or append";
    }
    *line = 0;
    if (!(seen & 1))
        return "it has no line \"imap = \"";
    if (!(seen & 2))
        return "it has no line \"user = \"";
    if (!(seen & 4))
        strcpy(s->secret, account);
    if (!(seen & 1u << 5))
        s->starttls = s->smtp_port == 587;
    if (!s->smtp_port)
        s->smtp_port = s->starttls ? 587 : 465;
    if (!(seen & 1u << 7))
        s->append = strcmp(s->imap, "imap.gmail.com") != 0;
    if (!(seen & 1u << 6) && draft_addr_ok(s->user, strlen(s->user)))
        strcpy(s->from, s->user);
    if (s->smtp[0] && !s->from[0])
        return "it has no line \"from = \", and the login name isn't an address";
    return NULL;
}
