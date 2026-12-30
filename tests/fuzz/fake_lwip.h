// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A fake lwIP under pico-sshd's real server.c, for the sshd_tcp fuzz target
// (docs/design/sshd-server-fuzz.md §2). It models what server.c relies on, not TCP:
//   - pcbs and pbufs are allocated one by one and freed when lwIP 2.2 would free them, so a use
//     afterwards is an ASan report; pbufs count references, and a chain refused with ERR_MEM
//     stays lwIP's and comes again;
//   - the receive window (TCP_WND, reopened by tcp_recved()) and a send queue bounded like
//     lwIP's (TCP_SND_BUF bytes, TCP_SND_QUEUELEN segments), emptied by ACKs;
//   - the lwIP lock: every tcp_* call from thread context must hold it;
//   - interrupt context: callbacks run only at interrupt points (fake_irq(), sleep_us(), the
//     outermost cyw43_arch_lwip_end()), with in_irq set; malloc/free/realloc/calloc are wrapped
//     (-Wl,--wrap) to abort under it, while the fake's own allocations go around the wrap;
//   - fake time (time_us_64()), moved by the script and by sleep_us(); poll callbacks every
//     interval × 2 × TCP_TMR_INTERVAL ms of it.
// Every rule broken aborts, so libFuzzer reports it.

#ifndef SOS_FUZZ_FAKE_LWIP_H
#define SOS_FUZZ_FAKE_LWIP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lwip/tcp.h"

typedef struct fake_conn fake_conn_t;

// Calls fake_lwip_fail() can make fail with ERR_MEM.
enum { FAKE_FAIL_WRITE, FAKE_FAIL_OUTPUT, FAKE_FAIL_CLOSE, FAKE_FAIL_N };

// Everything back to the start: connections forgotten, time 0. Aborts if a pcb other than the
// listener, or a pbuf, is still held (what the server must have given back), unless `force`.
void fake_lwip_reset(bool force);

// A client connects from `ip`:`port`: the listener's accept callback runs (an interrupt point).
// NULL if there's no listener or no room for another connection; otherwise the connection,
// which the server may have refused (fake_conn_open() is then false).
fake_conn_t *fake_connect(uint32_t ip, uint16_t port);

// The MSS and window the clients that connect from now on offer (fake_lwip_reset(): TCP_MSS and
// 65535), and a change of them on one connection after accept.
void fake_client_segments(uint16_t mss, uint16_t window);
void fake_set_segments(fake_conn_t *c, uint16_t mss, uint16_t window);

// What the client does; delivered at the next interrupt point. Data is split into a chain of
// `pieces` pbufs (1..4).
void fake_data(fake_conn_t *c, const uint8_t *data, size_t len, unsigned pieces);
void fake_fin(fake_conn_t *c);                  // the client closed its side
void fake_reset(fake_conn_t *c);                // a reset: err callback (ERR_RST), pcb freed
void fake_ack(fake_conn_t *c, size_t bytes);    // the client ACKs this much of what was sent
void fake_poll_now(fake_conn_t *c);             // the poll callback at the next point
void fake_fail(fake_conn_t *c, unsigned call, unsigned count);  // FAKE_FAIL_*: next count calls
void fake_close_later(fake_conn_t *c, bool later);  // the next tcp_close() frees later, not now

// Time moves on by `us`; due polls fire at the next interrupt point.
void fake_time(uint64_t us);

// An interrupt point: queued callbacks run (unless the lock is held or one is running).
void fake_irq(void);

// Per service pass: sleep_us() calls allowed before it counts as a spin (abort).
void fake_pass_begin(void);

// The connection's pcb still exists (lwIP hasn't freed it); the server hasn't closed it.
bool fake_conn_open(const fake_conn_t *c);
// The connection's last tcp_close() came with less than TCP_WND of window open, which lwIP
// answers with a reset (data the application never took, or a window not given back).
bool fake_conn_closed_with_rst(const fake_conn_t *c);
// The server has shut down its side (tcp_shutdown()) and hasn't closed or reset the rest.
bool fake_conn_shut(const fake_conn_t *c);
// The server closed it (tcp_close()) before the client's FIN was in, without having reset it.
bool fake_conn_left_closing(const fake_conn_t *c);
// The server reset the connection with tcp_abort() (as opposed to closing it).
bool fake_conn_aborted(const fake_conn_t *c);
// The most its receive window may open to: TCP_WND, or what the accept callback held it to.
size_t fake_conn_window_max(const fake_conn_t *c);
// Bytes the server sent and the client hasn't ACKed.
size_t fake_conn_unacked(const fake_conn_t *c);
// Everything the server has sent on it, in order (kept up to FAKE_OUT_MAX bytes).
const uint8_t *fake_conn_output(const fake_conn_t *c, size_t *len);
#define FAKE_OUT_MAX (256 * 1024)

// Every client still connected closes its side (FIN) and ACKs all it was sent, and the
// script's failures are cleared: what release checks need, whatever handles the script dropped.
void fake_all_hang_up(void);
// Every client ACKs all it was sent so far.
void fake_all_ack(void);
// Called in each sleep, once the time has moved on: what the client does meanwhile. NULL: nothing.
extern void (*fake_sleep_hook)(void);

void fake_snd_buf(size_t bytes);                // what a connection sends ahead of its ACKs (TCP_SND_BUF)

// How often thread context has taken the lwIP lock.
unsigned fake_lwip_lock_takes(void);

// Whether thread context holds the lwIP lock now (cyw43_arch_lwip_begin() without its end).
bool fake_lwip_locked(void);

// Connections whose pcb lwIP has freed are forgotten, so their slots (64 in all) can be used
// again: for tests that make many connections. Their fake_conn_t pointers are then invalid.
void fake_forget_closed(void);

// pcbs lwIP holds now, the listener included.
unsigned fake_live_pcbs(void);

#endif
