// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// STARTTLS for SMTP, the part in the clear (see starttls.h).

#include "proto/starttls.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "proto/smtp.h"                  // SMTP_EHLO_LITERAL, SMTP_READ_MAX

static void fail(starttls_t *s, const char *what, const char *detail) {
    if (s->st == STARTTLS_FAILED)
        return;
    s->st = STARTTLS_FAILED;
    if (detail && detail[0])
        snprintf(s->error, sizeof(s->error), "%s: %s", what, detail);
    else
        snprintf(s->error, sizeof(s->error), "%s", what);
}

// EHLO's lines after the first: the extensions, one a line.
static void on_line(void *ctx, unsigned code, const char *text, bool last) {
    starttls_t *s = ctx;
    (void)last;
    if (s->st != STARTTLS_EHLO || code != 250 || s->ehlo_lines++ == 0)
        return;
    if (strcspn(text, " ") == 8 && strncasecmp(text, "STARTTLS", 8) == 0)
        s->offered = true;
}

static bool out_busy(const starttls_t *s) {
    return s->out_pos < s->out_len;
}

// Two fixed lines, and nothing else, ever go out.
static void say(starttls_t *s, const char *line, starttls_state_t next) {
    s->out_len = (size_t)snprintf(s->out, sizeof(s->out), "%s\r\n", line);
    s->out_pos = 0;
    s->st = next;
}

static void flush(starttls_t *s) {
    while (s->st != STARTTLS_FAILED && out_busy(s)) {
        int w = s->io.write(s->io.ctx, (const uint8_t *)s->out + s->out_pos,
                            s->out_len - s->out_pos);
        if (w < 0)
            fail(s, "the connection failed", NULL);
        if (w <= 0)
            return;
        s->out_pos += (size_t)w;
    }
}

static void on_reply(starttls_t *s, unsigned code) {
    if (out_busy(s)) {
        fail(s, "the server answered before the command had been sent", NULL);
        return;
    }
    switch (s->st) {
    case STARTTLS_GREETING:
        if (code == 220)
            say(s, "EHLO " SMTP_EHLO_LITERAL, STARTTLS_EHLO);
        else
            fail(s, "the server refused the connection", s->r.text);
        break;
    case STARTTLS_EHLO:
        if (code != 250)
            fail(s, "the server refused EHLO", s->r.text);
        else if (!s->offered)
            fail(s, "the server doesn't offer TLS on this port (no STARTTLS)", NULL);
        else
            say(s, "STARTTLS", STARTTLS_ASKED);
        break;
    case STARTTLS_ASKED:
        if (code == 220)
            s->st = STARTTLS_GO;
        else
            fail(s, "the server refused to start TLS", s->r.text);
        break;
    case STARTTLS_GO:
    case STARTTLS_FAILED:
        break;
    }
}

void starttls_start(starttls_t *s, const mail_io_t *io) {
    memset(s, 0, sizeof(*s));
    smtp_reply_init(&s->r, on_line, s);
    s->io = *io;
    s->st = STARTTLS_GREETING;
}

starttls_state_t starttls_step(starttls_t *s) {
    char buf[128];
    size_t got = 0;
    flush(s);
    while (s->st != STARTTLS_FAILED && s->st != STARTTLS_GO && got < SMTP_READ_MAX) {
        int r = s->io.read(s->io.ctx, (uint8_t *)buf, sizeof(buf));
        if (r > (int)sizeof(buf))
            r = -1;                         // a transport that broke its contract
        if (r < 0)
            fail(s, "the connection closed", NULL);
        if (r <= 0)
            break;
        got += (size_t)r;
        size_t used = smtp_reply_feed(&s->r, buf, (size_t)r);
        if (s->r.failed) {
            fail(s, "the server's reply can't be read", s->r.why);
            break;
        }
        unsigned code = smtp_reply_take(&s->r);
        if (!code)
            continue;                       // part of a reply: all of it used
        // Nothing is owed to us but one reply at a time. After the last one this, with
        // tls_start_tls()'s look at what hasn't been read, keeps text put in on the way out of
        // the TLS session.
        if (used < (size_t)r) {
            fail(s, "the server sent more than its answer before TLS began", NULL);
            break;
        }
        on_reply(s, code);
        flush(s);
    }
    return s->st;
}

const char *starttls_error(const starttls_t *s) {
    return s->st == STARTTLS_FAILED ? s->error : "";
}
