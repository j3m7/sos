// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// One SMTP submission session as a client runs it (docs/design/email-send.md §5.1): the server's
// greeting, EHLO (with an address literal, once more with the From domain if the server refuses
// that), AUTH PLAIN (or LOGIN), then ready: any number of messages (MAIL FROM, RCPT TO each,
// DATA, the message dot-stuffed, the final dot), then QUIT. Pure C over a transport the caller
// gives (mail_io_t: implicit TLS on the board, a fake server in the tests), host-tested and
// fuzzed with any bytes as the server's.
//
// Non-blocking, for the main loop: smtp_step() does a bounded amount of reading and writing and
// returns the state. Time comes from the caller: a server that says nothing for SMTP_TIMEOUT_MS
// (SMTP_DOT_TIMEOUT_MS after the final dot, RFC 5321 §4.5.3.2) fails the session, as does a
// login not done within SMTP_LOGIN_MS.
//
// What happened to a message is one of three outcomes (§5.2): not sent (refused, stopped, or the
// connection lost before the final dot was written), sent (250 after the dot), or maybe sent (the
// dot was written, then no answer). A recipient the server refuses ends that message: RSET, not
// sent, nothing goes to the others (no partial delivery); the session is READY again, and
// whether to send another message or QUIT is the caller's choice. The message's source is asked once more
// at its end, before the dot (smtp_body_t.check): that is where the caller checks the bytes it
// handed over are the bytes the person confirmed (§7); a refusal there closes nothing yet, writes
// no dot, and the message is not sent.
//
// The password goes in once, at smtp_start(), encoded at once; the copies are wiped as soon as
// they have gone out, or when the session ends. A program never has it: there core 0 sends it, by
// smtp_start_login()'s hook. Server texts kept are printable ASCII.

#ifndef SOS_MAIL_SMTP_H
#define SOS_MAIL_SMTP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "proto/account.h"
#include "proto/session.h"               // mail_io_t
#include "proto/smtp_reply.h"

#define SMTP_TIMEOUT_MS     120000      // silence while waiting for a reply
#define SMTP_DOT_TIMEOUT_MS 600000      // ...for the reply to the final dot
#define SMTP_LOGIN_MS       90000       // from the start to logged in
#define SMTP_READ_MAX       2048        // bytes read per step at most
#define SMTP_STEP_BYTES     4096        // message bytes taken from the source per step at most
#define SMTP_RCPT_MAX       20          // recipients per message
#define SMTP_ADDR_MAX       254         // bytes of an address (RFC 5321 §4.5.3.1.3)
#define SMTP_CHUNK          512         // message bytes read from the source at once
#define SMTP_OUT_MAX        1100        // a command line, or a chunk dot-stuffed with its end
#define SMTP_EHLO_LITERAL   "[127.0.0.1]"

typedef enum {
    SMTP_S_GREETING,    // waiting for the 220
    SMTP_S_EHLO,        // EHLO sent
    SMTP_S_AUTH,        // AUTH PLAIN (or LOGIN's password) sent: waiting for 235
    SMTP_S_AUTH_LOGIN,  // AUTH LOGIN sent: waiting for 334 (the user name)
    SMTP_S_AUTH_USER,   // LOGIN's user name sent: waiting for 334 (the password)
    SMTP_S_READY,       // logged in: smtp_send() or smtp_quit()
    SMTP_S_MAIL,        // MAIL FROM sent
    SMTP_S_RCPT,        // an RCPT TO sent
    SMTP_S_DATA,        // DATA sent: waiting for 354
    SMTP_S_BODY,        // the message going out
    SMTP_S_DOT,         // the final dot queued or written: waiting for the 250
    SMTP_S_RSET,        // RSET sent after a refusal: the message isn't sent
    SMTP_S_QUIT,        // QUIT sent
    SMTP_S_DONE,        // quit cleanly
    SMTP_S_FAILED,      // see smtp_error() (and smtp_outcome() for a message under way)
} smtp_state_t;

typedef enum {
    SMTP_NOT_SENT,
    SMTP_SENT,
    SMTP_MAYBE_SENT,
} smtp_outcome_t;

enum {
    SMTP_CAP_AUTH_PLAIN = 1u << 0,
    SMTP_CAP_AUTH_LOGIN = 1u << 1,
    SMTP_CAP_SIZE       = 1u << 2,
};

// The message's bytes (the .eml, CRLF line ends: a bare LF or CR is sent as CRLF). read: > 0
// bytes, 0 at its end, < 0 can't be read. check: at the end, before the final dot: NULL to send,
// else why not (kept in smtp_error()).
typedef struct {
    int (*read)(void *ctx, uint8_t *buf, size_t cap);
    const char *(*check)(void *ctx);
    void *ctx;
} smtp_body_t;

// The envelope: addresses as the draft parser checked them (no '<', '>', space or control: the
// engine refuses any that has one, whatever the caller checked). The address strings must stay
// valid until the message's outcome is known; the array of rcpt pointers and the struct itself
// are copied by smtp_send(), so they may be on the caller's stack (#481).
typedef struct {
    const char *from;
    const char *const *rcpt;
    unsigned nrcpt;
    uint32_t size;                      // the message's bytes, for SIZE
} smtp_envelope_t;

// Which credentials smtp_start_login()'s hook is to write.
typedef enum {
    SMTP_LOGIN_NONE,
    SMTP_LOGIN_PLAIN,                   // base64("\0user\0password")
    SMTP_LOGIN_PASSWORD,                // base64(password)
} smtp_login_t;

typedef struct {
    smtp_reply_t r;
    mail_io_t io;
    smtp_state_t st;
    uint32_t last_ms, start_ms;
    uint32_t wait_ms;                   // when the reply now awaited began to be awaited (#532)
    char domain[SMTP_ADDR_MAX + 1];     // EHLO's fallback name: the From address's domain
    bool ehlo_again;                    // the literal was refused: EHLO <domain> sent
    unsigned ehlo_lines;
    unsigned caps;
    uint32_t size_max;                  // SIZE's limit (0: none given)
    char sasl[352];                     // PLAIN: base64("\0user\0password")
    size_t sasl_len;
    char login_user[176];               // LOGIN: base64(user)
    char sasl2[176];                    // LOGIN: base64(password)
    size_t sasl2_len;
    int (*login)(void *ctx, smtp_login_t what);     // sends the credentials instead of sasl and sasl2
    smtp_login_t login_due;             // login() is to be called with this, until it has taken them
    uint8_t out[SMTP_OUT_MAX];
    size_t out_len, out_pos;
    // The message under way.
    smtp_envelope_t env;                // env.rcpt points at rcpt below
    const char *rcpt[SMTP_RCPT_MAX];    // the caller's rcpt pointers, copied
    smtp_body_t body;
    unsigned rcpt_i;
    int refused;                        // the recipient refused (index), -1: none (or MAIL FROM)
    smtp_state_t refused_at;            // where: SMTP_S_MAIL, _RCPT, _DATA or _DOT (READY: not)
    uint8_t prev;                       // the last source byte (CRLF and dot-stuffing)
    bool line_start;
    size_t dot_at;                      // where the final dot starts in out (SIZE_MAX: not queued)
    bool dot_out;                       // a byte of the final dot has gone to the transport
    smtp_outcome_t outcome;
    unsigned code;                      // the message's last reply's code (a refusal's, not RSET's)
    char text[SMTP_TEXT_MAX + 1];       // ...and its text
    char error[SMTP_TEXT_MAX + 1 + 96];
} smtp_t;

// Start a session over io for user with the password (n bytes); domain is the From address's
// domain (EHLO's second try). The connection should be open: the greeting is read first. False,
// with the session failed, if the credentials can't be sent (too long, a NUL in them) or the
// domain isn't a host name.
bool smtp_start(smtp_t *s, const mail_io_t *io, const char *user, const char *password, size_t n,
                const char *domain, uint32_t now_ms);

// The same over a connection whose greeting has been had, in the clear, before TLS began
// (mail/starttls.h): EHLO goes first, and what the server offers is learned from its answer to
// that alone.
bool smtp_start_greeted(smtp_t *s, const mail_io_t *io, const char *user, const char *password,
                        size_t n, const char *domain, uint32_t now_ms);

// The same two (`greeted`: the second) for a caller that doesn't have the password. login (with io's
// ctx) writes what it is asked for to the connection, and no more, behind what io->write() took: 1
// once it has taken it, 0 for not now, < 0 failed. It is asked again until it has, and at most once
// for a session after that.
bool smtp_start_login(smtp_t *s, const mail_io_t *io, const char *user,
                      int (*login)(void *ctx, smtp_login_t what), const char *domain, bool greeted,
                      uint32_t now_ms);
// Is there something for the connection to take?
bool smtp_sending(const smtp_t *s);

smtp_state_t smtp_step(smtp_t *s, uint32_t now_ms);

// From SMTP_S_READY: send one message. The session is READY again once its outcome is known
// (smtp_outcome(), smtp_refused(), smtp_text() for the server's queue id or refusal), or FAILED.
// False, with the session still READY and smtp_error() saying why, if the envelope breaks a rule
// or the message is larger than the server's SIZE.
bool smtp_send(smtp_t *s, const smtp_envelope_t *env, const smtp_body_t *body, uint32_t now_ms);

// From SMTP_S_READY: QUIT. DONE once the server answers or closes.
void smtp_quit(smtp_t *s, uint32_t now_ms);

// Stop now (Ctrl-C): the session is FAILED ("stopped"); a message whose dot hadn't gone out is
// not sent, one whose dot had is maybe sent. The caller closes the connection.
void smtp_abort(smtp_t *s);

smtp_outcome_t smtp_outcome(const smtp_t *s);
int smtp_refused(const smtp_t *s);
// The refusal's code (450, 550, 552...) and the step it came at: MAIL, RCPT, DATA or the dot.
unsigned smtp_code(const smtp_t *s);
smtp_state_t smtp_refused_at(const smtp_t *s);
const char *smtp_text(const smtp_t *s);
const char *smtp_error(const smtp_t *s);

#endif
