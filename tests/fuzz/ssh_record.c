// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Records what a real SSH client sends, for fuzz_ssh's seeds (#296): serves one connection on
// 127.0.0.1:<port> with the fuzz targets' server (tests/fuzz/ssh_server.c, so the same host key,
// the same fixed RNG, the same callbacks), and writes every byte the client sent to <file>.
// fuzz_ssh then replays that file to the same point. tests/fuzz/record-ssh.sh drives it with
// OpenSSH's ssh and sftp.
//
//   ssh_record <port> <file>

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <wolfssh/error.h>

#include "ssh_server.h"

typedef struct {
    int fd;
    FILE *out;
} conn_t;

static int recv_socket(WOLFSSH *ssh, void *buf, word32 sz, void *ctx) {
    (void)ssh;
    conn_t *c = ctx;
    ssize_t n;
    do
        n = recv(c->fd, buf, sz, 0);
    while (n < 0 && errno == EINTR);
    if (n <= 0)
        return WS_CBIO_ERR_CONN_CLOSE;
    if (fwrite(buf, 1, (size_t)n, c->out) != (size_t)n)
        return WS_CBIO_ERR_GENERAL;
    return (int)n;
}

static int send_socket(WOLFSSH *ssh, void *buf, word32 sz, void *ctx) {
    (void)ssh;
    conn_t *c = ctx;
    ssize_t n = send(c->fd, buf, sz, MSG_NOSIGNAL);
    return n < 0 ? WS_CBIO_ERR_CONN_CLOSE : (int)n;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: ssh_record <port> <file>\n");
        return 2;
    }
    ssh_server_init();
    int lfd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)atoi(argv[1])),
                            .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (lfd < 0 || bind(lfd, (struct sockaddr *)&a, sizeof(a)) || listen(lfd, 1)) {
        perror("ssh_record: listen");
        return 1;
    }
    printf("listening\n");
    fflush(stdout);
    conn_t c = {accept(lfd, NULL, NULL), fopen(argv[2], "wb")};
    if (c.fd < 0 || !c.out) {
        perror("ssh_record");
        return 1;
    }
    const ssh_conn_t conn = {recv_socket, send_socket, &c, NULL, false, false};
    ssh_served_t served = ssh_server_serve(&conn);
    fclose(c.out);
    close(c.fd);
    close(lfd);
    static const char *const what[] = {"none", "auth", "login", "sftp"};
    printf("%s\n", what[served]);
    return 0;
}
