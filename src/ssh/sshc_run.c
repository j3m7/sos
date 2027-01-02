// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// An outgoing SSH connection for a command (see sshc_run.h).
//
// The job ends while a question is open, as every question's does, and the answer starts it again:
// the connection waits in `run` meanwhile, with nothing taken from it.

#include "ssh/sshc_run.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/heaptag.h"
#include "core/keyprov.h"
#include "core/loopwake.h"
#include "ssh/sshc_known.h"
#include "ssh/sshd.h"
#if SOS_HAVE_FILES
#include "ssh/sshc_files.h"
#include "ssh/sshc_keybase.h"
#endif

#define NET_WAIT_US 500000              // a missed wake costs this much at most

typedef struct {
    sshc_start_t s;
    char user[SSHC_USER_MAX + 1];
    char name[KNOWN_NAME_MAX + 1];      // the host as the known hosts file names it
    sshc_t *c;
    bool can_ask, working;
    bool aside;                         // its question waits in a stopped job, not in the foreground: the
                                        // shell's own job isn't the one that fails (cancel_question())
    sshc_line_fn line;                  // the prompt that is open is the command's own
    bool no_file;                       // root on the console, without a card: nothing to check against
    bool logged;
    unsigned unread;                    // lines of the known hosts that couldn't be compared
    shell_t *sh;                        // the shell it runs in
    uint16_t uid;                       // whose it is: as its line acted when it started
    char starter[SHELL_USER_MAX + 1];   // their name; "": a script
    bool detached;                      // it was, at the last sshc_run_poll()
    uint64_t back_us;                   // when it was attached again
    uint64_t start_us;
    char by[SHELL_USER_MAX + 20];       // who has ended it (sshc_run_end()), for the log; "": nobody
    char ended[SHELL_USER_MAX + 48];    // and for its user
#if SOS_HAVE_FILES
    sshc_place_t place;
    sshc_key_t key;
#endif
    char prompt[SSHC_USER_MAX + SSHC_HOST_MAX + 24];
} run_t;

static run_t *run;                      // the board's one connection

static void on_answer(shell_t *sh, char *answer, void *arg);
static const shell_answer_fn asking[] = {on_answer};

static bool finish(run_t *r) {
    sshc_close(r->c);
    if (r->s.done)
        r->s.done(r->s.arg);
    if (run == r)
        run = NULL;
    heap_release(HEAP_NET, r);
    return false;
}

static bool refuse(shell_t *sh, run_t *r, const char *why) {
    shell_eprintf(sh, "%s: %s: %s\n", r->s.cmd, r->name, why);
    if (!r->logged)
        shell_log_change(sh, "ssh: to %s@%s: %s", r->user, r->name, why);
    shell_job_failed(sh);
    return finish(r);
}

void sshc_run_wait(shell_t *sh, const sshc_t *c) {
    if (sshc_more(c)) {
        shell_job_ready(sh);
        return;
    }
    uint64_t until = time_us_64() + NET_WAIT_US, end = sshc_deadline_us(c);
    shell_job_wait_event(sh, WAKE_NET, end && end < until ? end : until);
}

size_t sshc_run_room(shell_t *sh, bool err) {
    int n;
    bool piped = shell_output_piped(sh);
    if (err && piped && !shell_in_background(sh) && !sh->job.route)
        n = sh->io->write_space ? sh->io->write_space(sh->ctx) : SHELL_ROOM_MAX;
    else
        n = shell_write_space(sh);
    if (err || !piped)
        n /= 2;                         // the terminal: room for "\n" -> "\r\n"
    return n > 0 ? (size_t)n : 0;
}

bool sshc_run_can_ask(shell_t *sh) {
    return !sh->io->unattended && shell_has_terminal(sh) && !sh->job.chain && !sh->job.route &&
           !shell_output_piped(sh);
}

bool sshc_run_size(shell_t *sh, unsigned *cols, unsigned *rows) {
    int w = sh->io->columns ? sh->io->columns(sh->ctx) : 0;
    int h = sh->io->rows ? sh->io->rows(sh->ctx) : 0;
    *cols = w > 0 ? (unsigned)w : 80;
    *rows = h > 0 ? (unsigned)h : 24;
    return w > 0 && h > 0;
}

// What was typed while the job ran must not answer: the question hasn't been read yet.
static void ask(shell_t *sh, run_t *r, bool secret) {
    if (!shell_in_background(sh))       // a background job's input is the foreground's
        shell_ahead_drop(sh);
    shell_ask(sh, r->prompt, secret, on_answer, r);
}

void sshc_run_ask(shell_t *sh, const char *prompt, sshc_line_fn line) {
    run->line = line;
    shell_ask_eof(sh, prompt, on_answer, run);
}

void sshc_run_idle(shell_t *sh) {
    shell_eprintf(sh, "%s: closed: this shell was detached, and nothing came or went for %u minutes\n",
                  run->s.cmd, SSHC_IDLE_MIN);
    shell_log_change(sh, "ssh: to %s@%s: closed: detached, and idle for %u minutes", run->user,
                     run->name, SSHC_IDLE_MIN);
    shell_job_failed(sh);
}

// --- ended by its user or root --------------------------------------------------------------------

static bool may_end(const shell_t *sh) {
    return shell_is_root(sh) || (shell_uid(sh) != SHELL_UID_NOBODY && shell_uid(sh) == run->uid);
}

// "console", "session 2", "detached", or "" (a script).
static void where(const shell_t *sh, char *out, size_t len) {
    if (sh->io->console)
        snprintf(out, len, "console");
    else if (sh->io->detached)
        snprintf(out, len, "detached");
    else if (sh->slot)
        snprintf(out, len, "session %u", (unsigned)sh->slot);
    else
        out[0] = '\0';
}

void sshc_run_show(shell_t *sh) {
    if (!run)
        return;
    char at[16], to[sizeof(run->user) + sizeof(run->name) + 8] = "";
    where(run->sh, at, sizeof(at));
    bool may = may_end(sh);
    if (may)
        snprintf(to, sizeof(to), ", to %s@%s", run->user, run->name);
    uint64_t secs = (time_us_64() - run->start_us) / 1000000;
    shell_printf(sh, "outgoing:  %s by %s%s%s, for %llum%02llus%s\n", run->s.cmd,
                 run->starter[0] ? run->starter : "a script",
                 !at[0] ? "" : run->sh->io->console ? ", on the " : run->sh->io->detached ? ", " : ", on ",
                 at, (unsigned long long)(secs / 60), (unsigned long long)(secs % 60), to);
    if (may)
        shell_printf(sh, "           ('ssh -O exit' ends it)\n");
}

void sshc_run_end(shell_t *sh) {
    if (!run) {
        shell_eprintf(sh, "ssh: no outgoing connection\n");
        shell_job_failed(sh);
        return;
    }
    const shell_t *own = run->sh;
    if (!may_end(sh)) {
        bool named = run->starter[0] && !shell_user_is_root(run->uid);
        shell_eprintf(sh, "ssh: only %s%sroot can end this connection\n", named ? run->starter : "",
                      named ? " or " : "");
        shell_job_failed(sh);
        return;
    }
    char at[16];
    bool same = shell_login_uid(sh) == shell_login_uid(own);     // the same person
    if (!run->by[0]) {                  // else it is on its way already: the first one ended it
        where(sh, at, sizeof(at));
        snprintf(run->by, sizeof(run->by), "%s%s%s%s", shell_login_user(sh), at[0] ? " (" : "", at,
                 at[0] ? ")" : "");
        snprintf(run->ended, sizeof(run->ended), "%s ended this connection%s", same ? "you" : shell_login_user(sh),
                 same && sh != own ? " from another shell" : "");
    }
    where(own, at, sizeof(at));
    shell_printf(sh, "ssh: ended %s%s %s%s%s%s\n", same ? "your"
                 : run->starter[0] ? run->starter : "a script",
                 same ? "" : "'s", run->s.cmd, at[0] ? " (" : "", at, at[0] ? ")" : "");
    loop_wake(WAKE_NET);                // its job may be waiting for the network
}

// Cancels the question that waits for on_answer(), which ends the connection; false: none is open.
static bool cancel_question(shell_t *sh, const char *note) {
    run->aside = sh->ask.fn != on_answer;
    return shell_question_cancel(sh, on_answer, note);
}

// It has been ended: the connection goes now, whatever its job waits for (a pager's key, a client that
// doesn't read, `fg` after Ctrl-Z), so that the board's one is free. The job says so to its user, and
// frees the rest, at its next step or when it is cancelled.
static void end_now(shell_t *sh) {
    char note[sizeof(run->ended) + 24],
        log[SSHC_USER_MAX + KNOWN_NAME_MAX + sizeof(run->by) + 32];
    snprintf(note, sizeof(note), "%s: closed: %s", run->s.cmd, run->ended);
    snprintf(log, sizeof(log), "ssh: to %s@%s: closed: ended by %s", run->user, run->name, run->by);
    shell_log_change_as(sh, run->uid, "%s", log);
    if (cancel_question(sh, note))
        return;
    sshc_close(run->c);
    run->c = NULL;
    run = NULL;
}

void sshc_run_poll(void) {
    if (!run)
        return;
    shell_t *sh = run->sh;
    if (run->by[0]) {
        end_now(sh);
        return;
    }
    uint64_t since = shell_question_started_us(sh, on_answer);      // now, if none is open
    if (sh->ask.fn == on_answer && sh->last_input_us > since)
        since = sh->last_input_us;      // someone is typing at it
    if (run->detached && !sh->io->detached)
        run->back_us = shell_now_us();  // or has come back to read it
    run->detached = sh->io->detached;
    if (run->back_us > since)
        since = run->back_us;
    if (shell_now_us() - since < SSHC_IDLE_US) {
        loop_due(since + SSHC_IDLE_US);
        return;
    }
    char note[80], what[SSHC_USER_MAX + KNOWN_NAME_MAX + 2];
    snprintf(note, sizeof(note), "%s: closed: nothing typed here for %u minutes", run->s.cmd,
             SSHC_IDLE_MIN);
    snprintf(what, sizeof(what), "%s@%s", run->user, run->name);
    const uint16_t uid = run->uid;
    if (cancel_question(sh, note))      // on_answer() has ended `run`
        shell_log_change_as(sh, uid, "ssh: to %s: closed: its question was idle for %u minutes", what,
                         SSHC_IDLE_MIN);
}

// --- the host's key ------------------------------------------------------------------------------

#if SOS_HAVE_FILES
static const char *look(run_t *r, const uint8_t *blob, size_t len, known_verdict_t *v,
                        unsigned *line, unsigned *types) {
    known_t *k = heap_alloc(HEAP_NET, sizeof(*k));
    if (!k)
        return "out of memory";
    const char *why = sshc_known_look(&r->place, r->s.to.host, r->s.to.port, blob, len, k, v);
    *line = why ? 0 : known_line(k, *v);
    *types = why ? 0 : k->types;
    r->unread = why ? 0 : k->unread;
    heap_release(HEAP_NET, k);
    return why;
}

static bool refuse_file(shell_t *sh, run_t *r, const char *why) {
    shell_eprintf(sh, "%s: %s: %s\n", r->s.cmd, r->place.known, why);
    return refuse(sh, r, "refused: its key can't be checked");
}
#endif

// True to go on: the key is accepted, or asked about. False: finished.
static bool host_key(shell_t *sh, run_t *r, bool *asked) {
    size_t len;
    const uint8_t *blob = sshc_host_key(r->c, &len);
    char print[64];
    sshd_fingerprint(blob, (uint32_t)len, print, sizeof(print));
#if SOS_HAVE_FILES
    if (!r->no_file) {
        known_verdict_t v;
        unsigned line, types;
        const char *why = look(r, blob, len, &v, &line, &types);
        if (why)
            return refuse_file(sh, r, why);
        switch (v) {
        case KNOWN_MATCH:
            sshc_host_key_accept(r->c);
            return true;
        case KNOWN_NONE:
            break;
        case KNOWN_CHANGED:
            shell_eprintf(sh, "%s: THE KEY OF %s HAS CHANGED. It offers %s, which isn't the one in "
                          "%s, line %u.\n", r->s.cmd, r->name, print, r->place.known, line);
            shell_eprintf(sh, "Someone may be answering in its place, or it was set up anew. If you "
                          "know why, forget the\nold key and connect again: ssh-keygen -R %s\n",
                          r->name);
            shell_log_change(sh, "ssh: to %s: refused: its key has changed, now %s", r->name, print);
            r->logged = true;
            return refuse(sh, r, "refused: its key has changed");
        case KNOWN_REVOKED:
            shell_eprintf(sh, "%s: %s, line %u, marks the key it offers as revoked: %s\n", r->s.cmd,
                          r->place.known, line, print);
            shell_log_change(sh, "ssh: to %s: refused: it offers a revoked key, %s", r->name, print);
            r->logged = true;
            return refuse(sh, r, "refused: its key is revoked");
        case KNOWN_BROKEN:
            snprintf(r->prompt, sizeof(r->prompt), "line %u can't be read", line);
            return refuse_file(sh, r, r->prompt);
        }
    }
#endif
    if (!r->can_ask) {
        shell_eprintf(sh, "%s: %s isn't in the known hosts, and there is nobody to ask here: "
                      "connect to it once by hand\n", r->s.cmd, r->name);
        return refuse(sh, r, "refused: its key isn't known");
    }
    if (shell_question_taken(sh, r->s.cmd, SHELL_QUESTIONS(asking)))
        return finish(r);
    shell_eprintf(sh, "The authenticity of %s can't be established: %s.\n", r->name,
                  r->no_file ? "there is no card to keep known hosts on"
                             : "this is the first connection");
    if (r->unread)
        shell_eprintf(sh, "(%u line%s of the known hosts couldn't be compared.)\n", r->unread,
                      r->unread == 1 ? "" : "s");
    shell_eprintf(sh, "Its %s key's fingerprint is\n  %s\n", known_blob_type(blob, len), print);
    shell_eprintf(sh, "Compare it with the one the host shows.%s\n",
                  r->no_file ? " It is asked for every time: it can't be kept." : "");
    snprintf(r->prompt, sizeof(r->prompt), "Type 'yes' to trust it and go on: ");
    ask(sh, r, false);
    *asked = true;
    return true;
}

// The user said yes. False: finished.
static bool trust(shell_t *sh, run_t *r) {
    (void)sh;                           // (without files)
#if SOS_HAVE_FILES
    if (!r->no_file) {
        size_t len;
        const uint8_t *blob = sshc_host_key(r->c, &len);
        // The card may have been changed while the question was open.
        bool said;
        const char *why = sshc_place(sh, &r->place, &said);
        if (!why)
            why = sshc_known_add(sh, &r->place, r->s.to.host, r->s.to.port, blob, len);
        if (why)
            return refuse_file(sh, r, why);
        shell_eprintf(sh, "Added to %s.\n", r->place.known);
    }
#endif
    sshc_host_key_accept(r->c);
    return true;
}

static void on_key(shell_t *sh, int key, void *arg) {
    run_t *r = arg;
    r->s.key(sh, key, r->s.arg);
}

// --- the job --------------------------------------------------------------------------------------

static bool step(shell_t *sh, void *arg, bool cancel) {
    run_t *r = arg;
    if (!r->c) {                        // ended from outside (end_now())
        char what[sizeof(r->ended)];
        const char *cmd = r->s.cmd;
        snprintf(what, sizeof(what), "%s", r->ended);
        if (r->working && r->s.ended && !cancel)
            r->s.ended(sh, r->s.arg);
        finish(r);
        shell_eprintf(sh, "%s%s: closed: %s\n", sh->term.at_line_start ? "" : "\n", cmd, what);
        shell_job_failed(sh);
        return false;
    }
    if (cancel) {
        const char *cmd = r->s.cmd;
        finish(r);                      // first: it may give the terminal back
        shell_eprintf(sh, "%s: stopped: %s\n", cmd, shell_stop_reason(sh));
        shell_job_failed(sh);
        return false;
    }
    sshc_state_t state = sshc_poll(r->c);
    if (r->working) {
        bool on = r->s.work(sh, r->c, state, r->s.arg);
        return on ? !r->line : finish(r);       // with a prompt open the answer starts it again
    }
    bool asked = false;
    switch (state) {
    case SSHC_CONNECTING:
        break;
    case SSHC_HOSTKEY:
        if (!host_key(sh, r, &asked))
            return false;
        if (asked)
            return false;               // the answer starts the job again
        break;
    case SSHC_PASSWORD:
        if (shell_question_taken(sh, r->s.cmd, SHELL_QUESTIONS(asking)))
            return finish(r);
        if (sshc_password_try(r->c) > 1)
            shell_eprintf(sh, "Wrong password.\n");
        snprintf(r->prompt, sizeof(r->prompt), "%s@%s's password: ", r->user, r->s.to.host);
        ask(sh, r, true);
        return false;
    case SSHC_READY:
        shell_log_change(sh, "ssh: to %s@%s: logged in (%s%s)", r->user, r->name,
                         sshc_login(r->c), r->can_ask ? "" : ", unattended");
        r->working = true;
        if (r->s.key)
            shell_run_bytes(sh, step, on_key, r);
        shell_job_ready(sh);
        return true;
    case SSHC_CLOSED:
    case SSHC_FAILED:
        return refuse(sh, r, sshc_error(r->c));
    }
    sshc_run_wait(sh, r->c);
    return true;
}

static void on_answer(shell_t *sh, char *answer, void *arg) {
    run_t *r = arg;
    if (r != run) {
        if (answer)
            keyprov_wipe(answer, strlen(answer));
        return;
    }
    if (!answer) {                      // Ctrl-C, the session's end, or another shell took over
        if (!r->aside)
            shell_job_failed(sh);
        finish(r);
        return;
    }
    if (r->line) {
        sshc_line_fn line = r->line;
        r->line = NULL;
        if (!line(sh, answer == SHELL_EOF ? NULL : answer, r->s.arg)) {
            finish(r);
            return;
        }
    } else {
        bool password = sshc_poll(r->c) == SSHC_PASSWORD, yes = !strcmp(answer, "yes");
        if (password)
            sshc_password(r->c, answer);
        keyprov_wipe(answer, strlen(answer));   // the shell's line keeps no copy
        if (!password && !yes) {
            shell_eprintf(sh, "Not trusted: nothing was sent to it.\n");
            shell_job_failed(sh);
            finish(r);
            return;
        }
        if (!password && !trust(sh, r))
            return;
    }
    shell_run_job(sh, step, r);
}

// Without known hosts: who sits there is asked each time.
static bool may_go_without_files(const shell_t *sh) {
    return shell_is_console(sh) && shell_is_root(sh);
}

#if SOS_HAVE_FILES
static const char *seed(void *arg, uint8_t out[SSHC_KEY_LEN]) {
    const run_t *r = arg;
    return sshc_keybase_open(r->place.uid, &r->key, out);
}

// The user's files: known hosts, and the key. NULL, or why it can't go on (*said: said already).
static const char *user_files(shell_t *sh, run_t *r, sshc_opts_t *o, char algos[KNOWN_ALGOS_MAX],
                              bool *said) {
    const char *why = sshc_place(sh, &r->place, said);
    if (why) {
        if (!may_go_without_files(sh))
            return why;
        r->no_file = true;              // it asks each time
        *said = false;                  // about the card, not about what comes next
        return NULL;
    }
    known_verdict_t v;
    unsigned line, types;
    why = look(r, NULL, 0, &v, &line, &types);
    if (!why && v == KNOWN_BROKEN) {
        snprintf(r->prompt, sizeof(r->prompt), "line %u can't be read", line);
        why = r->prompt;
    }
    if (why) {
        shell_eprintf(sh, "%s: %s: %s\n", r->s.cmd, r->place.known, why);
        return "refused: its key can't be checked";
    }
    if (types == KNOWN_OTHER)
        return "refused: it is known only by a key of a type this board can't check ('ssh-keygen "
               "-R' forgets it)";
    known_algos(types, algos);          // only the types it is known by, so another isn't "changed"
    o->algos = algos;

    bool there;
    why = sshc_key_load(&r->place, &r->key, &there);
    if (there && !why) {
        uint8_t s[SSHC_KEY_LEN];
        why = sshc_keybase_open(r->place.uid, &r->key, s);
        keyprov_wipe(s, sizeof(s));
    }
    if (there && why)
        shell_eprintf(sh, "%s: %s: %s: going on without the key\n", r->s.cmd, r->place.key, why);
    else if (there) {
        o->pub = r->key.pub;
        o->seed = seed;
        o->seed_arg = r;
    }
    return NULL;
}
#endif

bool sshc_run(shell_t *sh, const sshc_start_t *s) {
    if (shell_question_taken(sh, s->cmd, SHELL_QUESTIONS(asking)))
        goto no;
    if (run) {
        char who[SHELL_USER_MAX + 8];
        shell_who(run->sh, who, sizeof(who));
        shell_eprintf(sh, "%s: busy: the board makes one SSH connection at a time, and %s has it "
                      "('%s')%s\n", s->cmd, who, run->s.cmd, may_end(sh) ? "; 'ssh -O exit' ends it" : "");
        shell_log_change(sh, "ssh: to %s: busy", s->to.host);
        goto failed;
    }
    const char *user = s->to.user[0] ? s->to.user : shell_user(sh);
    if (!user[0]) {
        shell_eprintf(sh, "%s: say who to log in as: <user>@%s\n", s->cmd, s->to.host);
        goto failed;
    }
    run_t *r = heap_zalloc(HEAP_NET, sizeof(*r));
    if (!r) {
        shell_eprintf(sh, "%s: out of memory\n", s->cmd);
        shell_log_change(sh, "ssh: to %s: out of memory", s->to.host);
        goto failed;
    }
    r->s = *s;
    r->sh = sh;
    r->uid = shell_uid(sh);
    snprintf(r->starter, sizeof(r->starter), "%s", shell_user(sh));
    r->start_us = time_us_64();
    snprintf(r->user, sizeof(r->user), "%s", user);
    known_name(s->to.host, s->to.port, r->name);
    r->can_ask = sshc_run_can_ask(sh);
    run = r;
    sshc_opts_t o = {.to = &r->s.to, .user = r->user, .root = shell_is_root(sh), .what = s->what, .command = r->s.command,
                     .no_password = !r->can_ask,
                     .term = sh->io->console ? "vt100" : "xterm-256color"};
    sshc_run_size(sh, &o.cols, &o.rows);
    const char *why = NULL;
    bool said = false;
#if SOS_HAVE_FILES
    char algos[KNOWN_ALGOS_MAX];
    why = user_files(sh, r, &o, algos, &said);
#else
    r->no_file = true;
    if (!may_go_without_files(sh))
        why = "this build has no files to keep known hosts in: only root on the serial console can "
              "connect";
#endif
    if (!why)
        r->c = sshc_open(&o, &why);
    if (!r->c) {
        if (!said)
            refuse(sh, r, why);
        else {
            shell_log_change(sh, "ssh: to %s@%s: %s", r->user, r->name, why);
            shell_job_failed(sh);
            finish(r);
        }
        return false;
    }
    shell_run_job(sh, step, r);
    return true;
failed:
    shell_job_failed(sh);
no:
    if (s->done)
        s->done(s->arg);
    return false;
}
