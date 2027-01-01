// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// An outgoing SSH connection (see sshc.h).
//
// The host's key: wolfSSH calls host_key_cb() while it handles the server's key exchange reply,
// before it checks the signature. The callback only keeps the key and shuts the gate: io_recv()
// then says "nothing yet", so wolfSSH finishes with that reply (a bad signature ends it), sends
// its own NEWKEYS and stops at its next read, with nothing sent that says who is logging in.
// Whatever came behind the reply stays in the TCP buffer, since wolfSSH reads no more than the
// packet it is at; only for the version line does it ask for more than it may use, so there
// io_recv() gives it a byte at a time.

#include "ssh/sshc.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/asn_public.h>
#include <wolfssl/wolfcrypt/ed25519.h>
#include <wolfssl/wolfcrypt/error-crypt.h>
#include <wolfssh/ssh.h>
#include <wolfssh/internal.h>               // wolfSSH_SendPacket(): flush without reading

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/keyprov.h"
#include "ssh/sshc_known.h"
#include "tls/tls.h"

#define CONNECT_MS     15000
#define LOGIN_US       30000000ull  // the key exchange, and each part of the login
#define END_US         10000000ull  // from the end of the output to the channel's close
#define POLL_BYTES     (16 * 1024)  // taken from the network in one poll
#define LOGIN_BYTES    (256 * 1024) // taken before the login is done: far more than any needs
#define PENDING_READ   (6 * 1024)   // with more than this still to be sent, nothing is taken in
#define PENDING_MAX    (24 * 1024)  // and with more than this it ends
#define STUCK_US       60000000ull  // the server takes nothing of it
#define KEEP_US        60000000ull  // nothing sent for so long: something is, to see if it is there
#define NO_STATUS      0xffffffffu  // wolfSSH's exit status until the server sends one

struct sshc {
    struct wolfssh_client_terminal term;        // wolfSSH keeps a pointer to it
    sshc_state_t state;
    tls_conn_t *tls;
    WOLFSSH_CTX *ctx;
    WOLFSSH *ssh;
    uint64_t deadline_us;           // 0: none
    uint64_t sent_us;               // the server's end took something
    uint64_t stuck_us;              // since when more than PENDING_READ waits; 0: it doesn't
    size_t allow;                   // bytes this poll may still take
    size_t login_bytes;
    bool more;                      // the last poll ran into its limit
    // The version line.
    bool version_done;
    unsigned char version_at;       // where in a line: how much of "SSH-" it has matched, or NOT
    // The host's key.
    bool gate;                      // waiting for sshc_host_key_accept()
    bool accepted;
    size_t key_len;
    uint8_t key[KNOWN_BLOB_MAX];
    // The login.
    bool have_pub, key_tried, no_password, want_password, no_way;
    unsigned char tries;            // passwords sent
    const char *(*seed)(void *arg, uint8_t seed[SSHC_KEY_LEN]);
    void *seed_arg;
    uint8_t blob[SSHC_BLOB_LEN];
    size_t der_len, pw_len;         // both secrets are wiped once the request is made
    uint8_t der[96];
    char pw[SSHC_PASSWORD_MAX + 1];
    const char *login;
    bool eof_in, eof_wanted, eof_sent;
    uint64_t data_us;               // when the session's data last came or went
    bool size_due, redraw;          // the terminal's size is still to be sent
    unsigned cols, rows;
    char algos[KNOWN_ALGOS_MAX];    // wolfSSH keeps the pointer, not the list
    char error[128];
};

const char *sshc_admit(size_t heap_free_now, size_t heap_largest, size_t reserve) {
    if (heap_free_now < SSHC_HEAP_NEEDED + reserve)
        return "not enough free memory for an SSH connection ('mem' shows what holds it)";
    if (heap_largest < SSHC_BLOCK_NEEDED)
        return "not enough free memory in one piece for an SSH connection ('mem' shows the "
               "largest)";
    return NULL;
}

static void fail(sshc_t *c, const char *why) {
    if (c->state == SSHC_FAILED || c->state == SSHC_CLOSED)
        return;
    c->state = SSHC_FAILED;
    snprintf(c->error, sizeof(c->error), "%s", why);
}

// --- wolfSSH's callbacks ---------------------------------------------------------------------------

#define NOT_VERSION 0xff

// Sees the end of the line that starts with "SSH-": the last one before the packets.
static void version_byte(sshc_t *c, uint8_t b) {
    if (b == '\n') {
        c->version_done = c->version_at == 4;
        c->version_at = 0;
    } else if (c->version_at < 4)
        c->version_at = b == (uint8_t)"SSH-"[c->version_at] ? c->version_at + 1 : NOT_VERSION;
}

// Bytes waiting to be sent.
static size_t pending(const sshc_t *c) {
    return c->ssh->outputBuffer.length - c->ssh->outputBuffer.idx;
}

static int io_recv(WOLFSSH *ssh, void *buf, word32 len, void *arg) {
    sshc_t *c = arg;
    (void)ssh;
    // What comes in is answered: with much of that still waiting, no more of it. A little may
    // wait: a server that is itself waiting for us to read goes on.
    if (c->gate || pending(c) > PENDING_READ)
        return WS_CBIO_ERR_WANT_READ;
    if (!c->allow) {
        c->more = true;
        return WS_CBIO_ERR_WANT_READ;
    }
    if (!c->version_done && len > 1)
        len = 1;
    if (len > c->allow)
        len = (word32)c->allow;
    int n = tls_read(c->tls, buf, len);
    if (n < 0)
        return tls_poll(c->tls) == TLS_CLOSED ? WS_CBIO_ERR_CONN_CLOSE : WS_CBIO_ERR_CONN_RST;
    if (n == 0)
        return WS_CBIO_ERR_WANT_READ;
    c->allow -= (size_t)n;
    if (!c->version_done)
        version_byte(c, *(uint8_t *)buf);
    if (c->state != SSHC_READY) {
        c->login_bytes += (size_t)n;
        if (c->login_bytes > LOGIN_BYTES) {
            fail(c, "the host sends too much before the login");
            return WS_CBIO_ERR_GENERAL;
        }
    }
    return n;
}

static int io_send(WOLFSSH *ssh, void *buf, word32 len, void *arg) {
    sshc_t *c = arg;
    (void)ssh;
    int n = tls_write(c->tls, buf, len);
    if (n < 0)
        return tls_poll(c->tls) == TLS_CLOSED ? WS_CBIO_ERR_CONN_CLOSE : WS_CBIO_ERR_CONN_RST;
    if (n)
        c->sent_us = time_us_64();
    return n ? n : WS_CBIO_ERR_WANT_WRITE;
}

// 0 takes the key. At a new exchange of keys in the session, only the same one.
static int host_key_cb(const byte *key, word32 len, void *arg) {
    sshc_t *c = arg;
    if (c->accepted) {
        if (len == c->key_len && !memcmp(key, c->key, len))
            return 0;
        fail(c, "the host changed its key during the session");
        return -1;
    }
    if (len > sizeof(c->key) || !known_blob_type(key, len)) {
        fail(c, "the host's key isn't of a type this board can check");
        return -1;
    }
    memcpy(c->key, key, len);
    c->key_len = len;
    c->gate = true;
    return 0;
}

// The user's key as wolfSSH wants it, DER with both halves. False if it can't be had.
static bool load_key(sshc_t *c) {
    uint8_t seed[SSHC_KEY_LEN];
    ed25519_key key;
    if (c->seed(c->seed_arg, seed))
        return false;
    bool ok = false;
    if (!wc_ed25519_init(&key)) {
        const uint8_t *pub = c->blob + SSHC_BLOB_LEN - SSHC_KEY_LEN;
        if (!wc_ed25519_import_private_key(seed, SSHC_KEY_LEN, pub, SSHC_KEY_LEN, &key)) {
            int n = wc_Ed25519KeyToDer(&key, c->der, sizeof(c->der));
            ok = n > 0;
            c->der_len = ok ? (size_t)n : 0;
        }
        wc_ed25519_free(&key);
    }
    keyprov_wipe(seed, sizeof(seed));
    return ok;
}

// wolfSSH asks for the key first, once, if the server takes one, and for a password when there is no
// key or it was refused (the order since 1.7.0).
static int auth_cb(byte type, WS_UserAuthData *data, void *arg) {
    sshc_t *c = arg;
    if (c->have_pub && !c->key_tried && !c->der_len && (data->type & WOLFSSH_USERAUTH_PUBLICKEY) &&
        !load_key(c))
        c->have_pub = false;                // go on without it
    bool key_next = c->have_pub && !c->key_tried && (data->type & WOLFSSH_USERAUTH_PUBLICKEY);
    if (type == WOLFSSH_USERAUTH_PUBLICKEY) {
        if (!key_next) {
            c->no_way = true;
            return WOLFSSH_USERAUTH_FAILURE;
        }
        c->key_tried = true;
        c->login = "key";
        data->sf.publicKey.publicKeyType = (const byte *)"ssh-ed25519";
        data->sf.publicKey.publicKeyTypeSz = 11;
        data->sf.publicKey.publicKey = c->blob;
        data->sf.publicKey.publicKeySz = sizeof(c->blob);
        data->sf.publicKey.privateKey = c->der;
        data->sf.publicKey.privateKeySz = (word32)c->der_len;
        return WOLFSSH_USERAUTH_SUCCESS;
    }
    if (type != WOLFSSH_USERAUTH_PASSWORD || key_next)
        return WOLFSSH_USERAUTH_FAILURE;
    if (c->pw_len) {
        c->tries++;
        c->no_way = false;                  // the key's turn said so, if there was none
        c->login = "password";
        data->sf.password.password = (const byte *)c->pw;
        data->sf.password.passwordSz = (word32)c->pw_len;
        return WOLFSSH_USERAUTH_SUCCESS;
    }
    if (c->no_password || c->tries >= SSHC_PASSWORD_TRIES) {
        c->no_way = true;
        return WOLFSSH_USERAUTH_FAILURE;
    }
    c->want_password = true;
    c->no_way = false;                      // handshake() wipes the password while it is set
    return WOLFSSH_USERAUTH_WOULD_BLOCK;
}

// --- open and close --------------------------------------------------------------------------------

sshc_t *sshc_open(const sshc_opts_t *o, const char **err) {
    *err = sshc_admit(heap_free(), heap_largest_free(), heap_reserve());
    if (*err)
        return NULL;
    // Internal: it holds the key and the password for a moment (docs/design/psram.md §3.3).
    sshc_t *c = heap_zalloc_in(HEAP_NET, HEAP_INTERNAL, sizeof(*c));
    *err = "out of memory";
    if (!c)
        return NULL;
    c->state = SSHC_CONNECTING;
    c->login = "none";
    c->no_password = o->no_password;
    c->seed = o->seed;
    c->seed_arg = o->seed_arg;
    if (o->pub && o->seed) {
        sshc_key_blob(o->pub, c->blob);
        c->have_pub = true;
    }
    c->ctx = wolfSSH_CTX_new(WOLFSSH_ENDPOINT_CLIENT, NULL);
    if (c->ctx) {
        wolfSSH_SetIORecv(c->ctx, io_recv);
        wolfSSH_SetIOSend(c->ctx, io_send);
        wolfSSH_CTX_SetPublicKeyCheck(c->ctx, host_key_cb);
        wolfSSH_SetUserAuth(c->ctx, auth_cb);
        if (o->algos) {
            snprintf(c->algos, sizeof(c->algos), "%s", o->algos);
            if (wolfSSH_CTX_SetAlgoListKey(c->ctx, c->algos) != WS_SUCCESS)
                goto bad;
        }
        c->ssh = wolfSSH_new(c->ctx);
    }
    if (!c->ssh)
        goto bad;
    wolfSSH_SetIOReadCtx(c->ssh, c);
    wolfSSH_SetIOWriteCtx(c->ssh, c);
    wolfSSH_SetPublicKeyCheckCtx(c->ssh, c);
    wolfSSH_SetUserAuthCtx(c->ssh, c);
    wolfSSH_SetExitStatus(c->ssh, NO_STATUS);
    static const byte types[] = {WOLFSSH_SESSION_EXEC, WOLFSSH_SESSION_SUBSYSTEM,
                                 WOLFSSH_SESSION_TERMINAL};
    const char *name = o->what == SSHC_SFTP ? "sftp" : o->what == SSHC_EXEC ? o->command : "";
    c->term = (struct wolfssh_client_terminal){o->term, o->cols, o->rows};
    wolfSSH_SetTerminalResizeCtx(c->ssh, &c->term);
    if (wolfSSH_SetUsername(c->ssh, o->user) != WS_SUCCESS ||
        wolfSSH_SetChannelType(c->ssh, types[o->what], (byte *)(uintptr_t)name,
                               (word32)strlen(name)) != WS_SUCCESS)
        goto bad;
    c->tls = tls_open_plain(o->to->host, o->to->port, NULL, CONNECT_MS, o->root ? TLS_ROOT : TLS_USER);
    if (!c->tls)
        goto bad;
    *err = NULL;
    return c;
bad:
    sshc_close(c);
    return NULL;
}

void sshc_close(sshc_t *c) {
    if (!c)
        return;
    // Tell the server, once the keys are agreed: a connection that just drops is logged as an error.
    if (c->ssh && c->tls && (c->state == SSHC_READY || c->state == SSHC_CLOSED ||
                             c->state == SSHC_HOSTKEY || c->state == SSHC_PASSWORD))
        wolfSSH_SendDisconnect(c->ssh, WOLFSSH_DISCONNECT_BY_APPLICATION);
    if (c->ssh)
        wolfSSH_free(c->ssh);
    if (c->ctx)
        wolfSSH_CTX_free(c->ctx);
    tls_close(c->tls);
    keyprov_wipe(c, sizeof(*c));
    heap_release(HEAP_NET, c);
}

// --- driving it ------------------------------------------------------------------------------------

// wolfSSH's calls return what happened, or WS_FATAL_ERROR with the cause in the session.
static int cause(const sshc_t *c, int ret) {
    return ret == WS_FATAL_ERROR ? wolfSSH_get_error(c->ssh) : ret;
}

static void fail_wolf(sshc_t *c, int err) {
    const char *why = NULL;
    switch (err) {
    case WS_SOCKET_ERROR_E:
        if (tls_poll(c->tls) == TLS_FAILED)
            why = tls_error(c->tls);
        else if (c->login_bytes == 0)
            why = "the host closed the connection at once";
        else if (c->state != SSHC_READY)
            why = c->tries || c->key_tried ? "login refused: the host closed the connection"
                                           : "the host closed the connection during the login";
        else
            why = "the host closed the connection";
        break;
    case WS_DISCONNECT:
        why = c->state == SSHC_READY ? "the host ended the session"
              : c->accepted ? "login refused: the host ended the connection"
                            : "the host ended the connection";
        break;
    case WS_VERSION_E:
        why = "that isn't an SSH server (version 2)";
        break;
    case WS_MATCH_KEX_ALGO_E:
    case WS_MATCH_ENC_ALGO_E:
    case WS_MATCH_MAC_ALGO_E:
        why = "no way to encrypt that both this board and the host have";
        break;
    case WS_MATCH_KEY_ALGO_E:
        why = "the host has no key of a type this board can check";
        break;
    case WS_USER_AUTH_E:
        why = "login refused: the host takes neither a key nor a password";
        break;
    case WS_MEMORY_E:
    case MEMORY_E:                                  // wolfCrypt's own
        why = "out of memory";
        break;
    case WS_CRYPTO_FAILED:                          // the cause isn't told
    case WS_ED25519_E:
    case RNG_FAILURE_E:
        why = "the encryption failed, maybe for lack of memory ('mem' shows what holds it)";
        break;
    case WS_CHANOPEN_FAILED:
    case WS_CHANREQ_FAILED:                         // the channel, or the shell or command in it
        why = "the host refused to open a session";
        break;
    case WS_OVERFLOW_E:
    case WS_RECV_OVERFLOW_E:
        why = "the host sent a packet that is too large";
        break;
    case WS_VERIFY_MAC_E:
    case WS_DECRYPT_E:
        why = "a packet arrived damaged";
        break;
    }
    if (why)
        fail(c, why);
    else {
        char text[96];
        snprintf(text, sizeof(text), "%s (%d)", wolfSSH_ErrorToName(err), err);
        fail(c, text);
    }
}

static void wipe_secrets(sshc_t *c) {
    if (c->der_len)
        keyprov_wipe(c->der, sizeof(c->der));
    if (c->pw_len)
        keyprov_wipe(c->pw, sizeof(c->pw));
    c->der_len = c->pw_len = 0;
}

static void handshake(sshc_t *c) {
    unsigned tries = c->tries;
    bool key_tried = c->key_tried;
    int ret = wolfSSH_connect(c->ssh);
    // The password lasts until its request is made; the key was opened for this one.
    if (c->key_tried != key_tried || c->tries != tries || c->no_way)
        wipe_secrets(c);
    if (c->tries != tries || c->key_tried != key_tried)
        c->deadline_us = time_us_64() + LOGIN_US;
    if (c->state != SSHC_CONNECTING)        // a callback's failure
        return;
    if (ret == WS_SUCCESS) {
        c->state = SSHC_READY;
        c->deadline_us = 0;
        c->sent_us = c->data_us = time_us_64();
        return;
    }
    int err = cause(c, ret);
    if (err == WS_AUTH_PENDING && c->want_password) {
        c->want_password = false;
        c->state = SSHC_PASSWORD;
        c->deadline_us = 0;
    } else if (err == WS_WANT_READ || err == WS_WANT_WRITE) {
        if (c->gate) {
            c->state = SSHC_HOSTKEY;
            c->deadline_us = 0;
        }
    } else if (c->no_way || (err == WS_USER_AUTH_E && (c->tries || c->key_tried)))
        // The second: wolfSSH doesn't ask again for what the server refused (the key once, a
        // password three times).
        fail(c, c->tries ? "login refused: wrong password"
                : c->key_tried && c->no_password
                    ? "login refused: the host doesn't take this user's key, and there is nobody "
                      "to ask for a password"
                : c->key_tried ? "login refused: the host doesn't take this user's key"
                : c->no_password ? "login refused: there is no key, and nobody to ask for a "
                                   "password"
                               : "login refused: the host wants a key, and there is none");
    else
        fail_wolf(c, err);
}

static void send_size(sshc_t *c);

// What waits to be sent, and whether the server is still there.
static void flush(sshc_t *c) {
    uint64_t now = time_us_64();
    int ret = WS_SUCCESS;
    if (wolfSSH_OutputPending(c->ssh))              // what a full TCP buffer kept back
        ret = wolfSSH_SendPacket(c->ssh);
    else if (c->state == SSHC_READY && now - c->sent_us >= KEEP_US && !wolfSSH_RekeyPending(c->ssh))
        ret = wolfSSH_SendIgnore(c->ssh, NULL, 0);  // TCP finds out when it isn't acknowledged
    if (ret != WS_SUCCESS && cause(c, ret) != WS_WANT_WRITE) {
        fail_wolf(c, cause(c, ret));
        return;
    }
    now = time_us_64();                             // sent_us may be later than the first look
    if (pending(c) <= PENDING_READ)
        c->stuck_us = 0;
    else if (!c->stuck_us)
        c->stuck_us = now;
    else if (pending(c) > PENDING_MAX ||
             now - (c->sent_us > c->stuck_us ? c->sent_us : c->stuck_us) >= STUCK_US)
        fail(c, "the host doesn't take what it is sent");
}

sshc_state_t sshc_poll(sshc_t *c) {
    c->more = false;
    c->allow = POLL_BYTES;
    if (c->state == SSHC_CLOSED || c->state == SSHC_FAILED || c->state == SSHC_HOSTKEY ||
        c->state == SSHC_PASSWORD)
        return c->state;
    tls_state_t t = tls_poll(c->tls);
    if (c->state == SSHC_CONNECTING) {
        if (!c->deadline_us && t < TLS_READY)
            return c->state;
        if (!c->deadline_us && t == TLS_FAILED)
            fail(c, tls_error(c->tls));
        else {
            if (!c->deadline_us)
                c->deadline_us = time_us_64() + LOGIN_US;
            handshake(c);
        }
    } else
        flush(c);
    if (c->state == SSHC_READY && c->eof_wanted && !c->eof_sent)
        sshc_eof(c);
    send_size(c);
    if (c->deadline_us && time_us_64() >= c->deadline_us) {
        if (c->state == SSHC_READY)
            c->state = SSHC_CLOSED;                 // its output ended; the close never came
        else if (c->state == SSHC_CONNECTING)
            fail(c, "the host doesn't answer (30 s)");
    }
    return c->state;
}

bool sshc_more(const sshc_t *c) {
    return c->more;
}

uint64_t sshc_deadline_us(const sshc_t *c) {
    return c->deadline_us;
}

const uint8_t *sshc_host_key(const sshc_t *c, size_t *len) {
    *len = c->key_len;
    return c->key;
}

void sshc_host_key_accept(sshc_t *c) {
    if (c->state != SSHC_HOSTKEY)
        return;
    c->accepted = true;
    c->gate = false;
    c->state = SSHC_CONNECTING;
    c->deadline_us = time_us_64() + LOGIN_US;
}

void sshc_password(sshc_t *c, const char *pw) {
    if (c->state != SSHC_PASSWORD)
        return;
    c->pw_len = strnlen(pw, SSHC_PASSWORD_MAX + 1);
    if (c->pw_len > SSHC_PASSWORD_MAX) {
        c->pw_len = 0;
        fail(c, "no password sent: it is longer than 128 bytes");
        return;
    }
    memcpy(c->pw, pw, c->pw_len);
    c->state = SSHC_CONNECTING;
    c->deadline_us = time_us_64() + LOGIN_US;
    if (!c->pw_len)                                 // an empty one is a try, not a question again
        fail(c, "login refused: no password given");
}

unsigned sshc_password_try(const sshc_t *c) {
    return c->tries + 1u;
}

// What a call in the session gave, other than bytes: true to go on in this pass.
static bool event(sshc_t *c, int ret) {
    int err = cause(c, ret);
    switch (err) {
    case WS_SUCCESS:
    case WS_CHAN_RXD:
    case WS_EXTDATA:
    case WS_REKEYING:
        return true;
    case WS_WANT_READ:
    case WS_WANT_WRITE:
    case WS_WINDOW_FULL:
        return false;
    case WS_EOF:
        if (!c->ssh->channelList) {                 // it closed the channel without an end first
            c->state = SSHC_CLOSED;
            return false;
        }
        if (!c->eof_in) {
            c->eof_in = true;
            c->deadline_us = time_us_64() + END_US;
        }
        return true;
    case WS_CHANNEL_CLOSED:
        c->state = SSHC_CLOSED;
        return false;
    case WS_SOCKET_ERROR_E:
    case WS_DISCONNECT:
        if (c->eof_in) {
            c->state = SSHC_CLOSED;
            return false;
        }
        break;
    }
    fail_wolf(c, err);
    return false;
}

size_t sshc_read(sshc_t *c, void *buf, size_t len, bool *err_out) {
    *err_out = false;
    // Every turn takes at least one packet, and packets come out of this poll's allowance.
    while (c->state == SSHC_READY && len) {
        int n = wolfSSH_extended_data_read(c->ssh, buf, (word32)len);
        if (n > 0) {
            *err_out = true;
            c->data_us = time_us_64();
            return (size_t)n;
        }
        // Once the output has ended, stream_read() says only that: the exit status and the close
        // come through the worker, as a new exchange of keys does.
        int ret = c->eof_in ? wolfSSH_worker(c->ssh, NULL)
                            : wolfSSH_stream_read(c->ssh, buf, (word32)len);
        if (ret > 0) {
            c->data_us = time_us_64();
            return (size_t)ret;
        }
        if (!c->eof_in && cause(c, ret) == WS_REKEYING)
            ret = wolfSSH_worker(c->ssh, NULL);
        if (!event(c, ret))
            break;
    }
    return 0;
}

// What the server may still send before something is read.
static size_t window_left(const sshc_t *c) {
    return c->ssh->channelList ? c->ssh->channelList->windowSz : 0;
}

void sshc_pump(sshc_t *c) {
    // The window tells that data came: the worker's answer is another during an exchange of keys.
    size_t left = window_left(c);
    while (c->state == SSHC_READY && event(c, wolfSSH_worker(c->ssh, NULL))) {
    }
    if (window_left(c) < left)
        c->data_us = time_us_64();
}

uint64_t sshc_quiet_us(const sshc_t *c) {
    return window_left(c) ? c->data_us : 0;
}

size_t sshc_read_err(sshc_t *c, void *buf, size_t len) {
    int n = c->state == SSHC_READY ? wolfSSH_extended_data_read(c->ssh, buf, (word32)len) : 0;
    return n > 0 ? (size_t)n : 0;
}

size_t sshc_write(sshc_t *c, const void *buf, size_t len) {
    if (c->state != SSHC_READY || !len || c->eof_sent)
        return 0;
    // Whatever waits goes first: wolfSSH would call these bytes taken and leave them out.
    if (pending(c)) {
        event(c, wolfSSH_SendPacket(c->ssh));
        if (c->state != SSHC_READY || pending(c))
            return 0;
    }
    int ret = wolfSSH_stream_send(c->ssh, (byte *)(uintptr_t)buf, (word32)len);
    if (ret > 0) {
        c->data_us = time_us_64();
        return (size_t)ret;
    }
    event(c, ret);
    return 0;
}

void sshc_eof(sshc_t *c) {
    c->eof_wanted = true;
    if (c->state != SSHC_READY || c->eof_sent)
        return;
    int err = cause(c, wolfSSH_stream_send_eof(c->ssh));
    if (err != WS_REKEYING)                         // then again at the next poll
        c->eof_sent = true;
}

static void send_size(sshc_t *c) {
    if (c->state != SSHC_READY || !c->size_due || wolfSSH_RekeyPending(c->ssh))
        return;
    c->size_due = false;
    if (c->redraw)
        event(c, wolfSSH_ChangeTerminalSize(c->ssh, c->cols, c->rows > 1 ? c->rows - 1 : 2, 0, 0));
    if (c->state == SSHC_READY)
        event(c, wolfSSH_ChangeTerminalSize(c->ssh, c->cols, c->rows, 0, 0));
    c->redraw = false;
}

void sshc_resize(sshc_t *c, unsigned cols, unsigned rows, bool redraw) {
    c->cols = cols;
    c->rows = rows;
    c->redraw |= redraw;
    c->size_due = true;
    send_size(c);
}

int sshc_exit_status(const sshc_t *c) {
    word32 status = (word32)wolfSSH_GetExitStatus(c->ssh);
    return status == NO_STATUS ? -1 : (int)(status < INT32_MAX ? status : INT32_MAX);
}

const char *sshc_login(const sshc_t *c) {
    return c->login;
}

const char *sshc_error(const sshc_t *c) {
    return c->error[0] ? c->error : "unknown error";
}
