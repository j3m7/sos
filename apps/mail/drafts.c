// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See drafts.h.

#include "drafts.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "proto/header.h"
#include "proto/imap.h"
#include "proto/maildir.h"
#include "proto/mime.h"
#include "proto/mime_text.h"
#include "proto/reply.h"
#include "render.h"
#include "store.h"

#define QUOTE_MAX  (96u << 10)          // the editor takes 128 KB
#define HEADER_MAX (16u << 10)          // of the message, for its fields
#define TEXT_MAX   (MAIL_REPLY_HEAD_MAX + 1024 + QUOTE_MAX)

bool drafts_name_ok(const char *name) {
    size_t n = strspn(name, "abcdefghijklmnopqrstuvwxyz0123456789-_");
    return n && n < DRAFTS_NAME && !name[n];
}

void drafts_path(const char *home, const char *account, const char *name, char *out, size_t cap) {
    snprintf(out, cap, "%s/_drafts/%s/%s", home, account, name);
}

static void beside(const char *path, const char *what, char *out, size_t cap) { snprintf(out, cap, "%s%s", path, what); }

bool drafts_remove(const char *path) {
    char other[STORE_PATH + 8];
    if (unlink(path) < 0 && errno != ENOENT)
        return false;
    beside(path, ".re", other, sizeof other);
    unlink(other);
    beside(path, ".maybe", other, sizeof other);
    unlink(other);
    return true;
}

// --- a new one -----------------------------------------------------------------------------------------

typedef struct { char *b; size_t n; } out_t;            // of TEXT_MAX bytes

static void put(void *ctx, const char *s, size_t n) {
    out_t *o = ctx;
    if (n > TEXT_MAX - o->n)
        n = TEXT_MAX - o->n;
    memcpy(o->b + o->n, s, n);
    o->n += n;
}
static void puts_to(out_t *o, const char *s) { put(o, s, strlen(s)); }

typedef struct {
    char header[HEADER_MAX];
    size_t n;
    char from[1024], reply_to[1024], to[4096], cc[4096], subject[1024], date[128], id[1024], references[4096];
} fields_t;

static const char *field(fields_t *f, const char *name, char *to, size_t cap) {
    return mail_header_field(f->header, f->n, name, to, cap) ? to : NULL;
}

// A field of the message that is passed on, as it is read.
static void forward_line(out_t *o, const char *name, const char *value) {
    char shown[600];
    if (!value || !value[0])
        return;
    mime_hdr_decode(value, shown, sizeof shown);
    puts_to(o, name);
    puts_to(o, shown);
    puts_to(o, "\n");
}

static void forward_head(out_t *o, fields_t *f) {
    char subject[DRAFT_SUBJECT_MAX + 1 - 5];
    const char *was = field(f, "Subject", f->subject, sizeof f->subject);
    mime_hdr_decode(was ? was : "", subject, sizeof subject);
    puts_to(o, "To: \nCc: \nBcc: \nSubject: ");
    if (strncasecmp(subject, "Fwd:", 4) && strncasecmp(subject, "Fw:", 3))
        puts_to(o, "Fwd: ");
    puts_to(o, subject);
    puts_to(o, "\n\n\n---------- Forwarded message ----------\n");
    forward_line(o, "From: ", field(f, "From", f->from, sizeof f->from));
    forward_line(o, "Date: ", field(f, "Date", f->date, sizeof f->date));
    forward_line(o, "Subject: ", was);
    forward_line(o, "To: ", field(f, "To", f->to, sizeof f->to));
    forward_line(o, "Cc: ", field(f, "Cc", f->cc, sizeof f->cc));
    puts_to(o, "\n");
}

// The text as it is: what a draft can't have is left out, as mail_quote_feed() does. True: not all of it.
static bool forward_text(out_t *o, const char *text, size_t n) {
    bool cut = n > QUOTE_MAX;
    if (cut)
        for (n = QUOTE_MAX; n && ((unsigned char)text[n] & 0xC0) == 0x80;)
            n--;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)text[i] >= 0x20 ? text[i] != 0x7f : text[i] == '\n' || text[i] == '\t')
            put(o, text + i, 1);
    if (cut)
        puts_to(o, "\n[the rest isn't here: a draft opens in the editor up to 128 KB]\n");
    return cut;
}

static void add_note(char *note, size_t cap, const char *what) {
    size_t n = strlen(note);
    snprintf(note + n, cap - n, "%s%s", n ? "; " : "", what);
}

// The draft's text from the message's. NULL, or why not. *mark: which message it answers, or uid 0.
static const char *from_message(out_t *o, draft_make_t what, const char *message, bool header_only, const char *const self[2],
                                mail_reply_mark_t *mark, char *note, size_t cap) {
    int fd = open(message, O_RDONLY);
    if (fd < 0)
        return errno == ENOENT ? "the message was changed by another program: try again" : strerror(errno);
    fields_t *f = calloc(1, sizeof *f);
    render_t text = { 0 };
    const char *why = f ? NULL : "not enough memory";
    ssize_t k = 0;
    while (f && f->n < sizeof f->header && (k = read(fd, f->header + f->n, sizeof f->header - f->n)) > 0)
        f->n += (size_t)k;
    if (k < 0 || (f && lseek(fd, 0, SEEK_SET) < 0))
        why = strerror(errno);
    if (!why && !header_only)
        why = render_message(fd, MIME_TEXT_ONLY, QUOTE_MAX + 1, &text);
    close(fd);
    if (!why && what == DRAFT_FORWARD) {
        forward_head(o, f);
        bool cut = forward_text(o, text.b, text.n);
        add_note(note, cap, header_only ? "only its header is here" : "only its text goes on, no attachments");
        if (cut || text.cut)
            add_note(note, cap, "not all of the text");
        mark->uid = 0;                          // it is no answer
    } else if (!why) {
        mail_reply_info_t *info = malloc(sizeof *info);
        mail_reply_src_t src = {
            .from = field(f, "From", f->from, sizeof f->from), .reply_to = field(f, "Reply-To", f->reply_to, sizeof f->reply_to),
            .to = field(f, "To", f->to, sizeof f->to), .cc = field(f, "Cc", f->cc, sizeof f->cc),
            .subject = field(f, "Subject", f->subject, sizeof f->subject), .date = field(f, "Date", f->date, sizeof f->date),
            .message_id = field(f, "Message-ID", f->id, sizeof f->id),
            .references = field(f, "References", f->references, sizeof f->references),
            .self = { self[0], self[1] }, .all = what == DRAFT_REPLY_ALL };
        o->n = info ? mail_reply_head(&src, o->b, MAIL_REPLY_HEAD_MAX, info) : 0;
        if (!o->n) {
            why = "not enough memory";
        } else {
            if (text.n) {
                mail_quote_t q;
                mail_quote_init(&q, QUOTE_MAX, put, o);
                mail_quote_feed(&q, text.b, text.n);
                if (mail_quote_end(&q) || text.cut)
                    add_note(note, cap, "not all of it is quoted");
            } else {
                add_note(note, cap, header_only ? "only its header is here: nothing is quoted" : "it has no text to quote");
            }
            if (!info->taken)
                add_note(note, cap, "there is no address to answer to: fill in To");
            else if (info->left_out)
                add_note(note, cap, "some addresses are left out: they can't be used");
            if (info->no_id)
                mark->uid = 0;
            else
                strcpy(mark->message_id, info->message_id);
        }
        free(info);
    }
    render_free(&text);
    free(f);
    return why;
}

// The first draft-<n> that isn't there, taken with an empty file; what an earlier one of that name left beside it goes.
static const char *take_name(const char *home, const char *account, char name[DRAFTS_NAME], char *path, size_t cap) {
    char other[STORE_PATH + 8];
    snprintf(path, cap, "%s/_drafts/%s", home, account);
    if (!store_make_dirs(path))
        return strerror(errno);
    for (unsigned i = 1; i <= DRAFTS_MAX; i++) {
        snprintf(name, DRAFTS_NAME, "draft-%u", i);
        drafts_path(home, account, name, path, cap);
        int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd < 0 && errno == EEXIST)
            continue;
        if (fd < 0)
            return strerror(errno);
        close(fd);
        beside(path, ".re", other, sizeof other);
        unlink(other);
        beside(path, ".maybe", other, sizeof other);
        unlink(other);
        return NULL;
    }
    return "there are 99 drafts already: send or remove some";
}

const char *drafts_make(const char *home, const char *account, draft_make_t what, const char *message, bool header_only,
                        const char *const self[2], char name[DRAFTS_NAME], char *note, size_t cap) {
    static mail_reply_mark_t mark;
    static char mark_text[MAIL_REPLY_MARK_MAX];
    char path[STORE_PATH], other[STORE_PATH + 8];
    out_t o = { malloc(TEXT_MAX), 0 };
    const char *why = o.b ? NULL : "not enough memory";
    note[0] = '\0';
    memset(&mark, 0, sizeof mark);
    if (!why && what == DRAFT_NEW)
        puts_to(&o, "To: \nCc: \nBcc: \nSubject: \n\n");
    else if (!why) {
        if (!mail_reply_mark_of_path(home, account, message, &mark))
            mark.uid = 0;
        why = from_message(&o, what, message, header_only, self, &mark, note, cap);
    }
    if (!why)
        why = take_name(home, account, name, path, sizeof path);
    if (!why) {
        size_t n = mark.uid ? mail_reply_mark_format(&mark, mark_text, sizeof mark_text) : 0;
        beside(path, ".re", other, sizeof other);
        if (n && !store_write(other, (const uint8_t *)mark_text, n))
            add_note(note, cap, "the message won't be marked as answered");
        if (!store_write(path, (const uint8_t *)o.b, o.n)) {
            why = strerror(errno);
            drafts_remove(path);
        }
    }
    free(o.b);
    return why;
}

// --- those there are -----------------------------------------------------------------------------------

static int by_name(const void *a, const void *b) {
    const char *x = ((const drafts_row_t *)a)->name, *y = ((const drafts_row_t *)b)->name;
    size_t n = strlen(x), m = strlen(y);        // draft-10 behind draft-9
    return n != m ? (n > m) - (n < m) : strcmp(x, y);
}

static void look(const char *path, drafts_row_t *row) {
    static draft_t d;
    static draft_rcpt_t rcpt[2];
    char piece[512], other[STORE_PATH + 8];
    struct stat st;
    ssize_t n;
    int fd = open(path, O_RDONLY);
    draft_init(&d, rcpt, 2, NULL, NULL);
    while (fd >= 0 && !d.in_body && (n = read(fd, piece, sizeof piece)) > 0 && draft_feed(&d, piece, (size_t)n)) {
    }
    if (fd >= 0)
        close(fd);
    if (d.nrcpt) {
        strcpy(row->to, rcpt[0].addr);
        row->more = d.nrcpt - 1;
    }
    strcpy(row->subject, d.subject);
    beside(path, ".maybe", other, sizeof other);
    row->maybe = stat(other, &st) == 0;
}

int drafts_list(const char *home, const char *account, drafts_row_t *to, unsigned cap) {
    char path[STORE_PATH];
    unsigned n = 0;
    drafts_path(home, account, "", path, sizeof path);
    path[strlen(path) - 1] = '\0';
    DIR *d = opendir(path);
    if (!d)
        return errno == ENOENT ? 0 : -1;
    for (struct dirent *e; n < cap && (e = readdir(d));) {
        if (!drafts_name_ok(e->d_name))
            continue;
        memset(&to[n], 0, sizeof to[n]);
        strcpy(to[n++].name, e->d_name);
    }
    closedir(d);
    qsort(to, n, sizeof *to, by_name);
    for (unsigned i = 0; i < n; i++) {
        drafts_path(home, account, to[i].name, path, sizeof path);
        look(path, &to[i]);
    }
    return (int)n;
}

// --- a reply that was sent -----------------------------------------------------------------------------

static const char *mark_answered(const char *maildir, uint32_t uv, uint32_t uid) {
    const char *why = "it has gone";
    store_files_t *l = malloc(sizeof *l);
    if (!l)
        return "not enough memory";
    for (int tries = 0; tries < 2; tries++) {           // another program may rename it just now
        char from[STORE_PATH + 64], to[STORE_PATH + 64];
        unsigned n;
        if (!store_list(maildir, uv, l)) {
            why = strerror(errno);
            break;
        }
        const store_file_t *f = store_files_of(l, uid, &n);
        if (!n)
            break;
        if (n > 1) {
            why = "it has two files: a sync settles that";
            break;
        }
        if (f->flags & IMAP_FLAG_ANSWERED) {
            why = NULL;
            break;
        }
        if (!mail_maildir_path(maildir, uid, uv, f->flags, from, sizeof from) ||
            !mail_maildir_path(maildir, uid, uv, f->flags | IMAP_FLAG_ANSWERED, to, sizeof to)) {
            why = "its file's name is too long";
            break;
        }
        if (!rename(from, to)) {
            why = NULL;
            break;
        }
        if (errno != ENOENT) {
            why = strerror(errno);
            break;
        }
    }
    free(l);
    return why;
}

const char *drafts_answered(const char *home, const char *account, const char *path, const char *in_reply_to) {
    static mail_reply_mark_t mark;
    static char text[MAIL_REPLY_MARK_MAX + 1];
    char other[STORE_PATH + 8], maildir[STORE_PATH];
    size_t n = 0;
    ssize_t k = 0;
    beside(path, ".re", other, sizeof other);
    int fd = open(other, O_RDONLY);
    if (fd < 0)
        return errno == ENOENT ? NULL : strerror(errno);
    while (n < sizeof text && (k = read(fd, text + n, sizeof text - n)) > 0)
        n += (size_t)k;
    close(fd);
    // Somebody may have written it, or made another message of the draft.
    if (k < 0 || !mail_reply_mark_parse(text, n, &mark) || strcmp(mark.message_id, in_reply_to))
        return "the draft answers another message now";
    if (snprintf(maildir, sizeof maildir, "%s/%s%s%s", home, account, mark.folder[0] ? "/" : "", mark.folder) >= (int)sizeof maildir)
        return "its folder's name is too long";
    return mark_answered(maildir, mark.uidvalidity, mark.uid);
}
