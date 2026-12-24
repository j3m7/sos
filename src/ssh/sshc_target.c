// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Parsing the target of an outgoing SSH connection (see sshc_target.h).

#include "ssh/sshc_target.h"

#include <string.h>

const char *sshc_user_check(const char *user, size_t n) {
    if (n == 0)
        return "no user name";
    if (n > SSHC_USER_MAX)
        return "user name too long";
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)user[i] <= 0x20 || (unsigned char)user[i] >= 0x7f)
            return "the user name has a character that can't be in one";
    return NULL;
}

const char *sshc_target_parse(const char *s, size_t n, sshc_target_t *t) {
    size_t at = n;
    for (size_t i = 0; i < n; i++)
        if (s[i] == '@')
            at = i;                         // the last one: a user name may hold an '@'
    t->user[0] = t->host[0] = '\0';
    if (at < n) {
        const char *bad = sshc_user_check(s, at);
        if (bad)
            return bad;
        memcpy(t->user, s, at);
        t->user[at] = '\0';
        s += at + 1;
        n -= at + 1;
    }
    if (n == 0)
        return "no host name";
    if (n > SSHC_HOST_MAX)
        return "host name too long";
    if (s[0] == '-' || s[0] == '.')
        return "not a host name";
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z')
            c = (char)(c + 'a' - 'A');
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' ||
              c == '_'))
            return c == ':' ? "not a host name (a port is given with an option, and IPv6 isn't "
                              "supported)" : "not a host name";
        t->host[i] = c;
    }
    t->host[n] = '\0';
    return NULL;
}

bool sshc_is_remote(const char *arg, size_t *n, const char **path) {
    size_t i = strcspn(arg, ":/");
    if (i == 0 || arg[i] != ':')
        return false;
    *n = i;
    *path = arg + i + 1;
    return true;
}

bool sshc_port_parse(const char *s, uint16_t *port) {
    unsigned v = 0;
    if (!*s)
        return false;
    for (; *s; s++) {
        if (*s < '0' || *s > '9')
            return false;
        v = v * 10 + (unsigned)(*s - '0');
        if (v > 65535)
            return false;
    }
    if (v == 0)
        return false;
    *port = (uint16_t)v;
    return true;
}
