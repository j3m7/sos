// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `irc`: the client's connection and its view of the full-screen host (edit/fshost.h). The
// connection lives as long as the view: leaving, a dropped SSH session or the end of the command
// closes it, and nothing of a conversation is kept.
//
// The view's step drives the connection. The host steps only the view on top, so the list of
// conversations, shown over it, steps it too (#1364).
//
// One at a time on the board: a connection is about 40 KB of its memory.

#include "irc/irc_cmd.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "core/heaptag.h"
#include "core/keyprov.h"
#include "edit/fshost.h"
#include "edit/fslist.h"
#include "irc/irc_client.h"
#include "irc/irc_conf.h"
#include "irc/irc_view.h"
#if SOS_HAVE_FILES
#include "irc/irc_setup.h"
#include "irc/irc_store.h"
#endif
#include "time/timesync.h"
#include "time/tzshow.h"
#include "tls/tls.h"

#define CONNECT_MS 30000
#define LOG_BYTES  (8 * 1024)
#define POLL_US    50000u               // how often the connection is looked at while it is quiet
#define FRAME_US   100000u              // new lines are drawn this often at most

typedef struct {
    irc_conf_t conf;
    char pass[IRC_PASS_MAX + 1];        // until the session has it
    size_t pass_len;
    tls_conn_t *tls;
    bool tls_failed;                    // the connection failed before a session started
    bool started;                       // the session has
    bool ready;                         // it was logged in
    bool over;                          // the view is to close
    irc_client_t client;
    char *log;
    irc_view_t view;
    fslist_t *list;                     // the conversations, while shown
    uint64_t frame_at;                  // the next frame for new lines
    uint32_t stamp_s;
} run_t;

static run_t *run;                      // the one there is, or NULL

// What is asked for, from the typed line until the connection starts: a block of its own, so that
// the stack under the connection's first steps doesn't hold it.
typedef struct {
    irc_conf_t conf;
    char text[IRC_USER_MAX + IRC_HOST_MAX + 40];    // the password's question, or the saved one
} req_t;

static uint32_t now_ms(void) {
    return (uint32_t)(shell_now_us() / 1000);
}

static void failed(shell_t *sh, const char *why) {
    shell_eprintf(sh, "irc: %s\n", why);
    shell_job_failed(sh);
}

static void req_free(req_t *q) {
    keyprov_wipe(q, sizeof(*q));
    heap_release(HEAP_IRC, q);
}

static void run_free(run_t *r) {
    tls_close(r->tls);
    if (r->log)
        keyprov_wipe(r->log, LOG_BYTES);
    heap_release(HEAP_IRC, r->log);
    if (run == r)
        run = NULL;
    keyprov_wipe(r, sizeof(*r));
    heap_release(HEAP_IRC, r);
}

// Why it never got to a login, after the screen is the shell's again.
static void say_failed(shell_t *sh, run_t *r) {
    shell_eprintf(sh, "irc: %s:%u: ", r->conf.host, r->conf.port);
    char text[IRC_ERROR_MAX];
    irc_plain(text, sizeof(text), r->tls_failed ? tls_error(r->tls)
                                                : irc_session_error(&r->client.s));
    shell_eprintf(sh, "%s\n", text[0] ? text : "the connection was closed");
    const tls_stats_t *ts = r->tls_failed && !r->conf.plain ? tls_stats(r->tls) : NULL;
    if (ts && ts->untrusted) {
        irc_plain(text, sizeof(text), ts->untrusted_issuer);
        if (text[0])
            shell_eprintf(sh, "irc: no trusted root for %s\n", text);
        shell_eprintf(sh, "irc: to trust its root, run 'tls roots add %s:%u' as root (man tls)\n",
                      r->conf.host, r->conf.port);
    }
    shell_job_failed(sh);
}

// --- the connection ----------------------------------------------------------------------------------

static int io_read(void *ctx, uint8_t *buf, size_t cap) {
    return tls_read(ctx, buf, cap);
}

static int io_write(void *ctx, const uint8_t *buf, size_t n) {
    return tls_write(ctx, buf, n);
}

static void stamp(run_t *r, uint32_t ms) {
    if (r->stamp_s == ms / 1000 && r->client.stamp[0])
        return;
    r->stamp_s = ms / 1000;
    if (!timesync_clock_set())
        return;
    char now[TZSHOW_LEN];                       // "17:42 CET"
    tzshow((int64_t)time(NULL), TZSHOW_TIME, now, sizeof(now));
    snprintf(r->client.stamp, sizeof(r->client.stamp), "%.5s", now);
}

// The connection is open: the login. False if it can't start.
static bool login(run_t *r, uint32_t ms) {
    irc_io_t io = {io_read, io_write, r->tls, NULL};
    bool auth = r->conf.user[0] != '\0';
    bool ok = irc_client_start(&r->client, &io, r->conf.nick, auth ? r->conf.user : NULL,
                               auth ? r->pass : NULL, r->pass_len, ms);
    keyprov_wipe(r->pass, sizeof(r->pass));
    r->started = true;
    irc_view_state(&r->view, "logging in");
    return ok;
}

// One pass of the connection. When there is something to do next, as a view's step says it.
static uint64_t pump(run_t *r, const shell_t *sh) {
    // Nobody sees a detached shell: the connection ends with the SSH session (#949).
    if (sh->io && sh->io->detached)
        r->over = true;
    if (r->over)
        return FSHOST_NOW;
    if (!r->tls)
        return FSHOST_NONE;                     // it ended, and the user reads on
    uint32_t ms = now_ms();
    stamp(r, ms);
    r->client.typing = r->view.edit.len != 0;
    tls_state_t st = tls_poll(r->tls);
    if (!r->started) {
        if (st == TLS_FAILED || st == TLS_CLOSED)
            r->tls_failed = r->over = true;
        else if (st == TLS_READY)
            r->over = !login(r, ms);
        return FSHOST_NOW;
    }
    size_t end = irc_log_end(&r->client.log);
    irc_state_t s = irc_session_step(&r->client.s, ms);
    if (s == IRC_S_READY && !r->ready) {
        r->ready = true;
        irc_view_state(&r->view, "");
        irc_client_say(&r->client, "logged in: /join #channel, /help");
    } else if (s == IRC_S_FAILED && r->ready) {
        irc_client_say(&r->client, irc_session_error(&r->client.s));
        irc_client_say(&r->client, "disconnected: Ctrl-Q leaves");
        irc_view_state(&r->view, "disconnected");
        tls_close(r->tls);
        r->tls = NULL;
        return FSHOST_NOW;
    } else if (s == IRC_S_FAILED || s == IRC_S_DONE) {
        r->over = true;
        return FSHOST_NOW;
    }
    if (irc_log_end(&r->client.log) != end) {
        irc_view_log_changed(&r->view);
        return FSHOST_NOW;                      // where a line came from, there may be more
    }
    return irc_session_busy(&r->client.s, ms) ? FSHOST_NOW : shell_now_us() + POLL_US;
}

// --- the conversations: a list on top ---------------------------------------------------------------

static size_t row_count(void *ctx) {
    return ((run_t *)ctx)->client.targets;
}

static void row_text(void *ctx, size_t i, char *out, size_t cap, size_t cols) {
    const irc_target_t *t = &((run_t *)ctx)->client.target[i];
    char name[IRC_NAME_MAX], news[24] = "";
    irc_plain_name(name, sizeof(name), t->name);
    if (t->unread)
        snprintf(news, sizeof(news), "%u new", t->unread);
    size_t n = list_cell(out, cap, 0, name, cols > 60 ? 32 : cols / 2);
    snprintf(out + n, cap - n, " %s%s", news, t->in ? "" : "(not in it)");
}

static unsigned row_attr(void *ctx, size_t i) {
    return ((run_t *)ctx)->client.target[i].unread ? LIST_BOLD : 0;
}

static void list_open(fshost_t *h, fslist_t *v, void *arg, size_t i) {
    (void)v;
    irc_client_go(&((run_t *)arg)->client, (int)i);
    fshost_close(h, 0);
}

static uint64_t list_view_step(fshost_t *h, fslist_t *v, void *arg) {
    run_t *r = arg;
    uint64_t due = pump(r, fshost_shell(h));
    if (r->over) {
        fshost_close(h, 0);
        return FSHOST_NOW;
    }
    if (r->view.behind) {
        r->view.behind = false;                 // all of it is drawn when the list closes
        list_changed(fslist_list(v), LIST_KEEP);
    }
    return due;
}

static void list_closed(void *arg, bool cancelled) {
    (void)cancelled;
    ((run_t *)arg)->list = NULL;
}

static const fslist_client_t list_client = {
    .open = list_open,
    .step = list_view_step,
    .closed = list_closed,
};

static void show_channels(fshost_t *h, run_t *r) {
    list_source_t src = {.count = row_count, .row = row_text, .attr = row_attr, .ctx = r};
    r->list = fslist_new(&list_client, r, "conversations", src, "");
    if (!r->list) {
        fshost_message(h, "out of memory");
        return;
    }
    fslist_list(r->list)->empty = "none yet: /join #channel";
    if (!fslist_show(r->list, h)) {
        fslist_discard(r->list);
        r->list = NULL;
        return;
    }
    if (r->client.current > 0)
        list_goto(fslist_list(r->list), (size_t)r->client.current);
}

// --- the view ----------------------------------------------------------------------------------------

static void leave(fshost_t *h, run_t *r) {
    if (r->tls && r->started && r->client.s.st == IRC_S_READY) {
        irc_session_quit(&r->client.s, NULL, now_ms());
        irc_view_state(&r->view, "leaving");
    } else {                                    // nothing to say goodbye to, or asked twice
        fshost_close(h, 0);
    }
}

static void typed(fshost_t *h, run_t *r) {
    char line[LINEEDIT_MAX + 1];
    if (!irc_view_line(&r->view, line)) {
        fshost_message(h, "the line is too long: not sent (Ctrl-C clears it)");
        return;
    }
    irc_did_t did = irc_client_input(&r->client, line, now_ms());
    irc_view_log_changed(&r->view);
    if (did == IRC_LEAVE) {
        if (r->tls && r->started && r->client.s.st == IRC_S_QUIT)
            irc_view_state(&r->view, "leaving");
        else                                    // still connecting, or disconnected
            fshost_close(h, 0);
    }
    if (did != IRC_KEEP) {
        irc_view_clear_line(&r->view);
        r->view.follow = true;
    }
    if (did == IRC_SHOW_CHANNELS)
        show_channels(h, r);
}

static void view_key(fshost_t *h, void *self, int key) {
    run_t *r = self;
    switch (irc_view_key(&r->view, key)) {
    case IRC_VIEW_ENTER:
        typed(h, r);
        break;
    case IRC_VIEW_NEXT:
        irc_client_turn(&r->client, 1);
        break;
    case IRC_VIEW_PREV:
        irc_client_turn(&r->client, -1);
        break;
    case IRC_VIEW_CHANNELS:
        show_channels(h, r);
        break;
    case IRC_VIEW_LEAVE:
        leave(h, r);
        break;
    case IRC_VIEW_RESIZE:
        fshost_ask_size(h);
        break;
    case IRC_VIEW_NONE:
        break;
    }
}

static uint64_t view_step(fshost_t *h, void *self) {
    run_t *r = self;
    uint64_t due = pump(r, fshost_shell(h));
    if (r->over) {
        fshost_close(h, 0);
        return FSHOST_NOW;
    }
    // New lines wait for the frame under way: one can't be started over for ever.
    if (r->view.behind) {
        uint64_t now = shell_now_us();
        if (screen_drawn(&r->view.scr) && now >= r->frame_at) {
            r->view.behind = false;
            r->frame_at = now + FRAME_US;
            screen_changed(&r->view.scr);
        } else if (r->frame_at < due) {
            due = r->frame_at;
        }
    }
    return due;
}

static void view_resize(void *self, int rows, int cols) {
    irc_view_resize(&((run_t *)self)->view, rows, cols);
}

static void view_log_waiting(void *self, int n) {
    run_t *r = self;
    if (n != r->view.log_waiting)
        irc_view_log_waiting(&r->view, n);
}

// The run outlives the view: after() says how it ended, and frees it.
static void view_free(void *self) {
    (void)self;
}

static const fsview_ops_t view_ops = {
    .key = view_key,
    .step = view_step,
    .resize = view_resize,
    .log_waiting = view_log_waiting,
    .free = view_free,
};

static bool after(shell_t *sh, void *arg, bool cancel) {
    run_t *r = arg;
    bool detached = sh->io && sh->io->detached;
    if (!cancel && !detached && !r->ready &&
        (r->tls_failed || (r->started && r->client.s.st == IRC_S_FAILED)))
        say_failed(sh, r);
    run_free(r);
    return false;
}

// --- the command --------------------------------------------------------------------------------------

// Connect and show the view. `pass`: NULL for no account. Done with q.
static void start(shell_t *sh, req_t *q, const char *pass, size_t n) {
    if (run) {                                  // (another session was faster, at a question)
        req_free(q);
        failed(sh, "it already runs in another session");
        return;
    }
    // The view and the password's room in internal RAM; the lines wherever there is room.
    run_t *r = heap_zalloc_in(HEAP_IRC, HEAP_INTERNAL, sizeof(*r));
    char *log = r ? heap_zalloc_in(HEAP_IRC, HEAP_BULK, LOG_BYTES) : NULL;
    fshost_t *h = log ? fshost_new() : NULL;
    if (!h) {
        req_free(q);
        heap_release(HEAP_IRC, log);
        heap_release(HEAP_IRC, r);
        failed(sh, "out of memory");
        return;
    }
    run = r;
    r->conf = q->conf;
    r->log = log;
    if (pass) {
        memcpy(r->pass, pass, n);
        r->pass_len = n;
    }
    req_free(q);
    irc_client_init(&r->client, log, LOG_BYTES);
    irc_view_init(&r->view, &r->client, r->conf.host);
    strcpy(r->client.s.nick, r->conf.nick);      // shown until the login starts
    irc_view_state(&r->view, "connecting");
    r->tls = r->conf.plain
                 ? tls_open_plain(r->conf.host, r->conf.port, NULL, CONNECT_MS, TLS_USER)
                 : tls_open(r->conf.host, r->conf.port, NULL, CONNECT_MS, TLS_USER);
    if (!r->tls || tls_poll(r->tls) == TLS_FAILED) {    // refused at once: no screen for it
        r->tls_failed = r->tls != NULL;
        if (r->tls)
            say_failed(sh, r);
        else
            failed(sh, "out of memory");
        fshost_discard(h);
        run_free(r);
        return;
    }
    fshost_then(h, after, r);
    fshost_run(h, sh, &view_ops, r, &r->view.scr, &r->view.prompt);
}

static void got_password(shell_t *sh, char *answer, void *arg) {
    req_t *q = arg;
    size_t n = answer ? strlen(answer) : 0;
    if (n && n <= IRC_PASS_MAX) {
        start(sh, q, answer, n);
    } else {
        req_free(q);
        if (!answer)
            shell_eprintf(sh, "irc: cancelled\n");
        else
            failed(sh, n ? "the password is too long (128 characters at most)"
                         : "no password given");
    }
    if (answer)
        keyprov_wipe(answer, n);
}

// Ask for the account's password, saying where it goes, then start. The question is the shell's
// until it is answered, or dropped with the session: got_password() hears of both.
static void ask_password(shell_t *sh, req_t *q) {
    snprintf(q->text, sizeof(q->text), "IRC password for %s on %s:%u: ", q->conf.user, q->conf.host,
             (unsigned)q->conf.port);
    shell_ask(sh, q->text, true, got_password, q);
}

#if SOS_HAVE_FILES
// `irc` alone: as set up.
static void start_saved(shell_t *sh, req_t *q) {
    bool found;
    const char *err = irc_store_load(sh, &q->conf, &found);
    if (err || !found) {
        shell_eprintf(sh, "irc: %s ('irc setup', or give a server: man irc)\n",
                      err ? err : "not set up");
        shell_job_failed(sh);
        req_free(q);
    } else if (!q->conf.user[0]) {
        start(sh, q, NULL, 0);
    } else if (irc_store_open(&q->conf, q->text)) {
        start(sh, q, q->text, strlen(q->text));
    } else {
        if (q->conf.sealed_len)
            shell_eprintf(sh, "irc: the saved password doesn't open any more: 'irc setup' saves it "
                              "again\n");
        ask_password(sh, q);
    }
}
_Static_assert(sizeof(((req_t *)0)->text) > IRC_PASS_MAX, "a saved password fits");

static bool subcommand(shell_t *sh, const char *word) {
    if (!strcmp(word, "setup"))
        irc_setup(sh);
    else if (!strcmp(word, "show"))
        irc_show(sh);
    else if (!strcmp(word, "forget"))
        irc_forget(sh);
    else
        return false;
    return true;
}
static const shell_word_t irc_words[] = {
    {"setup", NULL, 0}, {"show", NULL, 0}, {"forget", NULL, 0}, {NULL, NULL, 0},
};
#define SAVED_USAGE "irc [setup | show | forget]\n       "
#else
#define irc_words NULL
#define SAVED_USAGE ""
#endif

static void usage(shell_t *sh) {
    shell_eprintf(sh, "usage: " SAVED_USAGE
                      "irc [-p] [-u <account>] -n <nickname> <server>[:<port>]  (man irc)\n");
    shell_job_failed(sh);
}

// The typed line into *c; false if it won't do, with the reason said.
static bool arguments(shell_t *sh, int argc, char **argv, irc_conf_t *c) {
    const char *err = NULL;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && !err; i++) {
        if (!strcmp(argv[i], "-p")) {
            c->plain = true;
        } else if (!strcmp(argv[i], "-n") && i + 1 < argc) {
            err = irc_conf_nick(c, argv[++i]);
        } else if (!strcmp(argv[i], "-u") && i + 1 < argc) {
            err = irc_conf_user(c, argv[++i]);
        } else {
            usage(sh);
            return false;
        }
    }
    if (!err && (i + 1 != argc || !c->nick[0])) {
        usage(sh);
        return false;
    }
    if (!err)
        err = irc_conf_server(c, argv[i]);
    if (!err && c->plain && c->user[0])
        err = "a password is sent over TLS only: leave out -p or -u";
    if (err)
        failed(sh, err);
    return !err;
}

static void irc_command(shell_t *sh, int argc, char **argv) {
    bool saved = SOS_HAVE_FILES && argc == 1;
#if SOS_HAVE_FILES
    if (argc == 2 && subcommand(sh, argv[1]))
        return;
#endif
    req_t *q = heap_zalloc_in(HEAP_IRC, HEAP_INTERNAL, sizeof(*q));
    if (!q) {
        failed(sh, "out of memory");
        return;
    }
    if (!saved && !arguments(sh, argc, argv, &q->conf)) {
        req_free(q);
        return;
    }
    const char *err = run ? "it already runs in another session: one at a time on this board"
                      : shell_output_piped(sh)
                          ? "it draws the whole screen: its output can't be piped" : NULL;
    if (err) {
        req_free(q);
        failed(sh, err);
#if SOS_HAVE_FILES
    } else if (saved) {
        start_saved(sh, q);
#endif
    } else if (q->conf.user[0]) {
        ask_password(sh, q);
    } else {
        start(sh, q, NULL, 0);
    }
}

void irc_help(shell_t *sh) {
    shell_printf(sh, "irc [-n <nick> <server>]  chat on an IRC server, full screen "
                     "(/quit leaves)\n");
}

const shell_cmd_t irc_commands[] = {
    {"irc", NULL, irc_command, irc_words, SHELL_SCREEN},
    {0},
};
