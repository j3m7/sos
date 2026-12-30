// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/wg_if.h"

#include <string.h>

#include "lwip/ip.h"
#include "lwip/prot/ip4.h"
#include "lwip/udp.h"
#include "pico/cyw43_arch.h"

#include "core/heaptag.h"
#include "net/route_out.h"

#define SLOT_SIZE   (WG_IF_MTU + WG_DATA_OVERHEAD)  // the longest message of a peer with our MTU
#define TIMER_MS    250u                    // how often the timers are looked at

typedef struct {
    uint16_t len;                           // coming in, the message; going out, the packet in it
    uint8_t msg[SLOT_SIZE];                 // going out, the packet starts at WG_DATA_HEADER
} slot_t;

// A queue one side fills in lwIP's context and the main loop empties. The loop works on the first
// slot without the lock: it stays counted until it is done with.
typedef struct {
    slot_t **slots;
    unsigned size, first, count;
} queue_t;

typedef struct {
    wg_t wg;
    wg_if_hooks_t hooks;
    uint8_t allowed_count;                  // wg_if_config_t's
    struct { ip4_addr_t net, mask; } allowed[NET_ALLOWED];
    struct udp_pcb *pcb;
    slot_t *rx_slots[WG_IF_RX], *tx_slots[WG_IF_TX];
    queue_t rx, tx;
    uint32_t index[WG_INDEXES];             // what the peer may answer to, for udp_in()
    unsigned indexes;
    bool asked;                             // a packet to send came since the last poll
    bool no_clock;
    wg_if_stats_t stats;
} tunnel_t;

static tunnel_t *t;

// The last handshake's time, from one tunnel to the next (wg_t's stamp).
static uint8_t last_stamp[sizeof(((wg_t *)0)->stamp)];

// The interface. It is there from wg_if_claim() on, before there is a tunnel to send through and
// without one: were it not, lwIP would send what is for the tunnel's subnet out over Wi-Fi, in the
// clear. Only when the Wi-Fi network has those addresses itself does it go (place()).
static struct {
    struct netif n, *wifi;
    ip4_addr_t addr, mask;
    bool claimed, placed;
} net;

// --- the queues ---------------------------------------------------------------------------------

// lwIP's lock is held (or this is its interrupt). NULL: full.
static slot_t *queue_room(queue_t *q) {
    return q->count < q->size ? q->slots[(q->first + q->count) % q->size] : NULL;
}

static slot_t *queue_first(queue_t *q) {
    cyw43_arch_lwip_begin();
    slot_t *s = q->count ? q->slots[q->first] : NULL;
    cyw43_arch_lwip_end();
    return s;
}

static void queue_done(queue_t *q) {
    cyw43_arch_lwip_begin();
    q->first = (q->first + 1) % q->size;
    q->count--;
    cyw43_arch_lwip_end();
}

// --- lwIP's side: interrupts --------------------------------------------------------------------

static void udp_in(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *from,
                   u16_t port) {
    tunnel_t *w = arg;
    (void)pcb;                              // connected: only the peer's address gets here
    (void)from;
    (void)port;
    uint8_t head[WG_HEAD_LEN];
    slot_t *s = queue_room(&w->rx);
    // What can't be the peer's takes no place in the queue.
    if (p->tot_len > SLOT_SIZE || pbuf_copy_partial(p, head, sizeof(head), 0) != sizeof(head) ||
        !wg_expected(head, p->tot_len, w->index, w->indexes)) {
        w->stats.rx_bad++;
    } else if (!s) {
        w->stats.rx_full++;
    } else {
        s->len = pbuf_copy_partial(p, s->msg, p->tot_len, 0);
        w->rx.count++;
        w->hooks.wake();
    }
    pbuf_free(p);
}

static err_t tunnel_output(struct netif *n, struct pbuf *p, const ip4_addr_t *to) {
    tunnel_t *w = t;
    (void)n;
    (void)to;                               // one peer: everything here is for it
    if (!w)
        return ERR_OK;                      // no tunnel yet: lost, as on any network
    if (p->tot_len > WG_IF_MTU)
        return ERR_VAL;
    w->asked = true;
    slot_t *s = queue_room(&w->tx);
    if (!s) {
        w->stats.tx_full++;
        w->hooks.wake();
        return ERR_MEM;
    }
    s->len = pbuf_copy_partial(p, s->msg + WG_DATA_HEADER, p->tot_len, 0);
    w->tx.count++;
    w->hooks.wake();
    return ERR_OK;
}

static err_t tunnel_init(struct netif *n) {
    // Neither broadcast nor ARP: every packet goes to the one peer.
    n->name[0] = 'w';
    n->name[1] = 'g';
    n->mtu = WG_IF_MTU;
    n->output = tunnel_output;
    return ERR_OK;
}

// --- the interface's place ----------------------------------------------------------------------

// Does a Wi-Fi network, the one joined or the board's own, share addresses with the tunnel's? Then lwIP could send its packets into
// the wrong one, and with the interface there no one on that network could reach the board.
// lwIP's lock is held.
static bool overlaps(const struct netif *n) {
    const ip4_addr_t *a = netif_ip4_addr(n);
    ip4_addr_t both;
    both.addr = net.mask.addr & netif_ip4_netmask(n)->addr;
    return !ip4_addr_isany(a) && ip4_addr_net_eq(&net.addr, a, &both);
}

static bool overlap(void) {
    const struct netif *n;
    NETIF_FOREACH(n) {
        if (route_out_number(n) == FW_AP && overlaps(n))    // the board's own Wi-Fi network
            return true;
    }
    return overlaps(net.wifi);
}

// Put the interface where it should be: there, unless the Wi-Fi network has its addresses. Taking
// it away ends the connections through it, so that they don't go on in the clear.
static void place(void) {
    cyw43_arch_lwip_begin();
    bool want = net.claimed && !overlap();
    if (want && !net.placed) {
        ip4_addr_t none = {0};
        memset(&net.n, 0, sizeof(net.n));
        if (netif_add(&net.n, &net.addr, &net.mask, &none, NULL, tunnel_init, ip4_input)) {
            netif_set_up(&net.n);
            netif_set_link_up(&net.n);      // with or without a session
            net.placed = true;
        }
    } else if (!want && net.placed) {
        netif_remove(&net.n);
        net.placed = false;
    }
    cyw43_arch_lwip_end();
}

const char *wg_if_claim(const ip4_addr_t *addr, uint8_t prefix, struct netif *wifi) {
    if (prefix < 8 || prefix == 31 || prefix > 32)
        return "the tunnel's prefix length is 8 to 30, or 32";
    ip4_addr_t mask;
    ip4_addr_set_u32(&mask, lwip_htonl(0xffffffffu << (32 - prefix)));
    uint32_t host = ip4_addr_get_u32(addr) & ~ip4_addr_get_u32(&mask);
    if (ip4_addr_isany(addr) || ip4_addr_ismulticast(addr) ||
        (prefix < 32 && (!host || host == (uint32_t)~ip4_addr_get_u32(&mask))))
        return "the tunnel's address isn't one a host can have";
    if (net.claimed && !(ip4_addr_eq(&net.addr, addr) && ip4_addr_eq(&net.mask, &mask))) {
        net.claimed = false;                // another address: a new interface
        place();
    }
    net.addr = *addr;
    net.mask = mask;
    net.wifi = wifi;
    net.claimed = true;
    place();
    return NULL;
}

void wg_if_place(void) {
    if (net.claimed)
        place();
}

// --- up and down --------------------------------------------------------------------------------

static void free_slots(slot_t **slots, unsigned n) {
    for (unsigned i = 0; i < n; i++) {
        if (slots[i])
            memset(slots[i], 0, sizeof(*slots[i]));
        heap_release(HEAP_NET, slots[i]);
    }
}

static void free_tunnel(tunnel_t *w) {
    free_slots(w->rx_slots, WG_IF_RX);
    free_slots(w->tx_slots, WG_IF_TX);
    wg_wipe(&w->wg);
    heap_release(HEAP_NET, w);
}

static bool alloc_slots(slot_t **slots, unsigned n) {
    for (unsigned i = 0; i < n; i++)
        if (!(slots[i] = heap_alloc_reserved(HEAP_NET, sizeof(slot_t))))
            return false;
    return true;
}

const char *wg_if_up(const wg_if_config_t *c, const wg_if_hooks_t *hooks, struct netif *wifi,
                     uint64_t now_ms) {
    if (t)
        return "the tunnel is already on";
    const char *err = wg_if_claim(&c->addr, c->prefix, wifi);
    if (err)
        return err;
    if (ip4_addr_isany(&c->endpoint) || !c->port)
        return "the peer has no address";
    if (ip4_addr_net_eq(&c->endpoint, &c->addr, &net.mask))
        return "the peer's address is inside the tunnel";
    tunnel_t *w = heap_zalloc(HEAP_NET, sizeof(*w));
    if (!w)
        return "not enough free memory";
    w->hooks = *hooks;
    w->allowed_count = c->allowed_count;
    for (unsigned i = 0; i < c->allowed_count; i++) {
        w->allowed[i].net = c->allowed[i].net;
        w->allowed[i].mask = c->allowed[i].mask;
    }
    w->rx = (queue_t){.slots = w->rx_slots, .size = WG_IF_RX};
    w->tx = (queue_t){.slots = w->tx_slots, .size = WG_IF_TX};
    if (!alloc_slots(w->rx_slots, WG_IF_RX) || !alloc_slots(w->tx_slots, WG_IF_TX)) {
        free_tunnel(w);
        return "not enough free memory";
    }
    if (!wg_init(&w->wg, c->priv, c->peer_pub, c->have_psk ? c->psk : NULL, c->keepalive_s,
                 hooks->random, hooks->random_ctx, now_ms)) {
        free_tunnel(w);
        return "the peer's key can't be used, or memory is short";
    }
    memcpy(w->wg.stamp, last_stamp, sizeof(last_stamp));
    ip_addr_t endpoint;
    ip_addr_copy_from_ip4(endpoint, c->endpoint);
    cyw43_arch_lwip_begin();
    w->pcb = udp_new();
    if (!w->pcb) {
        err = "too many network connections";
    } else {
        udp_bind_netif(w->pcb, wifi);       // never through the tunnel itself
        udp_recv(w->pcb, udp_in, w);
        if (udp_bind(w->pcb, IP4_ADDR_ANY, 0) != ERR_OK ||
            udp_connect(w->pcb, &endpoint, c->port) != ERR_OK) {
            err = "the network refused the tunnel";
            udp_remove(w->pcb);
        } else {
            t = w;                          // from here the interface's packets go to it
        }
    }
    cyw43_arch_lwip_end();
    if (err)
        free_tunnel(w);
    return err;
}

void wg_if_down(void) {
    tunnel_t *w = t;
    if (net.claimed) {
        net.claimed = false;
        place();
    }
    if (!w)
        return;
    cyw43_arch_lwip_begin();
    udp_remove(w->pcb);
    t = NULL;
    cyw43_arch_lwip_end();
    memcpy(last_stamp, w->wg.stamp, sizeof(last_stamp));
    free_tunnel(w);
}

void wg_if_forget(void) {
    wg_if_down();
    memset(last_stamp, 0, sizeof(last_stamp));
}

void wg_if_set_endpoint(const ip4_addr_t *a) {
    if (!t)
        return;
    ip_addr_t to;
    ip_addr_copy_from_ip4(to, *a);
    cyw43_arch_lwip_begin();
    udp_connect(t->pcb, &to, t->pcb->remote_port);
    cyw43_arch_lwip_end();
}

// --- the main loop's side -----------------------------------------------------------------------

// The callbacks count too, in interrupts.
static void count(uint32_t *n) {
    cyw43_arch_lwip_begin();
    ++*n;
    cyw43_arch_lwip_end();
}

static void send_message(tunnel_t *w, void *msg, size_t len) {
    // By reference: the Wi-Fi driver copies the frame out before udp_send() returns, and a
    // packet that waits for ARP is copied by lwIP.
    cyw43_arch_lwip_begin();
    // Before it goes: whatever index the peer learns from it is known to udp_in().
    w->indexes = wg_indexes(&w->wg, w->index);
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)len, PBUF_REF);
    if (p) {
        p->payload = msg;
        udp_send(w->pcb, p);                // lost if it fails, as any packet may be
        pbuf_free(p);
    }
    cyw43_arch_lwip_end();
}

static bool may_send(const tunnel_t *w, const ip4_addr_t *from) {
    if (ip4_addr_net_eq(from, &net.addr, &net.mask))
        return true;
    for (unsigned i = 0; i < w->allowed_count; i++)
        if (ip4_addr_net_eq(from, &w->allowed[i].net, &w->allowed[i].mask))
            return true;
    return false;
}

// Is this an IPv4 packet the peer may send us: from the tunnel's subnet or a network behind it, to
// our address? Returns its length, without the padding, or 0.
static size_t packet_for_us(const tunnel_t *w, const uint8_t *p, size_t len) {
    if (len < IP_HLEN || p[0] >> 4 != 4)
        return 0;
    size_t total = (size_t)p[2] << 8 | p[3];
    size_t header = (size_t)(p[0] & 15) * 4;
    ip4_addr_t from, to;
    memcpy(&from, p + 12, 4);
    memcpy(&to, p + 16, 4);
    if (header < IP_HLEN || total < header || total > len ||
        !ip4_addr_eq(&to, &net.addr) || ip4_addr_eq(&from, &to) || !may_send(w, &from))
        return 0;
    return total;
}

static void take_packet(tunnel_t *w, const uint8_t *data, size_t len) {
    size_t total = net.placed ? packet_for_us(w, data, len) : 0;
    if (!total) {
        count(&w->stats.rx_bad);
        return;
    }
    cyw43_arch_lwip_begin();
    // From the pool, as the Wi-Fi driver's are: TCP may keep it (net/rxpool.h).
    struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)total, PBUF_POOL);
    if (p) {
        pbuf_take(p, data, (u16_t)total);
        w->stats.rx_packets++;
        w->stats.rx_bytes += total;
        if (net.n.input(p, &net.n) != ERR_OK)
            pbuf_free(p);
    } else {
        w->stats.rx_full++;
    }
    cyw43_arch_lwip_end();
}

static void receive_all(tunnel_t *w, uint64_t now_ms) {
    // No more than were there: a fast sender can't keep the loop here.
    for (unsigned n = WG_IF_RX; n; n--) {
        slot_t *s = queue_first(&w->rx);
        if (!s)
            return;
        uint8_t *inner;
        size_t len;
        switch (wg_receive(&w->wg, s->msg, s->len, now_ms, &inner, &len)) {
        case WG_RX_DATA:
            take_packet(w, inner, len);
            break;
        case WG_RX_DROP:
            count(&w->stats.rx_bad);
            break;
        case WG_RX_KEEPALIVE:
        case WG_RX_RESPONSE:
        case WG_RX_COOKIE:
            break;
        }
        queue_done(&w->rx);
    }
}

static void send_all(tunnel_t *w, bool link, uint64_t now_ms) {
    for (unsigned n = WG_IF_TX; n; n--) {
        slot_t *s = queue_first(&w->tx);
        if (!s)
            return;
        size_t len = s->len, sealed = 0;
        if (link && wg_up(&w->wg, now_ms))
            sealed = wg_seal(&w->wg, s->msg, sizeof(s->msg), len, now_ms);
        else if (link && (w->wg.wanted || w->asked))
            return;                         // they go when the session is there
        // Else no Wi-Fi, or the peer was given up: dropped, rather than sent when they are old.
        if (sealed) {
            send_message(w, s->msg, sealed);
            w->stats.tx_packets++;
            w->stats.tx_bytes += len;
        }
        queue_done(&w->tx);
    }
}

// Is there a Wi-Fi network to send through, and is it apart from the tunnel's? It may change
// under us (another network, a new lease).
// WG_IF_UP if so, else what is in the way.
static wg_if_state_t check_link(void) {
    cyw43_arch_lwip_begin();
    bool link = netif_is_up(net.wifi) && netif_is_link_up(net.wifi) &&
                !ip4_addr_isany(netif_ip4_addr(net.wifi));
    bool same = link && overlap();
    cyw43_arch_lwip_end();
    return !link ? WG_IF_NO_LINK : same ? WG_IF_OVERLAP : WG_IF_UP;
}

// One step of the handshake, or whatever else the timers ask for. True: call again at once.
static bool work(tunnel_t *w, uint64_t now_ms) {
    uint8_t keepalive[WG_DATA_OVERHEAD];
    uint64_t unix_s;
    uint32_t ns;
    size_t n;
    w->no_clock = false;
    switch (wg_due(&w->wg, now_ms)) {
    case WG_DUE_HANDSHAKE:
        if (!w->hooks.clock(&unix_s, &ns)) {
            w->no_clock = true;             // still due: asked again at every poll
            return false;
        }
        if (!wg_start(&w->wg, now_ms, unix_s, ns))
            return false;
        break;
    case WG_DUE_KEEPALIVE:
        if ((n = wg_seal(&w->wg, keepalive, sizeof(keepalive), 0, now_ms)))
            send_message(w, keepalive, n);
        break;
    case WG_DUE_NOTHING:
        break;
    }
    switch (wg_step(&w->wg, now_ms)) {
    case WG_STEP_MORE:
        return true;
    case WG_STEP_SEND:
        send_message(w, w->wg.message, WG_INITIATION_LEN);
        w->stats.tries++;
        return false;
    case WG_STEP_UP:
        w->stats.ever = true;
        w->stats.session_ms = now_ms;
        w->stats.tries = 0;
        w->stats.bad_responses = 0;
        return true;                        // the keepalive that opens it
    case WG_STEP_BAD_RESPONSE:
        w->stats.bad_responses++;
        return false;
    case WG_STEP_FAILED:
    case WG_STEP_NOTHING:
        break;
    }
    return false;
}

uint32_t wg_if_poll(uint64_t now_ms) {
    if (!t)
        return UINT32_MAX;
    place();
    receive_all(t, now_ms);
    wg_expire(&t->wg, now_ms);              // with or without a network to call the peer through
    cyw43_arch_lwip_begin();
    bool asked = t->asked;
    t->asked = false;
    cyw43_arch_lwip_end();
    bool link = check_link() == WG_IF_UP;
    if (!link)
        t->wg.wanted = false;               // the time to give up counts from the link's return
    else if (asked && !wg_up(&t->wg, now_ms))
        wg_want(&t->wg, now_ms);
    bool more = link && work(t, now_ms);
    send_all(t, link, now_ms);
    return more || queue_first(&t->rx) ? 0 : TIMER_MS;
}

void wg_if_stats(wg_if_stats_t *s, uint64_t now_ms) {
    memset(s, 0, sizeof(*s));
    if (!t)
        return;
    wg_if_state_t link = check_link();
    cyw43_arch_lwip_begin();
    *s = t->stats;
    s->port = t->pcb->local_port;
    cyw43_arch_lwip_end();
    s->state = link != WG_IF_UP           ? link
               : wg_up(&t->wg, now_ms)    ? WG_IF_UP
               : t->no_clock              ? WG_IF_NO_CLOCK
               : t->wg.wanted             ? WG_IF_TRYING
                                          : WG_IF_IDLE;
}
