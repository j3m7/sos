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
// session ends). A program never has it: there core 0 sends it, by mail_session_start_login()'s hook.
// What the server says (its texts, an [ALERT]) is someone else's data: the texts
// this module keeps (mail_session_error(), mail_session_alert()) are printable ASCII only,
// anything else replaced by '?', and cut at MAIL_SESSION_TEXT_MAX.

#ifndef SOS_MAIL_SESSION_H
#define SOS_MAIL_SESSION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "proto/account.h"
#include "proto/imap.h"
#include "net/progress.h"

#define MAIL_SESSION_TIMEOUT_MS 30000   // silence while waiting for an answer
#define MAIL_SESSION_LOGIN_MS   60000   // from the start to logged in, however the server paces it
// After the login, while an answer is awaited, a progress floor (net/progress.h, #532): under
// this many bytes in a window fails, however often a byte comes. Generous: a slow command's
// occasional untagged lines stay above it; a drip of a byte every few seconds doesn't.
#define MAIL_SESSION_FLOOR_MS    120000
#define MAIL_SESSION_FLOOR_BYTES 1024
// ...and a time in all, however the answer is paced: a command (from when it was sent, or from the
// last piece of its literal) and the logout. Longer than a whole sync may take
// (MAIL_SYNC_TIME_LIMIT_MS and its grace), which ends in its own way first.
#define MAIL_SESSION_CMD_MS     (20u * 60 * 1000)
#define MAIL_SESSION_LOGOUT_MS  30000
#define MAIL_SESSION_TEXT_MAX   159
#define MAIL_SESSION_READ_MAX   2048    // bytes read per step at most
#define MAIL_SESSION_OUT_MAX    1600    // the longest command: a UID MOVE/COPY with its UID set
                                        // (cut to fit, at most 1000) and a folder name quoted
                                        // with escapes (up to 2 x 255) (2d)

// The connection. read: > 0 bytes read, 0 none yet, < 0 closed or failed. write: bytes accepted
// (0: would block), < 0 failed.
typedef struct {
    int (*read)(void *ctx, uint8_t *buf, size_t cap);
    int (*write)(void *ctx, const uint8_t *buf, size_t n);
    void *ctx;
} mail_io_t;

// The bytes of a literal that comes from elsewhere (an .eml on the card: mail_session_append()).
// read: > 0 bytes, 0 at the end, < 0 failed. check: at the end, before the literal's last byte
// goes out: NULL to finish the command, else why not (the session then fails, with the literal
// one byte short, so the server can't complete the command whatever it has received).
typedef struct {
    int (*read)(void *ctx, uint8_t *buf, size_t cap);
    const char *(*check)(void *ctx);
    void *ctx;
} mail_source_t;

typedef enum {
    MAIL_S_GREETING,    // waiting for the server's greeting
    MAIL_S_CAPA,        // CAPABILITY sent (before login, or after it when the login's answer
                        // didn't say what the server offers now)
    MAIL_S_AUTH,        // AUTHENTICATE PLAIN sent
    MAIL_S_READY,       // logged in: mail_session_command() for the work, or mail_session_logout()
    MAIL_S_BUSY,        // a command of the caller's is out; READY again when it completes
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
    uint32_t cmd_ms;                    // when the command or the logout under way was sent
    progress_t floor;                   // the answer's progress floor after the login (#532)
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
    int (*login)(void *ctx);            // sends the credentials instead of sasl[]; NULL: sasl[] has them
    bool login_due;                     // login() is to be called, until it has taken them
    uint8_t out[MAIL_SESSION_OUT_MAX];  // what is still to be written
    size_t out_len, out_pos;
    unsigned waits, wait_idx;           // synchronizing literals: send up to wait_at[wait_idx],
    size_t wait_at[IMAP_CMD_WAITS];     // then wait for the server's "+"
    imap_cmd_t cmd;                     // the caller's command being built
    char next_tag[IMAP_TAG_MAX + 1];
    const imap_handler_t *work;         // where untagged data goes while READY or BUSY
    void *work_ctx;
    char text[MAIL_SESSION_TEXT_MAX + 1];   // the last completion's text (filtered)
    char alert[MAIL_SESSION_TEXT_MAX + 1];  // the last [ALERT] (filtered), "" if none
    char error[MAIL_SESSION_TEXT_MAX + 1 + 64];
    uint8_t rest[256];                  // read but not parsed: a work handler held (#439)
    size_t rest_len, rest_pos;
    // A streamed literal (APPEND): waiting for "+", going out, or its last byte and CRLF sent.
    enum { LIT_NONE, LIT_WAIT, LIT_STREAM, LIT_TAIL } lit;
    mail_source_t lit_src;
    uint32_t lit_left;                  // bytes still to read from the source
    uint8_t lit_last;                   // the last byte, held back until the source's check
} mail_session_t;

// Start a session over io for `user` with `password` (n bytes). The connection should be open
// (the greeting is the first thing read). False, with the session failed, if the credentials
// can't be sent (too long, a NUL in them).
bool mail_session_start(mail_session_t *s, const mail_io_t *io, const char *user,
                        const char *password, size_t n, uint32_t now_ms);

// The same for a caller that doesn't have the password. login (with io's ctx) writes base64("\0user\0password") to the
// connection, and no more, behind what io->write() took: 1 once it has taken it, 0 for not now, < 0 failed. It is asked again
// until it has, at most once for a session after that.
void mail_session_start_login(mail_session_t *s, const mail_io_t *io, int (*login)(void *ctx), uint32_t now_ms);
// Is there something for the connection to take?
bool mail_session_sending(const mail_session_t *s);

// Advance. Returns the state.
mail_state_t mail_session_step(mail_session_t *s, uint32_t now_ms);

// From MAIL_S_READY: send LOGOUT. The session is then MAIL_S_DONE once the server has answered
// (or closed after its BYE).
void mail_session_logout(mail_session_t *s, uint32_t now_ms);

// --- the work, once logged in ---
//
// Untagged responses (LIST, STATUS, EXISTS, FETCH, ...) go to `h` (with ctx), from now on. The
// session keeps CAPABILITY, BYE and completions to itself.
void mail_session_handler(mail_session_t *s, const imap_handler_t *h, void *ctx);

// From inside a work handler's call: parse nothing more after the response being handled until
// mail_session_release(). mail_session_step() then reads nothing and keeps what it had read but
// not parsed; the session stays BUSY (its completion may be among those bytes) and a hold never
// counts as the server's silence. For work that mustn't run inside the parser's call, such as a
// file's rename on the card: the caller does it at its next step, then releases (#439).
void mail_session_hold(mail_session_t *s);
void mail_session_release(mail_session_t *s);
bool mail_session_held(const mail_session_t *s);

// End the session at once, without reading what the server still has to send and without
// LOGOUT: for work that would otherwise have to drain a long answer it won't use (#439). The
// session is then MAIL_S_DONE, closed by us (not a failure: the caller says why, if anything);
// mail_session_text() says `why`. The caller closes the connection.
void mail_session_abort(mail_session_t *s, const char *why);

// From MAIL_S_READY: start command `name` (an atom). Add its arguments to what this returns with
// imap_cmd_raw/number/string, then mail_session_send(). NULL if the session isn't ready.
imap_cmd_t *mail_session_command(mail_session_t *s, const char *name);

// Send the command built. The session is MAIL_S_BUSY until the server completes it, then
// MAIL_S_READY with mail_session_result() and mail_session_text(). A command that went bad
// (didn't fit, an argument that can't be sent) fails the session: false.
bool mail_session_send(mail_session_t *s, uint32_t now_ms);

// From MAIL_S_READY: APPEND to `folder` (n bytes, as LIST gave it) with `flags` ("(\\Seen)", or
// NULL) the n bytes `src` gives as the literal (docs/design/email-send.md §5.3). Without LITERAL+
// the literal waits for the server's "+"; a refusal before it ends the command (READY, NO). The
// literal goes out a piece per step, all but its last byte; then the source must be at its end
// with exactly n bytes given and its check agreeing, or the session fails with the literal one
// byte short. READY again when the server completes it (mail_session_result()). False, with the
// session still READY, if the command can't be built (n of 0, a folder name that can't be sent).
bool mail_session_append(mail_session_t *s, const char *folder, size_t folder_len,
                         const char *flags, uint32_t n, const mail_source_t *src, uint32_t now_ms);

// The last command's completion (OK, NO or BAD) and its text (filtered).
imap_status_t mail_session_result(const mail_session_t *s);
const char *mail_session_text(const mail_session_t *s);

// Why the session failed ("" if it hasn't).
const char *mail_session_error(const mail_session_t *s);

// The server's last [ALERT] text ("" if none): RFC 3501 says it must be shown to the user.
const char *mail_session_alert(const mail_session_t *s);

// The capabilities known (MAIL_CAP_*), once past the greeting or CAPABILITY.
unsigned mail_session_caps(const mail_session_t *s);

// Wipe the credentials and everything else (call when done with the session, failed or not).
void mail_session_wipe(mail_session_t *s);

#endif
