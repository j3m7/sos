// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A console command that runs on behind the console's lock (see console_hold.h).

#include "shell/console_hold.h"

#include <string.h>

#include "core/heaptag.h"
#include "shell/holdbuf.h"
#include "shell/keys.h"

typedef struct {
    shell_t login;                  // asks for the password, on the console's channel
    char buf[CONSOLE_HOLD_BUF];
} hold_mem_t;

static shell_t *console_sh;         // the console's shell
static const shell_io_t *real_io;   // and its channel
static void *real_ctx;
static hold_mem_t *mem;             // while held, and until the password shell is freed
static holdbuf_t held;
static bool holding;                // the console's shell is on the holding channel
static bool muted;                  // the password shell's work is done: it shows nothing more

static void wipe(void *p, size_t len) {
    volatile char *v = p;
    while (len--)
        *v++ = 0;
}

// --- the console's shell while held ----------------------------------------------------------

static int held_read(void *ctx, char *buf, int len) {
    (void)ctx;
    (void)buf;
    (void)len;
    return 0;
}

static void held_write(void *ctx, const char *s, int n) {
    (void)ctx;
    if (n > 0)
        holdbuf_put(&held, s, (size_t)n);
}

// A job that waits for room pauses with CONSOLE_HOLD_KEEP left, so what doesn't wait still fits.
static int held_write_space(void *ctx) {
    (void)ctx;
    if (console_sh->job.key)            // a full-screen program: redrawn whole on resume
        return 0;
    size_t room = holdbuf_room(&held);
    return room > CONSOLE_HOLD_KEEP ? (int)(room - CONSOLE_HOLD_KEEP) : 0;
}

// `logout` typed ahead before the lock: the console is locked already.
static void held_logout(void *ctx) {
    (void)ctx;
}

static int held_columns(void *ctx) {
    (void)ctx;
    return -1;
}

static const shell_io_t held_io = {
    .name = "console",
    .read = held_read,
    .write = held_write,
    .logout = held_logout,
    .crlf = false,
    .console = true,                // still the console's command, with the console's rights
    .write_space = held_write_space,
    .columns = held_columns,
};

// --- the password shell ------------------------------------------------------------------------

static void login_write(void *ctx, const char *s, int n) {
    if (!muted)
        real_io->write(ctx, s, n);
}

static void login_logout(void *ctx) {
    (void)ctx;
}

static shell_io_t login_io;         // the console's channel, but its writes can be muted

// -----------------------------------------------------------------------------------------------

void console_hold_init(shell_t *console, const shell_io_t *io, void *ctx) {
    console_sh = console;
    real_io = io;
    real_ctx = ctx;
    login_io = *io;
    login_io.write = login_write;
    login_io.logout = login_logout;
}

shell_t *console_hold(shell_t *console) {
    if (!real_io || console != console_sh || holding || mem)
        return NULL;
    // not the heap's last reserve; a shell: secret (psram.md §3.3)
    mem = heap_alloc_or_reclaim_in(HEAP_SHELL, HEAP_INTERNAL, sizeof(*mem));
    if (!mem)
        return NULL;
    memset(mem, 0, sizeof(*mem));
    holdbuf_init(&held, mem->buf, sizeof(mem->buf));
    if (console->job.key && console->job.bytes == console->job.key) {
        shell_raw_key(console, KEY_LOCKED);     // another machine's program: the job knows what it set
    } else if (console->job.key) {
        // A full-screen program: its page (a file, a mail) must not stay on the locked screen, nor
        // the note and the question be drawn inside it. Leave the alternate screen, with the
        // cursor shown and autowrap back on; KEY_ATTACHED enters it again on resume.
        static const char leave[] = "\x1b[?25h\x1b[?7h\x1b[?1049l";
        real_io->write(real_ctx, leave, (int)sizeof(leave) - 1);
    } else if (!console->term.at_line_start) {   // a progress line, say: the note starts a new line
        real_io->write(real_ctx, "\n", 1);
    }
    shell_rebind(console, &held_io, NULL);
    holding = true;
    muted = false;
    shell_bind(&mem->login, &login_io, real_ctx);
    return &mem->login;
}

void console_resume(shell_t *console) {
    if (!holding || console != console_sh)
        return;
    holdbuf_replay(&held, real_io->write, real_ctx, "\n");
    wipe(mem->buf, sizeof(mem->buf));
    shell_rebind(console, real_io, real_ctx);
    holding = false;
    muted = true;                   // its prompt, after this job of its own: not shown
    if (console->job.key && console->job.fn) {
        shell_raw_key(console, KEY_ATTACHED);
    } else {
        // The replay may end with the prompt (the command ended meanwhile), or without an open
        // question's prompt: erase the last line and draw it again.
        shell_hide_input(console);
        shell_show_input(console);
    }
}

void console_hold_poll(void) {
    if (!mem)
        return;
    if (!muted) {
        shell_poll(&mem->login);
        return;
    }
    shell_end(&mem->login);         // wipes what was typed there
    shell_forget(&mem->login);
    wipe(mem, sizeof(*mem));
    heap_release(HEAP_SHELL, mem);
    mem = NULL;
}

bool console_held(void) {
    return holding;
}
