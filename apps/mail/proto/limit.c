// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The words of the mail reader's `l` (see limit.h).

#include "proto/limit.h"

#include <stddef.h>
#include <string.h>

#include "proto/imap.h"

typedef struct {
    const char *at;
    size_t len;
} word_t;

typedef struct {
    char kind;                      // 'b' the sender or the subject, 'f', 's', or one of NFADT
    word_t text;                    // b f s: what to look for
} term_t;

static bool next_word(const char **p, word_t *w) {
    while (**p == ' ' || **p == '\t')
        (*p)++;
    w->at = *p;
    while (**p && **p != ' ' && **p != '\t')
        (*p)++;
    w->len = (size_t)(*p - w->at);
    return w->len > 0;
}

// The next term of the text: false at its end, or at one that isn't valid (*why says so).
static bool next_term(const char **p, term_t *t, const char **why) {
    word_t w;
    if (!next_word(p, &w))
        return false;
    if (w.at[0] != '~') {
        *t = (term_t){'b', w};
        return true;
    }
    char c = w.len == 2 ? w.at[1] : '\0';
    *t = (term_t){.kind = c};
    if (c && strchr("NFADT", c))
        return true;
    if (c != 'f' && c != 's') {
        *why = "a limit is text, ~f text, ~s text, ~N ~F ~A ~D ~T";
        return false;
    }
    if (next_word(p, &t->text))
        return true;
    *why = c == 'f' ? "~f wants the sender's text after it"
                    : "~s wants the subject's text after it";
    return false;
}

const char *mail_limit_check(const char *text, bool *summaries) {
    const char *why = NULL;
    term_t t;
    *summaries = false;
    if (strlen(text) > MAIL_LIMIT_MAX)
        return "the limit is too long";
    while (next_term(&text, &t, &why))
        *summaries |= t.text.at != NULL;
    return why;
}

static unsigned char fold(char c) {
    return c >= 'A' && c <= 'Z' ? (unsigned char)(c + ('a' - 'A')) : (unsigned char)c;
}

static bool has(const char *in, word_t w) {
    bool folded = true;
    for (size_t i = 0; i < w.len; i++)
        folded &= !(w.at[i] >= 'A' && w.at[i] <= 'Z');
    for (size_t n = strlen(in); n >= w.len; n--, in++) {
        size_t k = 0;
        while (k < w.len && (folded ? fold(in[k]) : (unsigned char)in[k]) == (unsigned char)w.at[k])
            k++;
        if (k == w.len)
            return true;
    }
    return false;
}

static bool flag_holds(char kind, const mail_limit_msg_t *m) {
    switch (kind) {
    case 'N':
        return !(m->flags & IMAP_FLAG_SEEN);
    case 'F':
        return m->flags & IMAP_FLAG_FLAGGED;
    case 'A':
        return m->flags & IMAP_FLAG_ANSWERED;
    case 'D':
        return m->deleted;
    default:
        return m->tagged;
    }
}

mail_limit_match_t mail_limit_match(const char *text, const mail_limit_msg_t *m) {
    const char *why = NULL;
    mail_limit_match_t is = MAIL_LIMIT_YES;
    term_t t;
    while (next_term(&text, &t, &why)) {
        if (!t.text.at) {
            if (!flag_holds(t.kind, m))
                return MAIL_LIMIT_NO;
        } else if (!m->s) {
            is = MAIL_LIMIT_NO_SUMMARY;         // unless a flag further on doesn't hold
        } else if (!(t.kind != 's' && has(m->s->from, t.text)) &&
                   !(t.kind != 'f' && has(m->s->subject, t.text))) {
            return MAIL_LIMIT_NO;
        }
    }
    return is;
}
