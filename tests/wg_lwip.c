// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// TCP through src/net/wg_if.c, the real lwIP with config/lwipopts.h, and Linux's WireGuard:
// started by tools/test/wg-interop.py --tcp, whose servers are at 10.99.0.1. A Wi-Fi interface
// stands in that carries the tunnel's UDP over a socket on this machine.
//
//   wg_lwip pub <private key>
//   wg_lwip run <private key> <Linux's public key> <preshared key>

#include <arpa/inet.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>

#undef htons                                // lwIP has its own
#undef htonl
#undef ntohs
#undef ntohl
#include "fw_open.h"
#include "wg_lwip_port.h"

#include "lwip/inet_chksum.h"
#include "lwip/init.h"
#include "lwip/prot/ip4.h"
#include "lwip/tcp.h"
#include "lwip/timeouts.h"
#include "net/tcpwnd.h"
#include "net/wg_if.h"

#define SIZE 1500000u

static int sock;
static struct netif wifi;
static uint16_t our_port;                   // the tunnel's UDP port in lwIP, network order

static uint64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

u32_t sys_now(void) {
    return (u32_t)now_ms();
}

static bool os_random(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    return getrandom(out, len, 0) == (ssize_t)len;
}

static bool os_clock(uint64_t *s, uint32_t *ns) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    *s = (uint64_t)t.tv_sec;
    *ns = (uint32_t)t.tv_nsec;
    return true;
}

static void no_wake(void) {
}

static void unhex(uint8_t out[32], const char *s) {
    for (int i = 0; i < 32; i++)
        if (sscanf(s + 2 * i, "%2hhx", &out[i]) != 1)
            exit(2);
}

static err_t wifi_output(struct netif *n, struct pbuf *p, const ip4_addr_t *to) {
    uint8_t b[1500];
    (void)n;
    (void)to;
    u16_t len = pbuf_copy_partial(p, b, sizeof(b), 0);
    if (len != p->tot_len || b[9] != IP_PROTO_UDP) {
        printf("FAIL: something other than the tunnel went out over Wi-Fi\n");
        exit(1);
    }
    memcpy(&our_port, b + 20, 2);
    if (send(sock, b + 28, len - 28u, 0) < 0)
        return ERR_IF;
    return ERR_OK;
}

static err_t wifi_arp(struct netif *n, struct pbuf *p) {
    (void)n;
    (void)p;                                // the announcement of our address
    return ERR_OK;
}

static err_t wifi_init(struct netif *n) {
    n->output = wifi_output;
    n->linkoutput = wifi_arp;
    n->hwaddr_len = 6;
    n->flags = NETIF_FLAG_ETHARP;           // what the filter knows Wi-Fi by (src/net/fw_in.c)
    n->mtu = 1500;
    return ERR_OK;
}

static void wifi_input(const uint8_t *msg, size_t len) {
    uint8_t h[28] = {0x45};
    h[2] = (uint8_t)((28 + len) >> 8);
    h[3] = (uint8_t)(28 + len);
    h[8] = 64;
    h[9] = IP_PROTO_UDP;
    memcpy(h + 12, "\xcb\x00\x71\x07\xc0\xa8\x01\x32", 8);
    uint16_t c = inet_chksum(h, 20);
    memcpy(h + 10, &c, 2);
    h[20] = 51820 >> 8;
    h[21] = 51820 & 255;
    memcpy(h + 22, &our_port, 2);
    h[24] = (uint8_t)((8 + len) >> 8);
    h[25] = (uint8_t)(8 + len);
    struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)(28 + len), PBUF_POOL);
    if (!p)
        return;                             // lost, as on the board
    pbuf_take(p, h, 28);
    pbuf_take_at(p, msg, (u16_t)len, 28);
    if (ip4_input(p, &wifi) != ERR_OK)
        pbuf_free(p);
}

// --- one transfer -------------------------------------------------------------------------------

static bool sending, connected, closed, wrong;
static size_t moved, given;
static char reply[16];

static err_t on_data(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t e) {
    (void)arg;
    (void)e;
    if (!p) {
        closed = true;
        return ERR_OK;
    }
    for (u16_t i = 0; i < p->tot_len; i++) {
        uint8_t v = pbuf_get_at(p, i);
        if (!sending)
            wrong = wrong || v != moved++ % 251;
        else if (strlen(reply) < sizeof(reply) - 1)
            reply[strlen(reply)] = (char)v;
    }
    tcp_recved(pcb, p->tot_len);
    pbuf_free(p);
    return ERR_OK;
}

static err_t on_connect(void *arg, struct tcp_pcb *pcb, err_t e) {
    (void)arg;
    (void)e;
    connected = true;
    if (!sending) {
        char size[16];
        int n = snprintf(size, sizeof(size), "%u", SIZE);
        tcp_write(pcb, size, (u16_t)n, TCP_WRITE_FLAG_COPY);
        tcp_output(pcb);
    }
    return ERR_OK;
}

static void on_error(void *arg, err_t e) {
    (void)arg;
    printf("FAIL: the connection was lost (%d)\n", e);
    exit(1);
}

static void write_more(struct tcp_pcb *pcb) {
    uint8_t b[1000];
    while (given < SIZE && tcp_sndbuf(pcb) >= sizeof(b)) {
        size_t n = SIZE - given < sizeof(b) ? SIZE - given : sizeof(b);
        for (size_t i = 0; i < n; i++)
            b[i] = (uint8_t)((given + i) % 251);
        if (tcp_write(pcb, b, (u16_t)n, TCP_WRITE_FLAG_COPY) != ERR_OK)
            break;
        given += n;
        if (given == SIZE)
            tcp_shutdown(pcb, 0, 1);
    }
    tcp_output(pcb);
}

// The main loop: the socket is read as the Wi-Fi interrupt would, and wg_if_poll() runs only
// every pass_ms, like behind other work.
static void transfer(bool send_it, unsigned pass_ms) {
    ip_addr_t to;
    IP4_ADDR(ip_2_ip4(&to), 10, 99, 0, 1);
    sending = send_it;
    connected = closed = wrong = false;
    moved = given = 0;
    memset(reply, 0, sizeof(reply));
    struct tcp_pcb *pcb = tcp_new();
    tcp_nagle_disable(pcb);
    tcp_recv(pcb, on_data);
    tcp_err(pcb, on_error);
    if (tcp_connect(pcb, &to, send_it ? 5002 : 5001, on_connect) != ERR_OK) {
        printf("FAIL: tcp_connect\n");
        exit(1);
    }
    tcpwnd_hold(pcb, SOS_TCP_WND_SMALL);
    uint64_t start = now_ms(), next = start;
    while (!closed && now_ms() - start < 30000) {
        uint8_t b[2048];
        struct pollfd f = {.fd = sock, .events = POLLIN};
        poll(&f, 1, 1);
        ssize_t n;
        while ((n = recv(sock, b, sizeof(b), MSG_DONTWAIT)) > 0)
            wifi_input(b, (size_t)n);
        if (now_ms() < next)
            continue;
        while (wg_if_poll(now_ms()) == 0) {
        }
        sys_check_timeouts();
        if (send_it && connected)
            write_more(pcb);
        wg_if_poll(now_ms());
        next = now_ms() + pass_ms;
    }
    uint64_t ms = now_ms() - start;
    wg_if_stats_t s;
    wg_if_stats(&s, now_ms());
    bool ok = send_it ? strtoul(reply, NULL, 10) == SIZE : moved == SIZE && !wrong;
    printf("%s: %u bytes %s Linux, a poll every %u ms, in %llu ms (queues full: %u in, %u out)\n",
           ok ? "ok" : "FAIL", SIZE, send_it ? "to" : "from", pass_ms, (unsigned long long)ms,
           s.rx_full, s.tx_full);
    if (!ok)
        exit(1);
    tcp_err(pcb, NULL);
    tcp_abort(pcb);
}

int main(int argc, char **argv) {
    wg_if_config_t c = {.have_psk = true, .port = 51820, .prefix = 24};
    if (argc == 3 && !strcmp(argv[1], "pub")) {
        unhex(c.priv, argv[2]);
        if (!wg_public_key(c.priv, c.peer_pub))
            return 1;
        for (int i = 0; i < 32; i++)
            printf("%02x", c.peer_pub[i]);
        printf("\n");
        return 0;
    }
    if (argc != 5)
        return 2;
    unhex(c.priv, argv[2]);
    unhex(c.peer_pub, argv[3]);
    unhex(c.psk, argv[4]);
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = lwip_htons(51820),
                             .sin_addr.s_addr = lwip_htonl(INADDR_LOOPBACK)};
    sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0 || connect(sock, (struct sockaddr *)&to, sizeof(to)))
        return 1;
    ip4_addr_t ip, mask, gw;
    IP4_ADDR(&ip, 192, 168, 1, 50);
    IP4_ADDR(&mask, 255, 255, 255, 0);
    IP4_ADDR(&gw, 192, 168, 1, 1);
    lwip_init();
    fw_open();
    netif_add(&wifi, &ip, &mask, &gw, NULL, wifi_init, ip4_input);
    netif_set_default(&wifi);
    netif_set_up(&wifi);
    netif_set_link_up(&wifi);
    IP4_ADDR(&c.endpoint, 203, 0, 113, 7);
    IP4_ADDR(&c.addr, 10, 99, 0, 2);
    const wg_if_hooks_t hooks = {os_random, NULL, os_clock, no_wake};
    const char *err = wg_if_up(&c, &hooks, &wifi, now_ms());
    if (err) {
        printf("FAIL: %s\n", err);
        return 1;
    }
    transfer(false, 1);
    transfer(true, 1);
    transfer(false, 20);
    transfer(true, 20);
    wg_if_down();
    return 0;
}
