// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The message mail send builds (see message.h).

#include "proto/message.h"

#include <stdio.h>
#include <string.h>

#include "time/timeconv.h"

#define LINE_7BIT_MAX 998

static void put(mail_msg_t *m, const char *s) {
    m->w(m->ctx, s, strlen(s));
}

static void putn(mail_msg_t *m, const char *s, size_t n) {
    m->w(m->ctx, s, n);
}

void mail_msg_date(int64_t t, int32_t utc_offset, char *out, size_t cap) {
    static const char days[7][4] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char months[12][4] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                       "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    if (utc_offset % 60 || utc_offset <= -86400 || utc_offset >= 86400)
        utc_offset = 0;
    int32_t m = utc_offset < 0 ? -utc_offset / 60 : utc_offset / 60;
    timeconv_cal_t c;
    timeconv_to_cal(t + utc_offset, &c);
    snprintf(out, cap, "%s, %02d %s %04d %02d:%02d:%02d %c%02d%02d", days[c.wday % 7], c.day,
             months[(c.month - 1) % 12], c.year, c.hour, c.min, c.sec,
             utc_offset < 0 ? '-' : '+', (int)(m / 60), (int)(m % 60));
}

// "To: " or "Cc: " and the draft's addresses of that kind, one per line after the first.
static bool addresses(mail_msg_t *m, const draft_t *d, draft_kind_t kind, const char *field) {
    bool any = false;
    for (unsigned i = 0; i < d->nrcpt; i++) {
        const draft_rcpt_t *r = &d->rcpt[i];
        if (r->kind != kind)
            continue;
        put(m, any ? ",\r\n " : field);
        size_t col = any ? 1 : strlen(field);
        if (r->name[0]) {
            char name[640];
            if (!mime_name_encode(r->name, strlen(r->name), col, name, sizeof(name))) {
                snprintf(m->error, sizeof(m->error), "a display name can't be encoded");
                return false;
            }
            put(m, name);
            put(m, " <");
            put(m, r->addr);
            put(m, ">");
        } else {
            put(m, r->addr);
        }
        any = true;
    }
    if (any)
        put(m, "\r\n");
    return true;
}

// In-Reply-To or References: one message id per line.
static void ids(mail_msg_t *m, const char *field, const char *v) {
    if (!v[0])
        return;
    put(m, field);
    bool first = true;
    while (*v) {
        while (*v == ' ')
            v++;
        if (!*v)
            break;
        const char *end = strchr(v, '>');
        size_t n = end ? (size_t)(end - v) + 1 : strlen(v);
        if (!first)
            put(m, "\r\n ");
        putn(m, v, n);
        first = false;
        v += n;
    }
    put(m, "\r\n");
}

bool mail_msg_begin(mail_msg_t *m, const mail_msg_opts_t *o, const draft_t *d,
                    mail_msg_write_fn w, void *ctx) {
    memset(m, 0, sizeof(*m));
    m->w = w;
    m->ctx = ctx;
    if (!o->from || !draft_addr_ok(o->from, strlen(o->from))) {
        snprintf(m->error, sizeof(m->error), "the account's From address isn't one this sends from");
        return false;
    }
    const char *domain = strrchr(o->from, '@') + 1;
    static const char hex[] = "0123456789abcdef";
    char id[33];
    for (int i = 0; i < 16; i++) {
        id[2 * i] = hex[o->random[i] >> 4];
        id[2 * i + 1] = hex[o->random[i] & 15];
    }
    id[32] = '\0';
    snprintf(m->message_id, sizeof(m->message_id), "<%s@%s>", id, domain);
    m->qp = !d->body_ascii || d->longest_line > LINE_7BIT_MAX;

    char date[40];
    mail_msg_date(o->date, o->utc_offset, date, sizeof(date));
    put(m, "Date: ");
    put(m, date);
    put(m, "\r\nFrom: ");
    put(m, o->from);
    put(m, "\r\n");
    if (!addresses(m, d, DRAFT_TO, "To: ") || !addresses(m, d, DRAFT_CC, "Cc: "))
        return false;
    if (d->subject[0]) {
        put(m, "Subject: ");
        size_t n = strlen(d->subject);
        if (mime_hdr_plain(d->subject, n)) {
            put(m, d->subject);
        } else {
            char enc[512];                  // 200 bytes as words: at most ~380
            if (!mime_2047_encode(d->subject, n, 9, enc, sizeof(enc))) {
                snprintf(m->error, sizeof(m->error), "the subject can't be encoded");
                return false;
            }
            put(m, enc);
        }
        put(m, "\r\n");
    }
    put(m, "Message-ID: ");
    put(m, m->message_id);
    put(m, "\r\n");
    ids(m, "In-Reply-To: ", d->in_reply_to);
    ids(m, "References: ", d->references);
    put(m, "MIME-Version: 1.0\r\nContent-Type: text/plain; charset=UTF-8\r\n"
           "Content-Transfer-Encoding: ");
    put(m, m->qp ? "quoted-printable" : "7bit");
    put(m, "\r\n\r\n");
    mime_qp_enc_init(&m->q, w, ctx);
    return true;
}

void mail_msg_body(void *ctx, const char *data, size_t n, bool eol) {
    mail_msg_t *m = ctx;
    if (m->qp) {
        mime_qp_enc_feed(&m->q, data, n, eol);
    } else {
        putn(m, data, n);
        if (eol)
            put(m, "\r\n");
    }
    if (n || eol)
        m->mid_line = !eol;
}

void mail_msg_end(mail_msg_t *m) {
    if (m->qp)
        mime_qp_enc_end(&m->q);
    if (m->mid_line)
        put(m, "\r\n");
    m->mid_line = false;
}

bool mail_draft_same(const draft_t *a, const draft_t *b) {
    if (a->nrcpt != b->nrcpt || strcmp(a->subject, b->subject) ||
        strcmp(a->in_reply_to, b->in_reply_to) || strcmp(a->references, b->references) ||
        a->body_len != b->body_len || a->body_ascii != b->body_ascii ||
        a->longest_line != b->longest_line)
        return false;
    for (unsigned i = 0; i < a->nrcpt; i++)
        if (strcmp(a->rcpt[i].addr, b->rcpt[i].addr) || strcmp(a->rcpt[i].name, b->rcpt[i].name) ||
            a->rcpt[i].kind != b->rcpt[i].kind)
            return false;
    return true;
}
