// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The IRC client's settings (see irc_conf.h).

#include "irc/irc_conf.h"

#include <stdio.h>
#include <string.h>

const char *irc_conf_server(irc_conf_t *c, const char *text) {
    size_t n = strcspn(text, ":");
    uint32_t port = c->plain ? IRC_PORT_PLAIN : IRC_PORT_TLS;
    if (n == 0 || n > IRC_HOST_MAX)
        return "the server is a name, like irc.example.org";
    for (size_t i = 0; i < n; i++) {
        char ch = text[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
              ((ch == '-' || ch == '.') && i)))
            return "the server's name has letters, digits, '-' and '.' only";
    }
    if (text[n]) {
        const char *p = text + n + 1;
        port = 0;
        for (; *p >= '0' && *p <= '9' && port <= 65535; p++)
            port = port * 10 + (uint32_t)(*p - '0');
        if (*p || !port || port > 65535)
            return "the port is a number from 1 to 65535";
    }
    memcpy(c->host, text, n);
    c->host[n] = '\0';
    c->port = (uint16_t)port;
    return NULL;
}

const char *irc_conf_nick(irc_conf_t *c, const char *text) {
    if (!irc_nick_ok(text))
        return "a nickname is up to 30 letters, digits and -[]\\`_^{|}, and starts with a letter "
               "or one of []\\`_^{|}";
    strcpy(c->nick, text);
    return NULL;
}

const char *irc_conf_user(irc_conf_t *c, const char *text) {
    size_t n = strlen(text);
    if (!n || n > IRC_USER_MAX)
        return "the account's name is 1 to 64 characters";
    for (const char *p = text; *p; p++)
        if (*p <= ' ' || *p > '~')
            return "the account's name is plain ASCII without spaces";
    strcpy(c->user, text);
    return NULL;
}

// --- the file ----------------------------------------------------------------------------------------

size_t irc_conf_write(const irc_conf_t *c, char *out, size_t cap) {
    int n = snprintf(out, cap, "v=1\nhost=%s\nport=%u\ntls=%s\nnick=%s\nuser=%s\nsecret=", c->host,
                     (unsigned)c->port, c->plain ? "no" : "yes", c->nick, c->user);
    if (n < 0 || (size_t)n + 2 * c->sealed_len + 2 > cap)
        return 0;
    char *p = out + n;
    for (size_t i = 0; i < c->sealed_len; i++) {
        *p++ = "0123456789abcdef"[c->sealed[i] >> 4];
        *p++ = "0123456789abcdef"[c->sealed[i] & 15];
    }
    *p++ = '\n';
    *p = '\0';
    return (size_t)(p - out);
}

// The value of the next line, "<key>=<value>\n", as a C string into out. False if it isn't that
// line or doesn't fit.
static bool take(const char **p, const char *end, const char *key, char *out, size_t cap) {
    size_t k = strlen(key), left = (size_t)(end - *p);
    const char *nl = left ? memchr(*p, '\n', left) : NULL;
    if (!nl || (size_t)(nl - *p) <= k || memcmp(*p, key, k) != 0 || (*p)[k] != '=')
        return false;
    const char *v = *p + k + 1;
    size_t n = (size_t)(nl - v);
    if (n >= cap || memchr(v, '\0', n))
        return false;
    memcpy(out, v, n);
    out[n] = '\0';
    *p = nl + 1;
    return true;
}

static int hex(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

static const char *read_lines(const char *text, size_t n, irc_conf_t *c) {
    static const char bad[] = "a line is missing, out of order or not in its one spelling";
    const char *p = text, *end = text + n;
    char v[IRC_HOST_MAX + 1], server[IRC_HOST_MAX + 9], port[8], again[8];
    if (!take(&p, end, "v", v, sizeof(v)) || strcmp(v, "1") != 0)
        return "not a version 1 settings file";
    if (!take(&p, end, "host", v, sizeof(v)) || strchr(v, ':') ||
        !take(&p, end, "port", port, sizeof(port)))
        return bad;
    snprintf(server, sizeof(server), "%s:%s", v, port);
    const char *err = irc_conf_server(c, server);
    if (err)
        return err;
    snprintf(again, sizeof(again), "%u", (unsigned)c->port);
    if (strcmp(port, again) != 0 || !take(&p, end, "tls", v, sizeof(v)) ||
        (strcmp(v, "yes") != 0 && strcmp(v, "no") != 0))
        return bad;
    c->plain = v[0] == 'n';
    if (!take(&p, end, "nick", v, sizeof(v)))
        return bad;
    err = irc_conf_nick(c, v);
    if (err)
        return err;
    if (!take(&p, end, "user", v, sizeof(v)))
        return bad;
    err = v[0] ? irc_conf_user(c, v) : NULL;
    if (err)
        return err;
    char secret[2 * IRC_SEALED_MAX + 1];
    if (!take(&p, end, "secret", secret, sizeof(secret)) || p != end)
        return bad;
    size_t h = strlen(secret);
    if (h && (h % 2 || h / 2 <= SEALER_OVERHEAD || !c->user[0]))
        return "the secret isn't a sealed password";
    for (size_t i = 0; i < h / 2; i++) {
        int hi = hex(secret[2 * i]), lo = hex(secret[2 * i + 1]);
        if (hi < 0 || lo < 0)
            return "the secret isn't lower-case hex";
        c->sealed[i] = (uint8_t)(hi << 4 | lo);
    }
    c->sealed_len = h / 2;
    return c->plain && c->user[0] ? "an account without TLS" : NULL;
}

const char *irc_conf_parse(uint16_t owner, const char *text, size_t n, irc_conf_t *c) {
    memset(c, 0, sizeof(*c));
    const char *err = read_lines(text, n, c);
    if (err)
        memset(c, 0, sizeof(*c));
    c->owner = owner;
    return err;
}
