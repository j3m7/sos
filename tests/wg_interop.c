// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/wg_proto.c against Linux's WireGuard: started by tools/test/wg-interop.py, which sets
// up the other end (10.99.0.1, UDP port 51820) in a network namespace of its own. We are
// 10.99.0.2. The protocol's clock is ours to say, so minutes pass in a moment here; Linux
// lives in real time.
//
//   wg_interop pub <private key>
//   wg_interop run <private key> <Linux's public key> <preshared key>

#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "net/ping_msg.h"
#include "net/wg_proto.h"

static wg_t w;
static int sock;
static uint64_t now_ms;                     // the protocol's clock
static uint8_t msg[2048], *inner;
static size_t inner_len;

static bool os_random(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    return getrandom(out, len, 0) == (ssize_t)len;
}

static void unhex(uint8_t out[32], const char *s) {
    for (int i = 0; i < 32; i++)
        if (sscanf(s + 2 * i, "%2hhx", &out[i]) != 1)
            exit(2);
}

static void fail(const char *what) {
    printf("FAIL: %s\n", what);
    exit(1);
}

// One packet from Linux, or WG_RX_DROP and *len 0 after the socket's timeout.
static wg_rx_t next_packet(ssize_t *len) {
    *len = recv(sock, msg, sizeof(msg), 0);
    if (*len <= 0) {
        *len = 0;
        return WG_RX_DROP;
    }
    return wg_receive(&w, msg, (size_t)*len, now_ms, &inner, &inner_len);
}

static void send_msg(const uint8_t *m, size_t n) {
    if (send(sock, m, n, 0) != (ssize_t)n)
        fail("send");
}

static void handshake(void) {
    struct timespec t;
    ssize_t n;
    usleep(25000);                          // Linux takes at most 50 a second from a peer
    clock_gettime(CLOCK_REALTIME, &t);
    if (!wg_start(&w, now_ms, (uint64_t)t.tv_sec, (uint32_t)t.tv_nsec) ||
        wg_step(&w, now_ms) != WG_STEP_MORE || wg_step(&w, now_ms) != WG_STEP_SEND)
        fail("making an initiation");
    send_msg(w.message, WG_INITIATION_LEN);
    for (int i = 0; i < 20; i++) {
        if (next_packet(&n) == WG_RX_RESPONSE) {
            if (wg_step(&w, now_ms) != WG_STEP_MORE || wg_step(&w, now_ms) != WG_STEP_UP)
                fail("Linux's response");
            return;
        }
    }
    fail("no response from Linux");
}

static void ping(unsigned seq, size_t data) {
    uint8_t m[WG_DATA_OVERHEAD + 1424], *p = m + WG_DATA_HEADER;
    size_t len = 28 + data;
    ssize_t n;
    memset(m, 0, sizeof(m));
    p[0] = 0x45;
    p[2] = (uint8_t)(len >> 8);
    p[3] = (uint8_t)len;
    p[8] = 64;
    p[9] = 1;
    memcpy(p + 12, "\x0a\x63\x00\x02\x0a\x63\x00\x01", 8);
    uint16_t c = ping_checksum(p, 20);
    p[10] = (uint8_t)(c >> 8);
    p[11] = (uint8_t)c;
    p[20] = 8;
    p[26] = (uint8_t)(seq >> 8);
    p[27] = (uint8_t)seq;
    for (size_t i = 0; i < data; i++)
        p[28 + i] = (uint8_t)(seq + i);
    c = ping_checksum(p + 20, 8 + data);
    p[22] = (uint8_t)(c >> 8);
    p[23] = (uint8_t)c;
    size_t sealed = wg_seal(&w, m, sizeof(m), len, now_ms);
    if (!sealed)
        fail("no session for a ping");
    send_msg(m, sealed);
    for (int i = 0; i < 20; i++) {
        if (next_packet(&n) == WG_RX_DATA && inner[20] == 0 && inner_len >= len &&
            inner[26] == (uint8_t)(seq >> 8) && inner[27] == (uint8_t)seq) {
            for (size_t k = 0; k < data; k++)
                if (inner[28 + k] != (uint8_t)(seq + k))
                    fail("a ping's contents");
            return;
        }
    }
    fail("a ping went unanswered");
}

int main(int argc, char **argv) {
    uint8_t priv[32], peer[32], psk[32];
    if (argc == 3 && !strcmp(argv[1], "pub")) {
        unhex(priv, argv[2]);
        if (!wg_public_key(priv, peer))
            return 1;
        for (int i = 0; i < 32; i++)
            printf("%02x", peer[i]);
        printf("\n");
        return 0;
    }
    if (argc != 5)
        return 2;
    unhex(priv, argv[2]);
    unhex(peer, argv[3]);
    unhex(psk, argv[4]);
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(51820),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    struct timeval second = {.tv_sec = 1};
    sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0 || connect(sock, (struct sockaddr *)&to, sizeof(to)) ||
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &second, sizeof(second)))
        fail("socket");
    if (!wg_init(&w, priv, peer, psk, 0, os_random, NULL, now_ms))
        fail("wg_init");

    // 20 minutes of the protocol's time, a ping a second, new sessions when the timers say.
    unsigned sessions = 0;
    wg_want(&w, now_ms);
    for (unsigned i = 0; i < 1200; i++, now_ms += 1000) {
        wg_due_t due = wg_due(&w, now_ms);
        if (due == WG_DUE_HANDSHAKE) {
            handshake();
            sessions++;
        }
        ping(i, (i * 37) % 1393);
    }
    if (sessions < 9 || sessions > 11)
        fail("number of sessions");
    printf("ok: 1200 pings through %u sessions\n", sessions);

    // A reboot: we forget the session, Linux doesn't. It has packets for us, gets no answer and
    // starts a handshake, which we drop. Ours must still work, and its packets then arrive.
    if (!wg_init(&w, priv, peer, psk, 0, os_random, NULL, now_ms))
        fail("wg_init");
    printf("send\n");
    fflush(stdout);
    ssize_t n;
    bool asked = false;
    for (int i = 0; i < 200 && !asked; i++) {
        wg_rx_t r = next_packet(&n);
        if (r != WG_RX_DROP)
            fail("a packet taken without a session");
        asked = n == WG_INITIATION_LEN && msg[0] == 1;
    }
    if (!asked)
        fail("Linux never started a handshake");
    handshake();
    ping(1, 56);
    for (int i = 0; i < 20; i++) {
        if (next_packet(&n) == WG_RX_DATA && inner[9] == 17) {
            printf("ok: Linux's own handshake dropped, ours taken, its packets arrive\n");
            return 0;
        }
    }
    fail("Linux's packets don't arrive");
}
