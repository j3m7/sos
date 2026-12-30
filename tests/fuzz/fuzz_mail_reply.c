// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/reply.c and reply_mark.c with any bytes as a stored message's header fields, its
// rendered text and a reply mark (docs/design/email-send.md §8). Input: [flags][limit][piece]
// then NUL-separated: From, Reply-To, To, Cc, Subject, Date, Message-ID, References, the quoted
// text, a mark. Checked:
//   - the head always parses as a draft (draft.c), unless it has no recipient at all: someone
//     else's header can't make mail reply write a draft that mail send refuses, nor a field it
//     didn't mean (only To, Cc, Bcc, Subject, In-Reply-To, References), nor more than 20
//     recipients; every recipient passes draft_addr_ok(); In-Reply-To is info.message_id;
//   - with -a no recipient is one of self; recipients are unique (any case);
//   - the quote fed in pieces is the quote fed whole, stays within its limit, and with the head
//     still parses as a draft (UTF-8, no control bytes); every line starts with '>';
//   - a mark that parses formats back to exactly its bytes, and one that formats parses back.

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "proto/draft.h"
#include "proto/reply.h"

#include "fuzz.h"

static draft_t d;
static draft_rcpt_t rcpt[DRAFT_RCPT_MAX];
static char head[MAIL_REPLY_HEAD_MAX];
static char qa[1 << 16], qb[1 << 16];
static size_t qa_len, qb_len;

static void no_body(void *ctx, const char *data, size_t n, bool eol) {
    (void)ctx, (void)data, (void)n, (void)eol;
}

static void into_a(void *ctx, const char *data, size_t n) {
    (void)ctx;
    if (qa_len + n > sizeof(qa))
        abort();
    memcpy(qa + qa_len, data, n);
    qa_len += n;
}

static void into_b(void *ctx, const char *data, size_t n) {
    (void)ctx;
    if (qb_len + n > sizeof(qb))
        abort();
    memcpy(qb + qb_len, data, n);
    qb_len += n;
}

// The next NUL-ended piece of the input (the rest if no NUL), as a C string.
static const char *next(const uint8_t **data, size_t *size, char *buf, size_t cap) {
    const uint8_t *nul = memchr(*data, 0, *size);
    size_t n = nul ? (size_t)(nul - *data) : *size;
    size_t k = n < cap - 1 ? n : cap - 1;
    memcpy(buf, *data, k);
    buf[k] = '\0';
    *data += n + (nul ? 1 : 0);
    *size -= n + (nul ? 1 : 0);
    return buf;
}

static bool is_self(const mail_reply_src_t *s, const char *addr) {
    return (s->self[0] && !strcasecmp(s->self[0], addr)) ||
           (s->self[1] && !strcasecmp(s->self[1], addr));
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    uint8_t flags = fuzz_byte(&data, &size);
    size_t limit = 128 + (size_t)fuzz_byte(&data, &size) * 16;
    size_t piece = 1 + fuzz_byte(&data, &size) % 32;
    static char f[8][4096], text[16384], mark[1024];
    mail_reply_src_t src = {0};
    const char **fields[] = {&src.from, &src.reply_to, &src.to, &src.cc,
                             &src.subject, &src.date, &src.message_id, &src.references};
    for (int i = 0; i < 8; i++)
        *fields[i] = next(&data, &size, f[i], sizeof(f[i]));
    next(&data, &size, text, sizeof(text));
    size_t text_len = strlen(text);
    next(&data, &size, mark, sizeof(mark));
    src.all = flags & 1;
    if (flags & 2)
        src.self[0] = "me@example.org";
    if (flags & 4)
        src.self[1] = "Ana@Example.com";

    static mail_reply_info_t info;
    size_t n = mail_reply_head(&src, head, sizeof(head), &info);
    if (n == 0 || n != strlen(head))
        abort();
    draft_init(&d, rcpt, DRAFT_RCPT_MAX, no_body, NULL);
    bool ok = draft_feed(&d, head, n) && draft_end(&d);
    if (!ok && (info.taken > 0 || strcmp(d.error, "no recipient (To, Cc or Bcc)") != 0))
        abort();
    if (ok) {
        if (d.nrcpt != info.taken || d.nrcpt > DRAFT_RCPT_MAX)
            abort();
        for (unsigned i = 0; i < d.nrcpt; i++) {
            if (!draft_addr_ok(d.rcpt[i].addr, strlen(d.rcpt[i].addr)) || d.rcpt[i].kind == DRAFT_BCC)
                abort();
            if (src.all && d.rcpt[i].kind == DRAFT_CC && is_self(&src, d.rcpt[i].addr))
                abort();
            for (unsigned k = 0; k < i; k++)
                if (!strcasecmp(d.rcpt[i].addr, d.rcpt[k].addr))
                    abort();
        }
        if (strcmp(d.in_reply_to, info.message_id) != 0)
            abort();
    }

    // The quote: whole and in pieces, the same; within the limit; a draft body with the head.
    mail_quote_t q;
    qa_len = qb_len = 0;
    mail_quote_init(&q, limit, into_a, NULL);
    mail_quote_feed(&q, text, text_len);
    bool cut_a = mail_quote_end(&q);
    mail_quote_init(&q, limit, into_b, NULL);
    for (size_t i = 0; i < text_len; i += piece)
        mail_quote_feed(&q, text + i, text_len - i < piece ? text_len - i : piece);
    bool cut_b = mail_quote_end(&q);
    if (cut_a != cut_b || qa_len != qb_len || memcmp(qa, qb, qa_len) != 0 || qa_len > limit)
        abort();
    for (size_t i = 0; i < qa_len; i++)
        if ((i == 0 || qa[i - 1] == '\n') && qa[i] != '>')
            abort();
    if (qa_len && qa[qa_len - 1] != '\n')
        abort();
    if (ok) {
        // Valid UTF-8 in, a valid draft out: the draft refuses bad UTF-8 itself, so only a
        // quote of text the render could have written (valid UTF-8) must pass.
        draft_t t;
        draft_rcpt_t to[2];
        draft_init(&t, to, 2, no_body, NULL);
        bool utf8 = draft_feed(&t, "To: a@b.cd\n\n", 12) && draft_feed(&t, text, text_len) &&
                    draft_end(&t);
        draft_init(&d, rcpt, DRAFT_RCPT_MAX, no_body, NULL);
        if (utf8 && !(draft_feed(&d, head, n) && draft_feed(&d, qa, qa_len) && draft_end(&d)))
            abort();
    }

    // The mark.
    static mail_reply_mark_t m, m2;
    static char back[MAIL_REPLY_MARK_MAX];
    size_t mlen = strlen(mark);
    if (mail_reply_mark_parse(mark, mlen, &m)) {
        size_t k = mail_reply_mark_format(&m, back, sizeof(back));
        if (k != mlen || memcmp(back, mark, k) != 0)
            abort();
    }
    // One made from the input's pieces: formats only if valid, and then parses back the same.
    memset(&m, 0, sizeof(m));
    memcpy(m.folder, f[0], strnlen(f[0], sizeof(m.folder) - 1));            // cut to fit
    memcpy(m.message_id, f[6], strnlen(f[6], sizeof(m.message_id) - 1));
    m.uid = flags;
    m.uidvalidity = (uint32_t)limit;
    size_t k = mail_reply_mark_format(&m, back, sizeof(back));
    if (k && (!mail_reply_mark_parse(back, k, &m2) || memcmp(&m, &m2, sizeof(m)) != 0))
        abort();
    return 0;
}
