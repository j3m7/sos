// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// pico-sshd's real server.c, with real wolfSSH behind it and the fake lwIP under it
// (tests/fuzz/fake_lwip.h), as src/ssh/sshd.c sets it up: 3 sessions, 4096/8192-byte buffers, an
// Ed25519 host key, 6 auth tries (docs/design/sshd-server-fuzz.md §3).
//
// Input: a start state byte, then a script of TCP events on up to 4 connections (one byte: the
// event in the high 4 bits, the connection in the low 2; then its arguments):
//   0 connect   address byte (10.0.0.1..3, or 10.0.0.66, which allow_connect_cb refuses)
//   1 data      u16 length, pieces byte, bytes (in the keyed and logged-in states, records of
//               [u16 length][SSH message], framed here as plaintext packets)
//   2 fin       3 reset     4 ack u16      5 poll
//   6 time      u16 × 10 ms
//   7 service   count byte: that many passes of ssh_server_service() and the application
//   8 burst     u16: the application writes that much to the connection's session
//   9 fail      call byte, count byte: tcp_write / tcp_output / tcp_close returns ERR_MEM
//  10 closemode byte: the connection's next tcp_close() frees the pcb at once or later
// Start states (wolfSSH_new() wrapped): fresh; keyed (key exchange skipped, user auth in the
// clear, so server.c's user_auth_cb sees any key blob); logged in (channels and SFTP in the
// clear).
// Checked, beyond ASan/UBSan/LSan and the fake's rules: the server settles (no session keeps
// work_pending with nothing arriving), every slot is given back once the clients close and the
// timeouts pass, and taking the server down leaves no pcb or pbuf behind.

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fake_lwip.h"
#include "fuzz.h"
#include "sshd_harness.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    sh_begin(fuzz_byte(&data, &size) % SH_START_N);
    while (size)
        sh_event(&data, &size);
    sh_end();
    return 0;
}

#ifdef SSHD_TCP_RECORD
// --- the recorder (sshd_tcp_record) --------------------------------------------------------------
//
// sshd_tcp_record [--raw] <port> <file>: serves one connection on 127.0.0.1:<port> through the
// fake lwIP and saves it (docs/design/sshd-server-fuzz.md §4). By default <file> is a script for
// this target: the client's bytes as data events, the service passes and ACKs that sent the
// server's replies back, then FIN. Every event goes through sh_event() as it is written, so
// replaying the file reproduces the server's side byte for byte (fixed host key and
// randomness), and the client's recorded keys and signature still fit. With --raw, <file> is
// only the client's bytes: the ssh target's input (ssh_server.c). Prints how far the session
// got: none, auth, login or sftp. tests/fuzz/record-sshd.sh and record-ssh.sh drive it.
//
// sshd_tcp_record --check <dir>: each seed-rec-<how far>-* in <dir> still gets that far.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "listdir.h"

static const char *const reached_name[] = {"none", "auth", "login", "sftp"};
#define NREACHED (sizeof(reached_name) / sizeof(reached_name[0]))

typedef struct {
    uint8_t *p;
    size_t len, cap;
} buf_t;

static void put(buf_t *b, const uint8_t *p, size_t n) {
    if (b->len + n > b->cap) {
        b->cap = (b->len + n) * 2;
        if (!(b->p = realloc(b->p, b->cap)))
            abort();
    }
    memcpy(b->p + b->len, p, n);
    b->len += n;
}

static buf_t script, raw;

// Write an event and do it.
static void event(const uint8_t *e, size_t n) {
    put(&script, e, n);
    sh_event(&e, &n);
}

static int record(int port, const char *file, bool raw_out) {
    int lfd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                            .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (lfd < 0 || bind(lfd, (struct sockaddr *)&a, sizeof(a)) || listen(lfd, 1)) {
        perror("sshd_tcp_record: listen");
        return 1;
    }
    printf("listening\n");
    fflush(stdout);
    int fd = accept(lfd, NULL, NULL);
    if (fd < 0) {
        perror("sshd_tcp_record: accept");
        return 1;
    }
    sh_begin(SH_FRESH);
    const uint8_t first = SH_FRESH, connect[] = {0x00, 0}, passes[] = {0x70, 3},
                  ack[] = {0x40, 0xff, 0xff}, fin = 0x20;
    put(&script, &first, 1);
    event(connect, sizeof(connect));
    size_t sent = 0;
    bool client_gone = false;
    for (int idle = 0; idle < 500;) {   // up to ~10 s without anything new
        bool news = false;
        struct pollfd p = {.fd = fd, .events = POLLIN};
        if (!client_gone && poll(&p, 1, 20) > 0) {
            uint8_t e[4 + 4096];
            ssize_t n = recv(fd, e + 4, sizeof(e) - 4, 0);
            if (n <= 0) {
                event(&fin, 1);
                client_gone = true;
            } else {
                e[0] = 0x10;
                e[1] = (uint8_t)(n >> 8);
                e[2] = (uint8_t)n;
                e[3] = 0;                       // one pbuf
                put(&raw, e + 4, (size_t)n);
                event(e, 4 + (size_t)n);
            }
            news = true;
        }
        event(passes, sizeof(passes));
        size_t len;
        const uint8_t *out = fake_conn_output(sh_conn(0), &len);
        if (len > sent) {
            if (!client_gone)
                send(fd, out + sent, len - sent, MSG_NOSIGNAL);
            sent = len;
            event(ack, sizeof(ack));
            news = true;
        }
        if (!fake_conn_open(sh_conn(0)) || (client_gone && !news))
            break;
        idle = news ? 0 : idle + 1;
    }
    close(fd);
    close(lfd);
    const buf_t *b = raw_out ? &raw : &script;
    FILE *f = fopen(file, "wb");
    if (!f || fwrite(b->p, 1, b->len, f) != b->len || fclose(f)) {
        perror(file);
        return 1;
    }
    printf("%s\n", reached_name[sh_reached()]);
    return 0;
}

typedef struct {
    const char *dir;
    int checked, failed;
} check_t;

static void check_one(const char *name, void *ctx) {
    check_t *c = ctx;
    if (strncmp(name, "seed-rec-", 9))
        return;
    int want = -1;
    for (size_t r = 0; r < NREACHED; r++) {
        size_t k = strlen(reached_name[r]);
        if (!strncmp(name + 9, reached_name[r], k) && name[9 + k] == '-')
            want = (int)r;
    }
    char path[4096];
    snprintf(path, sizeof(path), "%s/%s", c->dir, name);
    FILE *f = fopen(path, "rb");
    static uint8_t buf[1 << 20];
    size_t n = f ? fread(buf, 1, sizeof(buf), f) : 0;
    if (f)
        fclose(f);
    LLVMFuzzerTestOneInput(buf, n);
    c->checked++;
    if (sh_reached() != want) {
        fprintf(stderr, "%s: gets to %s\n", name, reached_name[sh_reached()]);
        c->failed++;
    }
}

static int check(const char *dir) {
    check_t c = {dir, 0, 0};
    if (list_dir(dir, check_one, &c))
        return 1;
    printf("%d recorded seeds checked, %d failed\n", c.checked, c.failed);
    return c.failed || !c.checked;
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--check"))
        return check(argv[2]);
    if (argc == 4 && !strcmp(argv[1], "--raw"))
        return record(atoi(argv[2]), argv[3], true);
    if (argc == 3)
        return record(atoi(argv[1]), argv[2], false);
    fprintf(stderr, "usage: sshd_tcp_record [--raw] <port> <file> | --check <dir>\n");
    return 2;
}
#endif
