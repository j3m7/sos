// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What the mail reader's `l` may say (docs/design/mail-reader-2.md §6): words with spaces between
// them, every one of which has to hold for a message to be shown.
//
//   text              the sender or the subject has it
//   ~f text  ~s text  the sender has it; the subject has it
//   ~N ~F ~A ~D ~T    not seen, flagged, answered, deleted, tagged
//
// Text is looked for as the list's `/` does: case is ignored (ASCII only) unless the word has a
// capital. Pure: no card, nothing allocated (tests/test_mail_limit.c).

#ifndef SOS_MAIL_LIMIT_H
#define SOS_MAIL_LIMIT_H

#include <stdbool.h>

#include "proto/summary.h"

#define MAIL_LIMIT_MAX 64           // bytes of a limit's text, without its NUL

// NULL if `text` can be used, else why not, in words. *summaries: it has a word that looks at the
// sender or the subject. A text of spaces alone holds for every message.
const char *mail_limit_check(const char *text, bool *summaries);

// A message, as far as a limit looks at it.
typedef struct {
    unsigned flags;                 // IMAP_FLAG_*, a waiting change applied
    bool deleted, tagged;
    const mail_summary_t *s;        // NULL: it has none
} mail_limit_msg_t;

typedef enum {
    MAIL_LIMIT_NO,
    MAIL_LIMIT_YES,
    MAIL_LIMIT_NO_SUMMARY,          // the ~N words hold, and there is no summary to look at
} mail_limit_match_t;

// Whether the words of `text`, which mail_limit_check() passed, hold for the message.
mail_limit_match_t mail_limit_match(const char *text, const mail_limit_msg_t *m);

#endif
