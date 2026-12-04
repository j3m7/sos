// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// lwIP's random numbers (LWIP_RAND, config/lwipopts.h) and TCP initial sequence numbers
// (LWIP_HOOK_TCP_ISN, below). The random numbers: DNS query ids and source ports, DHCP
// transaction ids, the first local UDP and TCP ports, IGMP report delays, ping ids. They go out
// on the wire, so they come from a keystream keyed from wolfCrypt's DRBG (core/random.h), like
// every other random value SOS sends, not from the SDK's generator whose state seeds the DRBG.
//
// ChaCha20 under a key drawn once at boot, one block per number, its counter as the nonce. lwIP
// asks for them in its background (interrupt) context and in the main loop: net_rand() makes no
// allocation, and takes its counter with interrupts off.

#ifndef SOS_NETRAND_H
#define SOS_NETRAND_H

#include <stdbool.h>

// Draws the key: after wolfCrypt_Init(), before lwIP starts (cyw43_arch_init() calls
// lwip_init(), which already asks for numbers). False if the DRBG gave nothing.
bool net_rand_init(void);

// unsigned int sos_net_rand(void), declared in config/lwipopts.h for lwIP: the next 32 bits. A
// call before net_rand_init() succeeded is a panic: there is no key yet.

// unsigned int sos_tcp_isn(local_ip, local_port, remote_ip, remote_port), declared in
// config/lwipopts.h (LWIP_HOOK_TCP_ISN): a new TCP connection's initial sequence number, as
// RFC 6528 gives it: M + F(addresses and ports, secret). M is a clock of 4 us ticks, F is ChaCha20
// under a second key drawn at boot with the connection's addresses and ports as the nonce. A
// connection's numbers rise with time, as TCP needs to tell its segments from an older one's
// on the same addresses and ports (TIME_WAIT reuse); another connection's can't be told from
// them. Addresses as lwIP keeps them (network byte order), ports in host order. No key yet: a
// panic.

#endif
