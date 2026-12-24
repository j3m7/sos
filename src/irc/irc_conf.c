// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The IRC client's settings (see irc_conf.h).

#include "irc/irc_conf.h"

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
        if ((unsigned char)*p <= ' ' || *p == 0x7f)
            return "the account's name has no spaces or control characters";
    strcpy(c->user, text);
    return NULL;
}
