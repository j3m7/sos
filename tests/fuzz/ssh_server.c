// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The ssh and sftp targets' server (ssh_replay.h): pico-sshd's real server.c through the fake
// lwIP (sshd_harness.h), one connection. A client's bytes go in as data events, with service
// passes and ACKs between them, so the replies go out as they would to a real client. The
// host key and randomness are fixed, so a session recorded with `sshd_tcp_record --raw`
// (tests/fuzz/record-ssh.sh) replays to the same point. sh_end()'s checks (the server comes to
// rest, every slot is given back) apply to these targets too.

#include <string.h>

#include "ssh_replay.h"
#include "sshd_harness.h"

#define CHUNK 4096                      // client bytes per data event (fresh)

static void event(const uint8_t *e, size_t n) {
    sh_event(&e, &n);
}

// A data event on connection 0, then a few passes and an ACK of all the server sent.
static void send_and_serve(const uint8_t *p, size_t n) {
    static uint8_t e[4 + 0xffff];
    static const uint8_t passes[] = {0x70, 3}, ack[] = {0x40, 0xff, 0xff};
    e[0] = 0x10;
    e[1] = (uint8_t)(n >> 8);
    e[2] = (uint8_t)n;
    e[3] = 0;                           // one pbuf
    memcpy(e + 4, p, n);
    event(e, 4 + n);
    event(passes, sizeof(passes));
    event(ack, sizeof(ack));
}

// Passes until the replies to everything sent have gone out, then how far it got; then the
// checks and the server taken down. Before the login the server takes a message only once its
// last reply is acknowledged: an ACK for each of a login's.
static ssh_served_t finish(void) {
    static const uint8_t passes[] = {0x70, 3}, ack[] = {0x40, 0xff, 0xff};
    for (int i = 0; i < 24; i++) {
        event(passes, sizeof(passes));
        event(ack, sizeof(ack));
    }
    static const ssh_served_t served[] = {SSH_SERVED_NONE, SSH_SERVED_AUTH, SSH_SERVED_LOGIN,
                                          SSH_SERVED_SFTP};
    ssh_served_t got = served[sh_reached()];
    sh_end();
    return got;
}

void ssh_server_init(void) {
    // sshd_harness.c sets itself up on first use.
}

ssh_served_t ssh_server_replay(const uint8_t *data, size_t size) {
    static const uint8_t connect[] = {0x00, 0};
    sh_begin(SH_FRESH);
    event(connect, sizeof(connect));
    for (size_t off = 0; off < size; off += CHUNK)
        send_and_serve(data + off, size - off < CHUNK ? size - off : CHUNK);
    return finish();
}

ssh_served_t ssh_server_replay_logged_in(const uint8_t *data, size_t size) {
    static const uint8_t connect[] = {0x00, 0};
    sh_begin(SH_LOGGED_IN);
    event(connect, sizeof(connect));
    // Whole records per data event (the harness frames each as a packet), under its u16 length.
    size_t start = 0, off = 0;
    while (off + 2 <= size) {
        size_t rec = 2 + ((size_t)data[off] << 8 | data[off + 1]);
        if (off + rec > size)
            break;                      // a short last record is dropped
        if (off + rec - start > 0xffff) {
            send_and_serve(data + start, off - start);
            start = off;
        }
        off += rec;
    }
    if (off > start)
        send_and_serve(data + start, off - start);
    return finish();
}
