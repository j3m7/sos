// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See keymode.h.

#include "core/keymode.h"

#include <stdio.h>
#include <string.h>

#include "core/failcount.h"

#define REQUEST_MAGIC 0x4b4d0000u       // "KM"; below it the operation and its complement

uint32_t keymode_pack(keymode_req_t req) {
    uint32_t w = ((uint32_t)req.what << 4 | (req.arg & 0xfu)) & 0xffu;
    return REQUEST_MAGIC | w << 8 | (~w & 0xffu);
}

keymode_req_t keymode_unpack(uint32_t word) {
    static const keymode_req_t known[] = {
        { KEYMODE_TRY, 0 }, { KEYMODE_ADD, 0 }, { KEYMODE_REVOKE, 0 }, { KEYMODE_REVOKE, 1 },
        { KEYMODE_REVOKE, 2 }, { KEYMODE_REVOKE, 3 }, { KEYMODE_SECURE, 0 },
    };
    for (unsigned i = 0; i < sizeof(known) / sizeof(known[0]); i++)
        if (word == keymode_pack(known[i]))
            return known[i];
    return (keymode_req_t){ KEYMODE_NONE, 0 };
}

#define RESULT_MAGIC 0x4b520000u        // "KR"; below it the end and the wrong passwords

uint32_t keymode_pack_result(int how, unsigned n) {
    return RESULT_MAGIC | ((uint32_t)how & 0xffu) << 8 | (n > 0xff ? 0xffu : n);
}

const char *keymode_result_text(uint32_t word, unsigned *n, bool *serious) {
    if ((word & 0xffff0000u) != RESULT_MAGIC)
        return NULL;
    *n = word & 0xffu;
    unsigned how = word >> 8 & 0xffu;
    *serious = *n > 0 || (how != KEYMODE_DID && how != KEYMODE_STOPPED);
    switch (how) {
    case KEYMODE_RUNNING: return "cut short by a restart";
    case KEYMODE_DID:     return "done";
    case KEYMODE_FAILED:  return "FAILED";
    case KEYMODE_STOPPED: return "ended, nothing was done";
    default:              return NULL;
    }
}

static const keymode_op_t *op;
static const keymode_io_t *io;

static enum {
    DELAY,                              // a wrong password earned a wait
    PASSWORD,
    CHECKING,
    INPUT,                              // the lines the operation needs, one by one
    CONFIRM,
    BUTTON_UP, BUTTON_DOWN,             // seen up first, then held
    LEAVING,                            // over: waiting for the button to be up
} state;
static keymode_end_t end;
static keymode_work_t *work;            // the line being typed is in it
static size_t len;
static bool too_long;
static unsigned input;                  // which of them
static unsigned wrong;                  // passwords, in this boot
static uint64_t not_before;             // no question before this
static uint64_t active;                 // the last key, or the last question
static uint64_t held_since;
static uint64_t left_at;                // when LEAVING began
static bool was_connected, said_let_go;

const char keymode_enough[] = "";

static void wipe_line(void) {
    volatile char *v = work->line;
    for (size_t i = 0; i < sizeof(work->line); i++)
        v[i] = 0;
    len = 0;
    too_long = false;
}

static void leave(keymode_end_t how, const char *why) {
    wipe_line();
    end = how;
    state = LEAVING;
    said_let_go = false;
    left_at = io->now_ms();
    io->write(why);
}

static void stop(const char *why) {
    leave(KEYMODE_STOPPED, why);
}

static void ask(void) {
    wipe_line();
    for (unsigned i = 0; state != INPUT && i < 4096 && io->read() >= 0; i++)
        ;                               // typed before the question: not its answer
    active = io->now_ms();
    io->write(state == PASSWORD ? "Console password: " : state == INPUT ? op->prompts[input] : op->question);
}

static void ask_confirm(void) {
    const char *why = op->prepare ? op->prepare(work->text, work->inputs) : NULL;
    if (why) {
        io->write("\nNot done: ");
        io->write(why);
        stop(".\n");
        return;
    }
    state = CONFIRM;
    io->write("\n");
    io->write(op->text ? op->text : work->text);
    ask();
}

static void next_input(void) {
    if (input == op->inputs) {
        ask_confirm();
        return;
    }
    state = INPUT;
    ask();
}

static void first_input(void) {
    if (op->inputs) {
        io->write("\n");
        io->write(op->intro);
    }
    next_input();
}

static void ask_password(void) {
    if (!io->has_password()) {
        first_input();
        return;
    }
    uint64_t now = io->now_ms();
    if (now < not_before) {
        char s[48];
        snprintf(s, sizeof(s), "next try in %u s\n", (unsigned)((not_before - now + 999) / 1000));
        io->write(s);
        state = DELAY;
        return;
    }
    state = PASSWORD;
    ask();
}

static void begin(void) {
    input = 0;
    io->write("\nKey mode: ");
    io->write(op->title);
    io->write("\nThe network, the card and every other command are off. Ctrl-C goes back to a normal start.\n");
    ask_password();
}

void keymode_start(const keymode_op_t *the_op, const keymode_io_t *the_io, keymode_work_t *the_work) {
    op = the_op;
    io = the_io;
    work = the_work;
    end = KEYMODE_RUNNING;
    wrong = 0;
    active = io->now_ms();
    not_before = active + failcount_delay_ms(io->failures());
    was_connected = io->connected();
    begin();
}

static void wrong_password(void) {
    wrong++;
    not_before = io->now_ms() + failcount_delay_ms(io->failures());
    io->write("wrong password\n");
    if (wrong >= KEYMODE_TRIES)
        stop("Too many wrong passwords.\n");
    else
        ask_password();
}

static void got_line(void) {
    if (state == PASSWORD) {
        if (!len && !too_long) {        // an empty answer isn't one, as at the login
            ask();
            return;
        }
        io->count_attempt();            // before the check: a restart in the middle has counted
        bool started = !too_long && len <= KEYMODE_PASSWORD && io->check_begin(work->line);
        wipe_line();
        if (started)
            state = CHECKING;
        else
            wrong_password();
        return;
    }
    if (state == INPUT) {
        const char *why = too_long ? "that line is too long" : op->take(input, work->line, work->inputs);
        if (why == keymode_enough) {
            input = op->inputs;
        } else if (why) {
            io->write(why);
            io->write("\n");
        } else {
            input++;
        }
        next_input();
        return;
    }
    bool right = !too_long && !strcmp(work->line, op->answer);
    if (!right) {
        stop("That isn't it.\n");
        return;
    }
    wipe_line();
    active = io->now_ms();
    state = BUTTON_UP;
    io->write("Now hold the board's BOOTSEL button for a second.\n");
}

static void key(int c) {
    if (c == 0x03) {
        if (state == CHECKING)
            io->check_abort();          // counted, as at the login
        stop("^C\n");
        return;
    }
    active = io->now_ms();
    if (state != PASSWORD && state != INPUT && state != CONFIRM)
        return;                         // typed while nothing was asked: never an answer
    if (c == '\r' || c == '\n') {
        // The other half of a CR LF is an empty line: harmless, but for the confirmation's.
        if (state != PASSWORD && !len && !too_long)
            return;
        io->write("\n");
        got_line();
    } else if (c == 0x7f || c == 0x08) {
        if (len) {
            work->line[--len] = '\0';
            if (state != PASSWORD)
                io->write("\b \b");
        }
    } else if (c >= 0x20) {
        if (len == KEYMODE_LINE) {
            too_long = true;
            return;
        }
        work->line[len++] = (char)c;
        work->line[len] = '\0';
        if (state != PASSWORD) {
            char s[2] = { (char)c, '\0' };
            io->write(s);
        }
    }
}

static void poll_button(void) {
    bool held = io->button();
    uint64_t now = io->now_ms();
    if (state == BUTTON_UP) {
        if (!held)
            state = BUTTON_DOWN, held_since = 0;
        return;
    }
    if (!held) {
        held_since = 0;
        return;
    }
    if (!held_since)
        held_since = now ? now : 1;
    if (now - held_since < KEYMODE_HOLD_MS)
        return;
    bool ok = op->run(io->write);
    leave(ok ? KEYMODE_DID : KEYMODE_FAILED, "");
}

keymode_end_t keymode_step(void) {
    if (state == LEAVING) {
        if (!io->button() || io->now_ms() - left_at >= KEYMODE_LET_GO_MS)
            return end;
        if (!said_let_go) {
            said_let_go = true;
            io->write("Let go of the button: the board restarts then.\n");
        }
        return KEYMODE_RUNNING;
    }
    bool connected = io->connected();
    if (connected && !was_connected) {
        if (state == CHECKING) {
            io->check_abort();
            not_before = io->now_ms() + failcount_delay_ms(io->failures());
        }
        was_connected = true;
        begin();
        return KEYMODE_RUNNING;
    }
    was_connected = connected;
    int c = io->read();
    if (c >= 0) {
        key(c);
        return KEYMODE_RUNNING;
    }
    if (state == DELAY) {
        if (io->now_ms() >= not_before)
            ask_password();
        return KEYMODE_RUNNING;
    }
    if (state == CHECKING) {
        int r = io->check_step();
        if (r == KEYMODE_CHECK_RIGHT) {
            io->clear_count();
            not_before = 0;
            first_input();
        } else if (r != KEYMODE_CHECK_MORE) {
            wrong_password();
        }
        return KEYMODE_RUNNING;
    }
    if (io->now_ms() - active >= KEYMODE_IDLE_MS) {
        stop("\nNo answer.\n");
        return KEYMODE_RUNNING;
    }
    if (state == BUTTON_UP || state == BUTTON_DOWN) {
        if (connected)
            poll_button();
        else
            state = BUTTON_UP;          // nobody sees what it does: not now
    }
    return KEYMODE_RUNNING;
}

unsigned keymode_wrong(void) {
    return wrong;
}
