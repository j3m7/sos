// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// mail reply's draft (see reply.h).

#include "mail/reply.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "core/heaptag.h"
#include "mail/mime.h"

// --- addresses -----------------------------------------------------------------------------------

static bool blank(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

// s at '(': past its matching ')' (nested, \ escapes), or at e.
static const char *past_comment(const char *s, const char *e) {
    unsigned depth = 0;
    for (; s < e; s++) {
        if (*s == '\\' && s + 1 < e)
            s++;
        else if (*s == '(')
            depth++;
        else if (*s == ')' && --depth == 0)
            return s + 1;
    }
    return e;
}

// s at '"': past its closing '"', or at e.
static const char *past_quote(const char *s, const char *e) {
    for (s++; s < e; s++) {
        if (*s == '\\' && s + 1 < e)
            s++;
        else if (*s == '"')
            return s + 1;
    }
    return e;
}

// The first top-level (outside quotes and comments) one of `stops` in [s, e), or e.
static const char *find_top(const char *s, const char *e, const char *stops, bool in_angle_too) {
    bool angle = false;
    while (s < e) {
        if (*s == '"') {
            s = past_quote(s, e);
            continue;
        }
        if (*s == '(') {
            s = past_comment(s, e);
            continue;
        }
        if (*s == '<')
            angle = true;
        else if (*s == '>')
            angle = false;
        if ((!angle || in_angle_too) && strchr(stops, *s))
            return s;
        s++;
    }
    return e;
}

typedef struct {
    char *out;
    size_t cap, len;
} buf_t;

static void put_c(buf_t *b, char c) {
    if (b->len + 1 < b->cap)
        b->out[b->len++] = c;
    b->out[b->len] = '\0';
}

// A display name's raw text: quotes removed (their \ escapes undone), comments dropped, runs of
// blanks made one space. If comment is set, the first comment's text instead (a bare address's
// name).
static void raw_name(const char *s, const char *e, buf_t *b, bool comment) {
    b->len = 0;
    b->out[0] = '\0';
    bool space = false;
    while (s < e) {
        if (comment) {
            if (*s == '(') {
                const char *end = past_comment(s, e);
                raw_name(s + 1, end > s + 1 && end[-1] == ')' ? end - 1 : end, b, false);
                return;
            }
            if (*s == '"') {
                s = past_quote(s, e);
                continue;
            }
            s++;
            continue;
        }
        if (*s == '(') {
            s = past_comment(s, e);
            space = b->len > 0;
            continue;
        }
        if (*s == '"') {
            const char *end = past_quote(s, e);
            for (const char *q = s + 1; q < end && !(q == end - 1 && *q == '"'); q++) {
                if (*q == '\\' && q + 1 < end - 1)
                    q++;
                if (space)
                    put_c(b, ' ');
                space = false;
                put_c(b, blank(*q) ? ' ' : *q);
            }
            s = end;
            continue;
        }
        if (blank(*s)) {
            space = b->len > 0;
            s++;
            continue;
        }
        if (space)
            put_c(b, ' ');
        space = false;
        put_c(b, *s++);
    }
}

// An address's text: blanks and comments dropped. In angle brackets (`angle`), an obsolete
// route's last address ("<@a,@b:user@c>"): the last ':' outside comments and quotes.
static void raw_addr(const char *s, const char *e, char *out, size_t cap, bool angle) {
    if (angle) {
        const char *colon = NULL;
        for (const char *t = s; t < e;) {
            if (*t == '(') {
                t = past_comment(t, e);
            } else if (*t == '"') {
                t = past_quote(t, e);
            } else {
                if (*t == ':')
                    colon = t;
                t++;
            }
        }
        if (colon)
            s = colon + 1;
    }
    size_t n = 0;
    while (s < e) {
        if (*s == '(') {
            s = past_comment(s, e);
            continue;
        }
        if (!blank(*s) && n + 1 < cap)
            out[n++] = *s;
        s++;
    }
    out[n] = '\0';
}

// The decoded name kept to what a draft takes: no < > " , ; \ (blanks), one space between words.
static void clean_name(const char *raw, char *out, size_t cap) {
    char dec[DRAFT_NAME_MAX + 1];
    mime_hdr_decode(raw, dec, sizeof(dec));
    size_t n = 0;
    bool space = false;
    for (const char *s = dec; *s; s++) {
        char c = strchr("<>\",;\\", *s) ? ' ' : *s;
        if (c == ' ' || c == '\t') {
            space = n > 0;
            continue;
        }
        if (space && n + 1 < cap)
            out[n++] = ' ';
        space = false;
        if (n + 1 < cap)
            out[n++] = c;
    }
    out[n] = '\0';
}

bool mail_addr_next(const char **p, mail_addr_t *a) {
    const char *s = *p, *e = s + strlen(s);
    while (true) {
        while (s < e && (blank(*s) || *s == ',' || *s == ';'))
            s++;
        if (s >= e) {
            *p = s;
            return false;
        }
        const char *end = find_top(s, e, ",;:", false);
        if (end < e && *end == ':') {           // a group's name: its members follow
            s = end + 1;
            continue;
        }
        const char *next = end < e ? end + 1 : e;
        const char *lt = find_top(s, end, "<", true);
        memset(a, 0, sizeof(*a));
        buf_t b = {a->raw, sizeof(a->raw), 0};
        if (lt < end) {
            const char *gt = lt + 1;
            while (gt < end && *gt != '>')
                gt++;
            raw_addr(lt + 1, gt, a->addr, sizeof(a->addr), true);
            raw_name(s, lt, &b, false);
        } else {
            raw_addr(s, end, a->addr, sizeof(a->addr), false);
            raw_name(s, end, &b, true);
        }
        s = next;
        if (!a->addr[0])
            continue;                           // "Undisclosed recipients:;" and the like
        clean_name(a->raw, a->name, sizeof(a->name));
        if (!strcasecmp(a->name, a->addr))
            a->name[0] = '\0';
        a->ok = draft_addr_ok(a->addr, strlen(a->addr));
        *p = s;
        return true;
    }
}

// --- the head ------------------------------------------------------------------------------------

static void put(buf_t *b, const char *s, size_t n) {
    if (b->len + n < b->cap) {
        memcpy(b->out + b->len, s, n);
        b->len += n;
    } else {
        b->len = b->cap;                        // over: the caller sees len >= cap
    }
    if (b->len < b->cap)
        b->out[b->len] = '\0';
}

static void puts_(buf_t *b, const char *s) {
    put(b, s, strlen(s));
}

static bool has_text(const char *s) {
    return s && *s;
}

// One message id of the draft's form at *p (skipping anything else), moving past it.
static bool next_id(const char **p, const char **id, size_t *n) {
    const char *s = *p;
    while (*s) {
        const char *lt = strchr(s, '<');
        if (!lt)
            break;
        const char *gt = strchr(lt, '>');
        if (!gt)
            break;
        size_t k = (size_t)(gt - lt) + 1;
        s = gt + 1;
        if (draft_ids_ok(lt, k)) {
            *id = lt;
            *n = k;
            *p = s;
            return true;
        }
    }
    *p = s + strlen(s);
    return false;
}

static bool is_self(const mail_reply_src_t *src, const char *addr) {
    for (int i = 0; i < 2; i++)
        if (src->self[i] && !strcasecmp(src->self[i], addr))
            return true;
    return false;
}

typedef struct {
    const mail_reply_src_t *src;
    mail_reply_info_t *info;
    char taken[DRAFT_RCPT_MAX][DRAFT_ADDR_MAX + 1];
    buf_t line;                             // the To or Cc line being made
    size_t room;                            // bytes the To and Cc lines may still take
    bool first;
    mail_addr_t a;                          // the address being looked at
} rcpt_t;

static void left_out(rcpt_t *r, const char *addr) {
    if (!r->info->left_out++)
        snprintf(r->info->first_left_out, sizeof(r->info->first_left_out), "%s", addr);
}

// The addresses of `list` onto r->line, without self (if skip_self) and those already taken.
static void add_list(rcpt_t *r, const char *list, bool skip_self) {
    if (!has_text(list))
        return;
    mail_addr_t *a = &r->a;
    const char *p = list;
    while (mail_addr_next(&p, a)) {
        if (!a->ok) {
            left_out(r, a->addr);
            continue;
        }
        if (skip_self && is_self(r->src, a->addr))
            continue;
        bool dup = false;
        for (unsigned i = 0; i < r->info->taken && !dup; i++)
            dup = !strcasecmp(r->taken[i], a->addr);
        if (dup)
            continue;
        size_t cost = (r->first ? 0 : 2) + strlen(a->addr) +
                      (a->name[0] ? strlen(a->name) + 3 : 0);
        if (r->info->taken >= DRAFT_RCPT_MAX || cost > r->room) {
            left_out(r, a->addr);
            continue;
        }
        if (!r->first)
            puts_(&r->line, ", ");
        if (a->name[0]) {
            puts_(&r->line, a->name);
            puts_(&r->line, " <");
            puts_(&r->line, a->addr);
            puts_(&r->line, ">");
        } else {
            puts_(&r->line, a->addr);
        }
        r->room -= cost;
        r->first = false;
        snprintf(r->taken[r->info->taken++], DRAFT_ADDR_MAX + 1, "%s", a->addr);
    }
}

// True if every address of list is one of self (and there is at least one).
static bool all_self(const mail_reply_src_t *src, const char *list, mail_addr_t *a) {
    const char *p = list;
    unsigned n = 0;
    while (mail_addr_next(&p, a)) {
        if (!is_self(src, a->addr))
            return false;
        n++;
    }
    return n > 0;
}

static bool any_ok(const char *list, mail_addr_t *a) {
    const char *p = list;
    while (mail_addr_next(&p, a))
        if (a->ok)
            return true;
    return false;
}

// s cut to at most n bytes on a UTF-8 boundary: the length kept.
static size_t utf8_cut(const char *s, size_t n) {
    size_t len = strlen(s);
    if (len <= n)
        return len;
    while (n > 0 && ((unsigned char)s[n] & 0xc0) == 0x80)
        n--;
    return n;
}

static void subject_of(const char *orig, char *out) {
    char dec[DRAFT_SUBJECT_MAX + 1];
    mime_hdr_decode(has_text(orig) ? orig : "", dec, sizeof(dec));
    size_t lead = strspn(dec, " ");             // mime_hdr_decode made tabs blanks
    memmove(dec, dec + lead, strlen(dec + lead) + 1);
    bool re = !strncasecmp(dec, "re:", 3);
    size_t k = re ? utf8_cut(dec, DRAFT_SUBJECT_MAX) : utf8_cut(dec, DRAFT_SUBJECT_MAX - 4);
    snprintf(out, DRAFT_SUBJECT_MAX + 1, "%s%.*s", re ? "" : "Re: ", (int)k, dec);
}

#define IDS_KEPT 64

// References: the original's ids (the first, then the latest ones), then its Message-ID, within
// DRAFT_IDS_MAX bytes.
static void references_of(const char *refs, const char *msgid, buf_t *b) {
    const char *id[IDS_KEPT];
    size_t len[IDS_KEPT];
    unsigned n = 0;
    const char *p = has_text(refs) ? refs : "", *s;
    size_t k;
    while (next_id(&p, &s, &k)) {
        if (k == strlen(msgid) && !memcmp(s, msgid, k))
            continue;                           // it goes last anyway
        if (n == IDS_KEPT) {                    // keep the first, slide the rest
            for (unsigned i = 1; i + 1 < IDS_KEPT; i++) {
                id[i] = id[i + 1];
                len[i] = len[i + 1];
            }
            n--;
        }
        id[n] = s;
        len[n++] = k;
    }
    size_t total = strlen(msgid);
    for (unsigned i = 0; i < n; i++)
        total += len[i] + 1;
    unsigned from = 0, drop_to = 1;             // ids [1, drop_to) are dropped
    while (total > DRAFT_IDS_MAX && drop_to < n)
        total -= len[drop_to++] + 1;
    if (total > DRAFT_IDS_MAX)                  // the first and the Message-ID alone too long
        from = n;
    for (unsigned i = from; i < n; i++) {
        if (i >= 1 && i < drop_to)
            continue;
        put(b, id[i], len[i]);
        puts_(b, " ");
    }
    puts_(b, msgid);
}

// mail_reply_head()'s working space: on the heap for the call only, not in .bss for good.
typedef struct {
    char subject[DRAFT_SUBJECT_MAX + 1], refs[DRAFT_IDS_MAX + 2];
    rcpt_t r;
    char to_line[DRAFT_HEADER_MAX], cc_line[DRAFT_HEADER_MAX];
    char who[DRAFT_NAME_MAX + 1], date[80];
} head_work_t;

static void head_write(const mail_reply_src_t *src, buf_t *b, mail_reply_info_t *info,
                       head_work_t *w);

size_t mail_reply_head_size(void) {
    return sizeof(head_work_t);
}

size_t mail_reply_head(const mail_reply_src_t *src, char *out, size_t cap,
                       mail_reply_info_t *info) {
    memset(info, 0, sizeof(*info));
    if (cap < MAIL_REPLY_HEAD_MAX)
        return 0;
    // Strings the head is built from, written to the caller's buffer, never to a file (psram.md §5)
    head_work_t *w = heap_alloc_or_reclaim_in(HEAP_MAIL, HEAP_BULK, sizeof(*w));
    if (!w) {
        info->oom = true;
        return 0;
    }
    buf_t b = {out, cap, 0};
    head_write(src, &b, info, w);
    heap_release(HEAP_MAIL, w);
    return b.len < cap ? b.len : 0;
}

static void head_write(const mail_reply_src_t *src, buf_t *b, mail_reply_info_t *info,
                       head_work_t *w) {
    char *subject = w->subject, *refs = w->refs;
    subject_of(src->subject, subject);
    const char *p = has_text(src->message_id) ? src->message_id : "", *id;
    size_t idn;
    if (next_id(&p, &id, &idn))
        snprintf(info->message_id, sizeof(info->message_id), "%.*s", (int)idn, id);
    info->no_id = !info->message_id[0];
    buf_t rb = {refs, sizeof(w->refs), 0};
    refs[0] = '\0';
    if (!info->no_id)
        references_of(src->references, info->message_id, &rb);

    // The fixed lines first: To and Cc get what's left of the header block.
    size_t fixed = strlen("To: \nCc: \nBcc: \nSubject: \n\n") + strlen(subject);
    if (!info->no_id)
        fixed += strlen("In-Reply-To: \n") + strlen(info->message_id) + strlen("References: \n") +
                 strlen(refs);
    rcpt_t *r = &w->r;
    memset(r, 0, sizeof(*r));
    r->src = src;
    r->info = info;
    r->room = DRAFT_HEADER_MAX - 1 - fixed;     // fixed is at most ~2.2 KB

    const char *primary = has_text(src->reply_to) && any_ok(src->reply_to, &r->a)
                              ? src->reply_to : src->from;
    bool own = primary == src->from && has_text(src->from) && all_self(src, src->from, &r->a);
    if (own)
        primary = src->to;                      // a message the account sent: to its To again
    r->line = (buf_t){w->to_line, sizeof(w->to_line), 0};
    w->to_line[0] = '\0';
    r->first = true;
    add_list(r, primary, false);
    r->line = (buf_t){w->cc_line, sizeof(w->cc_line), 0};
    w->cc_line[0] = '\0';
    r->first = true;
    if (src->all) {
        if (!own)
            add_list(r, src->to, true);
        add_list(r, src->cc, true);
    }

    puts_(b, "To: ");
    puts_(b, w->to_line);
    puts_(b, "\nCc: ");
    puts_(b, w->cc_line);
    puts_(b, "\nBcc: \nSubject: ");
    puts_(b, subject);
    puts_(b, "\n");
    if (!info->no_id) {
        puts_(b, "In-Reply-To: ");
        puts_(b, info->message_id);
        puts_(b, "\nReferences: ");
        puts_(b, refs);
        puts_(b, "\n");
    }
    puts_(b, "\n\n\n");                         // the block's end, a line to write on, a blank

    // The attribution: the sender's name (or address) and the date as the original has them.
    char *who = w->who, *date = w->date;
    mail_addr_t *a = &r->a;
    const char *fp = has_text(src->from) ? src->from : "";
    who[0] = '\0';
    if (mail_addr_next(&fp, a)) {
        if (a->name[0])
            snprintf(who, sizeof(w->who), "%s", a->name);   // decoded and made safe already
        else
            mime_hdr_decode(a->addr, who, sizeof(w->who));  // someone else's bytes: made safe
    }
    mime_hdr_decode(has_text(src->date) ? src->date : "", date, sizeof(w->date));
    if (date[0]) {
        puts_(b, "On ");
        puts_(b, date);
        puts_(b, ", ");
    }
    puts_(b, who[0] ? who : "someone");
    puts_(b, " wrote:\n");
}

// --- the quote -----------------------------------------------------------------------------------

void mail_quote_init(mail_quote_t *q, size_t limit, mail_quote_write_fn write, void *ctx) {
    memset(q, 0, sizeof(*q));
    q->limit = limit < 128 ? 128 : limit;
    q->write = write;
    q->ctx = ctx;
    q->bol = true;
}

static void emit(mail_quote_t *q, const char *s, size_t n) {
    q->write(q->ctx, s, n);
    q->used += n;
}

#define NOTE_ROOM (sizeof(MAIL_QUOTE_NOTE) - 1 + 1)     // the note and a line end before it

static void cut(mail_quote_t *q) {
    if (!q->bol)
        emit(q, "\n", 1);
    emit(q, MAIL_QUOTE_NOTE, sizeof(MAIL_QUOTE_NOTE) - 1);
    q->bol = true;
    q->cut = true;
}

// Whether k more bytes leave room for the note.
static bool fits(const mail_quote_t *q, size_t k) {
    return q->used + k + NOTE_ROOM <= q->limit;
}

void mail_quote_feed(mail_quote_t *q, const char *data, size_t n) {
    for (size_t i = 0; i < n && !q->cut; i++) {
        unsigned char c = (unsigned char)data[i];
        if (q->cont && (c & 0xc0) == 0x80) {    // the rest of a character: its room was kept
            emit(q, data + i, 1);
            q->cont--;
            continue;
        }
        q->cont = 0;
        if (c == '\r' || c == 0x7f || (c < 0x20 && c != '\t' && c != '\n'))
            continue;
        if (c == '\n') {
            size_t k = q->bol ? 2 : 1;
            if (!fits(q, k)) {
                cut(q);
                return;
            }
            emit(q, q->bol ? ">\n" : "\n", k);
            q->bol = true;
            continue;
        }
        // A character's first byte: room for all of it (and the line's prefix) or the cut.
        size_t len = c < 0xc0 ? 1 : c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : 2;
        size_t prefix = q->bol ? (c == '>' ? 1 : 2) : 0;
        if (!fits(q, prefix + len)) {
            cut(q);
            return;
        }
        if (prefix)
            emit(q, c == '>' ? ">" : "> ", prefix);
        emit(q, data + i, 1);
        q->cont = (uint8_t)(len - 1);
        q->bol = false;
    }
}

bool mail_quote_end(mail_quote_t *q) {
    if (!q->cut && !q->bol)
        emit(q, "\n", 1);                       // NOTE_ROOM kept a byte for it
    q->bol = true;
    return q->cut;
}
