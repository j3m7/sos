// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A TCP connection's receive window below lwIP's TCP_WND (#678). TCP_WND is the largest window
// any connection gets (fetch's); the others are held to SOS_TCP_WND_SMALL (config/lwipopts.h),
// so the receive buffers sized by it stay small. lwIP starts every pcb at TCP_WND, reopens the
// window only by what tcp_recved() hands back, and resets a connection closed with less than
// TCP_WND open (it takes that for data the application never read); so the window is lowered
// once, before anything is received, and the difference is given back before tcp_close().
// The SSH server does the same for its sessions itself (PICO_SSHD_TCP_WND, pico-sshd.h).

#ifndef SOS_TCPWND_H
#define SOS_TCPWND_H

#include <stdint.h>

#include "lwip/tcp.h"

// The window to use for a request of `want` bytes: 0 for SOS_TCP_WND_SMALL, at most TCP_WND.
static inline uint32_t tcpwnd_pick(uint32_t want) {
    if (!want)
        return SOS_TCP_WND_SMALL;
    return want < TCP_WND ? want : TCP_WND;
}

// Hold a new connection to `wnd` bytes of window: right after tcp_connect(), or in the accept
// callback, before any data has arrived. Under the lwIP lock.
static inline void tcpwnd_hold(struct tcp_pcb *pcb, uint32_t wnd) {
    if (wnd < TCP_WND)
        pcb->rcv_wnd = pcb->rcv_ann_wnd = (tcpwnd_size_t)wnd;
}

// Before tcp_close() of a connection held by tcpwnd_hold(): give back the difference, so one
// whose data was all taken closes with a FIN. Data not taken still leaves the window short of
// TCP_WND, and lwIP still resets that connection. Under the lwIP lock.
static inline void tcpwnd_give_back(struct tcp_pcb *pcb, uint32_t wnd) {
    if (wnd < TCP_WND)
        pcb->rcv_wnd = (tcpwnd_size_t)(pcb->rcv_wnd + (TCP_WND - wnd));
}

#endif
