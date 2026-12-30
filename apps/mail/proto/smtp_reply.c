// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// SMTP replies (see smtp_reply.h).

#include "proto/smtp_reply.h"

#include <string.h>

void smtp_reply_init(smtp_reply_t *r, smtp_line_fn fn, void *ctx) {
    memset(r, 0, sizeof(*r));
    r->line_fn = fn;
    r->ctx = ctx;
}

static void bad(smtp_reply_t *r, const char *why) {
    if (!r->failed) {
        r->failed = true;
        r->why = why;
    }
}

static void keep(char *out, size_t cap, const char *in, size_t n) {
    size_t i = 0;
    for (; i < n && i + 1 < cap; i++)
        out[i] = (in[i] >= ' ' && in[i] <= '~') ? in[i] : '?';
    out[i] = '\0';
}

// A whole line (without its line end): "ddd", "ddd text", "ddd-text".
static void line_end(smtp_reply_t *r) {
    const char *l = r->line;
    size_t n = r->len;
    r->len = 0;
    if (n < 3 || l[0] < '2' || l[0] > '5' || l[1] < '0' || l[1] > '9' || l[2] < '0' || l[2] > '9') {
        bad(r, "a reply line without its code");
        return;
    }
    if (n > 3 && l[3] != ' ' && l[3] != '-') {
        bad(r, "a reply code not followed by a space or '-'");
        return;
    }
    unsigned code = (unsigned)(l[0] - '0') * 100 + (unsigned)(l[1] - '0') * 10 + (unsigned)(l[2] - '0');
    if (r->lines && code != r->code) {
        bad(r, "a reply whose lines have different codes");
        return;
    }
    if (++r->lines > SMTP_REPLY_LINES) {
        bad(r, "a reply with too many lines");
        return;
    }
    bool last = n == 3 || l[3] == ' ';
    const char *text = n > 4 ? l + 4 : "";
    size_t tlen = n > 4 ? n - 4 : 0;
    if (r->lines == 1) {
        r->code = code;
        keep(r->text, sizeof(r->text), text, tlen);
    }
    if (r->line_fn) {
        char shown[SMTP_LINE_MAX];
        keep(shown, sizeof(shown), text, tlen);
        r->line_fn(r->ctx, code, shown, last);
    }
    if (last)
        r->complete = true;
}

size_t smtp_reply_feed(smtp_reply_t *r, const char *data, size_t n) {
    size_t i = 0;
    while (i < n && !r->failed && !r->complete) {
        char c = data[i++];
        if (c == '\n') {
            if (r->len && r->line[r->len - 1] == '\r')
                r->len--;
            line_end(r);
            continue;
        }
        // Room for the line and its CRLF within SMTP_LINE_MAX.
        if (r->len + 2 >= SMTP_LINE_MAX && !(c == '\r' && r->len + 1 < SMTP_LINE_MAX)) {
            bad(r, "a reply line too long");
            break;
        }
        r->line[r->len++] = c;
    }
    return i;
}

unsigned smtp_reply_take(smtp_reply_t *r) {
    if (!r->complete || r->failed)
        return 0;
    unsigned code = r->code;
    r->complete = false;
    r->lines = 0;
    r->len = 0;
    return code;
}
