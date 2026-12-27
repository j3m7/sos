// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host stand-in for what src/time/nts.c uses of lwIP's UDP API (and pbufs, addresses, errors),
// for tests/test_nts_sync.c, which defines the functions as a fake network.
#pragma once

#include <stdint.h>

typedef uint8_t u8_t;
typedef uint16_t u16_t;
typedef int8_t err_t;
#define ERR_OK          0
#define ERR_MEM        -1
#define ERR_RTE        -4
#define ERR_INPROGRESS -5
#define ERR_VAL        -6
#define ERR_ARG        -16

typedef struct { uint32_t addr; } ip_addr_t;
#define ip_addr_cmp(a, b)   ((a)->addr == (b)->addr)
#define IPADDR_TYPE_V4      0
#define IP_GET_TYPE(ipaddr) IPADDR_TYPE_V4

typedef enum { PBUF_TRANSPORT } pbuf_layer;
typedef enum { PBUF_RAM } pbuf_type;

struct pbuf {
    void *payload;
    u16_t tot_len, len;
};

struct pbuf *pbuf_alloc(pbuf_layer layer, u16_t length, pbuf_type type);
u8_t pbuf_free(struct pbuf *p);
u16_t pbuf_copy_partial(const struct pbuf *p, void *dataptr, u16_t len, u16_t offset);

struct udp_pcb;
typedef void (*udp_recv_fn)(void *arg, struct udp_pcb *pcb, struct pbuf *p,
                            const ip_addr_t *addr, u16_t port);

struct udp_pcb *udp_new_ip_type(u8_t type);
void udp_recv(struct udp_pcb *pcb, udp_recv_fn recv, void *recv_arg);
struct netif;
void udp_bind_netif(struct udp_pcb *pcb, const struct netif *netif);
err_t udp_connect(struct udp_pcb *pcb, const ip_addr_t *ipaddr, u16_t port);
err_t udp_send(struct udp_pcb *pcb, struct pbuf *p);
void udp_remove(struct udp_pcb *pcb);
