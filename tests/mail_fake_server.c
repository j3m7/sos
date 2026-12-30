// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The fake IMAP server of mail_fake_server.h.

#include "mail_fake_server.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "proto/imap.h"

uint32_t fake_fnv(uint32_t h, const void *data, size_t n) {
    const uint8_t *p = data;
    for (size_t i = 0; i < n; i++)
        h = (h ^ p[i]) * 16777619u;
    return h;
}

static void put(fake_imap_t *s, const void *data, size_t n) {
    if (s->hashing) {
        s->hash = fake_fnv(s->hash, data, n);
        s->hash_len += (uint32_t)n;
    }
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
    s->in_len = s->in_pos = s->line_len = s->raw_len = s->literal_left = 0;
    s->literal_skip = 0;
    s->raw[0] = '\0';
    s->closed = false;
    s->commands = 0;
    s->drop_after = 0;
    s->list_expunges = 0;
    say(s, "* OK [CAPABILITY IMAP4rev1 SASL-IR AUTH=PLAIN] hi\r\n");
}

void fake_imap_add_id(fake_imap_t *s, uint32_t uid, unsigned flags, const char *subject,
                      const char *message_id) {
    if (s->n >= FAKE_IMAP_MSGS_MAX)
        return;
    fake_msg_t *m = &s->msgs[s->n++];
    m->lie = 0;
    m->uid = uid;
    m->flags = flags;
    char id[64] = "";                       // fits the text with a short subject
    if (message_id)
        snprintf(id, sizeof(id), "Message-ID: %.48s\r\n", message_id);
    snprintf(m->text, sizeof(m->text),
             "Subject: %s\r\nFrom: a@example.com\r\n%s\r\nBody of %u, long enough to see.\r\n",
             subject, id, (unsigned)uid);
    m->size = (uint32_t)strlen(m->text);
}

void fake_imap_add(fake_imap_t *s, uint32_t uid, unsigned flags, const char *subject) {
    fake_imap_add_id(s, uid, flags, subject, NULL);
}

void fake_imap_add_sized(fake_imap_t *s, uint32_t uid, unsigned flags, uint32_t size) {
    if (s->n >= FAKE_IMAP_MSGS_MAX)
        return;
    fake_msg_t *m = &s->msgs[s->n++];
    m->lie = 0;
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

// Remove message q (1-based), saying so unless quiet (FAKE_MOVE_QUIET).
static void expunge_at(fake_imap_t *s, unsigned q, bool quiet) {
    memmove(&s->msgs[q - 1], &s->msgs[q], (s->n - q) * sizeof(s->msgs[0]));
    s->n--;
    s->expunged++;
    if (!quiet)
        say(s, "* %u EXPUNGE\r\n", q);
}

// A folder name for LIST: quoted, with \ and " escaped.
// A UID FETCH answer's literal: hashed while it is sent, then kept in answers[].
static void begin_answer(fake_imap_t *s) {
    s->hashing = true;
    s->hash = FAKE_FNV_BASIS;
    s->hash_len = 0;
}

static void end_answer(fake_imap_t *s, uint32_t label, bool known) {
    s->hashing = false;
    if (s->nanswers < FAKE_IMAP_ANSWERS_MAX)
        s->answers[s->nanswers++] = (fake_answer_t){
            .uidvalidity = s->uidvalidity, .label = label, .hash = s->hash, .len = s->hash_len,
            .known = known,
        };
}

static void say_quoted_name(fake_imap_t *s, const char *name) {
    char out[300];
    size_t o = 0;
    out[o++] = '"';
    for (const char *p = name; *p && o < sizeof(out) - 3; p++) {
        if (*p == '"' || *p == '\\')
            out[o++] = '\\';
        out[o++] = *p;
    }
    out[o++] = '"';
    out[o] = '\0';
    say(s, "%s", out);
}

bool fake_imap_set_flags(fake_imap_t *s, uint32_t uid, unsigned flags) {
    for (unsigned i = 0; i < s->n; i++)
        if (s->msgs[i].uid == uid) {
            s->msgs[i].flags = flags;
            return true;
        }
    return false;
}

fake_box_t *fake_imap_add_box(fake_imap_t *s, const char *name, bool trash) {
    if (s->nboxes >= FAKE_IMAP_BOXES_MAX)
        return NULL;
    fake_box_t *b = &s->boxes[s->nboxes++];
    memset(b, 0, sizeof(*b));
    snprintf(b->name, sizeof(b->name), "%s", name);
    b->trash = trash;
    b->uidnext = 1;
    return b;
}

fake_box_t *fake_imap_box(fake_imap_t *s, const char *name) {
    for (unsigned i = 0; i < s->nboxes; i++)
        if (!strcmp(s->boxes[i].name, name))
            return &s->boxes[i];
    return NULL;
}

void fake_imap_say(fake_imap_t *s, const char *text) { say(s, "%s", text); }

void fake_imap_answer(fake_imap_t *s, const char *line) {
    char tag[16], cmd[32];
    if (sscanf(line, "%15s %31s", tag, cmd) != 2)
        return;
    s->commands++;
    // The log: the command as it came (a literal as {n+} and its bytes), else the line given.
    const char *wire = s->raw_len ? s->raw : line;
    size_t ll = strlen(wire);
    if (s->log_len + ll + 1 < sizeof(s->log)) {
        memcpy(s->log + s->log_len, wire, ll);
        s->log[s->log_len + ll] = '\n';
        s->log_len += ll + 1;
        s->log[s->log_len] = '\0';
    }
    unsigned caps = s->caps ? s->caps : FAKE_CAP_MOVE | FAKE_CAP_UIDPLUS | FAKE_CAP_SPECIALUSE;
    if (caps & FAKE_CAP_NONE)
        caps = 0;
    const char *rest = line + strlen(tag) + 1 + strlen(cmd);
    char name[48];                          // for choose(): "UID MOVE" for UID commands
    char sub0[16] = "";
    if (!strcmp(cmd, "UID"))
        sscanf(rest, " %15s", sub0);
    snprintf(name, sizeof(name), "%s%s%s", cmd, sub0[0] ? " " : "", sub0);
    unsigned lie = s->lie | (s->choose ? s->choose(s->choose_arg, name) : 0);
    if (lie & FAKE_DROP)
        s->drop_after = 1;
    if (lie & FAKE_JUNK)
        say(s, "* 3 RECENT\r\n* OK [ALERT] nothing\r\n* FLAGS (\\Seen \\Deleted)\r\n");
    if ((lie & FAKE_REFUSE) && strcmp(cmd, "LOGOUT")) {
        say(s, "%s NO not now\r\n", tag);
        return;
    }
    if (!strcmp(cmd, "AUTHENTICATE")) {
        say(s, "%s OK [CAPABILITY IMAP4rev1 LITERAL+%s%s%s] in\r\n", tag,
            (caps & FAKE_CAP_MOVE) ? " MOVE" : "", (caps & FAKE_CAP_UIDPLUS) ? " UIDPLUS" : "",
            (caps & FAKE_CAP_SPECIALUSE) ? " SPECIAL-USE" : "");
    } else if (!strcmp(cmd, "APPEND")) {
        s->appends++;
        say(s, "%s OK [APPENDUID %u 1] appended\r\n", tag, (unsigned)s->uidvalidity);
    } else if (!strcmp(cmd, "LIST")) {
        char delim = s->delim ? s->delim : '/';
        say(s, "* LIST (\\HasNoChildren) \"%c\" \"INBOX\"\r\n", delim);
        for (unsigned i = 0; i < s->nboxes; i++) {
            bool su = (caps & FAKE_CAP_SPECIALUSE) != 0;
            say(s, "* LIST (\\HasNoChildren%s%s) \"%c\" ",
                s->boxes[i].trash && su ? " \\Trash" : "", s->boxes[i].sent && su ? " \\Sent" : "",
                delim);
            say_quoted_name(s, s->boxes[i].name);
            say(s, "\r\n");
        }
        say(s, "%s OK listed\r\n", tag);
    } else if (!strcmp(cmd, "EXPUNGE")) {          // never from the engine: every \Deleted goes
        for (unsigned q = 1; s->selected && q <= s->n;)
            if (s->msgs[q - 1].flags & IMAP_FLAG_DELETED)
                expunge_at(s, q, false);
            else
                q++;
        say(s, s->selected ? "%s OK expunged\r\n" : "%s BAD not selected\r\n", tag);
    } else if (!strcmp(cmd, "STORE")) {            // by sequence number: never from the engine
        unsigned from = 0, to = 0;
        if (sscanf(rest, " %u:%u", &from, &to) != 2)
            to = from;
        bool add = strstr(rest, "+FLAGS") != NULL;
        unsigned f = flag_bits(rest);
        for (unsigned q = from; s->selected && q >= 1 && q <= to && q <= s->n; q++)
            s->msgs[q - 1].flags = add ? s->msgs[q - 1].flags | f : s->msgs[q - 1].flags & ~f;
        say(s, s->selected ? "%s OK stored\r\n" : "%s BAD not selected\r\n", tag);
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
            if ((lie & FAKE_LIST_SHORT) && q == from + 1)
                continue;                   // a row missing from an OK answer (#528)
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
            char to[sizeof(s->boxes[0].name)];      // a whole box name (255-byte targets)
            folder_arg(after, to, sizeof(to));
            bool move = !strcmp(sub, "MOVE");
            fake_box_t *box = fake_imap_box(s, to);
            if (s->nboxes && !box) {
                say(s, "%s NO [TRYCREATE] no such folder\r\n", tag);
                return;
            }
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
                if (box && box->n < FAKE_IMAP_BOX_MSGS) {        // its copy there, a new UID
                    box->msgs[box->n] = s->msgs[q - 1];
                    box->msgs[box->n++].uid = box->uidnext++;
                }
                if (move)
                    expunge_at(s, q, (lie & FAKE_MOVE_QUIET) != 0);
                else
                    q++;
            }
            say(s, "%s OK done\r\n", tag);
        } else if (!strcmp(sub, "EXPUNGE")) {
            for (unsigned q = 1; q <= s->n;)
                if (in_set(set, s->msgs[q - 1].uid) && (s->msgs[q - 1].flags & IMAP_FLAG_DELETED))
                    expunge_at(s, q, false);
                else
                    q++;
            say(s, "%s OK expunged\r\n", tag);
        } else {
            say(s, "%s BAD what?\r\n", tag);
        }
    } else if (!strcmp(cmd, "UID")) {
        // UID FETCH <set> <items>: the set's messages in sequence order (or reversed), each
        // answer with its own lies.
        char set[1100] = "";
        const char *items = "";
        if (!strncmp(rest, " FETCH ", 7)) {
            const char *a = rest + 7, *sp = strchr(a, ' ');
            size_t k = sp ? (size_t)(sp - a) : strlen(a);
            if (k >= sizeof(set))
                k = sizeof(set) - 1;
            memcpy(set, a, k);
            set[k] = '\0';
            items = sp ? sp + 1 : "";
        }
        bool header = strstr(items, "BODY.PEEK[HEADER]") != NULL;
        if (lie & FAKE_EXPUNGE)
            expunge_first(s);
        unsigned order[FAKE_IMAP_MSGS_MAX], n_order = 0;
        for (unsigned q = 1; q <= s->n && !(lie & FAKE_FETCH_NO); q++)
            if (set[0] && in_set(set, s->msgs[q - 1].uid))
                order[n_order++] = q;
        if (!strstr(items, "BODY")) {       // only the items: apps/mail/sync.c's messages beyond the newest
            for (unsigned o = 0; o < n_order; o++) {
                const fake_msg_t *m = &s->msgs[order[o] - 1];
                say(s, "* %u FETCH (UID %u FLAGS (%s) RFC822.SIZE %u)\r\n", order[o], (unsigned)m->uid,
                    flags_text(m->flags), (unsigned)m->size);
            }
            n_order = 0;
        }
        for (unsigned o = 0; o < n_order; o++) {
            unsigned q = (lie & FAKE_REORDER) ? order[n_order - 1 - o] : order[o];
            const fake_msg_t *m = &s->msgs[q - 1];
            unsigned ml = lie | (s->choose ? s->choose(s->choose_arg, "UID FETCH msg") : 0) |
                          (header ? 0 : m->lie);
            if (ml & FAKE_SKIP_MSG)
                continue;
            unsigned uid = m->uid;
            if (ml & FAKE_WRONG_UID) {          // the one answered next, else one past it
                unsigned o2 = (o + 1) % n_order;
                unsigned q2 = (lie & FAKE_REORDER) ? order[n_order - 1 - o2] : order[o2];
                uid = n_order > 1 ? s->msgs[q2 - 1].uid : uid + 1;
            }
            char uid_item[24] = "";
            if (!(ml & FAKE_NO_UID))
                snprintf(uid_item, sizeof(uid_item), "UID %u", uid);
            bool after = (ml & FAKE_UID_AFTER) && uid_item[0];
            const char *pre = after || !uid_item[0] ? "" : uid_item;
            const char *gap = pre[0] ? " " : "";
            size_t n = announced_len(m, header);
            if (ml & FAKE_LIE_BIG) {            // announced small, sent huge
                size_t big = s->big ? s->big : 40000;
                say(s, "* %u FETCH (%s%s%s {%zu}\r\n", q, pre, gap,
                    header ? "BODY[HEADER]" : "BODY[]", big);       // the section asked for
                begin_answer(s);
                fill(s, 'x', big);
            } else {
                const char *sect = (ml & FAKE_LIE_SECTION) ? "BODY[1]"
                                   : header ? "BODY[HEADER]" : "BODY[]";
                say(s, "* %u FETCH (%s%s%s {%zu}\r\n", q, pre, gap, sect, n);
                begin_answer(s);
                put_body(s, m, (ml & FAKE_LIE_SHORT) && n ? n / 2 : n);
            }
            end_answer(s, uid_item[0] ? uid : 0, !((ml & FAKE_LIE_SHORT) && n));
            if (after)
                say(s, " %s", uid_item);
            say(s, ")\r\n");
            if (ml & (FAKE_LIE_TWICE | FAKE_LIE_OTHER_SEQ)) {  // more data, to be ignored
                say(s, "* %u FETCH (UID %u BODY[] {5}\r\n", (ml & FAKE_LIE_TWICE) ? q : q + 1,
                    uid);
                begin_answer(s);
                say(s, "EXTRA");
                end_answer(s, uid, true);
                say(s, ")\r\n");
            }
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

static void line_put(fake_imap_t *s, char c) {
    if (s->line_len < sizeof(s->line) - 1)
        s->line[s->line_len++] = c;
}

static void raw_put(fake_imap_t *s, char c) {
    if (s->raw_len < sizeof(s->raw) - 1) {
        s->raw[s->raw_len++] = c;
        s->raw[s->raw_len] = '\0';
    }
}

// The client's bytes: a command line ends with CRLF, unless it ends with a literal's {n} or
// {n+}: then n bytes follow (for {n}, after the server's "+"), and the line goes on. The literal
// becomes a quoted string in line[] (what fake_imap_answer() parses); raw[] keeps "{n+}" and
// the bytes as they came, without the CRLF between them, for the log.
static int srv_write(void *ctx, const uint8_t *buf, size_t n) {
    fake_imap_t *s = ctx;
    if (s->closed && s->in_pos >= s->in_len)
        return -1;
    for (size_t i = 0; i < n; i++) {
        char c = (char)buf[i];
        if (s->literal_skip) {
            s->literal_bytes++;
            if (--s->literal_skip == 0)
                line_put(s, '"');
            continue;
        }
        if (s->literal_left) {
            raw_put(s, c);
            if (c == '"' || c == '\\')
                line_put(s, '\\');
            line_put(s, c);
            if (--s->literal_left == 0)
                line_put(s, '"');
            continue;
        }
        if (s->line_len >= sizeof(s->line) - 1) {
            s->line_len = s->raw_len = 0;       // a line longer than any command: forget it
            s->raw[0] = '\0';
        }
        line_put(s, c);
        raw_put(s, c);
        if (s->line_len < 2 || s->line[s->line_len - 2] != '\r' || c != '\n')
            continue;
        s->line_len -= 2;
        s->raw_len -= 2;
        s->raw[s->raw_len] = '\0';
        s->line[s->line_len] = '\0';
        // A literal at the end of the line?
        char *open = strrchr(s->line, '{');
        char *end;
        unsigned long len = open ? strtoul(open + 1, &end, 10) : 0;
        if (open && end != open + 1 && (!strcmp(end, "}") || !strcmp(end, "+}")) &&
            len < sizeof(s->line)) {
            bool sync = !strcmp(end, "}");
            s->line_len = (size_t)(open - s->line);
            line_put(s, '"');
            s->literal_left = len;
            if (!len)
                line_put(s, '"');
            if (sync)
                say(s, "+ go ahead\r\n");
            continue;
        }
        // A literal too long to keep (APPEND's message): its bytes are counted and dropped, and
        // the line goes on with it as "".
        if (open && end != open + 1 && (!strcmp(end, "}") || !strcmp(end, "+}")) && len) {
            s->line_len = (size_t)(open - s->line);
            line_put(s, '"');
            s->literal_skip = len;
            if (!strcmp(end, "}"))
                say(s, "+ go ahead\r\n");
            continue;
        }
        fake_imap_answer(s, s->line);
        s->line_len = s->raw_len = 0;
        s->raw[0] = '\0';
    }
    return (int)n;
}

mail_io_t fake_imap_io(fake_imap_t *s) {
    return (mail_io_t){srv_read, srv_write, s};
}
