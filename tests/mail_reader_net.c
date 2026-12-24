// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The network side of src/mail/mail_cmd.c and mail_send.c for tests/test_mail_reader.c: what the
// reader's `$`, `s` and send run is the commands' own code (mail_sync_run(), mail_move_run(),
// mail_send_answer()), so the test needs the stand-ins mail_cmd_stubs.c gives test_mail_cmd.c for
// TLS (a connection is one to the fake IMAP server, mail_fake_server.c, or the fake SMTP server,
// smtp_fake_server.c), for the sealed password (kept behind a marker) and for the few board
// services a mail job asks of its surroundings. The shell, the card and the clock are the reader's
// test's own (a real shell, the card in memory).

#include "mail_reader_net.h"

#include <stdlib.h>
#include <string.h>

#include "core/keyprov.h"
#include "core/random.h"
#include "core/settings.h"
#include "mail/account.h"
#include "mail/mailkey.h"
#include "time/timesync.h"
#include "tls/tls.h"

fake_imap_t reader_imap;
unsigned reader_imap_opens;
unsigned reader_reads_per_step;
bool reader_net_down;
fake_smtp_t reader_smtp;
unsigned reader_smtp_opens;
bool reader_smtp_down;
static unsigned smtp_taken;                 // final dots of the connections before this one

void reader_smtp_reset(void) {
    fake_smtp_init(&reader_smtp);
    reader_smtp_opens = 0;
    reader_smtp_down = false;
    smtp_taken = 0;
}

unsigned reader_smtp_messages(void) {
    return smtp_taken + reader_smtp.messages;
}

bool reader_net_open_fails;
size_t reader_net_write_max;

bool timesync_clock_set(void) {
    return true;
}

bool random_bytes(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    static uint32_t x = 12345;
    for (size_t i = 0; i < len; i++) {
        x = x * 1103515245u + 12345u;
        out[i] = (uint8_t)(x >> 16);
    }
    return true;
}

void keyprov_wipe(void *p, size_t len) {
    volatile uint8_t *v = p;
    while (len--)
        *v++ = 0;
}

const char *settings_may_save(void) { return NULL; }
const sos_config_t *settings(void) {
    static sos_config_t cfg;                // no time zone: UTC
    return &cfg;
}

// Account passwords: kept as they are, behind a marker (the sealing is tested in test_mailseal).
#define SEAL_MARK "stub-sealed-password-for-the-tests:"

const char *mailkey_unavailable(void) {
    return NULL;
}

const char *mailkey_seal(mail_account_t *a, const char *pw, size_t n) {
    if (n + sizeof(SEAL_MARK) > sizeof(a->sealed))
        return "too long";
    memcpy(a->sealed, SEAL_MARK, sizeof(SEAL_MARK) - 1);
    memcpy(a->sealed + sizeof(SEAL_MARK) - 1, pw, n);
    a->sealed_len = sizeof(SEAL_MARK) - 1 + n;
    return NULL;
}

const char *mailkey_open(const mail_account_t *a, char *out, size_t cap) {
    size_t m = sizeof(SEAL_MARK) - 1;
    if (a->sealed_len < m || memcmp(a->sealed, SEAL_MARK, m) || a->sealed_len - m >= cap)
        return "can't open the password";
    memcpy(out, a->sealed + m, a->sealed_len - m);
    out[a->sealed_len - m] = '\0';
    return NULL;
}

// --- TLS: a connection is one to the fake IMAP server ---------------------------------------

struct tls_conn {
    mail_io_t io;
    bool fail;
    bool closed_by_server;
    tls_stats_t stats;
};

static unsigned reads_this_step;

void reader_net_step(void) {
    reads_this_step = 0;
}

tls_conn_t *tls_open(const char *host, uint16_t port, const char *alpn, uint32_t timeout_ms,
                     tls_use_t use) {
    (void)host;
    (void)alpn;
    (void)timeout_ms;
    (void)use;
    tls_conn_t *c = reader_net_open_fails ? NULL : calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    if (port == READER_IMAP_PORT) {
        reader_imap_opens++;
        fake_imap_connect(&reader_imap);
        c->io = fake_imap_io(&reader_imap);
        c->fail = reader_net_down;
    } else if (port == READER_SMTP_PORT) {
        reader_smtp_opens++;
        // The server's state anew, the test's knobs kept (a connection is a fresh session).
        fake_smtp_t knobs = reader_smtp;
        smtp_taken += reader_smtp.messages;     // a test counts what every connection took
        fake_smtp_init(&reader_smtp);
        reader_smtp.auth = knobs.auth;
        reader_smtp.size = knobs.size;
        reader_smtp.refuse_rcpt = knobs.refuse_rcpt;
        reader_smtp.refuse_mail = knobs.refuse_mail;
        reader_smtp.data_code = knobs.data_code;
        reader_smtp.dot_code = knobs.dot_code;
        reader_smtp.close_after_dot = knobs.close_after_dot;
        reader_smtp.silent_after_dot = knobs.silent_after_dot;
        reader_smtp.chunk = knobs.chunk;
        reader_smtp.wchunk = knobs.wchunk;
        reader_smtp.user = knobs.user;
        reader_smtp.password = knobs.password;
        c->io = fake_smtp_io(&reader_smtp);
        c->fail = reader_smtp_down;
    } else {
        c->fail = true;
    }
    return c;
}

// No account of these tests asks for STARTTLS (tests/test_mail_cmd.c's do).
tls_conn_t *tls_open_ex(const char *host, uint16_t port, const tls_opts_t *opts,
                        uint32_t timeout_ms, tls_use_t use) {
    (void)opts;
    return tls_open(host, port, NULL, timeout_ms, use);
}
int tls_clear_read(tls_conn_t *c, void *buf, size_t len) { (void)c; (void)buf; (void)len; return -1; }
int tls_clear_write(tls_conn_t *c, const void *buf, size_t len) { (void)c; (void)buf; (void)len; return -1; }
bool tls_start_tls(tls_conn_t *c) { (void)c; return false; }
void tls_clear_fail(tls_conn_t *c, const char *why) { (void)c; (void)why; }

tls_state_t tls_poll(tls_conn_t *c) {
    if (!c || c->fail)
        return TLS_FAILED;
    return c->closed_by_server ? TLS_CLOSED : TLS_READY;
}

int tls_read(tls_conn_t *c, void *buf, size_t len) {
    if (!c || c->fail)
        return -1;
    if (reader_reads_per_step && reads_this_step >= reader_reads_per_step)
        return 0;                           // nothing more has arrived in this step
    reads_this_step++;
    int r = c->io.read(c->io.ctx, buf, len);
    if (r < 0)
        c->closed_by_server = true;
    return r;
}

int tls_write(tls_conn_t *c, const void *buf, size_t len) {
    if (!c || c->fail)
        return -1;
    if (reader_net_write_max && len > reader_net_write_max)
        len = reader_net_write_max;         // a short write: the rest goes next time
    return c->io.write(c->io.ctx, buf, len);
}

void tls_close(tls_conn_t *c) {
    free(c);
}

const char *tls_error(const tls_conn_t *c) {
    return c && c->fail ? "connection refused (test)" : "closed";
}

const tls_stats_t *tls_stats(const tls_conn_t *c) {
    return c ? &c->stats : NULL;
}
