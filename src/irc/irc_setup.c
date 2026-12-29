// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The questions of `irc setup`, and what `irc show` and `irc forget` do (see irc_setup.h). The
// answers so far are a block of the session's own, passed from question to question. Each one's
// callback hears of its end, answered or not (Ctrl-C, the session gone), so the last one frees it.

#include "irc/irc_setup.h"

#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "core/keyprov.h"
#include "irc/irc_conf.h"
#include "irc/irc_store.h"

typedef struct {
    irc_conf_t conf;                            // no password in it until the last answer
    bool had_password;                          // one was saved before
    char server[IRC_HOST_MAX + 9];              // as typed: its usual port depends on TLS
    char prompt[IRC_USER_MAX + IRC_HOST_MAX + 64];
} form_t;

static void got_server(shell_t *sh, char *answer, void *arg);
static void got_tls(shell_t *sh, char *answer, void *arg);
static void got_nick(shell_t *sh, char *answer, void *arg);
static void got_user(shell_t *sh, char *answer, void *arg);
static void got_password(shell_t *sh, char *answer, void *arg);

static void form_free(form_t *f) {
    keyprov_wipe(f, sizeof(*f));
    heap_release(HEAP_IRC, f);
}

static char *trim(char *s) {
    s += strspn(s, " \t");
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = '\0';
    return s;
}

static bool cancelled(shell_t *sh, form_t *f, const char *answer) {
    if (answer)
        return false;
    form_free(f);
    shell_eprintf(sh, "irc setup: cancelled, nothing changed\n");
    return true;
}

static void failed(shell_t *sh, const char *why) {
    shell_eprintf(sh, "irc: %s\n", why);
    shell_job_failed(sh);
}

// "<what> [<now>]: ", Enter keeping what is there.
static void ask(shell_t *sh, form_t *f, const char *what, const char *now, shell_answer_fn fn) {
    snprintf(f->prompt, sizeof(f->prompt), *now ? "%s [%s]: " : "%s: ", what, now);
    shell_ask(sh, f->prompt, false, fn, f);
}

static void ask_server(shell_t *sh, form_t *f) {
    ask(sh, f, "Server (name, or name:port)", f->server, got_server);
}
static void ask_tls(shell_t *sh, form_t *f) {
    ask(sh, f, "Encrypt the connection with TLS (yes or no)", f->conf.plain ? "no" : "yes",
        got_tls);
}
static void ask_nick(shell_t *sh, form_t *f) {
    ask(sh, f, "Nickname", f->conf.nick, got_nick);
}
static void ask_user(shell_t *sh, form_t *f) {
    ask(sh, f, f->conf.user[0] ? "Account to log in to ('-': none)"
                               : "Account to log in to (empty: none)", f->conf.user, got_user);
}

// The end of the questions.
static void save(shell_t *sh, form_t *f) {
    const char *err = irc_store_save(sh, &f->conf);
    if (err) {
        shell_eprintf(sh, "irc setup: not saved: %s\n", err);
        shell_job_failed(sh);
    } else {
        shell_eprintf(sh, "Saved. 'irc' connects to %s as %s.\n", f->conf.host, f->conf.nick);
    }
    form_free(f);
}

static void got_server(shell_t *sh, char *answer, void *arg) {
    form_t *f = arg;
    if (cancelled(sh, f, answer))
        return;
    answer = trim(answer);
    if (*answer) {
        irc_conf_t c = {0};
        const char *err = irc_conf_server(&c, answer);
        if (err) {
            shell_eprintf(sh, "%s\n", err);
            ask_server(sh, f);
            return;
        }
        snprintf(f->server, sizeof(f->server), "%s", answer);
    } else if (!f->server[0]) {
        ask_server(sh, f);
        return;
    }
    ask_tls(sh, f);
}

static void got_tls(shell_t *sh, char *answer, void *arg) {
    form_t *f = arg;
    if (cancelled(sh, f, answer))
        return;
    answer = trim(answer);
    bool yes = !strcmp(answer, "yes") || !strcmp(answer, "y");
    if (*answer && !yes && strcmp(answer, "no") != 0 && strcmp(answer, "n") != 0) {
        ask_tls(sh, f);
        return;
    }
    if (*answer)
        f->conf.plain = !yes;
    irc_conf_server(&f->conf, f->server);      // checked already; now with its usual port
    if (f->conf.plain)
        shell_eprintf(sh, "Without TLS everybody on the way can read along.\n");
    ask_nick(sh, f);
}

static void got_nick(shell_t *sh, char *answer, void *arg) {
    form_t *f = arg;
    if (cancelled(sh, f, answer))
        return;
    answer = trim(answer);
    const char *err = *answer || !f->conf.nick[0] ? irc_conf_nick(&f->conf, answer) : NULL;
    if (err) {
        shell_eprintf(sh, "%s\n", err);
        ask_nick(sh, f);
        return;
    }
    if (f->conf.plain) {                        // a password goes over TLS only
        f->conf.user[0] = '\0';
        save(sh, f);
        return;
    }
    ask_user(sh, f);
}

static void got_user(shell_t *sh, char *answer, void *arg) {
    form_t *f = arg;
    if (cancelled(sh, f, answer))
        return;
    answer = trim(answer);
    const char *err = NULL;
    if (!strcmp(answer, "-"))
        f->conf.user[0] = '\0';
    else if (*answer)
        err = irc_conf_user(&f->conf, answer);
    if (err) {
        shell_eprintf(sh, "%s\n", err);
        ask_user(sh, f);
        return;
    }
    if (!f->conf.user[0]) {
        save(sh, f);
        return;
    }
    err = irc_store_no_secrets();
    if (err) {
        shell_eprintf(sh, "The password can't be kept, so 'irc' asks for it: %s.\n", err);
        save(sh, f);
        return;
    }
    snprintf(f->prompt, sizeof(f->prompt), "Password for %s on %s:%u (empty: %s): ", f->conf.user,
             f->conf.host, (unsigned)f->conf.port,
             f->had_password ? "drops the saved one" : "asked for each time");
    shell_ask(sh, f->prompt, true, got_password, f);
}

static void got_password(shell_t *sh, char *answer, void *arg) {
    form_t *f = arg;
    if (cancelled(sh, f, answer))
        return;
    size_t n = strlen(answer);
    bool ok = !n || (n <= IRC_PASS_MAX && irc_store_seal(&f->conf, answer, n));
    keyprov_wipe(answer, n);
    if (ok) {
        save(sh, f);
        return;
    }
    form_free(f);
    failed(sh, n > IRC_PASS_MAX ? "nothing saved: a password is 128 characters at most"
                                : "nothing saved: sealing the password failed");
}

void irc_setup(shell_t *sh) {
    form_t *f = heap_zalloc_in(HEAP_IRC, HEAP_INTERNAL, sizeof(*f));
    if (!f) {
        failed(sh, "out of memory");
        return;
    }
    bool found;
    irc_conf_t *c = &f->conf;
    const char *err = irc_store_load(sh, c, &found);
    if (err)
        shell_eprintf(sh, "irc: the saved settings can't be read (%s): new ones\n", err);
    c->owner = shell_uid(sh);
    f->had_password = c->sealed_len != 0;
    c->sealed_len = 0;                          // sealed for the old settings: typed again
    if (c->port == (c->plain ? IRC_PORT_PLAIN : IRC_PORT_TLS))
        strcpy(f->server, c->host);             // the usual port goes with the answer about TLS
    else if (c->host[0])
        snprintf(f->server, sizeof(f->server), "%s:%u", c->host, (unsigned)c->port);
    ask_server(sh, f);
}

void irc_show(shell_t *sh) {
    irc_conf_t c;
    bool found;
    const char *err = irc_store_load(sh, &c, &found);
    if (err || !found) {
        failed(sh, err ? err : "not set up ('irc setup')");
        return;
    }
    shell_printf(sh, "server:   %s:%u%s\n", c.host, (unsigned)c.port, c.plain ? " (no TLS)" : "");
    shell_printf(sh, "nickname: %s\n", c.nick);
    if (!c.user[0])
        shell_printf(sh, "account:  none\n");
    else
        shell_printf(sh, "account:  %s, password %s\n", c.user,
                     c.sealed_len ? "saved" : "asked for each time");
}

void irc_forget(shell_t *sh) {
    bool found;
    const char *err = irc_store_forget(sh, &found);
    if (err)
        failed(sh, err);
    else
        shell_eprintf(sh, found ? "irc: settings removed\n" : "irc: there were no settings\n");
}
