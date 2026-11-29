// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The SSH server of the fuzz targets and the recorder (see ssh_server.h).

#include "ssh_server.h"

#include <stdlib.h>
#include <string.h>

#include <wolfssl/wolfcrypt/coding.h>
#include <wolfssh/error.h>
#include <wolfssh/internal.h>           // acceptState, clientState: ssh_conn_t.logged_in
#include <wolfssh/keygen.h>
#include <wolfssh/version.h>
#include <wolfssh/wolfsftp.h>

#include "memcard.h"
#include "seed.h"

// The RNG's starting points: one for the host key, one for every connection.
#define HOSTKEY_SEED 0x5305u
#define CONN_SEED    0x5306u

// As pico-sshd (server.c SSH_PROTO_ID_STR, max_auth_tries) and src/ssh/sshd.c (the banner).
#define PROTO_ID_STR   "SSH-2.0-picoSSH wolfSSHv" LIBWOLFSSH_VERSION_STRING "\r\n"
#define MAX_AUTH_TRIES 6
#define AUTH_KEY_MAX   128          // pico-sshd's SSH_AUTH_KEY_MAX
static const char banner[] = "\r\nSOS - Small/Secure OS\r\n\r\n";

// tests/fuzz/keys/user-INSECURE-*.pub
static const char *const trusted_b64[] = {
    "AAAAC3NzaC1lZDI1NTE5AAAAIFSZu/mT5O1ktlLiD/B0Vs9WHXwpiJ5qThRd6tCU21Jz",
    "AAAAE2VjZHNhLXNoYTItbmlzdHAyNTYAAAAIbmlzdHAyNTYAAABBBCrDEyqtGeBcR/z+aLO9N7VPlMQGBDXv03Cl"
    "HHx0PjACGRiMg/hb+50ZzsFe9xyVGxt4qmjG+xcNPe54aUQU6LY=",
};
#define NTRUSTED (sizeof(trusted_b64) / sizeof(trusted_b64[0]))
static uint8_t trusted[NTRUSTED][AUTH_KEY_MAX];
static word32 trusted_len[NTRUSTED];

static WOLFSSH_CTX *ctx;

// One connection's state: what pico-sshd keeps in ssh_session_t for these callbacks.
typedef struct {
    const ssh_conn_t *conn;
    WOLFSSH *ssh;
    bool accepting;                 // CS_ACCEPT
    bool sftp;
    bool authed;                    // a key was accepted, its signature verified
    bool starved;                   // recv had nothing since the last check
    unsigned auth_tries;
    uint8_t auth_key[AUTH_KEY_MAX];
    word32 auth_key_len;
} session_t;

// --- I/O -----------------------------------------------------------------------------------------

static int io_recv(WOLFSSH *ssh, void *buf, word32 sz, void *c) {
    session_t *s = c;
    int n = s->conn->recv(ssh, buf, sz, s->conn->io_ctx);
    if (n == WS_CBIO_ERR_WANT_READ)
        s->starved = true;
    return n;
}

static int io_send(WOLFSSH *ssh, void *buf, word32 sz, void *c) {
    session_t *s = c;
    return s->conn->send(ssh, buf, sz, s->conn->io_ctx);
}

// --- pico-sshd's callbacks, in behaviour ---------------------------------------------------------

static int auth_types(WOLFSSH *ssh, void *c) {
    (void)ssh; (void)c;
    return WOLFSSH_USERAUTH_PUBLICKEY;      // auth_enabled, with an auth_cb
}

static int auth_result(byte result, WS_UserAuthData *auth, void *c) {
    session_t *s = c;
    if (!s || !auth)
        return WS_SUCCESS;
    s->auth_key_len = 0;
    if (result == WOLFSSH_USERAUTH_SUCCESS && auth->type == WOLFSSH_USERAUTH_PUBLICKEY) {
        s->authed = true;           // wolfSSH reports success only after the signature verifies
        word32 n = auth->sf.publicKey.publicKeySz;
        if (n <= sizeof(s->auth_key)) {
            memcpy(s->auth_key, auth->sf.publicKey.publicKey, n);
            s->auth_key_len = n;
        }
    }
    return WS_SUCCESS;
}

// src/ssh/sshd.c auth_cb inside pico-sshd's user_auth_cb (with its try count).
static int auth(byte type, WS_UserAuthData *a, void *c) {
    session_t *s = c;
    int ret;
    if (!a || !s)
        return WOLFSSH_USERAUTH_FAILURE;
    if (type == WOLFSSH_USERAUTH_PUBLICKEY) {
        ret = WOLFSSH_USERAUTH_FAILURE;
        if (a->sf.publicKey.publicKey) {
            ret = WOLFSSH_USERAUTH_INVALID_PUBLICKEY;
            for (size_t i = 0; i < NTRUSTED; i++)
                if (a->sf.publicKey.publicKeySz == trusted_len[i] &&
                    !memcmp(a->sf.publicKey.publicKey, trusted[i], trusted_len[i]))
                    ret = WOLFSSH_USERAUTH_SUCCESS;
        }
    } else {
        ret = WOLFSSH_USERAUTH_INVALID_AUTHTYPE;
    }
    if (ret != WOLFSSH_USERAUTH_SUCCESS && ret != WOLFSSH_USERAUTH_INVALID_AUTHTYPE &&
        ++s->auth_tries >= MAX_AUTH_TRIES)
        ret = WOLFSSH_USERAUTH_REJECTED;
    return ret;
}

static int req_shell(WOLFSSH_CHANNEL *channel, void *c) {
    (void)channel; (void)c;
    return WS_SUCCESS;
}

static int req_subsys(WOLFSSH_CHANNEL *channel, void *c) {
    session_t *s = c;
    const char *cmd = wolfSSH_ChannelGetSessionCommand(channel);
    if (s && cmd && wolfSSH_ChannelGetSessionCommandSz(channel) == 4 && !strcmp(cmd, "sftp") &&
        channel == wolfSSH_ChannelNext(s->ssh, NULL) && s->accepting) {
        s->sftp = true;
        return WS_SUCCESS;
    }
    return WS_ERROR;
}

static int req_exec(WOLFSSH_CHANNEL *channel, void *c) {
    (void)channel; (void)c;
    return WS_ERROR;
}

// --- setup ---------------------------------------------------------------------------------------

void ssh_server_init(void) {
    if (ctx)
        return;
    if (wolfSSH_Init() != WS_SUCCESS)
        abort();
    for (size_t i = 0; i < NTRUSTED; i++) {
        trusted_len[i] = sizeof(trusted[i]);
        if (Base64_Decode((const byte *)trusted_b64[i], (word32)strlen(trusted_b64[i]), trusted[i],
                          &trusted_len[i]) != 0)
            abort();
    }
    static uint8_t der[256];
    wolfssh_host_seed_reset(HOSTKEY_SEED);
    int der_len = wolfSSH_MakeEd25519Key(der, sizeof(der), WOLFSSH_ED25519KEY);
    if (der_len <= 0 || !(ctx = wolfSSH_CTX_new(WOLFSSH_ENDPOINT_SERVER, NULL)))
        abort();
    wolfSSH_CTX_SetBanner(ctx, banner);
    wolfSSH_CTX_SetSshProtoIdStr(ctx, PROTO_ID_STR);
    wolfSSH_SetUserAuth(ctx, auth);
    wolfSSH_SetUserAuthResult(ctx, auth_result);
    wolfSSH_SetUserAuthTypes(ctx, auth_types);
    wolfSSH_SetIORecv(ctx, io_recv);
    wolfSSH_SetIOSend(ctx, io_send);
    wolfSSH_CTX_SetChannelReqShellCb(ctx, req_shell);
    wolfSSH_CTX_SetChannelReqSubsysCb(ctx, req_subsys);
    wolfSSH_CTX_SetChannelReqExecCb(ctx, req_exec);
    if (wolfSSH_CTX_UsePrivateKey_buffer(ctx, der, (word32)der_len, WOLFSSH_FORMAT_ASN1) < 0)
        abort();
}

// --- one connection ------------------------------------------------------------------------------

// A loop that goes this many rounds is making no progress: on the board it would hold the
// main loop. With all input in memory and sends that never block, it is a finding.
#define MAX_ROUNDS 100000

// Waiting for more is fine; anything else ends the session.
static bool waiting(int err) {
    return err == WS_WANT_READ || err == WS_WANT_WRITE || err == WS_CHAN_RXD ||
           err == WS_REKEYING || err == WS_WINDOW_FULL || err == WS_EXTDATA;
}

// Nothing more will come: the input is used up (fuzzing) and wolfSSH wants more.
static bool idle(session_t *s, int err) {
    return s->conn->stop_when_idle && s->starved && err == WS_WANT_READ;
}

static void serve_sftp(session_t *s) {
    for (int round = 0;; round++) {
        if (round == MAX_ROUNDS)
            abort();
        s->starved = false;
        if (!wolfSSH_SFTP_PendingSend(s->ssh) && wolfSSH_ChannelIdPeek(s->ssh, 0, NULL, 1) <= 0) {
            int res = wolfSSH_worker(s->ssh, NULL), err = wolfSSH_get_error(s->ssh);
            if (res < 0 && res != WS_CHAN_RXD && !waiting(err))
                return;                                 // closed, EOF or an error
            if (wolfSSH_ChannelIdPeek(s->ssh, 0, NULL, 1) <= 0) {
                if (idle(s, err))
                    return;
                continue;
            }
        }
        if (s->ssh->error == WS_CHAN_RXD) // as pico-sshd does: a stale one makes wolfSSH retry
            s->ssh->error = WS_SUCCESS;     // a failed request forever
        int res = wolfSSH_SFTP_read(s->ssh), err = wolfSSH_get_error(s->ssh);
        if (res < 0 && !waiting(err))
            return;
        if (idle(s, err))
            return;
    }
}

static void serve_shell(session_t *s) {
    uint8_t buf[512];
    for (int round = 0;; round++) {
        if (round == MAX_ROUNDS)
            abort();
        s->starved = false;
        word32 channel = 0;
        int res = wolfSSH_worker(s->ssh, &channel);
        int rc = res == WS_FATAL_ERROR ? wolfSSH_get_error(s->ssh) : res;
        if (res < 0 && !waiting(rc) && rc != WS_EOF)
            return;                                     // closed or an error
        // Drain the channel, as pico-sshd's ssh_session_drain_channels().
        int n;
        while ((n = wolfSSH_ChannelIdRead(s->ssh, channel, buf, sizeof(buf))) > 0)
            if (s->conn->shell_data)
                s->conn->shell_data(s->conn->io_ctx, buf, (size_t)n);
        if (rc == WS_EOF || idle(s, wolfSSH_get_error(s->ssh)))
            return;
    }
}

ssh_served_t ssh_server_serve(const ssh_conn_t *conn) {
    session_t s = {.conn = conn, .accepting = true};
    memcard_reset();
    wolfssh_host_seed_reset(CONN_SEED);
    if (!(s.ssh = wolfSSH_new(ctx)))
        abort();
    if (conn->logged_in) {
        // Where wolfSSH_accept() is once it has sent USERAUTH_SUCCESS: next it waits for a
        // channel to open. No key exchange ran, so the keys are "none".
        s.ssh->acceptState = ACCEPT_SERVER_USERAUTH_SENT;
        s.ssh->clientState = CLIENT_USERAUTH_DONE;
        s.authed = true;
    }
    wolfSSH_SFTP_SetDefaultPath(s.ssh, "/");
    wolfSSH_SetUserAuthCtx(s.ssh, &s);
    wolfSSH_SetUserAuthResultCtx(s.ssh, &s);
    wolfSSH_SetIOReadCtx(s.ssh, &s);
    wolfSSH_SetIOWriteCtx(s.ssh, &s);
    wolfSSH_SetChannelReqCtx(s.ssh, &s);

    ssh_served_t served = SSH_SERVED_NONE;
    for (int round = 0;; round++) {
        if (round == MAX_ROUNDS)
            abort();
        s.starved = false;
        int res = wolfSSH_accept(s.ssh), err = wolfSSH_get_error(s.ssh);
        if (res == WS_SUCCESS || res == WS_SFTP_COMPLETE) {
            served = s.sftp ? SSH_SERVED_SFTP : SSH_SERVED_LOGIN;
            break;
        }
        if ((err != WS_WANT_READ && err != WS_WANT_WRITE) || idle(&s, err))
            break;
    }
    s.accepting = false;
    if (served == SSH_SERVED_NONE && s.authed)
        served = SSH_SERVED_AUTH;
    if (served == SSH_SERVED_SFTP)
        serve_sftp(&s);
    else if (served == SSH_SERVED_LOGIN)
        serve_shell(&s);
    wolfSSH_free(s.ssh);
    return served;
}

// --- replaying -----------------------------------------------------------------------------------

typedef struct {
    const uint8_t *data;
    size_t size, read;
} stream_t;

static int recv_stream(WOLFSSH *ssh, void *buf, word32 sz, void *c) {
    (void)ssh;
    stream_t *s = c;
    size_t left = s->size - s->read;
    if (!left)
        return WS_CBIO_ERR_WANT_READ;
    size_t n = sz < left ? sz : left;
    memcpy(buf, s->data + s->read, n);
    s->read += n;
    return (int)n;
}

static int send_away(WOLFSSH *ssh, void *buf, word32 sz, void *c) {
    (void)ssh; (void)buf; (void)c;
    return (int)sz;
}

ssh_served_t ssh_server_replay(const uint8_t *data, size_t size) {
    stream_t s = {data, size, 0};
    const ssh_conn_t conn = {recv_stream, send_away, &s, NULL, true, false};
    return ssh_server_serve(&conn);
}

ssh_served_t ssh_server_replay_logged_in(const uint8_t *data, size_t size) {
    // Each message as an SSH binary packet (RFC 4253 6) with no MAC: length, padding length,
    // the message, then at least 4 bytes of padding to a multiple of 8 (the "none" cipher's
    // block). At most 5 + 3 + 8 bytes more than the message.
    uint8_t *out = malloc(size / 2 * 15 + size + 16), *o = out;
    if (!out)
        abort();
    while (size >= 2) {
        size_t len = (size_t)data[0] << 8 | data[1];
        if (len > size - 2)
            break;
        size_t pad = 8 - (5 + len) % 8;
        if (pad < 4)
            pad += 8;
        uint32_t packet = (uint32_t)(1 + len + pad);
        *o++ = (uint8_t)(packet >> 24);
        *o++ = (uint8_t)(packet >> 16);
        *o++ = (uint8_t)(packet >> 8);
        *o++ = (uint8_t)packet;
        *o++ = (uint8_t)pad;
        memcpy(o, data + 2, len);
        o += len;
        memset(o, 0, pad);
        o += pad;
        data += 2 + len;
        size -= 2 + len;
    }
    stream_t s = {out, (size_t)(o - out), 0};
    const ssh_conn_t conn = {recv_stream, send_away, &s, NULL, true, true};
    ssh_served_t served = ssh_server_serve(&conn);
    free(out);
    return served;
}
