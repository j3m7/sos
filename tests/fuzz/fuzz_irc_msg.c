// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/irc/irc_msg.c with anything as the server's stream. Input: [bytes per read][the stream].
// Checked:
//   - a line is 1 to IRC_LINE_MAX bytes without CR, LF or NUL, however the stream is cut;
//   - a line taken apart and put together again, if it can be, says the same;
//   - text made plain is UTF-8 that termtext_filter() leaves as it is, on one line, within its
//     buffer.

#include <stdlib.h>
#include <string.h>

#include "irc/irc_msg.h"
#include "shell/termtext.h"

#include "fuzz.h"

static void check_plain(const char *in, size_t cap) {
    char *out = malloc(cap), again[IRC_LINE_MAX * 4 + 8];
    if (!out)
        abort();
    size_t n = irc_plain(out, cap, in);
    if (n >= cap || strlen(out) != n || strpbrk(out, "\r\n\t"))
        abort();
    termtext_t t = TERMTEXT_INIT;
    size_t m = termtext_filter(&t, (const uint8_t *)out, n, again);
    m += termtext_flush(&t, again + m);
    if (m != n || memcmp(out, again, n) != 0)
        abort();
    // As a name: one word of the same text.
    n = irc_plain_name(out, cap, in);
    if (n >= cap || strlen(out) != n || strpbrk(out, " \r\n\t") || strstr(out, "\xc2\xa0") ||
        strstr(out, "\xe3\x80\x80"))
        abort();
    t = (termtext_t)TERMTEXT_INIT;
    m = termtext_filter(&t, (const uint8_t *)out, n, again);
    m += termtext_flush(&t, again + m);
    if (m != n || memcmp(out, again, n) != 0)
        abort();
    free(out);
}

static void check_line(char *line) {
    irc_msg_t m, m2;
    if (!irc_parse(line, &m))
        return;
    if (m.argc > IRC_ARGS_MAX || m.num > 999 || !*m.cmd)
        abort();
    for (unsigned i = 0; i < IRC_ARGS_MAX; i++)
        if (!m.arg[i] || (i >= m.argc && *m.arg[i]) || (i + 1 < m.argc && strchr(m.arg[i], ' ')))
            abort();
    char out[IRC_LINE_MAX + 3];
    size_t n = irc_build(out, sizeof(out), m.cmd, m.arg, m.argc);
    if (n > IRC_LINE_MAX + 2 || strlen(out) != n)
        abort();
    if (n) {
        if (strcspn(out, "\r\n") != n - 2)
            abort();
        out[n - 2] = '\0';
        if (!irc_parse(out, &m2) || m2.argc != m.argc || strcmp(m2.cmd, m.cmd) != 0)
            abort();
        for (unsigned i = 0; i < m.argc; i++)
            if (strcmp(m.arg[i], m2.arg[i]) != 0)
                abort();
    }
    (void)irc_same(m.source, m.arg[0], true);
    if (irc_nick_ok(m.source) && !irc_target_ok(m.source))
        abort();
    check_plain(m.arg[0], 24);
    if (m.argc) {
        static char text[IRC_LINE_MAX + 1];
        strcpy(text, m.arg[m.argc - 1]);
        check_plain(text, sizeof(text) * 2);
        char word[16];
        const char *rest = NULL;
        if (irc_ctcp(text, word, sizeof(word), &rest))
            check_plain(rest, 100);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static irc_reader_t r;
    size_t chunk = 1 + fuzz_byte(&data, &size) % 64;
    irc_reader_init(&r);
    while (size) {
        size_t piece = size < chunk ? size : chunk;
        while (piece) {
            size_t used = 0;
            bool whole = irc_reader_feed(&r, data, piece, &used);
            if (used == 0 || used > piece || (!whole && used != piece))
                abort();
            if (whole) {
                size_t n = strlen(r.line);
                if (n == 0 || n > IRC_LINE_MAX || n != r.len || strpbrk(r.line, "\r\n"))
                    abort();
                check_line(r.line);
            }
            data += used;
            size -= used;
            piece -= used;
        }
    }
    return 0;
}
