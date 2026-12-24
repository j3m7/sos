// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The WireGuard protocol for one peer (docs/design/wireguard.md): handshakes this side starts,
// packets, the replay window, cookies and the protocol's timers, as bytes and times. The caller
// moves the packets and says what time it is.
//
// This side only starts handshakes (Noise IKpsk2's initiator). One the peer starts is dropped
// unread: WireGuard peers cope, and a stranger can't make the board do public-key work.
//
// Never from an interrupt: wolfCrypt allocates memory for nearly every call here, and an X25519
// takes milliseconds. A handshake is cut into steps of one X25519 each (wg_step()).
//
// Needs only wolfCrypt: no Pico SDK or lwIP dependency, host tested and fuzzed.

#ifndef SOS_WG_PROTO_H
#define SOS_WG_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WG_KEY_LEN          32
#define WG_INITIATION_LEN   148
#define WG_RESPONSE_LEN     92
#define WG_COOKIE_LEN       64
#define WG_DATA_HEADER      16                      // before a data message's inner packet
#define WG_DATA_TAG         16                      // after it
#define WG_DATA_OVERHEAD    (WG_DATA_HEADER + WG_DATA_TAG)

// The protocol's times (WireGuard's paper, §6.1), in ms.
#define WG_REKEY_AFTER_MS       120000u     // a session this old is replaced when it is used
#define WG_REJECT_AFTER_MS      180000u     // and at this age it isn't used at all
#define WG_REKEY_ATTEMPT_MS     90000u      // tries for a session end after this long
#define WG_REKEY_TIMEOUT_MS     5000u       // between two tries
#define WG_KEEPALIVE_MS         10000u      // an answer to data, when there's nothing to say
#define WG_COOKIE_MS            120000u     // a cookie's life

// Fills out with len random bytes; false if it can't (core/random.h's random_bytes()).
typedef bool (*wg_random_fn)(void *ctx, uint8_t *out, size_t len);

typedef struct {
    bool valid;
    uint32_t local, remote;                 // each side's index for it
    uint8_t send_key[WG_KEY_LEN], recv_key[WG_KEY_LEN];
    uint64_t send_counter;                  // the next packet's
    uint64_t recv_next;                     // the highest counter received, plus one
    uint64_t recv_seen;                     // bit n: recv_next - 1 - n was received
    uint64_t born_ms;
} wg_session_t;

typedef enum {
    WG_HS_NONE,
    WG_HS_EPHEMERAL,                        // next: our ephemeral public key
    WG_HS_STATIC,                           // next: its secret with the peer's key; the message
    WG_HS_SENT,                             // waiting for the response
    WG_HS_RESPONSE_EE,                      // a response came. Next: the ephemerals' secret
    WG_HS_RESPONSE_SE,                      // next: our key with its ephemeral; the session
} wg_hs_t;

typedef struct {
    // The configuration, and what follows from it.
    uint8_t priv[WG_KEY_LEN], pub[WG_KEY_LEN], peer_pub[WG_KEY_LEN], psk[WG_KEY_LEN];
    uint8_t static_secret[WG_KEY_LEN];      // X25519(priv, peer_pub)
    uint32_t persistent_ms;                 // a keepalive this often; 0: none
    wg_random_fn random;
    void *random_ctx;
    // The handshake under way.
    wg_hs_t hs;
    uint32_t hs_local;
    uint8_t hs_priv[WG_KEY_LEN], hs_chain[WG_KEY_LEN], hs_hash[WG_KEY_LEN];
    uint8_t rx_chain[WG_KEY_LEN];           // after the first half of a response
    uint8_t message[WG_INITIATION_LEN];     // the initiation, to send when wg_step() says so
    uint8_t response[WG_RESPONSE_LEN];      // the one being worked on
    uint8_t stamp[12];                      // the last timestamp sent (TAI64N)
    bool have_cookie;
    uint8_t cookie[16];
    uint64_t cookie_ms;
    // Sessions: the one in use, and the one before it, for packets still under way.
    wg_session_t current, previous;
    // The timers.
    bool wanted;                            // a handshake is asked for
    uint64_t wanted_ms;                     // since when
    uint64_t tried_ms;                      // the last try
    uint32_t retry_ms;                      // the next one this long after it
    bool tried;
    bool unanswered;                        // data was sent, and nothing received since
    uint64_t unanswered_ms;
    bool owe_keepalive;                     // data was received, and nothing sent since
    uint64_t owe_ms;
    uint64_t traffic_ms;                    // the last packet either way
} wg_t;

// Make a private key and, from it, the public one. False: no random numbers or no memory.
bool wg_make_key(wg_random_fn random, void *random_ctx, uint8_t priv[WG_KEY_LEN],
                 uint8_t pub[WG_KEY_LEN]);
bool wg_public_key(const uint8_t priv[WG_KEY_LEN], uint8_t pub[WG_KEY_LEN]);

// Start over with these keys. psk NULL: none. persistent_s: a keepalive after this many seconds
// without traffic, and a session kept up for it; 0: neither. Two X25519. False (and w wiped) if
// a key is unusable or memory is short.
bool wg_init(wg_t *w, const uint8_t priv[WG_KEY_LEN], const uint8_t peer_pub[WG_KEY_LEN],
             const uint8_t *psk, unsigned persistent_s, wg_random_fn random, void *random_ctx,
             uint64_t now_ms);

// Wipe everything: keys, sessions, the cookie.
void wg_wipe(wg_t *w);

// Is there a session to send in?
bool wg_up(const wg_t *w, uint64_t now_ms);

// Wipe the keys that are too old to be used. wg_due() does it too; for when that isn't called.
void wg_expire(wg_t *w, uint64_t now_ms);

// What the timers ask for. The caller asks every pass, or after the events that can change it.
typedef enum {
    WG_DUE_NOTHING,
    WG_DUE_HANDSHAKE,                       // wg_start(), then wg_step() until it says otherwise
    WG_DUE_KEEPALIVE,                       // wg_seal() of 0 bytes, and send it
} wg_due_t;
wg_due_t wg_due(wg_t *w, uint64_t now_ms);

// There's a packet to send and no session: ask for one. (Traffic asks for later ones itself.)
void wg_want(wg_t *w, uint64_t now_ms);

// Begin a handshake, dropping one under way. unix_s and unix_ns: the time now, from a clock that
// has been checked: a peer ignores a time older than the last one it saw. The time sent never
// goes back while w lives, whatever the clock does; a caller that keeps w->stamp and puts it back
// after wg_init() has that for longer. False: no random numbers.
bool wg_start(wg_t *w, uint64_t now_ms, uint64_t unix_s, uint32_t unix_ns);

typedef enum {
    WG_STEP_NOTHING,                        // nothing to do
    WG_STEP_MORE,                           // call again
    WG_STEP_SEND,                           // send w->message, WG_INITIATION_LEN bytes
    WG_STEP_UP,                             // a new session: wg_seal() works
    WG_STEP_BAD_RESPONSE,                   // the response was forged, or the preshared keys
                                            // differ; still waiting for a good one
    WG_STEP_FAILED,                         // out of memory: this try is over, the timers go on
} wg_step_t;
wg_step_t wg_step(wg_t *w, uint64_t now_ms);

// Could this be a message for us? A first look that costs nearly nothing, for where the packet
// arrives: its type, its length and the index it names. head: its first WG_HEAD_LEN bytes; len:
// all of it. index: from wg_indexes(), as of the last message sent. It proves nothing about who
// sent it.
#define WG_HEAD_LEN     12
#define WG_INDEXES      3
unsigned wg_indexes(const wg_t *w, uint32_t index[WG_INDEXES]);     // how many there are
bool wg_expected(const uint8_t head[WG_HEAD_LEN], size_t len, const uint32_t *index, unsigned n);

// A packet from the network. Data is opened in place.
typedef enum {
    WG_RX_DROP,                             // not from the peer, or not for now
    WG_RX_DATA,                             // *inner, *inner_len: an IP packet and padding
    WG_RX_KEEPALIVE,                        // from the peer, with nothing in it
    WG_RX_RESPONSE,                         // call wg_step()
    WG_RX_COOKIE,                           // the peer is busy: the next try carries its cookie
} wg_rx_t;
wg_rx_t wg_receive(wg_t *w, uint8_t *msg, size_t len, uint64_t now_ms, uint8_t **inner,
                   size_t *inner_len);

// Seal a packet of len bytes that the caller has put at buf + WG_DATA_HEADER, in place; len 0 is
// a keepalive. It is padded to 16 bytes as far as cap (all of buf) allows. Returns the message's
// length, or 0: no session (it is asked for), no room or no memory.
size_t wg_seal(wg_t *w, uint8_t *buf, size_t cap, size_t len, uint64_t now_ms);

#endif
