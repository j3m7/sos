// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What the `irc` command knows while it runs: the session (irc_session.h), the conversations the
// user is in, the lines shown, and what a typed line does. Pure C: the screen (irc_view.h) reads
// the log, and the command (irc_cmd.c) gives the transport and the time.
// Host-tested (tests/test_irc_client.c).
//
// The lines are plain text (irc_plain() on everything the server sent), whole lines one after
// another, each ending in a NUL, in a buffer the caller gives; the oldest go, a quarter of it at
// once, when a new one needs their room. A line has the time and, but for the client's own,
// where it belongs:
//
//   12:34 #sos <nick> hello           a message in a channel
//   12:34 #sos * nick waves           /me
//   12:34 *nick* hello                a message to us
//   12:34 -> *nick* hello             ours to somebody
//   12:34 #sos -nick- text            a notice
//   12:34 #sos -!- nick has joined    what happened, in the client's words
//   12:34 -!- text                    ... or the server's
//
// A server can't make it keep more than that buffer and IRC_TARGETS conversations, of which those
// strangers open by writing to us take IRC_TARGETS_THEIRS at most.
//
// Which conversation is the current one, where a typed line goes, is the user's to say: it changes
// with their commands and keys, and when the server says they are in the channel of their last
// /join. That one waits for no more than the server's answer: a refusal ends it, and so does a line
// said in the current conversation. And it doesn't change while they are typing, unless there was
// none for the line to be meant for. Nothing else a server says changes it.

#ifndef SOS_IRC_CLIENT_H
#define SOS_IRC_CLIENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "irc/irc_msg.h"
#include "irc/irc_session.h"

#define IRC_TARGETS        16
#define IRC_TARGETS_THEIRS 8            // a message from a stranger opens one only below this many
#define IRC_LOG_LINE       (IRC_LINE_MAX + 2 * IRC_NAME_MAX + 32)    // a line's most, with its NUL
#define IRC_LOG_MIN        (4 * IRC_LOG_LINE)

typedef struct {
    char name[IRC_NAME_MAX];
    bool in;                            // a channel we are in; true for a person
    bool chosen;                        // the user has gone to it
    unsigned unread;                    // messages since it was last the current one
} irc_target_t;

// The log: positions count every byte ever added, so one stays good while lines go.
typedef struct {
    char *buf;
    size_t cap;
    size_t first;                       // the position of the oldest line
    size_t len;                         // bytes held
} irc_log_t;

typedef struct {
    irc_session_t s;
    irc_log_t log;
    irc_target_t target[IRC_TARGETS];
    unsigned targets;
    int current;                        // -1: none
    char asked[IRC_NAME_MAX];           // the channel of the last /join, until we are in it, it is
                                        // refused, or the user goes or speaks on; ""
    bool typing;                        // the user's line isn't empty: the caller's to keep
    char stamp[8];                      // "12:34", the caller's to keep; "" before the clock is set
    unsigned names;                     // people counted in the list of names under way
    char line[IRC_LOG_LINE];            // the line being made
} irc_client_t;

typedef enum {
    IRC_DID,                            // done, or said why not in the log
    IRC_KEEP,                           // not now: the line stays with the user
    IRC_SHOW_CHANNELS,                  // /channels: the caller's to show
    IRC_LEAVE,                          // /quit: done with; the session is in IRC_S_QUIT if there
                                        // is a server to say it to, which the caller waits for
} irc_did_t;

// Nothing in it yet; log lines go to buf (cap at least IRC_LOG_MIN bytes).
void irc_client_init(irc_client_t *c, char *buf, size_t cap);

// Start the session: irc_session_start(), with the client taking its messages.
bool irc_client_start(irc_client_t *c, const irc_io_t *io, const char *nick, const char *user,
                      const char *pass, size_t n, uint32_t now_ms);

// What the user typed: a command after '/', else a message to the current conversation ("//x"
// sends "/x").
irc_did_t irc_client_input(irc_client_t *c, char *line, uint32_t now_ms);

// Make conversation i the current one (its unread count is then 0).
void irc_client_go(irc_client_t *c, int i);
// The next one (step 1) or the one before (-1), round the ends.
void irc_client_turn(irc_client_t *c, int step);

// A line of the client's own: "12:34 -!- <text>". `text` is plain already.
void irc_client_say(irc_client_t *c, const char *text);

// --- reading the log -------------------------------------------------------------------------------

static inline size_t irc_log_end(const irc_log_t *l) {
    return l->first + l->len;
}
// The line that starts at position `at` (first <= at < irc_log_end()), a C string.
static inline const char *irc_log_line(const irc_log_t *l, size_t at) {
    return l->buf + (at - l->first);
}
// The start of the line before the one at `at`; `at` itself if that is the oldest.
size_t irc_log_before(const irc_log_t *l, size_t at);

#endif
