// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A small SMTP submission server for host tests (see smtp_fake_server.h).

#define _GNU_SOURCE
#include "smtp_fake_server.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

static void say(fake_smtp_t *f, const char *text) {
    size_t n = strlen(text);
    if (f->out_len + n <= sizeof(f->out)) {
        memcpy(f->out + f->out_len, text, n);
        f->out_len += n;
    }
}

void fake_smtp_init(fake_smtp_t *f) {
    memset(f, 0, sizeof(*f));
    f->auth = FAKE_SMTP_PLAIN | FAKE_SMTP_LOGIN;
    f->size = 10485760;
    f->refuse_rcpt = -1;
    f->data_code = 354;
    f->dot_code = 250;
    f->user = "me@example.com";
    f->password = "secret pw";
    say(f, "220 fake.example ESMTP ready\r\n");
}

static size_t b64_decode(const char *in, uint8_t *out, size_t cap) {
    static const char a[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint32_t v = 0;
    unsigned bits = 0;
    size_t n = 0;
    for (; *in && *in != '='; in++) {
        const char *p = strchr(a, *in);
        if (!p)
            return 0;
        v = v << 6 | (uint32_t)(p - a);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n < cap)
                out[n++] = (uint8_t)(v >> bits);
        }
    }
    return n;
}

static bool plain_ok(fake_smtp_t *f, const char *b64) {
    uint8_t buf[512];
    size_t n = b64_decode(b64, buf, sizeof(buf));
    char want[512];
    int k = snprintf(want, sizeof(want), "%c%s%c%s", 0, f->user, 0, f->password);
    return k > 0 && (size_t)k == n && !memcmp(buf, want, n);
}

static bool decoded_is(const char *b64, const char *want) {
    uint8_t buf[512];
    size_t n = b64_decode(b64, buf, sizeof(buf));
    return n == strlen(want) && !memcmp(buf, want, n);
}

static void logline(fake_smtp_t *f, const char *l) {
    int n = snprintf(f->log + f->log_len, sizeof(f->log) - f->log_len, "%s\n", l);
    if (n > 0 && f->log_len + (size_t)n < sizeof(f->log))
        f->log_len += (size_t)n;
}

static void data_line(fake_smtp_t *f, const char *l, size_t n) {
    if (n == 1 && l[0] == '.') {
        f->in_data = false;
        f->messages++;
        if (f->close_after_dot)
            f->closed = true;
        else if (!f->silent_after_dot) {
            char r[64];
            snprintf(r, sizeof(r), "%u %s\r\n", f->dot_code,
                     f->dot_code == 250 ? "2.0.0 OK queued as Q123" : "5.7.1 rejected");
            say(f, r);
        }
        return;
    }
    if (n && l[0] == '.') {             // un-dot-stuff
        l++;
        n--;
    }
    if (f->data_len + n + 2 <= sizeof(f->data)) {
        memcpy(f->data + f->data_len, l, n);
        memcpy(f->data + f->data_len + n, "\r\n", 2);
        f->data_len += n + 2;
    }
    if (f->talk_in_data && f->data_len > 0) {
        f->talk_in_data = false;
        say(f, "554 5.0.0 no thanks\r\n");
    }
}

static void command(fake_smtp_t *f, char *l) {
    if (f->login_step == 1) {
        logline(f, l);
        f->login_user_ok = decoded_is(l, f->user);
        f->login_step = 2;
        say(f, "334 UGFzc3dvcmQ6\r\n");
        return;
    }
    if (f->login_step == 2) {
        logline(f, l);
        f->login_step = 0;
        say(f, f->login_user_ok && decoded_is(l, f->password) ? "235 2.7.0 OK\r\n"
                                                                : "535 5.7.8 bad credentials\r\n");
        return;
    }
    logline(f, l);
    if (!strncasecmp(l, "EHLO ", 5)) {
        if (f->refuse_literal && l[5] == '[') {
            say(f, "501 5.5.4 a real name, please\r\n");
            return;
        }
        say(f, "250-fake.example hello\r\n");
        if (f->size) {
            char r[48];
            snprintf(r, sizeof(r), "250-SIZE %u\r\n", (unsigned)f->size);
            say(f, r);
        }
        if (f->auth) {
            say(f, "250-AUTH");
            if (f->auth & FAKE_SMTP_PLAIN)
                say(f, " PLAIN");
            if (f->auth & FAKE_SMTP_LOGIN)
                say(f, " LOGIN");
            say(f, "\r\n");
        }
        say(f, "250 8BITMIME\r\n");
    } else if (!strncasecmp(l, "AUTH PLAIN ", 11)) {
        say(f, (f->auth & FAKE_SMTP_PLAIN) && plain_ok(f, l + 11) ? "235 2.7.0 OK\r\n"
                                                                   : "535 5.7.8 bad credentials\r\n");
    } else if (!strcasecmp(l, "AUTH LOGIN") && (f->auth & FAKE_SMTP_LOGIN)) {
        f->login_step = 1;
        say(f, "334 VXNlcm5hbWU6\r\n");
    } else if (!strncasecmp(l, "MAIL FROM:", 10)) {
        f->rcpts = 0;
        say(f, f->refuse_mail ? "550 5.7.1 not you\r\n" : "250 2.1.0 OK\r\n");
    } else if (!strncasecmp(l, "RCPT TO:", 8)) {
        say(f, (int)f->rcpts++ == f->refuse_rcpt ? "550 5.1.1 no such user\r\n" : "250 2.1.5 OK\r\n");
    } else if (!strcasecmp(l, "DATA")) {
        char r[48];
        snprintf(r, sizeof(r), "%u go ahead\r\n", f->data_code);
        say(f, r);
        if (f->data_code == 354) {
            f->in_data = true;
            f->data_len = 0;
        }
    } else if (!strcasecmp(l, "RSET")) {
        say(f, "250 2.0.0 reset\r\n");
    } else if (!strcasecmp(l, "QUIT")) {
        say(f, "221 2.0.0 bye\r\n");
        f->closed = true;
    } else {
        say(f, "500 5.5.2 what?\r\n");
    }
}

static int fs_read(void *ctx, uint8_t *buf, size_t cap) {
    fake_smtp_t *f = ctx;
    size_t left = f->out_len - f->out_pos;
    if (left == 0) {
        f->out_len = f->out_pos = 0;
        return f->closed ? -1 : 0;
    }
    size_t n = left < cap ? left : cap;
    if (f->chunk && n > f->chunk)
        n = f->chunk;
    memcpy(buf, f->out + f->out_pos, n);
    f->out_pos += n;
    return (int)n;
}

static int fs_write(void *ctx, const uint8_t *buf, size_t n) {
    fake_smtp_t *f = ctx;
    if (f->closed)
        return -1;
    if (f->wchunk && n > f->wchunk)
        n = f->wchunk;
    for (size_t i = 0; i < n; i++) {
        char c = (char)buf[i];
        if (c == '\n') {
            size_t k = f->line_len;
            if (k && f->line[k - 1] == '\r')
                k--;
            f->line[k] = '\0';
            if (f->in_data)
                data_line(f, f->line, k);
            else
                command(f, f->line);
            f->line_len = 0;
        } else if (f->line_len + 1 < sizeof(f->line)) {
            f->line[f->line_len++] = c;
        }
    }
    return (int)n;
}

mail_io_t fake_smtp_io(fake_smtp_t *f) {
    mail_io_t io = {fs_read, fs_write, f};
    return io;
}
