// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The SSH client (src/ssh/sshc.c on wolfSSH's client half) against anything a server can send.
//
// Input: [how][bytes]. how & 3 is where it starts:
//   0, 3  the first byte of the connection: <bytes> is the server's stream. The client's random
//         numbers are the same each time, so a recorded session replays past its login
//         (seed-ready-*, made by `test_sshc_openssh --record` and `test_sshc --record`);
//   1     the login, no keys agreed: everything is in the clear, and <bytes> is a list of messages,
//         each [16-bit length][message], sent as packets;
//   2     the session, logged in and its command running, the same way.
// 4: the stream comes in small pieces; 8: the user has a key; 16: the transport takes little at a
// time; 32: SFTP, not a command. The host's key is accepted and passwords are given when asked.
//
// abort() if anything but the version and the exchange of keys goes out before the host's key is
// accepted, if a fourth password is asked for, if more output comes than went in, or if the
// connection doesn't end once the server's end is seen.

#include "ssh/sshc.c"

#include <stdlib.h>

#include "fuzz.h"
#include "wolfssh_host/seed.h"

static const uint8_t *in;
static size_t in_len, in_at, piece;
static bool small_writes;
static sshc_t *client;
static uint8_t early[1 << 16];              // what goes out before the host's key is accepted
static size_t early_len;
static uint64_t now_us;
static unsigned reads, writes;

// --- the transport and the board -------------------------------------------------------------------

struct tls_conn { int open; };
static tls_conn_t conn;

tls_conn_t *tls_open_plain(const char *host, uint16_t port, const tls_opts_t *o, uint32_t ms,
                           tls_use_t use) {
    (void)host; (void)port; (void)o; (void)ms; (void)use;
    conn.open++;
    return &conn;
}
tls_state_t tls_poll(tls_conn_t *c) { (void)c; return in_at < in_len ? TLS_READY : TLS_CLOSED; }
const char *tls_error(const tls_conn_t *c) { (void)c; return "error"; }
void tls_close(tls_conn_t *c) { if (c) c->open--; }
int tls_read(tls_conn_t *c, void *buf, size_t len) {
    (void)c;
    if (in_at == in_len)
        return -1;
    if (piece && ++reads % 3 == 0)
        return 0;
    if (piece && len > piece)
        len = piece;
    if (len > in_len - in_at)
        len = in_len - in_at;
    memcpy(buf, in + in_at, len);
    in_at += len;
    return (int)len;
}
int tls_write(tls_conn_t *c, const void *buf, size_t len) {
    (void)c;
    if (small_writes && ++writes % 4 == 0)
        return 0;
    if (small_writes && len > 9)
        len = 9;
    if (client && !client->accepted) {
        if (len > sizeof(early) - early_len)
            abort();
        memcpy(early + early_len, buf, len);
        early_len += len;
    }
    return (int)len;
}

// The version, then whole messages in the clear (the last may be on its way still): KEXINIT,
// KEXDH_INIT and NEWKEYS, UNIMPLEMENTED and DISCONNECT; after NEWKEYS nothing.
static void check_early(void) {
    const uint8_t *nl = early_len ? memchr(early, '\n', early_len) : NULL;
    if (!nl)
        return;
    if (memcmp(early, "SSH-2.0-", 8))
        abort();
    size_t at = (size_t)(nl - early) + 1;
    while (at + 5 < early_len) {
        uint8_t type = early[at + 5];
        if (type != 20 && type != 30 && type != 21 && type != 3 && type != 1)
            abort();
        at += 4 + ((size_t)early[at + 1] << 16 | (size_t)early[at + 2] << 8 | early[at + 3]);
        if (type == 21 && at < early_len)
            abort();
    }
}
uint64_t time_us_64(void) { return now_us += 10; }
size_t heap_free(void) { return 1 << 20; }
size_t heap_largest_free(void) { return 1 << 20; }
int wolfSSH_SFTP_free(WOLFSSH *ssh) { (void)ssh; return WS_SUCCESS; }
int wolfSSH_SFTP_accept(WOLFSSH *ssh) { (void)ssh; return WS_FATAL_ERROR; }

// --- the run ----------------------------------------------------------------------------------------

static uint8_t seed32[SSHC_KEY_LEN], pub32[SSHC_KEY_LEN];
static const char *give_seed(void *arg, uint8_t out[SSHC_KEY_LEN]) {
    (void)arg;
    memcpy(out, seed32, SSHC_KEY_LEN);
    return NULL;
}

static sshc_state_t reached;                // the furthest: for the seeds' check
static size_t output;
static uint8_t stream[1 << 18];

// The messages as packets in the clear.
static void frame(const uint8_t *data, size_t size) {
    size_t n = 0;
    while (size >= 2) {
        size_t len = (size_t)data[0] << 8 | data[1];
        data += 2;
        size -= 2;
        if (len > size)
            len = size;
        size_t pad = 8 - (len + 5) % 8;
        if (pad < 4)
            pad += 8;
        if (n + 5 + len + pad > sizeof(stream))
            break;
        uint32_t total = (uint32_t)(1 + len + pad);
        stream[n++] = (uint8_t)(total >> 24);
        stream[n++] = (uint8_t)(total >> 16);
        stream[n++] = (uint8_t)(total >> 8);
        stream[n++] = (uint8_t)total;
        stream[n++] = (uint8_t)pad;
        memcpy(stream + n, data, len);
        n += len;
        memset(stream + n, 0, pad);
        n += pad;
        data += len;
        size -= len;
    }
    in = stream;
    in_len = n;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static bool ready;
    if (!ready) {
        wolfSSH_Init();
        memset(seed32, 7, sizeof(seed32));
        ed25519_key key;
        wc_ed25519_init(&key);
        wc_ed25519_import_private_only(seed32, sizeof(seed32), &key);
        if (wc_ed25519_make_public(&key, pub32, sizeof(pub32)))
            abort();
        wc_ed25519_free(&key);
        ready = true;
    }
    uint8_t how = fuzz_byte(&data, &size);
    unsigned from = how & 3;
    in_at = output = 0;
    client = NULL;
    early_len = 0;
    piece = how & 4 ? 7 : 0;
    small_writes = how & 16;
    now_us = 0;
    reads = writes = 0;
    in = data;
    in_len = size;
    if (from == 1 || from == 2)
        frame(data, size);

    static const sshc_target_t to = {.host = "nas.example.org", .port = 22};
    sshc_opts_t o = {.to = &to, .user = "alice", .what = how & 32 ? SSHC_SFTP : SSHC_EXEC,
                     .command = "true"};
    if (how & 8) {
        o.pub = pub32;
        o.seed = give_seed;
    }
    wolfssh_host_seed_reset(0);
    const char *err;
    sshc_t *c = sshc_open(&o, &err);
    if (!c)
        abort();
    client = c;
    if (from == 1 || from == 2) {           // no keys: the login or the session in the clear
        c->accepted = c->version_done = true;
        c->ssh->isKeying = 0;
        c->ssh->serverState = SERVER_KEXINIT_DONE;
        c->ssh->connectState = CONNECT_KEYED;
    }
    if (from == 2) {
        WOLFSSH_CHANNEL *ch = ChannelNew(c->ssh, ID_CHANTYPE_SESSION, c->ctx->windowSz,
                                         c->ctx->maxPacketSz);
        if (!ch || ChannelAppend(c->ssh, ch) != WS_SUCCESS)
            abort();
        ch->openConfirmed = 1;
        ch->peerWindowSz = 1000;
        ch->peerMaxPacketSz = 1000;
        c->ssh->serverState = SERVER_DONE;
        c->ssh->connectState = CONNECT_DONE;
        c->state = SSHC_READY;
    }
    reached = SSHC_CONNECTING;
    unsigned after = 0;                     // polls since the end of the input
    sshc_state_t s;
    while ((s = sshc_poll(c)) != SSHC_CLOSED && s != SSHC_FAILED) {
        if (s > reached)
            reached = s;
        if (s == SSHC_HOSTKEY) {
            size_t len;
            const uint8_t *key = sshc_host_key(c, &len);
            if (!known_blob_type(key, len) || c->ssh->connectState > CONNECT_KEYED)
                abort();
            if (sshc_poll(c) != SSHC_HOSTKEY)
                abort();
            check_early();
            sshc_host_key_accept(c);
        } else if (s == SSHC_PASSWORD) {
            if (sshc_password_try(c) > SSHC_PASSWORD_TRIES)
                abort();
            sshc_password(c, "sesame");
        } else if (s == SSHC_READY) {
            uint8_t buf[700];
            bool e;
            size_t n;
            while ((n = sshc_read(c, buf, sizeof(buf), &e)) > 0) {
                if (n > sizeof(buf) || (output += n) > in_len)
                    abort();
            }
            sshc_write(c, "input", 5);
            if (in_at > in_len / 2)
                sshc_eof(c);
        }
        if (in_at == in_len && ++after > 1000)
            abort();                        // it doesn't see the end
    }
    if (s == SSHC_FAILED && !sshc_error(c)[0])
        abort();
    if (!c->accepted)
        check_early();
    (void)sshc_exit_status(c);
    client = NULL;
    sshc_close(c);
    if (conn.open)
        abort();
    return 0;
}

#ifdef SSHC_SEED_CHECK
// The recorded sessions (seed-ready-*) still get past the login: one that doesn't, after a change
// to wolfSSH or its settings, must be recorded again.
#include <dirent.h>
int main(int argc, char **argv) {
    DIR *d = argc == 2 ? opendir(argv[1]) : NULL;
    unsigned files = 0, bad = 0;
    for (struct dirent *e; d && (e = readdir(d));) {
        static uint8_t buf[1 << 18];
        char path[1024];
        if (strncmp(e->d_name, "seed-ready-", 11))
            continue;
        snprintf(path, sizeof(path), "%s/%s", argv[1], e->d_name);
        FILE *f = fopen(path, "rb");
        size_t n = f ? fread(buf, 1, sizeof(buf), f) : 0;
        if (f)
            fclose(f);
        LLVMFuzzerTestOneInput(buf, n);
        files++;
        if (reached != SSHC_READY) {
            printf("%s doesn't get to its session any more: record it again\n", e->d_name);
            bad++;
        }
    }
    if (d)
        closedir(d);
    printf("%u sessions, %u stale\n", files, bad);
    return !files || bad;
}
#endif
