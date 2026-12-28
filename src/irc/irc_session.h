// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// One IRC session as a client runs it: the login (NICK and USER, another nickname when the one
// asked for is taken, SASL PLAIN when there is a password), PING answered, what is sent held to a
// rate networks accept, and QUIT. Pure C over a transport the caller gives (irc_io_t: a TLS
// connection on the board, a script in the tests), so it is host-tested
// (tests/test_irc_session.c) and fuzzed with any bytes as the server's
// (tests/fuzz/fuzz_irc_session.c).
//
// Non-blocking, for the main loop: irc_session_step() does a bounded amount of reading and
// writing and returns the state. Time comes from the caller (now_ms). A login not done within
// IRC_LOGIN_MS fails the session. After it, a server that says nothing for IRC_SILENT_MS is sent a
// PING, and fails it if there is still nothing IRC_ANSWER_MS later.
//
// A session with a password logs in with it or not at all: a server that offers no SASL PLAIN, or
// that says welcome before the password was accepted, fails the session. The password goes in
// once, at the start: it is encoded at once, and wiped when that line has been handed to the
// transport, or when the session ends.
//
// What a server can make the session keep is fixed: one line, one PING's answer (the newest: a
// server that asks again before the last answer has gone gets one), and its nickname.

#ifndef SOS_IRC_SESSION_H
#define SOS_IRC_SESSION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "irc/irc_msg.h"

#define IRC_LOGIN_MS   60000
#define IRC_SILENT_MS  120000
#define IRC_ANSWER_MS  60000
#define IRC_QUIT_MS    2000             // how long QUIT waits for the server to close
#define IRC_READ_MAX   1024             // bytes read per step at most
#define IRC_LINES_MAX  32               // the server's lines taken per step at most
// Lines sent: IRC_BURST at once, then one every IRC_LINE_MS. RFC 2812 (§5.8) has servers count 2 s
// for each line and close on a client 10 s ahead.
#define IRC_BURST      5
#define IRC_LINE_MS    2000
#define IRC_QUEUE_MAX  1024             // lines waiting for their turn, bytes
#define IRC_NICK_TRIES 4                // the nickname asked for, then with '_' added
#define IRC_USER_MAX   64               // the SASL login name
#define IRC_PASS_MAX   128
#define IRC_ERROR_MAX  160

// The connection. read: > 0 bytes read, 0 none yet, < 0 closed or failed. write: bytes accepted
// (0: would block), < 0 failed.
typedef struct {
    int (*read)(void *ctx, uint8_t *buf, size_t cap);
    int (*write)(void *ctx, const uint8_t *buf, size_t n);
    void *ctx;
    // The line "AUTHENTICATE <base64 of NUL, the name, NUL, the password>", for a caller that hasn't the password
    // itself. > 0: all of it is taken, 0: not all yet, call again; < 0 failed. NULL: irc_session_start() has it.
    int (*login)(void *ctx);
} irc_io_t;

typedef enum {
    IRC_S_LOGIN,        // until the server's welcome (001)
    IRC_S_READY,
    IRC_S_QUIT,         // QUIT asked: waiting for the server to close
    IRC_S_DONE,         // closed after QUIT
    IRC_S_FAILED,       // see irc_session_error()
} irc_state_t;

// A message from the server, in both IRC_S_LOGIN and IRC_S_READY; not PING, PONG, CAP and
// AUTHENTICATE, which are the session's. Its text is the server's as it came: irc_plain() before
// it is shown. Called after the session has taken note of it (`nick` is the new one after a
// NICK of ours). `m` is valid during the call, which may send, and may change its arguments' text.
typedef void (*irc_message_fn)(void *ctx, irc_msg_t *m);

typedef struct {
    irc_io_t io;
    irc_message_fn on_message;
    void *ctx;
    irc_state_t st;
    irc_reader_t in;
    uint8_t got[256];                   // read, and not all taken yet
    size_t got_len, got_at;
    bool more;                          // the last step stopped at its limit: there may be more
    char nick[IRC_NAME_MAX];            // ours: asked for, then what the server says it is
    char wanted[IRC_NICK_MAX + 1];
    unsigned tries;
    bool ascii;                         // names by a CASEMAPPING that isn't rfc1459: []\~ have
                                        // no other case
    // SASL. `sasl` is the encoded name and password, "" once sent or without any.
    bool auth;                          // log in with a password
    unsigned char auth_at;              // how far it is
    bool offered;                       // CAP LS named sasl
    bool login_due;                     // io.login() is to be called, until it has taken the line
    char sasl[4 * ((IRC_USER_MAX + IRC_PASS_MAX + 4) / 3) + 1];
    // Sending: `wire` is the line going out, `queue` whole lines waiting for their turn.
    char wire[IRC_LINE_MAX + 3];
    size_t wire_len, wire_at;
    char queue[IRC_QUEUE_MAX];
    size_t queue_len;
    uint32_t credit_ms;                 // what may be sent now, IRC_LINE_MS a line
    uint32_t credit_at;                 // when it was last counted
    char pong[IRC_LINE_MAX + 1];
    bool pong_due;
    uint32_t started_ms, heard_ms, asked_ms;
    bool asked;                         // our PING waits for an answer, or to go out
    bool ping_due;                      // ... to go out
    char error[IRC_ERROR_MAX];
} irc_session_t;

// Start on a connection that is ready: `nick` (irc_nick_ok()), and for SASL a login name and the
// password's n bytes (user NULL: none; pass NULL: io->login sends them). False if one of them can't be sent (the session has then
// failed, and says why).
bool irc_session_start(irc_session_t *s, const irc_io_t *io, irc_message_fn on_message, void *ctx,
                       const char *nick, const char *user, const char *pass, size_t n,
                       uint32_t now_ms);

irc_state_t irc_session_step(irc_session_t *s, uint32_t now_ms);

// It has something to do now, not only when the server says something, the connection takes more
// again, or time passes.
bool irc_session_busy(const irc_session_t *s, uint32_t now_ms);

typedef enum {
    IRC_SENT,           // queued: it goes out in its turn
    IRC_FULL,           // too many lines wait: nothing was queued
    IRC_BAD,            // it can't be one line (irc_build())
    IRC_OFFLINE,        // not logged in
} irc_sent_t;

// Send a message (irc_build()'s arguments).
irc_sent_t irc_session_send(irc_session_t *s, const char *cmd, const char *const *args, unsigned n);

// Leave: QUIT goes out before what is queued and is the last line that does. Then the session waits
// for the server to close (IRC_QUIT_MS at most). Before the login is done, it is DONE at once.
void irc_session_quit(irc_session_t *s, const char *why, uint32_t now_ms);

// Why it failed: one line of plain text (irc_plain()), "" if it hasn't.
const char *irc_session_error(const irc_session_t *s);

// Ours, as the server compares names.
bool irc_session_is_me(const irc_session_t *s, const char *name);

// Zero what it holds.
void irc_session_wipe(irc_session_t *s);

#endif
