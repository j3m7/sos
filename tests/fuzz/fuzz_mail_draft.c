// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/draft.c with any bytes as a draft (anything that can write /var/mail can write one:
// docs/design/email-send.md §3, §7). Input: [piece size][the draft...]. Fed whole and in pieces;
// checked:
//   - the same outcome, error, recipients, subject, ids and body either way;
//   - what parses can't splice a header line or an SMTP command: every address passes
//     draft_addr_ok() and holds no CR, LF, NUL, space, '<' or '>'; display names, the subject and
//     the ids hold no CR, LF or other control character; at most 20 recipients;
//   - the body handed on has no CR, its length is body_len, and it stops at the caps;
//   - the message built from it (message.c) has only the builder's own header fields, one per
//     line or folded with CRLF SP, no Bcc address in the headers, no line over 998 (76 in a
//     quoted-printable body), only CRLF line ends and printable ASCII in the headers, and ends
//     in CRLF; and a second parse of the same bytes agrees with the first.

#include <stdlib.h>
#include <string.h>

#include "proto/draft.h"
#include "proto/message.h"

#include "fuzz.h"

typedef struct {
    char *buf;
    size_t len, cap;
} sink_t;

static void on_body(void *ctx, const char *data, size_t n, bool eol) {
    sink_t *s = ctx;
    if (s->len + n + 1 > s->cap)
        abort();                            // more than the cap ever lets through
    memcpy(s->buf + s->len, data, n);
    s->len += n;
    if (eol)
        s->buf[s->len++] = '\n';
}

static bool no_controls(const char *s) {
    for (; *s; s++)
        if ((unsigned char)*s < 0x20 || *s == 0x7f)
            return false;
    return true;
}

static draft_t whole, cut, again;
static draft_rcpt_t whole_to[DRAFT_RCPT_MAX], cut_to[DRAFT_RCPT_MAX], again_to[DRAFT_RCPT_MAX];
static char msg[DRAFT_BODY_MAX * 3 + 65536];
static size_t msg_len;

static void collect(void *ctx, const char *s, size_t n) {
    (void)ctx;
    if (msg_len + n > sizeof(msg))
        abort();
    memcpy(msg + msg_len, s, n);
    msg_len += n;
}

static bool known_field(const char *l, size_t n) {
    static const char *const names[] = {
        "Date: ", "From: ", "To: ", "Cc: ", "Subject: ", "Message-ID: ", "In-Reply-To: ",
        "References: ", "MIME-Version: ", "Content-Type: ", "Content-Transfer-Encoding: ",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (n >= strlen(names[i]) && !memcmp(l, names[i], strlen(names[i])))
            return true;
    return false;
}

// No Bcc address in a To or Cc line, unless a To/Cc address holds it anyway (b@x.com in ab@x.com).
static void bcc_absent(const char *l, size_t n) {
    for (unsigned r = 0; r < whole.nrcpt; r++) {
        const char *bcc = whole.rcpt[r].addr;
        if (whole.rcpt[r].kind != DRAFT_BCC || !memmem(l, n, bcc, strlen(bcc)))
            continue;
        bool shown = false;
        for (unsigned k = 0; k < whole.nrcpt && !shown; k++)
            shown = whole.rcpt[k].kind != DRAFT_BCC &&
                    (strstr(whole.rcpt[k].addr, bcc) || strstr(whole.rcpt[k].name, bcc));
        if (!shown)
            abort();                        // a Bcc address in the headers
    }
}

static void check_message(const uint8_t *data, size_t size) {
    static mail_msg_t m;
    mail_msg_opts_t o = {.from = "me@example.com", .date = 1796013492};
    msg_len = 0;
    if (!mail_msg_begin(&m, &o, &whole, collect, NULL))
        return;                             // a name or subject that doesn't fit: refused
    draft_init(&again, again_to, DRAFT_RCPT_MAX, mail_msg_body, &m);
    if (!draft_feed(&again, (const char *)data, size) || !draft_end(&again) ||
        !mail_draft_same(&whole, &again))
        abort();
    mail_msg_end(&m);
    if (msg_len < 2 || memcmp(msg + msg_len - 2, "\r\n", 2))
        abort();
    bool body = false, in_addrs = false;   // in a To or Cc field (its lines)
    size_t i = 0;
    while (i < msg_len) {
        const char *l = msg + i;
        const char *cr = memchr(l, '\r', msg_len - i);
        if (!cr || cr + 1 >= msg + msg_len || cr[1] != '\n')
            abort();                        // every line ends in CRLF
        size_t n = (size_t)(cr - l);
        if (memchr(l, '\n', n) || n > 998 || (body && m.qp && n > MIME_QP_LINE))
            abort();
        if (!body) {
            if (n == 0) {
                body = true;
            } else {
                if (!(l[0] == ' ' || known_field(l, n)))
                    abort();                // a field the builder didn't write
                for (size_t k = 0; k < n; k++)
                    if ((unsigned char)l[k] < 0x20 || (unsigned char)l[k] > 0x7e)
                        abort();
                if (l[0] != ' ')
                    in_addrs = !memcmp(l, "To: ", 4) || !memcmp(l, "Cc: ", 4);
                if (in_addrs)
                    bcc_absent(l, n);
            }
        }
        i += n + 2;
    }
    if (!body)
        abort();
}

static char body_a[DRAFT_BODY_MAX + 2], body_b[DRAFT_BODY_MAX + 2];

static bool run(draft_t *d, draft_rcpt_t *to, sink_t *s, const uint8_t *data, size_t size,
                size_t piece) {
    draft_init(d, to, DRAFT_RCPT_MAX, on_body, s);
    size_t i = 0;
    while (i < size) {
        size_t k = size - i < piece ? size - i : piece;
        if (!draft_feed(d, (const char *)data + i, k))
            return false;
        i += k;
    }
    return draft_end(d);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    size_t piece = 1 + fuzz_byte(&data, &size) % 64;
    sink_t a = {body_a, 0, sizeof(body_a)}, b = {body_b, 0, sizeof(body_b)};
    bool ok = run(&whole, whole_to, &a, data, size, size ? size : 1);
    bool ok2 = run(&cut, cut_to, &b, data, size, piece);
    if (ok != ok2 || strcmp(whole.error, cut.error) || whole.error_line != cut.error_line)
        abort();
    if (!ok)
        return 0;
    if (whole.nrcpt != cut.nrcpt || whole.nrcpt == 0 || whole.nrcpt > DRAFT_RCPT_MAX ||
        memcmp(whole.rcpt, cut.rcpt, sizeof(whole.rcpt[0]) * whole.nrcpt) ||
        strcmp(whole.subject, cut.subject) || strcmp(whole.references, cut.references) ||
        strcmp(whole.in_reply_to, cut.in_reply_to) || a.len != b.len ||
        memcmp(body_a, body_b, a.len))
        abort();
    for (unsigned i = 0; i < whole.nrcpt; i++) {
        const char *addr = whole.rcpt[i].addr;
        if (!draft_addr_ok(addr, strlen(addr)) || strpbrk(addr, "\r\n <>") ||
            !no_controls(whole.rcpt[i].name) || strpbrk(whole.rcpt[i].name, "<>\",;\\"))
            abort();
    }
    if (!no_controls(whole.subject) || !no_controls(whole.references) ||
        !no_controls(whole.in_reply_to))
        abort();
    if (a.len != whole.body_len || memchr(body_a, '\r', a.len) || a.len > DRAFT_BODY_MAX)
        abort();
    check_message(data, size);
    return 0;
}
