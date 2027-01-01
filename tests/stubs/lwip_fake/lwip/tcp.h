// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The fake lwIP's TCP (tests/fuzz/fake_lwip.c, docs/design/sshd-server-fuzz.md §2): the types,
// constants and calls pico-sshd's server.c uses, with lwIP 2.2's error codes and SOS's
// config/lwipopts.h sizes. A model of what server.c relies on, not of TCP.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lwip/pbuf.h"

typedef int8_t err_t;
#define ERR_OK          0
#define ERR_MEM        -1
#define ERR_BUF        -2
#define ERR_TIMEOUT    -3
#define ERR_RTE        -4
#define ERR_INPROGRESS -5
#define ERR_VAL        -6
#define ERR_WOULDBLOCK -7
#define ERR_USE        -8
#define ERR_ALREADY    -9
#define ERR_ISCONN    -10
#define ERR_CONN      -11
#define ERR_IF        -12
#define ERR_ABRT      -13
#define ERR_RST       -14
#define ERR_CLSD      -15
#define ERR_ARG       -16

// config/lwipopts.h
#define TCP_MSS          1460
#define TCP_WND          (16 * TCP_MSS)        // SOS_TCP_WND_FETCH_SEGS
#define SOS_TCP_WND_SMALL (8 * TCP_MSS)
#define PICO_SSHD_TCP_WND SOS_TCP_WND_SMALL
#define PICO_SSHD_TCP_WND_INITIAL (2 * TCP_MSS) // SOS_SSH_TCP_WND_INITIAL_SEGS's default
typedef u32_t tcpwnd_size_t;            // LWIP_WND_SCALE
#define TCP_SND_BUF      (8 * TCP_MSS)
#define TCP_SND_QUEUELEN ((4 * (TCP_SND_BUF) + (TCP_MSS - 1)) / (TCP_MSS))
#define TCP_TMR_INTERVAL 50

#define TCP_WRITE_FLAG_COPY 0x01
#define SOF_REUSEADDR       0x04
#define SOF_KEEPALIVE       0x08
#define IPADDR_TYPE_ANY     46
#define IPADDR_STRLEN_MAX   16          // IPv4 only, as config/lwipopts.h builds lwIP

typedef struct { uint32_t addr; } ip_addr_t;
#define ip_addr_set(dst, src) (*(dst) = *(src))
#define ip_addr_cmp(a, b)     ((a)->addr == (b)->addr)
#define ip_2_ip4(ip)          (ip)
#define lwip_ntohl(n)         __builtin_bswap32(n)
char *ip4addr_ntoa(const ip_addr_t *addr);
char *ipaddr_ntoa_r(const ip_addr_t *addr, char *buf, int buflen);

struct tcp_pcb;
typedef err_t (*tcp_accept_fn)(void *arg, struct tcp_pcb *newpcb, err_t err);
typedef err_t (*tcp_recv_fn)(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err);
typedef err_t (*tcp_sent_fn)(void *arg, struct tcp_pcb *tpcb, u16_t len);
typedef err_t (*tcp_poll_fn)(void *arg, struct tcp_pcb *tpcb);
typedef void (*tcp_err_fn)(void *arg, err_t err);

struct tcp_pcb {
    // The fields server.c reads or sets.
    ip_addr_t remote_ip, local_ip;
    u16_t remote_port;
    u32_t keep_idle, keep_intvl, keep_cnt;
    u8_t so_options;
    u8_t prio;                  // tcp_setprio()
    u16_t mss;                  // the client's MSS, and the largest window it has offered
    tcpwnd_size_t snd_wnd_max;  // (fake_client_segments(), fake_set_segments())
    // The receive window as lwIP keeps it: the fake mirrors its own count here, takes what the
    // accept callback sets, and checks it at tcp_close() (less than TCP_WND open: a reset).
    tcpwnd_size_t rcv_wnd, rcv_ann_wnd;
    // The next sequence number expected and the edge the window is announced up to: server.c
    // sets the edge at accept; the fake doesn't model announcements (both stay as set).
    u32_t rcv_nxt, rcv_ann_right_edge;
    u16_t flags;                // tcp_set_flags() (TF_ACK_NOW: the fake sends nothing for it)
    // The fake's own (fake_lwip.c).
    struct fake_conn *fake;
};
#define ip_set_option(pcb, opt) ((pcb)->so_options |= (u8_t)(opt))

struct tcp_pcb *tcp_new_ip_type(u8_t type);
err_t tcp_bind(struct tcp_pcb *pcb, const ip_addr_t *ipaddr, u16_t port);
struct tcp_pcb *tcp_listen_with_backlog(struct tcp_pcb *pcb, u8_t backlog);
void tcp_arg(struct tcp_pcb *pcb, void *arg);
void tcp_accept(struct tcp_pcb *pcb, tcp_accept_fn accept);
void tcp_recv(struct tcp_pcb *pcb, tcp_recv_fn recv);
void tcp_sent(struct tcp_pcb *pcb, tcp_sent_fn sent);
void tcp_err(struct tcp_pcb *pcb, tcp_err_fn err);
void tcp_poll(struct tcp_pcb *pcb, tcp_poll_fn poll, u8_t interval);
err_t tcp_write(struct tcp_pcb *pcb, const void *dataptr, u16_t len, u8_t apiflags);
err_t tcp_output(struct tcp_pcb *pcb);
void tcp_recved(struct tcp_pcb *pcb, u16_t len);
err_t tcp_close(struct tcp_pcb *pcb);
err_t tcp_shutdown(struct tcp_pcb *pcb, int shut_rx, int shut_tx);
void tcp_abort(struct tcp_pcb *pcb);
void tcp_nagle_disable(struct tcp_pcb *pcb);
#define TF_ACK_NOW 0x02U
#define tcp_set_flags(pcb, set_flags) ((pcb)->flags = (u16_t)((pcb)->flags | (set_flags)))
#define TCP_PRIO_MIN    1
#define TCP_PRIO_NORMAL 64
#define TCP_PRIO_MAX    127
void tcp_setprio(struct tcp_pcb *pcb, u8_t prio);
u16_t tcp_sndbuf(const struct tcp_pcb *pcb);
u16_t tcp_sndqueuelen(const struct tcp_pcb *pcb);
