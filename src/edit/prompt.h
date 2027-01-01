// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_PROMPT_H
#define SOS_PROMPT_H

#include <stdbool.h>
#include <stddef.h>

// The bottom line of a full-screen view (#964): a text prompt ("Search: "), a choice ("replace?
// Y yes, N no"), or a message. One for the editor, the pager and the views to come, so each
// doesn't handle UTF-8 Backspace, the length cap, the cancel keys and the drawing by itself.
// Pure C, host tested: keys (keys.h codes) in, a row for the frame driver (screen.h) out. The
// view embeds a prompt_t, gives it the keys first, and acts on what prompt_key() returns.

// The key that stops a search or a replace, as the bottom row names it. Ctrl-G stops them too, and is the only one in a
// program that Ctrl-C ends: there sdk/view/view.c answers (built with PROMPT_IN_PROGRAM, sdk/view/files.sh).
#ifdef PROMPT_IN_PROGRAM
const char *prompt_stop_key(void);
#else
static inline const char *prompt_stop_key(void) {
    return "Ctrl-C";
}
#endif

#define PROMPT_TEXT_MAX 64              // bytes typed at a text prompt
#define PROMPT_MSG_MAX  128             // a message or a choice's question, with its NUL

typedef enum {
    PROMPT_IDLE,                        // nothing asked; a message may be shown
    PROMPT_TEXT,
    PROMPT_CHOICE,
} prompt_mode_t;

typedef enum {
    PROMPT_NOT_MINE,    // nothing was asked: the key is the view's. A message, unless it is
                        // progress, is gone with it.
    PROMPT_TYPING,      // taken; still open
    PROMPT_ENTER,       // a text prompt answered: prompt_text() is the answer. Closed.
    PROMPT_CHOSE,       // a choice answered: prompt_choice() is its key. Closed.
    PROMPT_CANCEL,      // closed without an answer
} prompt_result_t;

typedef struct {
    unsigned char mode;                 // prompt_mode_t
    bool keep;                          // the message is progress: keys don't clear it
    int also;                           // a text prompt's own cancel key (the one that opened it)
    int choice;                         // the last choice's key, lower case
    const char *label;                  // a text prompt's label (the caller's string)
    const char *keys;                   // a choice's keys, lower case (the caller's string)
    size_t cap;                         // a text prompt's limit, at most PROMPT_TEXT_MAX
    size_t len;
    char text[PROMPT_TEXT_MAX + 1];     // what was typed; the answer after PROMPT_ENTER
    char msg[PROMPT_MSG_MAX];           // the message
    char question[PROMPT_MSG_MAX];      // a choice's question
} prompt_t;

// Nothing asked, nothing shown.
void prompt_init(prompt_t *p);

// A message, shown until the next key (cut to PROMPT_MSG_MAX on a character's boundary). ""
// clears. While a text prompt or a choice is open it waits under it, and shows once the prompt
// closes (a sync's word under a question doesn't hide the question).
void prompt_message(prompt_t *p, const char *msg);
// The same, but it stays over keys, until the next message or prompt_progress(p, "") (a sync's
// progress line).
void prompt_progress(prompt_t *p, const char *msg);

// Open a text prompt: `label` (kept by pointer, "Search: "), the text to start from (NULL or ""
// for none, and it may be this prompt's own text, the last answer; cut to `cap` on a
// character's boundary), the most bytes it takes (at most
// PROMPT_TEXT_MAX), and a key that cancels it besides Ctrl-C, Ctrl-G and Ctrl-Q (the key that
// opened it, 0 for none). Only whole characters go in: one that doesn't fit is refused.
void prompt_ask(prompt_t *p, const char *label, const char *prefill, size_t cap, int also);

// Open a choice: `question` is shown ("replace? Y yes, N no, A all"; copied, and a message
// shown before it is cleared), `keys` are the letters that answer it, lower case, kept by
// pointer ("yna"); a letter answers in either case. Ctrl-C, Ctrl-G and Ctrl-Q cancel; any other
// key is ignored. Once it is answered the line shows a message that came meanwhile, or nothing.
void prompt_choose(prompt_t *p, const char *question, const char *keys);

// Close whatever is open, without an answer (the view is leaving the question itself). The
// message stays.
void prompt_close(prompt_t *p);

// A key. See prompt_result_t.
prompt_result_t prompt_key(prompt_t *p, int key);

static inline bool prompt_open(const prompt_t *p) {
    return p->mode != PROMPT_IDLE;
}
// The text prompt's answer (also while typing).
static inline const char *prompt_text(const prompt_t *p) {
    return p->text;
}
static inline int prompt_choice(const prompt_t *p) {
    return p->choice;
}

// Whether the line has anything to show: a prompt, or a message. A view whose bottom line is
// also its status row (the pager) draws the status when this is false.
bool prompt_shown(const prompt_t *p);
// The line's contents over `cols` columns, appended to out at n (after screen_row_start());
// returns the new n. A text prompt: its label and the text; when they don't fit, the end of the
// text, with a column left for the cursor, and a long label cut from its start. A choice: its
// question; when it doesn't fit, up to its last '?', then its keys, "replace? (y/n/a)"
// (cut with "…" if even that is too long). Otherwise the message, cut at the width.
size_t prompt_row(const prompt_t *p, char *out, size_t n, size_t cols);
// With a text prompt open: the column (1-based) the cursor goes to, after the text, at most
// `cols`. False otherwise: the cursor is the view's.
bool prompt_cursor(const prompt_t *p, size_t cols, int *col);

#endif
