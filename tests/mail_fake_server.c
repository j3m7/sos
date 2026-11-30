// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The fake IMAP server of mail_fake_server.h.

#include "mail_fake_server.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mail/imap.h"

static void put(fake_imap_t *s, const void *data, size_t n) {
    if (s->closed)
        return;
    if (s->out_max && s->in_len + n > s->out_max) {     // too much for this connection: it drops
        s->closed = true;
        return;
    }
    if (s->in_len + n > s->in_cap) {
        size_t cap = s->in_cap ? s->in_cap : 4096;
        while (cap < s->in_len + n)
            cap *= 2;
        uint8_t *p = realloc(s->in, cap);
        if (!p)
            abort();
        s->in = p;
        s->in_cap = cap;
    }
    memcpy(s->in + s->in_len, data, n);
    s->in_len += n;
}

static void say(fake_imap_t *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void say(fake_imap_t *s, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    put(s, buf, (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
    if (s->drop_after) {
        s->drop_after--;
        if (!s->drop_after)
            s->closed = true;
    }
}

static void fill(fake_imap_t *s, char c, size_t n) {
    char buf[256];
    memset(buf, c, sizeof(buf));
    while (n) {
        size_t k = n < sizeof(buf) ? n : sizeof(buf);
        put(s, buf, k);
        n -= k;
    }
}

void fake_imap_init(fake_imap_t *s) {
    memset(s, 0, sizeof(*s));
    s->uidvalidity = 1000;
}

void fake_imap_free(fake_imap_t *s) {
    free(s->in);
    s->in = NULL;
    s->in_cap = s->in_len = s->in_pos = 0;
}

void fake_imap_connect(fake_imap_t *s) {
    s->selected = false;
    s->in_len = s->in_pos = s->line_len = 0;
    s->closed = false;
    s->commands = 0;
    s->drop_after = 0;
    s->list_expunges = 0;
    say(s, "* OK [CAPABILITY IMAP4rev1 SASL-IR AUTH=PLAIN] hi\r\n");
}

void fake_imap_add(fake_imap_t *s, uint32_t uid, unsigned flags, const char *subject) {
    if (s->n >= FAKE_IMAP_MSGS_MAX)
        return;
    fake_msg_t *m = &s->msgs[s->n++];
    m->uid = uid;
    m->flags = flags;
    snprintf(m->text, sizeof(m->text),
             "Subject: %s\r\nFrom: a@example.com\r\n\r\nBody of %u, long enough to see.\r\n",
             subject, (unsigned)uid);
    m->size = (uint32_t)strlen(m->text);
}

void fake_imap_add_sized(fake_imap_t *s, uint32_t uid, unsigned flags, uint32_t size) {
    if (s->n >= FAKE_IMAP_MSGS_MAX)
        return;
    fake_msg_t *m = &s->msgs[s->n++];
    m->uid = uid;
    m->flags = flags;
    m->size = size;
    m->text[0] = '\0';
}

void fake_imap_drop(fake_imap_t *s, uint32_t uid) {
    for (unsigned i = 0; i < s->n; i++)
        if (s->msgs[i].uid == uid) {
            memmove(&s->msgs[i], &s->msgs[i + 1], (s->n - i - 1) * sizeof(s->msgs[0]));
            s->n--;
            return;
        }
}

// A generated message: a header, a blank line, then lines of filler, `size` bytes in all.
static size_t generated_header(const fake_msg_t *m, char *out, size_t cap) {
    int n = snprintf(out, cap, "Subject: m%u\r\nFrom: a@example.com\r\n\r\n", (unsigned)m->uid);
    return n < 0 ? 0 : (size_t)n;
}

const char *fake_imap_body(const fake_imap_t *s, unsigned i, char *buf, size_t *n) {
    const fake_msg_t *m = &s->msgs[i];
    if (m->text[0]) {
        *n = strlen(m->text);
        return m->text;
    }
    char head[96];
    size_t h = generated_header(m, head, sizeof(head));
    for (size_t k = 0; k < m->size; k++)
        buf[k] = k < h ? head[k] : (k % 72 == 70 ? '\r' : k % 72 == 71 ? '\n' : 'x');
    *n = m->size;
    return buf;
}

// The bytes a UID FETCH announces for the message: all of it, or the header with its blank line.
static size_t announced_len(const fake_msg_t *m, bool header) {
    if (m->text[0]) {
        size_t n = strlen(m->text);
        if (header) {
            const char *end = strstr(m->text, "\r\n\r\n");
            n = end ? (size_t)(end - m->text) + 4 : n;
        }
        return n;
    }
    char head[96];
    size_t h = generated_header(m, head, sizeof(head));
    return header ? (h < m->size ? h : m->size) : m->size;
}

static void put_body(fake_imap_t *s, const fake_msg_t *m, size_t n) {
    if (m->text[0]) {
        put(s, m->text, n);
        return;
    }
    char head[96];
    size_t h = generated_header(m, head, sizeof(head));
    put(s, head, n < h ? n : h);
    for (size_t k = h; k < n; k++) {
        char c = k % 72 == 70 ? '\r' : k % 72 == 71 ? '\n' : 'x';
        put(s, &c, 1);
    }
}

static const char *flags_text(unsigned f) {
    static char out[96];
    snprintf(out, sizeof(out), "%s%s%s%s%s", f & IMAP_FLAG_SEEN ? "\\Seen " : "",
             f & IMAP_FLAG_FLAGGED ? "\\Flagged " : "", f & IMAP_FLAG_ANSWERED ? "\\Answered " : "",
             f & IMAP_FLAG_DELETED ? "\\Deleted " : "", f & IMAP_FLAG_DRAFT ? "\\Draft" : "");
    size_t n = strlen(out);
    if (n && out[n - 1] == ' ')
        out[n - 1] = '\0';
    return out;
}

// The first message, expunged in the middle of an answer: its EXPUNGE, and gone from the list.
static void expunge_first(fake_imap_t *s) {
    if (!s->n)
        return;
    say(s, "* 1 EXPUNGE\r\n");
    memmove(&s->msgs[0], &s->msgs[1], (s->n - 1) * sizeof(s->msgs[0]));
    s->n--;
}

// A UID set ("1,3:5,9") holds uid?
static bool in_set(const char *set, uint32_t uid) {
    const char *p = set;
    while (*p && *p != ' ') {
        char *end;
        unsigned long a = strtoul(p, &end, 10), b = a;
        p = end;
        if (*p == ':') {
            b = strtoul(p + 1, &end, 10);
            p = end;
        }
        if (a > b) {
            unsigned long t = a;
            a = b;
            b = t;
        }
        if (uid >= a && uid <= b)
            return true;
        if (*p == ',')
            p++;
        else
            break;
    }
    return false;
}

// A folder argument: a quoted string (with \\ and \" escapes) or an atom, into out.
static const char *folder_arg(const char *p, char *out, size_t cap) {
    size_t o = 0;
    while (*p == ' ')
        p++;
    if (*p == '"') {
        for (p++; *p && *p != '"'; p++) {
            if (*p == '\\' && p[1])
                p++;
            if (o + 1 < cap)
                out[o++] = *p;
        }
        if (*p == '"')
            p++;
    } else {
        for (; *p && *p != ' '; p++)
            if (o + 1 < cap)
                out[o++] = *p;
    }
    out[o] = '\0';
    return p;
}

static unsigned flag_bits(const char *p) {
    unsigned f = 0;
    if (strstr(p, "\\Seen"))
        f |= IMAP_FLAG_SEEN;
    if (strstr(p, "\\Answered"))
        f |= IMAP_FLAG_ANSWERED;
    if (strstr(p, "\\Flagged"))
        f |= IMAP_FLAG_FLAGGED;
    if (strstr(p, "\\Deleted"))
        f |= IMAP_FLAG_DELETED;
    if (strstr(p, "\\Draft"))
        f |= IMAP_FLAG_DRAFT;
    return f;
}

// Remove message q (1-based), saying so.
static void expunge_at(fake_imap_t *s, unsigned q) {
    memmove(&s->msgs[q - 1], &s->msgs[q], (s->n - q) * sizeof(s->msgs[0]));
    s->n--;
    s->expunged++;
    say(s, "* %u EXPUNGE\r\n", q);
}

void fake_imap_answer(fake_imap_t *s, const char *line) {
    char tag[16], cmd[32];
    if (sscanf(line, "%15s %31s", tag, cmd) != 2)
        return;
    s->commands++;
    size_t ll = strlen(line);
    if (s->log_len + ll + 1 < sizeof(s->log)) {
        memcpy(s->log + s->log_len, line, ll);
        s->log[s->log_len + ll] = '\n';
        s->log_len += ll + 1;
        s->log[s->log_len] = '\0';
    }
    unsigned caps = s->caps ? s->caps : FAKE_CAP_MOVE | FAKE_CAP_UIDPLUS;
    if (caps & FAKE_CAP_NONE)
        caps = 0;
    const char *rest = line + strlen(tag) + 1 + strlen(cmd);
    unsigned lie = s->lie | (s->choose ? s->choose(s->choose_arg, cmd) : 0);
    if (lie & FAKE_DROP)
        s->drop_after = 1;
    if (lie & FAKE_JUNK)
        say(s, "* 3 RECENT\r\n* OK [ALERT] nothing\r\n* FLAGS (\\Seen \\Deleted)\r\n");
    if ((lie & FAKE_REFUSE) && strcmp(cmd, "LOGOUT")) {
        say(s, "%s NO not now\r\n", tag);
        return;
    }
    if (!strcmp(cmd, "AUTHENTICATE")) {
        say(s, "%s OK [CAPABILITY IMAP4rev1 LITERAL+%s%s] in\r\n", tag,
            (caps & FAKE_CAP_MOVE) ? " MOVE" : "", (caps & FAKE_CAP_UIDPLUS) ? " UIDPLUS" : "");
    } else if (!strcmp(cmd, "EXAMINE") || !strcmp(cmd, "SELECT")) {
        s->selected = !strcmp(cmd, "SELECT");
        uint32_t next = s->n ? s->msgs[s->n - 1].uid + 1 : 1;
        if (!(lie & FAKE_NO_EXISTS))
            say(s, "* %u EXISTS\r\n", s->n);
        if (!(lie & FAKE_NO_UIDVALID))
            say(s, "* OK [UIDVALIDITY %u] ok\r\n", (unsigned)s->uidvalidity);
        say(s, "* OK [UIDNEXT %u] ok\r\n%s OK [%s] done\r\n", (unsigned)next, tag,
            s->selected ? "READ-WRITE" : "READ-ONLY");
    } else if (!strcmp(cmd, "FETCH")) {
        unsigned from = (unsigned)atoi(rest);
        for (unsigned q = from; q >= 1 && q <= s->n; q++) {
            if ((lie & FAKE_EXPUNGE) && q == from + 1 && s->n) {
                expunge_first(s);
                s->list_expunges++;
            }
            if (q > s->n)
                break;
            say(s, "* %u FETCH (UID %u FLAGS (%s) RFC822.SIZE %u)\r\n", q,
                (unsigned)s->msgs[q - 1].uid, flags_text(s->msgs[q - 1].flags),
                (unsigned)s->msgs[q - 1].size);
        }
        say(s, "%s OK done\r\n", tag);
    } else if (!strcmp(cmd, "UID") && strncmp(rest, " FETCH ", 7) != 0) {
        char sub[16] = "", set[1100] = "";
        sscanf(rest, " %15s %1099s", sub, set);
        const char *after = strstr(rest, set) + strlen(set);
        if (!s->selected || (!strcmp(sub, "MOVE") && !(caps & FAKE_CAP_MOVE)) ||
            (!strcmp(sub, "EXPUNGE") && !(caps & FAKE_CAP_UIDPLUS))) {
            say(s, "%s BAD not here\r\n", tag);
        } else if (!strcmp(sub, "STORE")) {
            bool add = strstr(after, "+FLAGS") != NULL;
            unsigned f = flag_bits(after);
            for (unsigned q = 1; q <= s->n; q++)
                if (in_set(set, s->msgs[q - 1].uid)) {
                    if (add)
                        s->msgs[q - 1].flags |= f;
                    else
                        s->msgs[q - 1].flags &= ~f;
                    say(s, "* %u FETCH (UID %u FLAGS (%s))\r\n", q,
                        (unsigned)s->msgs[q - 1].uid, flags_text(s->msgs[q - 1].flags));
                }
            say(s, "%s OK stored\r\n", tag);
        } else if (!strcmp(sub, "MOVE") || !strcmp(sub, "COPY")) {
            char to[128];
            folder_arg(after, to, sizeof(to));
            bool move = !strcmp(sub, "MOVE");
            for (unsigned q = 1; q <= s->n;) {
                if (!in_set(set, s->msgs[q - 1].uid)) {
                    q++;
                    continue;
                }
                if (s->nops < FAKE_IMAP_OPS_MAX) {
                    s->ops[s->nops].uid = s->msgs[q - 1].uid;
                    s->ops[s->nops].copy = !move;
                    snprintf(s->ops[s->nops].to, sizeof(s->ops[0].to), "%s", to);
                    s->nops++;
                }
                if (move)
                    expunge_at(s, q);
                else
                    q++;
            }
            say(s, "%s OK done\r\n", tag);
        } else if (!strcmp(sub, "EXPUNGE")) {
            for (unsigned q = 1; q <= s->n;)
                if (in_set(set, s->msgs[q - 1].uid) && (s->msgs[q - 1].flags & IMAP_FLAG_DELETED))
                    expunge_at(s, q);
                else
                    q++;
            say(s, "%s OK expunged\r\n", tag);
        } else {
            say(s, "%s BAD what?\r\n", tag);
        }
    } else if (!strcmp(cmd, "UID")) {
        unsigned uid = 0;
        char what[32] = "";
        sscanf(rest, " FETCH %u %31s", &uid, what);
        if (lie & FAKE_EXPUNGE)
            expunge_first(s);
        for (unsigned q = 1; q <= s->n && !(lie & FAKE_FETCH_NO); q++) {
            const fake_msg_t *m = &s->msgs[q - 1];
            if (m->uid != uid)
                continue;
            bool header = !strcmp(what, "BODY.PEEK[HEADER]");
            size_t n = announced_len(m, header);
            if (lie & FAKE_LIE_BIG) {           // announced small, sent huge
                size_t big = s->big ? s->big : 40000;
                say(s, "* %u FETCH (UID %u BODY[] {%zu}\r\n", q, uid, big);
                fill(s, 'x', big);
                say(s, ")\r\n");
                continue;
            }
            const char *sect = (lie & FAKE_LIE_SECTION) ? "BODY[1]"
                               : header ? "BODY[HEADER]" : "BODY[]";
            say(s, "* %u FETCH (UID %u %s {%zu}\r\n", q, uid, sect, n);
            put_body(s, m, (lie & FAKE_LIE_SHORT) && n ? n / 2 : n);
            say(s, ")\r\n");
            if (lie & (FAKE_LIE_TWICE | FAKE_LIE_OTHER_SEQ))    // more data, to be ignored
                say(s, "* %u FETCH (UID %u BODY[] {5}\r\nEXTRA)\r\n",
                    (lie & FAKE_LIE_TWICE) ? q : q + 1, uid);
        }
        say(s, (lie & FAKE_FETCH_NO) ? "%s NO gone\r\n" : "%s OK done\r\n", tag);
    } else if (!strcmp(cmd, "LOGOUT")) {
        say(s, "* BYE bye\r\n%s OK done\r\n", tag);
    } else {
        say(s, "%s BAD what?\r\n", tag);
    }
}

static int srv_read(void *ctx, uint8_t *buf, size_t cap) {
    fake_imap_t *s = ctx;
    size_t left = s->in_len - s->in_pos;
    if (left == 0)
        return s->closed ? -1 : 0;
    size_t piece = s->piece ? s->piece : 97;    // uneven pieces
    size_t n = left < cap ? left : cap;
    if (n > piece)
        n = piece;
    memcpy(buf, s->in + s->in_pos, n);
    s->in_pos += n;
    return (int)n;
}

static int srv_write(void *ctx, const uint8_t *buf, size_t n) {
    fake_imap_t *s = ctx;
    if (s->closed && s->in_pos >= s->in_len)
        return -1;
    for (size_t i = 0; i < n; i++) {
        if (s->line_len >= sizeof(s->line) - 1)
            s->line_len = 0;                    // a line longer than any command: forget it
        s->line[s->line_len++] = (char)buf[i];
        if (s->line_len >= 2 && s->line[s->line_len - 2] == '\r' &&
            s->line[s->line_len - 1] == '\n') {
            s->line[s->line_len - 2] = '\0';
            fake_imap_answer(s, s->line);
            s->line_len = 0;
        }
    }
    return (int)n;
}

mail_io_t fake_imap_io(fake_imap_t *s) {
    return (mail_io_t){srv_read, srv_write, s};
}
