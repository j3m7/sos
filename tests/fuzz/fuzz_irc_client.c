// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/irc/irc_client.c with anything as the server's side, and anything typed. Input:
// [pieces: a length byte n, then n bytes: the server's if n is even, else typed: a line ends at CR
// or LF, Ctrl-N and Ctrl-P turn to another conversation, Ctrl-U empties the line].
// The session is logged in. Checked after each piece:
//   - every line of the log is one termtext_filter() leaves as it is, and they add up;
//   - what the server says changes the current conversation only to the channel asked for, and
//     while something is typed only when there was none;
//   - the conversations stay within their number, and their names are ones to send to;
//   - what goes to the terminal has no control character but the screen's own escape sequences,
//     and no row outgrows its room (a scratch block of exactly that many bytes).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "irc_client.h"
#include "shell/termtext.h"

#include "fuzz.h"

static const uint8_t *in;
static size_t in_len;
static irc_client_t c;
static char logbuf[IRC_LOG_MIN];

static int rd(void *ctx, uint8_t *buf, size_t cap) {
    (void)ctx;
    size_t n = in_len < cap ? in_len : cap;
    memcpy(buf, in, n);
    in += n;
    in_len -= n;
    return (int)n;
}

static int wr(void *ctx, const uint8_t *buf, size_t n) {
    (void)ctx;
    (void)buf;
    return (int)n;
}

static void check_log(void) {
    size_t at = c.log.first;
    if (c.log.len > c.log.cap)
        abort();
    while (at < irc_log_end(&c.log)) {
        const char *s = irc_log_line(&c.log, at);
        size_t n = strlen(s);
        char again[2 * IRC_LOG_LINE];
        termtext_t t = TERMTEXT_INIT;
        if (n >= IRC_LOG_LINE || strpbrk(s, "\n\t"))
            abort();
        size_t m = termtext_filter(&t, (const uint8_t *)s, n, again);
        m += termtext_flush(&t, again + m);
        if (m != n || memcmp(s, again, n) != 0)
            abort();
        at += n + 1;
    }
    if (at != irc_log_end(&c.log) || c.targets > IRC_TARGETS || c.current >= (int)c.targets)
        abort();
    for (unsigned i = 0; i < c.targets; i++)
        if (!irc_target_ok(c.target[i].name))
            abort();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static const irc_io_t io = {rd, wr, NULL, NULL};
    static const uint8_t welcome[] = ":irc 001 me :Welcome\r\n";
    static char typed[IRC_LINE_MAX + 1];
    size_t typed_len = 0;
    uint32_t now = 1000;
    irc_client_init(&c, logbuf, sizeof(logbuf));
    strcpy(c.stamp, "12:34");
    if (!irc_client_start(&c, &io, "me", NULL, NULL, 0, now))
        abort();
    c.typing = false;
    in = welcome;
    in_len = sizeof(welcome) - 1;
    irc_session_step(&c.s, now);
    while (size) {
        size_t n = fuzz_byte(&data, &size);
        size_t got = n < size ? n : size;
        now += 500;
        // Where a typed line goes: a server moves it only to the channel asked for, and with
        // something typed only from nowhere.
        c.typing = typed_len != 0;
        bool server = !(n & 1);
        int was = c.current;
        char asked[IRC_NAME_MAX];
        strcpy(asked, c.asked);
        if (n & 1) {
            for (size_t i = 0; i < got; i++) {
                uint8_t key = data[i];
                if (key == '\r' || key == '\n') {
                    char line[sizeof(typed)];
                    memcpy(line, typed, typed_len);
                    line[typed_len] = '\0';
                    if (typed_len && irc_client_input(&c, line, now) != IRC_KEEP)
                        typed_len = 0;
                } else if (key == 0x0e || key == 0x10) {
                    irc_client_turn(&c, key == 0x0e ? 1 : -1);
                } else if (key == 0x15) {
                    typed_len = 0;
                } else if (key >= ' ' && typed_len < IRC_LINE_MAX) {
                    typed[typed_len++] = (char)key;
                }
            }
        } else {
            in = data;
            in_len = got;
        }
        while (in_len && c.s.st == IRC_S_READY)
            irc_session_step(&c.s, now);
        in_len = 0;
        irc_session_step(&c.s, now);
        if (server && c.current != was &&
            ((c.typing && was >= 0) || !irc_is_channel(asked) ||
             !irc_same(c.target[c.current].name, asked, !c.s.ascii)))
            abort();
        data += got;
        size -= got;
        check_log();
    }
    return 0;
}
