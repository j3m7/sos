// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See setup.h. The questions are lines on the terminal, before any screen is open. Ctrl-C ends the program there as anywhere:
// nothing is written before the last answer.

#include "setup.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NAME "irc.conf"
#define PATH 300

static int failed(const char *what, const char *text) {
    fprintf(stderr, "irc: %s: %s\n", what, text);
    return 1;
}

static bool place(char *to) {
    const char *home = getenv("HOME");
    if (!home || !*home) {                      // root's programs run as "nobody"
        fprintf(stderr, "irc: settings are kept in your home directory, and you have none here (root's programs have none): "
                        "give the server and the nickname (man irc)\n");
        return false;
    }
    if (snprintf(to, PATH, "%s/" NAME, strcmp(home, "/") ? home : "") >= PATH - 8) {
        failed(home, "the name is too long");
        return false;
    }
    return true;
}

// 1: read; 0: there is no file; -1: it can't be used, and *why says so.
static int load(const char *path, irc_conf_t *c, bool *old, const char **why) {
    static char text[IRC_CONF_FILE_MAX + 1];
    memset(c, 0, sizeof *c);
    *old = false;
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        *why = strerror(errno);
        return errno == ENOENT ? 0 : -1;
    }
    size_t n = 0;
    ssize_t k = 0;
    while (n < sizeof text && (k = read(fd, text + n, sizeof text - n)) > 0)
        n += (size_t)k;
    int e = errno;
    close(fd);
    *why = k < 0 ? strerror(e) : n > IRC_CONF_FILE_MAX ? "it is too long" : irc_conf_parse(text, n, c, old);
    if (!*why && c->user[0] && !c->secret[0])
        strcpy(c->secret, IRC_SECRET);
    return *why ? -1 : 1;
}

// Beside the old one, then in its place. False: errno.
static bool save(const char *path, const irc_conf_t *c) {
    char text[IRC_CONF_FILE_MAX], part[PATH + 8];
    size_t n = irc_conf_write(c, text, sizeof text), at = 0;
    snprintf(part, sizeof part, "%s.part", path);
    int fd = open(part, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        return false;
    ssize_t k = 1;
    while (at < n && (k = write(fd, text + at, n - at)) > 0)
        at += (size_t)k;
    int e = k ? errno : ENOSPC;
    bool ok = n && at == n;
    if (ok && fsync(fd) < 0) {
        ok = false;
        e = errno;
    }
    if (close(fd) < 0 && ok) {
        ok = false;
        e = errno;
    }
    if (ok && rename(part, path) == 0)
        return true;
    if (ok)
        e = errno;
    unlink(part);
    errno = e;
    return false;
}

void setup_how_to_add(FILE *to, const irc_conf_t *c, bool other) {
    fprintf(to, "The password is kept by SOS, which asks for it:\n");
    if (other)
        fprintf(to, "    secret remove %s\n", c->secret);
    fprintf(to, "    secret add %s %s:%u\n", c->secret, c->host, (unsigned)c->port);
}

bool setup_load(irc_conf_t *c, bool *old) {
    char path[PATH];
    const char *why;
    if (!place(path))
        return false;
    int r = load(path, c, old, &why);
    if (r < 0)
        failed(path, why);
    if (r <= 0)
        fprintf(stderr, "irc: not set up: 'irc setup', or give a server (man irc)\n");
    return r > 0;
}

// --- the questions -----------------------------------------------------------------------------------

// "<what> [<now>]: " and what is typed, without the spaces around it. NULL: the input ended. A line that is too long is asked
// for again.
static char *ask(const char *what, const char *now) {
    static char line[200];
    for (;;) {
        printf(*now ? "%s [%s]: " : "%s: ", what, now);
        fflush(stdout);
        size_t n = 0;
        int c;
        bool bad = false;
        while ((c = getchar()) != EOF && c != '\n') {
            if (!c || n == sizeof line - 1)
                bad = true;
            else
                line[n++] = (char)c;
        }
        if (c == EOF)
            return NULL;
        if (bad) {
            printf("That is too long.\n");
            continue;
        }
        while (n && strchr(" \t\r", line[n - 1]))
            n--;
        line[n] = '\0';
        return line + strspn(line, " \t");
    }
}

typedef const char *put_fn(irc_conf_t *c, const char *text);

// One that `put` takes; Enter keeps what is there, and '-' or nothing leaves an `optional` one empty. False: the input ended.
static bool ask_for(irc_conf_t *c, const char *what, char *value, bool optional, put_fn *put) {
    for (;;) {
        const char *a = ask(what, value), *err = NULL;
        if (!a)
            return false;
        if (optional && (!strcmp(a, "-") || (!*a && !*value)))
            *value = '\0';
        else if (*a || !*value)
            err = put(c, a);
        if (!err)
            return true;
        printf("%s\n", err);
    }
}

static bool ask_server(irc_conf_t *c, char *server, size_t cap) {
    for (;;) {
        const char *a = ask("Server (name, or name:port)", server);
        if (!a)
            return false;
        irc_conf_t t = { 0 };
        const char *err = *a || !*server ? irc_conf_server(&t, a) : NULL;
        if (err) {
            printf("%s\n", err);
            continue;
        }
        if (*a && strchr(a, ':'))               // not as typed: the port may have any number of zeros in front
            snprintf(server, cap, "%s:%u", t.host, (unsigned)t.port);
        else if (*a)
            snprintf(server, cap, "%s", t.host);
        break;
    }
    for (;;) {
        const char *a = ask("Encrypt the connection with TLS (yes or no)", c->plain ? "no" : "yes");
        if (!a)
            return false;
        bool yes = !strcmp(a, "yes") || !strcmp(a, "y");
        if (*a && !yes && strcmp(a, "no") && strcmp(a, "n"))
            continue;
        if (*a)
            c->plain = !yes;
        break;
    }
    if (c->plain)
        printf("Without TLS everybody on the way can read along.\n");
    return !irc_conf_server(c, server);         // checked already; now with its usual port
}

static bool questions(irc_conf_t *c) {
    char server[IRC_HOST_MAX + 9] = "";
    if (c->port == (c->plain ? IRC_PORT_PLAIN : IRC_PORT_TLS))
        strcpy(server, c->host);                // the usual port goes with the answer about TLS
    else if (c->host[0])
        snprintf(server, sizeof server, "%s:%u", c->host, (unsigned)c->port);
    if (!ask_server(c, server, sizeof server) || !ask_for(c, "Nickname", c->nick, false, irc_conf_nick))
        return false;
    if (c->plain)                               // a password goes over TLS only
        c->user[0] = '\0';
    else if (!ask_for(c, c->user[0] ? "Account to log in to ('-': none)" : "Account to log in to (empty: none)", c->user, true,
                      irc_conf_user))
        return false;
    if (!c->user[0])
        c->secret[0] = '\0';
    else if (!c->secret[0])
        strcpy(c->secret, IRC_SECRET);
    return true;
}

int setup_ask(void) {
    char path[PATH];
    const char *why;
    irc_conf_t c;
    bool old;
    if (!place(path))
        return 1;
    if (load(path, &c, &old, &why) < 0)
        fprintf(stderr, "irc: the saved settings can't be read (%s): new ones\n", why);
    if (old)
        fprintf(stderr, SETUP_OLD_PASSWORD);
    irc_conf_t was = c;
    if (!questions(&c)) {
        fprintf(stderr, "\nirc setup: cancelled, nothing changed\n");
        return 1;
    }
    if (!save(path, &c))
        return failed("not saved", strerror(errno));
    printf("Saved. 'irc' connects to %s as %s.\n", c.host, c.nick);
    if (c.secret[0]) {                          // the one there was is for the server there was
        bool other = was.secret[0] && (strcmp(was.host, c.host) || was.port != c.port);
        if (was.secret[0] && !other)
            printf("If its password isn't stored yet: ");
        setup_how_to_add(stdout, &c, other);
        printf("Then: irc\n");
    }
    return 0;
}

int setup_show(void) {
    irc_conf_t c;
    bool old;
    if (!setup_load(&c, &old))
        return 1;
    printf("server:   %s:%u%s\nnickname: %s\n", c.host, (unsigned)c.port, c.plain ? " (no TLS)" : "", c.nick);
    if (!c.user[0])
        printf("account:  none\n");
    else
        printf("account:  %s  secret %s\n", c.user, c.secret);
    return 0;
}

int setup_forget(void) {
    char path[PATH];
    const char *why;
    irc_conf_t c;
    bool old;
    if (!place(path))
        return 1;
    load(path, &c, &old, &why);                 // for its secret's name; settings that can't be read go too
    if (unlink(path) == 0) {
        printf("Removed.");
        if (c.secret[0])
            printf(" Its secret stays until: secret remove %s", c.secret);
        printf("\n");
    }
    else if (errno == ENOENT)
        printf("irc: there were no settings\n");
    else
        return failed(path, strerror(errno));
    return 0;
}
