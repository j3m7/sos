// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// One IMAP session as a client runs it (docs/design/email-sync.md §3): the server's greeting,
// CAPABILITY when the greeting didn't carry it, AUTHENTICATE PLAIN (in one line with SASL-IR,
// else after the server's "+"), then ready for the work, then LOGOUT. Pure C over a transport the
// caller gives (mail_io_t: a TLS connection on the board, a script in the tests), so it is
// host-tested and fuzzed with any bytes as the server's.
//
// Non-blocking, for the main loop: mail_session_step() does a bounded amount of reading and
// writing and returns the state. Time comes from the caller (now_ms): a server that says nothing
// for MAIL_SESSION_TIMEOUT_MS fails the session, and so does a login not done within
// MAIL_SESSION_LOGIN_MS. A server that answers a command before the transport has taken all of
// it fails it too (and the buffer is wiped).
//
// The password goes in once, at mail_session_start(): it is encoded into the AUTHENTICATE line at
// once and the copy is wiped as soon as that line has been handed to the transport (or the
// session ends). What the server says (its texts, an [ALERT]) is someone else's data: the texts
// this module keeps (mail_session_error(), mail_session_alert()) are printable ASCII only,
// anything else replaced by '?', and cut at MAIL_SESSION_TEXT_MAX.

#ifndef SOS_MAIL_SESSION_H
#define SOS_MAIL_SESSION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mail/account.h"
#include "mail/imap.h"

#define MAIL_SESSION_TIMEOUT_MS 30000   // silence while waiting for an answer
#define MAIL_SESSION_LOGIN_MS   60000   // from the start to logged in, however the server paces it
#define MAIL_SESSION_TEXT_MAX   159
#define MAIL_SESSION_READ_MAX   2048    // bytes read per step at most
#define MAIL_SESSION_OUT_MAX    512     // the longest command (AUTHENTICATE PLAIN with SASL-IR)

// The connection. read: > 0 bytes read, 0 none yet, < 0 closed or failed. write: bytes accepted
// (0: would block), < 0 failed.
typedef struct {
    int (*read)(void *ctx, uint8_t *buf, size_t cap);
    int (*write)(void *ctx, const uint8_t *buf, size_t n);
    void *ctx;
} mail_io_t;

typedef enum {
    MAIL_S_GREETING,    // waiting for the server's greeting
    MAIL_S_CAPA,        // CAPABILITY sent (before login, or after it when the login's answer
                        // didn't say what the server offers now)
    MAIL_S_AUTH,        // AUTHENTICATE PLAIN sent
    MAIL_S_READY,       // logged in: the work goes here (later phases), or mail_session_logout()
    MAIL_S_LOGOUT,      // LOGOUT sent
    MAIL_S_DONE,        // logged out cleanly
    MAIL_S_FAILED,      // see mail_session_error()
} mail_state_t;

// The capabilities the client looks at.
enum {
    MAIL_CAP_IMAP4REV1  = 1u << 0,      // IMAP4rev1 (or IMAP4rev2)
    MAIL_CAP_AUTH_PLAIN = 1u << 1,
    MAIL_CAP_SASL_IR    = 1u << 2,
    MAIL_CAP_LOGINDISABLED = 1u << 3,
    MAIL_CAP_LITERALPLUS = 1u << 4,     // LITERAL+
    MAIL_CAP_IDLE       = 1u << 5,
    MAIL_CAP_UIDPLUS    = 1u << 6,
    MAIL_CAP_MOVE       = 1u << 7,
    MAIL_CAP_SPECIAL_USE = 1u << 8,
    MAIL_CAP_CONDSTORE  = 1u << 9,
};

typedef struct {
    imap_parser_t p;
    mail_io_t io;
    mail_state_t st;
    uint32_t last_ms;                   // when the server last said something (or we started)
    uint32_t start_ms;
    unsigned tagn;                      // the last tag used: "a<tagn>"
    char tag[IMAP_TAG_MAX + 1];         // the command waiting for its completion ("" if none)
    // Events from the parser, handled after each feed.
    bool greeted, done, cont, bye;
    imap_status_t done_st;
    unsigned caps;
    bool caps_known;
    bool caps_fresh;                    // since the last command that could change them
    bool logged_in;
    bool sasl_sent;                     // the encoded credentials went out
    char sasl[352];                     // base64("\0user\0password"), wiped once sent
    size_t sasl_len;
    uint8_t out[MAIL_SESSION_OUT_MAX];  // what is still to be written
    size_t out_len, out_pos;
    char text[MAIL_SESSION_TEXT_MAX + 1];   // the last completion's text (filtered)
    char alert[MAIL_SESSION_TEXT_MAX + 1];  // the last [ALERT] (filtered), "" if none
    char error[MAIL_SESSION_TEXT_MAX + 1 + 64];
} mail_session_t;

// Start a session over io for `user` with `password` (n bytes). The connection should be open
// (the greeting is the first thing read). False, with the session failed, if the credentials
// can't be sent (too long, a NUL in them).
bool mail_session_start(mail_session_t *s, const mail_io_t *io, const char *user,
                        const char *password, size_t n, uint32_t now_ms);

// Advance. Returns the state.
mail_state_t mail_session_step(mail_session_t *s, uint32_t now_ms);

// From MAIL_S_READY: send LOGOUT. The session is then MAIL_S_DONE once the server has answered
// (or closed after its BYE).
void mail_session_logout(mail_session_t *s, uint32_t now_ms);

// Why the session failed ("" if it hasn't).
const char *mail_session_error(const mail_session_t *s);

// The server's last [ALERT] text ("" if none): RFC 3501 says it must be shown to the user.
const char *mail_session_alert(const mail_session_t *s);

// The capabilities known (MAIL_CAP_*), once past the greeting or CAPABILITY.
unsigned mail_session_caps(const mail_session_t *s);

// Wipe the credentials and everything else (call when done with the session, failed or not).
void mail_session_wipe(mail_session_t *s);

#endif
