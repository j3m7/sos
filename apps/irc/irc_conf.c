// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The irc program's settings (see irc_conf.h).

#include "irc_conf.h"

#include <stdio.h>
#include <string.h>

const char *irc_conf_server(irc_conf_t *c, const char *text) {
    size_t n = strcspn(text, ":");
    uint32_t port = c->plain ? IRC_PORT_PLAIN : IRC_PORT_TLS;
    if (n == 0 || n > IRC_HOST_MAX)
        return "the server is a name of up to 63 characters, like irc.example.org";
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
        return "a nickname is up to 30 letters, digits and -[]\\`_^{|}, and starts with a letter or one of []\\`_^{|}";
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

const char *irc_conf_secret(irc_conf_t *c, const char *text) {
    size_t n = strspn(text, "abcdefghijklmnopqrstuvwxyz0123456789-");
    if (!n || n > IRC_SECRET_MAX || text[n])
        return "a secret's name is 1 to 31 of a-z, 0-9 and '-'";
    strcpy(c->secret, text);
    return NULL;
}

// --- the file ----------------------------------------------------------------------------------------

size_t irc_conf_write(const irc_conf_t *c, char *out, size_t cap) {
    int n = snprintf(out, cap, "v=1\nhost=%s\nport=%u\ntls=%s\nnick=%s\nuser=%s\nsecret=%s\n", c->host, (unsigned)c->port,
                     c->plain ? "no" : "yes", c->nick, c->user, c->secret);
    return n < 0 || (size_t)n >= cap ? 0 : (size_t)n;
}

// The value of the next line, "<key>=<value>\n", as a C string into out. False if it isn't that line or doesn't fit.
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

static const char *read_lines(const char *text, size_t n, irc_conf_t *c, bool *old) {
    static const char bad[] = "a line is missing, out of order or not in its one spelling";
    const char *p = text, *end = text + n;
    char v[IRC_CONF_FILE_MAX], host[IRC_HOST_MAX + 1], server[IRC_HOST_MAX + 9], port[8], again[8];
    if (!take(&p, end, "v", v, sizeof v) || strcmp(v, "1") != 0)
        return "not a version 1 settings file";
    if (!take(&p, end, "host", host, sizeof host) || strchr(host, ':') || !take(&p, end, "port", port, sizeof port))
        return bad;
    snprintf(server, sizeof server, "%s:%s", host, port);
    const char *err = irc_conf_server(c, server);
    if (err)
        return err;
    snprintf(again, sizeof again, "%u", (unsigned)c->port);
    if (strcmp(port, again) != 0 || !take(&p, end, "tls", v, sizeof v) || (strcmp(v, "yes") != 0 && strcmp(v, "no") != 0))
        return bad;
    c->plain = v[0] == 'n';
    if (!take(&p, end, "nick", v, sizeof v))
        return bad;
    err = irc_conf_nick(c, v);
    if (err)
        return err;
    if (!take(&p, end, "user", v, sizeof v))
        return bad;
    err = v[0] ? irc_conf_user(c, v) : NULL;
    if (err)
        return err;
    if (!take(&p, end, "secret", v, sizeof v) || p != end)
        return bad;
    if (v[0] && !c->user[0])
        return "a secret without an account";
    if (c->plain && c->user[0])
        return "an account without TLS";
    size_t k = strlen(v);
    if (k > IRC_SECRET_MAX && k % 2 == 0 && strspn(v, "0123456789abcdef") == k)
        *old = true;
    else if (k)
        err = irc_conf_secret(c, v);
    return err;
}

const char *irc_conf_parse(const char *text, size_t n, irc_conf_t *c, bool *old) {
    bool sealed = false;
    memset(c, 0, sizeof *c);
    const char *err = read_lines(text, n, c, &sealed);
    if (err)
        memset(c, 0, sizeof *c);
    if (old)
        *old = sealed;
    return err;
}
