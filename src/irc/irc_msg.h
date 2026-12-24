// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// IRC messages (RFC 1459, RFC 2812): the lines of the server's stream, a line taken apart, a line
// put together, and the text in one made plain. Pure C, no allocation, host-tested
// (tests/test_irc_msg.c) and fuzzed (tests/fuzz/fuzz_irc_msg.c).
//
// A message is one line of at most 512 bytes with its CR LF: an optional ":<source> ", the command
// (a word or a three-digit numeric), and up to 15 arguments, of which the last may hold spaces
// after a ':'. IRCv3 message tags ("@<tags> " in front) are skipped as they arrive, whatever
// their length: the client asks for no capability that brings any.

#ifndef SOS_IRC_MSG_H
#define SOS_IRC_MSG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define IRC_LINE_MAX 510                // a line's bytes without its CR LF
#define IRC_ARGS_MAX 15
#define IRC_NAME_MAX 64                 // a nickname or a channel's name as the client keeps it

// --- the stream's lines ---------------------------------------------------------------------------

typedef struct {
    char line[IRC_LINE_MAX + 1];        // the line so far; whole once irc_reader_feed() says so
    size_t len;
    bool tags;                          // inside the tags in front of it
    bool done;                          // `line` was handed over: the next byte starts another
    bool cut;                           // the line was longer than IRC_LINE_MAX: the rest is lost
} irc_reader_t;

void irc_reader_init(irc_reader_t *r);

// Take bytes from data[0..n) up to the end of a line (CR, LF or both). True when r->line holds a
// whole line, a C string, valid until the next call; *used says how many bytes were taken: call
// again with the rest. Empty lines are skipped. A NUL in a line is '?'.
bool irc_reader_feed(irc_reader_t *r, const uint8_t *data, size_t n, size_t *used);

// --- a line taken apart ----------------------------------------------------------------------------

typedef struct {
    const char *source;                 // the nickname or the server's name; "" for none
    const char *userhost;               // what follows it, "user@host"; "" for none
    const char *cmd;
    unsigned num;                       // the numeric, 1-999; 0 for a word
    unsigned argc;
    const char *arg[IRC_ARGS_MAX];      // never NULL: "" past argc
} irc_msg_t;

// Split `line` in place; *m points into it. False if it isn't a message (no command).
bool irc_parse(char *line, irc_msg_t *m);

// --- a line put together ---------------------------------------------------------------------------

// "<cmd> <args...>\r\n" into out (at least IRC_LINE_MAX + 3 bytes to hold any, a C string), the
// last argument after a ':' where it needs one. Its length; 0, with out empty, if it can't be one
// line: over IRC_LINE_MAX, a CR or LF anywhere, or an argument before the last that is empty,
// holds a space or starts with ':'.
size_t irc_build(char *out, size_t cap, const char *cmd, const char *const *args, unsigned n);

// --- text ------------------------------------------------------------------------------------------

// Someone else's text as one line of plain text, for the screen: mIRC's formatting codes (colours
// with their numbers, bold, ...) left out, the rest through termtext_filter(), a tab a space. Cut
// to fit `cap` (> 0) on a character's boundary. The length.
size_t irc_plain(char *out, size_t cap, const char *in);
// The same for a name (a nickname, a channel): one word, as a tab and every kind of space in
// it is '.'. What follows a name on the screen can then not be part of it.
size_t irc_plain_name(char *out, size_t cap, const char *in);

// A CTCP request or answer in a PRIVMSG or NOTICE ("\x01ACTION waves\x01"): its word into `word`
// (cut to cap), upper case, and *rest what follows it, in place (the closing \x01 is taken off).
// False if `text` isn't one.
bool irc_ctcp(char *text, char *word, size_t cap, const char **rest);

// Two names the same, ignoring case as servers do: ASCII, and with `rfc1459` also {}|^ as the
// lower case of []\~.
bool irc_same(const char *a, const char *b, bool rfc1459);

// A nickname the client may ask for: 1-30 of letters, digits and -[]\`_^{|}, not starting with
// a digit or '-'.
#define IRC_NICK_MAX 30
bool irc_nick_ok(const char *s);
// Starts as a channel's name does ('#' or '&'), and is one: no space, comma or control
// character, at most IRC_NAME_MAX - 1 bytes.
bool irc_is_channel(const char *s);
// A name a message can go to: a channel or somebody's nickname, as a server may spell it: 1 to
// IRC_NAME_MAX - 1 bytes, no space, comma or control character, not starting with ':'.
bool irc_target_ok(const char *s);

#endif
