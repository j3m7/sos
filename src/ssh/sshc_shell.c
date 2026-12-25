// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The interactive session (see sshc_shell.h): a job that has the terminal to itself. It takes
// what is typed as bytes (shell_run_bytes()), and what the server sends through sshc_term.c's
// filter straight to the terminal.

#include "ssh/sshc_shell.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/heaptag.h"
#include "core/keyprov.h"
#include "core/loopwake.h"
#include "shell/console_hold.h"
#include "shell/keys.h"
#include "ssh/sshc_term.h"

#define DROP_READS     256              // of TYPED bytes: more than any channel holds
#define STEP_US        5000
#define KEY_HELD_US    200000           // the beginning of a cursor report that goes no further: typed
#define CHUNK          512
#define TYPED          32               // read at once
#define NO_ROOM_US     60000000ull      // the terminal takes nothing: see if the session has ended
#define NOT_TAKEN_US   2000000ull       // the server takes nothing typed: more of it is dropped
#define ANSWER_US      2000000ull       // the program there has stopped waiting for its answer (fsterm.c: 3 s)
#define PAUSE_US       1000000ull       // nothing typed for so long: what was dropped is over

#define NOTE_DROPPED "\r\n[ssh: the other machine doesn't take what you type: from here on it is " \
                     "dropped, until\r\nit does and you pause. ~. leaves]\r\n\a"
#define NOTE_ENTER   "\r\n[ssh: Enter not sent: part of what you typed was dropped, so this line may be " \
                     "cut.\r\nWait a second, then Ctrl-C or Ctrl-U clears it there, or Enter sends it as it is]\r\n\a"
#define PASTE_BEGIN  "\x1b[200~"         // around what is pasted, if the program there asked for it
#define PASTE_END    "\x1b[201~"
#define PASTE_LEN    (sizeof(PASTE_END) - 1)

typedef struct {
    shell_t *sh;
    sshc_term_t term;
    sshc_esc_t esc;
    sshc_size_t size;
    uint8_t asked;                      // times the terminal was asked for its size, less the answers
    bool started, left, leave, resized, attached;
    bool away;                          // the console is locked: the terminal isn't ours
    bool dropping;                      // what is typed goes nowhere, up to a pause
    bool cut;                           // some was dropped: the next Enter isn't sent
    bool paste, paste_end;              // a paste has begun there; its end was dropped
    char last[PASTE_LEN];               // the latest bytes typed
    const char *note;                   // to be shown when there is room
    unsigned cols, rows;                // as the terminal said; 0: it didn't
    uint64_t alone_us;                  // since when the shell is detached; 0: it isn't
    uint64_t size_us;                   // when a program there asked for the size; 0: answered
    uint64_t room_us;                   // since when the terminal has no room; 0: it has
    uint64_t typed_us;                  // when something was last typed
    uint64_t taken_us;                  // when the server last took all that was typed, or some
    size_t have, at;                    // for the terminal: bytes in out, and those written
    size_t keys;                        // for the server
    char in[CHUNK], out[CHUNK + SSHC_TERM_EXTRA], typed[CHUNK];
} tty_t;

static void put(tty_t *x, const char *s, size_t n) {
    x->sh->io->write(x->sh->ctx, s, (int)n);    // as a full-screen program's (fsterm.c)
}

static void put_text(tty_t *x, const char *s) {
    put(x, s, strlen(s));
}

static void restore(tty_t *x) {
    char end[SSHC_TERM_RESET];
    if (x->started && !x->left && !x->away && !x->sh->io->detached)
        put(x, end, sshc_term_reset(&x->term, end));
    x->left = true;
}

static void tty_done(void *arg) {
    tty_t *x = arg;
    // Stopped from outside. An SSH session is gone then; the console's terminal is still there.
    if (x->started && x->sh->io->console)
        restore(x);
    keyprov_wipe(x, sizeof(*x));                // what was typed, a password among it maybe
    heap_release(HEAP_NET, x);
}

static void tty_key(shell_t *sh, int key, void *arg) {
    tty_t *x = arg;
    char end[SSHC_TERM_RESET];
    x->sh = sh;
    if (key == KEY_LOCKED) {
        if (x->started && !x->left)
            put(x, end, sshc_term_reset(&x->term, end));
        x->away = true;
        return;
    }
    x->resized |= key == KEY_RESIZED || key == KEY_ATTACHED;
    x->attached |= key == KEY_ATTACHED;
    if (key == KEY_ATTACHED)
        x->away = false;
}

// Puts c where the server gets it from, or drops it (keys()).
static void send_key(tty_t *x, char c) {
    memmove(x->last, x->last + 1, PASTE_LEN - 1);
    x->last[PASTE_LEN - 1] = c;
    if (!x->dropping && x->keys == sizeof(x->typed)) {
        x->dropping = x->cut = true;
        x->note = NOTE_DROPPED;
    }
    bool begin = !memcmp(x->last, PASTE_BEGIN, PASTE_LEN), end = !memcmp(x->last, PASTE_END, PASTE_LEN);
    if (x->dropping) {                  // a second paste in here changes nothing for the first
        x->paste_end |= end && x->paste;
        return;
    }
    if (begin || end)
        x->paste = begin;
    if (x->cut && (c == '\r' || c == '\n')) {
        x->cut = false;
        x->dropping = true;             // with what follows at once: pasted lines would send it
        x->note = NOTE_ENTER;
        return;
    }
    if (c == 'C' - '@' || c == 'U' - '@')
        x->cut = false;
    x->typed[x->keys++] = c;
}

static void typed_byte(tty_t *x, char c) {
    char out[2];
    size_t n;
    switch (sshc_esc_feed(&x->esc, c, out, &n)) {
    case SSHC_KEY_LEAVE:
        x->leave = true;
        break;
    case SSHC_KEY_HELP:
        put_text(x, "\r\n~.  leave this session\r\n~~  send one ~\r\n~?  this list\r\n"
                    "(at the start of a line)\r\n");
        break;
    case SSHC_KEY_SEND:
        for (size_t i = 0; i < n; i++)
            send_key(x, out[i]);
    }
}

// Asked for where its cursor stops in the far corner: the console can't tell its size.
static void ask_size(tty_t *x) {
    put_text(x, "\x1b" "7\x1b[999;999H\x1b[6n\x1b" "8");
    if (x->asked < UINT8_MAX)
        x->asked++;
}

// The size of the terminal that shows the session. False: not known, and 80x24 it is.
static bool size_now(const tty_t *x, unsigned *cols, unsigned *rows) {
    if (sshc_run_size(x->sh, cols, rows))
        return true;
    if (!x->cols)
        return false;
    *cols = x->cols;
    *rows = x->rows;
    return true;
}

// A program there asked for the window's size by way of the terminal, which never sees the question
// (sshc_term.c). The answer says what the server has been told already. It goes between two keys, never
// into a paste or behind keys the server doesn't take, and not when it would come too late.
static void answer_size(tty_t *x, sshc_t *c) {
    unsigned cols, rows;
    if (!x->size_us)
        return;
    if (time_us_64() - x->size_us >= ANSWER_US) {
        x->size_us = 0;
        return;
    }
    if (x->keys || x->dropping || x->paste)
        return;
    x->size_us = 0;
    if (!size_now(x, &cols, &rows) || rows < 2)     // one row would read as a key: Ctrl-F3
        return;
    x->keys = (size_t)snprintf(x->typed, sizeof(x->typed), "\x1b[%u;%uR", rows, cols);
    size_t n = sshc_write(c, x->typed, x->keys);
    x->keys -= n;
    memmove(x->typed, x->typed + n, x->keys);
}

// The channel is empty. Nothing typed for a moment, and the server takes it again: the rest of what
// was cut is over.
static void pause_over(tty_t *x) {
    if (!x->dropping || x->keys || time_us_64() - x->typed_us < PAUSE_US)
        return;
    x->dropping = false;
    if (x->paste_end) {                         // or what comes next would be part of the paste
        memcpy(x->typed, PASTE_END, PASTE_LEN);
        x->keys = PASTE_LEN;
        x->paste = x->paste_end = false;
    }
}

// What was typed goes to the server. While it takes nothing the rest waits in the channel, but not
// for long: "~." may be in it. After that everything is read, and dropped from the first byte that
// has no place up to a pause, so that the pieces of a paste are never joined.
static void keys(tty_t *x, sshc_t *c) {
    char buf[TYPED], held[SSHC_SIZE_MAX];
    for (;;) {
        size_t n = sshc_write(c, x->typed, x->keys);
        x->keys -= n;
        memmove(x->typed, x->typed + n, x->keys);
        if (n || !x->keys)
            x->taken_us = time_us_64();
        if (x->leave || (!x->dropping && sizeof(x->typed) - x->keys < 2 * (TYPED + SSHC_SIZE_MAX) &&
                         time_us_64() - x->taken_us < NOT_TAKEN_US))
            break;
        int got = shell_read_bytes(x->sh, buf, sizeof(buf));
        if (got <= 0) {
            pause_over(x);
            break;
        }
        x->typed_us = time_us_64();
        for (int i = 0; i < got && !x->leave; i++) {
            unsigned rows, cols;
            if (!x->asked) {
                typed_byte(x, buf[i]);
            } else if (sshc_size_feed(&x->size, buf[i], held, &n, &rows, &cols)) {
                if (rows < 2) {                 // a key's: Shift-F3 is "ESC [ 1 ; 2 R"
                    int k = snprintf(held, sizeof(held), "\x1b[%u;%uR", rows, cols);
                    for (int j = 0; j < k && !x->leave; j++)
                        typed_byte(x, held[j]);
                    continue;
                }
                x->asked--;
                x->cols = cols;
                x->rows = rows;
                sshc_resize(c, cols, rows, false);
            } else
                for (size_t k = 0; k < n && !x->leave; k++)
                    typed_byte(x, held[k]);
        }
    }
    keyprov_wipe(buf, sizeof(buf));             // a password for the other machine, maybe
    keyprov_wipe(held, sizeof(held));
    // A key that looked like the beginning of the answer (Escape) doesn't wait long for the rest. The
    // answer itself is known however late it comes: it is never sent as typed.
    if (x->size.len && time_us_64() - x->typed_us >= KEY_HELD_US) {
        for (unsigned k = 0; k < x->size.len; k++)
            typed_byte(x, x->size.held[k]);
        x->size.len = 0;
    }
    if (x->dropping || x->size.len)
        shell_job_wait_until(x->sh, time_us_64() + KEY_HELD_US / 2);    // to see the pause
    if (x->note && shell_job_room(x->sh, (int)strlen(x->note))) {
        put_text(x, x->note);
        x->note = NULL;
    }
}

static void new_size(tty_t *x, sshc_t *c) {
    shell_t *sh = x->sh;
    char modes[SSHC_TERM_RESET];
    // Another terminal, or this one after the console's lock: made as it was, as far as the filter
    // knows, and the program there is made to draw again by a size that changes.
    if (x->attached)
        put(x, modes, sshc_term_again(&x->term, modes));
    unsigned cols, rows;
    bool known = size_now(x, &cols, &rows);
    if (known || x->attached)
        sshc_resize(c, cols, rows, x->attached);
    if (!known && sh->io->console)
        ask_size(x);                            // the lock came before the answer
    x->resized = x->attached = false;
}

// The terminal is the shell's again. What was typed for the other machine isn't for this one's prompt.
static void give_back(tty_t *x) {
    char buf[TYPED];
    restore(x);
    for (unsigned i = 0; !x->leave && i < DROP_READS && shell_read_bytes(x->sh, buf, sizeof(buf)) > 0; i++) {
    }
    keyprov_wipe(buf, sizeof(buf));
}

static void tty_ended(shell_t *sh, void *arg) {
    tty_t *x = arg;
    x->sh = sh;
    give_back(x);
    if (x->started && !x->away && !sh->io->detached)
        put_text(x, "\r\n");             // the other machine's prompt stands there
}

static bool over(tty_t *x, sshc_t *c, sshc_state_t state) {
    shell_t *sh = x->sh;
    give_back(x);
    if (state == SSHC_FAILED) {
        shell_eprintf(sh, "ssh: %s\n", sshc_error(c));
        shell_job_failed(sh);
    } else
        shell_eprintf(sh, "ssh: the session has ended\n");
    return false;
}

// Nothing can be shown now. Nobody looks (detached, locked), or the terminal has stood still for a
// minute: then go on without it, so that a session whose server is gone ends.
static bool no_room(tty_t *x, sshc_t *c) {
    shell_t *sh = x->sh;
    bool nobody = x->away || sh->io->detached;
    uint64_t now = time_us_64();
    if (!x->room_us)
        x->room_us = now;
    if (nobody || now - x->room_us >= NO_ROOM_US) {
        sshc_pump(c);
        sshc_state_t state = sshc_poll(c);
        if (state != SSHC_READY)
            return over(x, c, state);
    }
    if (nobody)
        sshc_run_wait(sh, c);           // KEY_ATTACHED ends it
    else
        shell_job_wait_room(sh, now + SHELL_WAIT_MAX_US);
    return true;
}

// Nobody is there (its shell is detached), and nothing came or went for as long. A server that waits for
// room has more to say: something runs there. So may something that prints nothing, which can't be told
// from a shell's prompt.
static bool idle(tty_t *x, const sshc_t *c) {
    if (!x->sh->io->detached) {
        x->alone_us = 0;
        return false;
    }
    uint64_t now = time_us_64(), quiet = sshc_quiet_us(c);
    if (!x->alone_us)
        x->alone_us = now;
    return quiet && now - (quiet > x->alone_us ? quiet : x->alone_us) >= SSHC_IDLE_US;
}

static bool tty_work(shell_t *sh, sshc_t *c, sshc_state_t state, void *arg) {
    tty_t *x = arg;
    x->sh = sh;
    uint64_t t0 = time_us_64();
    unsigned cols, rows;
    if (state == SSHC_READY && idle(x, c)) {
        x->left = true;                         // no terminal to put back
        sshc_run_idle(sh);
        return false;
    }
    if (!x->started && sh->io->console && console_held())
        x->away = true;                         // locked during the login, before keys came here
    if (!x->started && (x->away || sh->io->detached))
        return no_room(x, c);
    if (!x->started) {
        x->started = true;
        sshc_term_init(&x->term);
        shell_term_flush(sh);
        if (!x->resized && !sshc_run_size(sh, &cols, &rows) && sh->io->console)
            ask_size(x);
    }
    if (x->resized && !sh->io->detached)
        new_size(x, c);
    keys(x, c);
    if (x->leave)
        return over(x, c, SSHC_CLOSED);
    answer_size(x, c);
    for (unsigned round = 0; loop_step_more(t0, time_us_64(), STEP_US, round); round++) {
        if (x->at == x->have) {
            bool err;
            size_t n = sshc_read(c, x->in, sizeof(x->in), &err);
            x->room_us = 0;
            x->at = 0;
            x->have = sshc_term_filter(&x->term, (const uint8_t *)x->in, n, x->out);
            if (x->term.size_asked) {
                x->term.size_asked = false;
                x->size_us = time_us_64();
                answer_size(x, c);
            }
            if (!n) {
                state = sshc_poll(c);
                if (state != SSHC_READY)
                    return over(x, c, state);
                sshc_run_wait(sh, c);
                return true;
            }
        }
        int room = shell_write_space(sh);
        if (room <= 0)
            return no_room(x, c);
        x->room_us = 0;
        size_t n = x->have - x->at;
        if (n > (size_t)room)
            n = (size_t)room;
        put(x, x->out + x->at, n);
        x->at += n;
    }
    shell_job_ready(sh);
    return true;
}

void sshc_shell(shell_t *sh, const sshc_target_t *to) {
    if (!sshc_run_can_ask(sh) || shell_in_background(sh)) {
        shell_eprintf(sh, "ssh: a session needs the terminal: here, give a command to run there\n");
        shell_job_failed(sh);
        return;
    }
    tty_t *x = heap_zalloc(HEAP_NET, sizeof(*x));
    if (!x) {
        shell_eprintf(sh, "ssh: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    x->sh = sh;
    sshc_start_t s = {.cmd = "ssh", .to = *to, .what = SSHC_SHELL, .work = tty_work,
                      .key = tty_key, .ended = tty_ended, .done = tty_done, .arg = x};
    sshc_run(sh, &s);
}
