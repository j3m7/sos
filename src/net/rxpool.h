// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What may stay in lwIP's pool of receive buffers (PBUF_POOL_SIZE, config/lwipopts.h) after the
// frame that brought it has been handled, so that there are always buffers for the next ones.
// lwIP calls both, as config/lwipopts.h sets them up.

#ifndef SOS_NET_RXPOOL_H
#define SOS_NET_RXPOOL_H

// Buffers holding TCP segments that arrived out of order: all connections together, and one of
// them. Data a connection has refused counts against both totals, but isn't bounded itself: lwIP
// keeps it until the connection takes it.
#define RXPOOL_TOTAL 8
#define RXPOOL_CONN  6
// The share of that for connections others opened to the board and haven't logged in on: every
// accepted one whose priority is TCP_PRIO_NORMAL or lower (sshd raises it at the login).
#define RXPOOL_IN_TOTAL 3
#define RXPOOL_IN_CONN  2
// The longest packet for another host that waits, in lwIP's heap, until its next hop's hardware address is known.
#define RXPOOL_WAITS    256

// The functions, declared where lwIP is given them (config/lwipopts.h):
// sos_ooseq_limit() (TCP_OOSEQ_PBUFS_LIMIT) says how many buffers pcb's out-of-order queue may
// hold now. sos_ip4_input() (LWIP_HOOK_IP4_INPUT) puts every packet through the filter
// (net/fw_in.h). Of what that lets in it takes, and frees, a ping from a host whose
// link address isn't known, after asking for it, and returns 1; 0 leaves the packet to lwIP.
// The reply to such a ping would sit in its buffer until the address is learned, or for 5 s.
// With SOS_FEATURE_FORWARD: sos_ip4_canforward() (LWIP_HOOK_IP4_CANFORWARD) lets lwIP pass on what the filter
// let through to another host, and nothing else.

#endif
