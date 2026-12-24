// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "httpd/httpd_cmd.h"

#include <string.h>

#include "core/heaptag.h"
#include "httpd/httpd.h"
#include "httpd/httpd_file.h"
#include "httpd/httpd_path.h"

void httpd_help(shell_t *sh) {
    shell_printf(sh, "httpd             the web server: is it running, and what it has served\n");
    shell_printf(sh, "httpd check <url path>  why a page is or isn't served (/~you/plot.html)\n");
    if (shell_is_root(sh)) {
        shell_printf(sh, "httpd start|stop  serve ~/public_html and /var/www, until the next boot\n");
        shell_printf(sh, "httpd on|off      the same, and at every boot from now on\n");
    }
}

static void status(shell_t *sh) {
    static const char *const says[] = {
        [HTTPD_BOOT_OFF] = "doesn't start at boot",
        [HTTPD_BOOT_ON] = "starts at boot",
        [HTTPD_BOOT_UNKNOWN] = "start at boot unknown (dmesg says why)",
    };
    const char *boot = says[httpd_at_boot()];
    if (!httpd_running()) {
        shell_printf(sh, "not running, %s\n", boot);
        return;
    }
    httpd_status_t s;
    httpd_status(&s);
    shell_printf(sh, "running on port 80, %u connection%s open, %u waiting; %s\n", s.open,
                 s.open == 1 ? "" : "s", s.waiting, boot);
    shell_printf(sh, "requests: %lu (%lu sent, %lu redirected, %lu refused, %lu unavailable)\n",
                 (unsigned long)s.since.requests, (unsigned long)s.since.ok,
                 (unsigned long)s.since.redirected, (unsigned long)s.since.refused,
                 (unsigned long)s.since.unavailable);
    shell_printf(sh, "sent: %llu bytes of files\n", (unsigned long long)s.since.bytes);
    shell_printf(sh, "connections cut short: %lu, turned away: %lu\n",
                 (unsigned long)s.since.cut, (unsigned long)s.turned_away);
}

typedef struct {
    httpd_path_t p;
    httpd_file_t f;
} check_t;

// One name of the path a step (httpd_file_find()).
static bool check_step(shell_t *sh, void *arg, bool cancel) {
    check_t *c = arg;
    const httpd_file_t *f = &c->f;
    httpd_file_result_t r = cancel ? HTTPD_FILE_OK : httpd_file_find(&c->p, &c->f);
    if (r == HTTPD_FILE_MORE) {
        shell_job_ready(sh);
        return true;
    }
    if (cancel) {
        heap_release(HEAP_HTTP, c);
        return false;
    }
    switch (r) {
    case HTTPD_FILE_OK:
        shell_printf(sh, "served: %s (%llu bytes, %s)\n", f->path, (unsigned long long)f->size,
                     httpd_file_type(f->path));
        break;
    case HTTPD_FILE_DIR:
        shell_printf(sh, "redirected: %s is a directory, the browser asks again with a '/'\n",
                     f->path);
        break;
    case HTTPD_FILE_BUSY:
        shell_printf(sh, "not now: %s: %s\n", f->path, f->why);
        shell_job_failed(sh);
        break;
    default:
        shell_printf(sh, "not served: %s%s%s\n", f->path, f->path[0] ? ": " : "",
                     f->why ? f->why : "no");
        shell_job_failed(sh);
        break;
    }
    heap_release(HEAP_HTTP, c);
    return false;
}

static void check(shell_t *sh, const char *target) {
    check_t *c = heap_alloc_reserved(HEAP_HTTP, sizeof(*c));
    if (!c) {
        shell_eprintf(sh, "httpd: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    c->f.step = 0;
    int st = httpd_path_parse(target, &c->p);
    // Why something isn't served tells what is there, so a user asks about their own only.
    const char *user = sh->user;
    bool own = shell_is_root(sh) || (c->p.user[0] && !strcmp(c->p.user, user));
    if (!st && own) {
        shell_run_job(sh, check_step, c);
        return;
    }
    heap_release(HEAP_HTTP, c);
    if (st)
        shell_eprintf(sh, "httpd: %s\n",
                      target[0] != '/' ? "give the path as in the URL, from its first '/'"
                      : st == 414      ? "the path is too long: 414"
                      : st == 404      ? "names with a leading '.' are never served: 404"
                                       : "not a path a browser can ask for: 400");
    else
        shell_eprintf(sh, "httpd: you can check your own pages: /~%s/...\n", user);
    shell_job_failed(sh);
}

// `on` and `off`: the setting, and the server now. If it can't be saved, `on` changes nothing and
// `off` still stops the server.
static void at_boot(shell_t *sh, bool on) {
    const char *why = httpd_set_at_boot(on);
    if (why) {
        shell_eprintf(sh, "httpd: not saved: %s\n", why);
        shell_job_failed(sh);
        if (on)
            return;
        if (httpd_running())
            shell_log_change(sh, "httpd: stopped");
        httpd_stop();
        shell_eprintf(sh, "httpd: stopped until the next boot\n");
        return;
    }
    shell_log_change(sh, "httpd: %s", on ? "on" : "off");
    if (on)
        why = httpd_start();            // NULL too if it runs already
    else
        httpd_stop();
    if (why) {
        shell_eprintf(sh, "httpd: on, but not started now: %s\n", why);
        shell_job_failed(sh);
        return;
    }
    shell_eprintf(sh, "httpd: %s\n", on ? "on, on port 80" : "off");
}

static void httpd_command(shell_t *sh, int argc, char **argv) {
    const char *sub = argc > 1 ? argv[1] : NULL;
    if (!sub) {
        status(sh);
        return;
    }
    if (!strcmp(sub, "check") && argc == 3) {
        check(sh, argv[2]);
        return;
    }
    bool start = !strcmp(sub, "start"), on = !strcmp(sub, "on");
    bool boot = on || !strcmp(sub, "off");
    if (argc != 2 || (!start && !boot && strcmp(sub, "stop"))) {
        shell_eprintf(sh, "usage: httpd [start | stop | on | off | check <url path>]  (man httpd)\n");
        shell_job_failed(sh);
        return;
    }
    if (!shell_require_root(sh))
        return;
    if (boot) {
        at_boot(sh, on);
        return;
    }
    if (start == httpd_running()) {
        shell_eprintf(sh, "httpd: %s\n", start ? "already running" : "not running");
        return;
    }
    if (start) {
        const char *why = httpd_start();
        if (why) {
            shell_eprintf(sh, "httpd: not started: %s\n", why);
            shell_job_failed(sh);
            return;
        }
    } else {
        httpd_stop();
    }
    shell_log_change(sh, "httpd: %s", start ? "started" : "stopped");
    shell_eprintf(sh, "httpd: %s\n", start ? "started, on port 80" : "stopped");
}

static const shell_word_t httpd_words[] = {
    {"start", NULL, SHELL_ROOT}, {"stop", NULL, SHELL_ROOT}, {"on", NULL, SHELL_ROOT},
    {"off", NULL, SHELL_ROOT},   {"check", NULL, 0},         {NULL, NULL, 0},
};
const shell_cmd_t httpd_commands[] = {
    {"httpd", NULL, httpd_command, httpd_words, 0},
    {0},
};
