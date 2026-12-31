// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The callbacks run in interrupt context: they copy what came into memory that is there already,
// count, and wake the loop. They never allocate, log or touch the card. Everything else here is
// the main loop's and takes lwIP's lock around what the two share.

#include "httpd/httpd_tcp.h"

#include <string.h>

#include "lwip/tcp.h"
#include "pico/cyw43_arch.h"
#include "pico/time.h"

#include "lwip/priv/tcp_priv.h"         // tcp_process_refused_data()

#include "core/heaptag.h"
#include "core/loopwake.h"
#include "net/tcpwnd.h"

#define SLOTS (HTTPD_CONNS + HTTPD_WAITING)
#define RX_SIZE (2 * TCP_MSS)           // the receive window too, so what comes always fits
#define WAIT_US 30000000u
// What all of the server's connections may have queued together, in lwIP's memory: MEM_SIZE counts
// on it (config/lwipopts.h, which says what the 80 are). One has at most half, also when it is alone:
// a client that goes away then can't stop those who come after it until its time runs out. Decided on
// measurements (Pico 2 W, 2026-12): alone with all of it a download is faster, 296 KB/s against 191, but
// with that client stalled the next one waits 13 s for its first byte, against under 0.1 s.
#define SEG_EXTRA 80
#define SEND_ALL (4 * (TCP_MSS + SEG_EXTRA))
#define SEND_ONE (SEND_ALL / 2)
// The least segment size served, IPv4's own least: a client that asks for less is reset.
#define SEG_MIN 536

typedef struct {
    enum { FREE, WAITING, TAKEN } use;
    struct tcp_pcb *pcb;                // NULL: lwIP has finished with it, or we have
    uint64_t since;                     // WAITING: when it was accepted
    uint8_t *rx;                        // rx_at..rx_len is unread
    uint16_t rx_at, rx_len;
    bool dropping;                      // what comes is thrown away
    bool eof;                           // the client has closed its side
    bool shut;                          // we have closed ours
    bool lost;                          // reset, or timed out in lwIP
    bool fin;                           // our end took a segment of its own
    uint16_t seg;                       // the segments' size
    uint32_t sent, acked;
} slot_t;

static slot_t slots[SLOTS];
static struct tcp_pcb *listener;
static uint32_t turned_away;
static unsigned places = HTTPD_CONNS;   // how many are served at once

// lwIP lock held. The pcb is lwIP's alone from here on.
static void forget(slot_t *s) {
    tcp_arg(s->pcb, NULL);
    tcp_recv(s->pcb, NULL);
    tcp_sent(s->pcb, NULL);
    tcp_err(s->pcb, NULL);
    s->pcb = NULL;
}

// Both sides are closed and the client has everything: lwIP may free the pcb at any moment and
// not say so (TIME_WAIT), so it is let go of here.
static void forget_if_over(slot_t *s) {
    if (s->eof && s->shut && s->acked == s->sent)
        forget(s);
}

// lwIP lock held: reset the connection, and let the loop find it lost.
static void reset(slot_t *s) {
    struct tcp_pcb *pcb = s->pcb;
    forget(s);
    s->lost = true;
    tcp_abort(pcb);
}

static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
    slot_t *s = arg;
    (void)err;
    if (!p) {
        s->eof = true;
        forget_if_over(s);
        loop_wake(WAKE_HTTPD);
        return ERR_OK;
    }
    if (s->dropping) {
        tcp_recved(pcb, p->tot_len);
        pbuf_free(p);
        return ERR_OK;
    }
    // A waiting connection's request stays with lwIP, in one packet buffer at most.
    if (!s->rx && pbuf_clen(p) > 1) {
        pbuf_free(p);                   // lwIP doesn't, after ERR_ABRT
        reset(s);
        loop_wake(WAKE_HTTPD);
        return ERR_ABRT;
    }
    if (!s->rx || p->tot_len > RX_SIZE - (s->rx_len - s->rx_at))
        return ERR_MEM;                 // lwIP keeps it and offers it again
    if (p->tot_len > RX_SIZE - s->rx_len) {
        s->rx_len = (uint16_t)(s->rx_len - s->rx_at);
        memmove(s->rx, s->rx + s->rx_at, s->rx_len);
        s->rx_at = 0;
    }
    s->rx_len = (uint16_t)(s->rx_len + pbuf_copy_partial(p, s->rx + s->rx_len, p->tot_len, 0));
    pbuf_free(p);
    loop_wake(WAKE_HTTPD);
    return ERR_OK;
}

static err_t on_sent(void *arg, struct tcp_pcb *pcb, u16_t len) {
    slot_t *s = arg;
    (void)pcb;
    s->acked += len;
    forget_if_over(s);
    loop_wake(WAKE_HTTPD);
    return ERR_OK;
}

// The pcb is gone already. ERR_CLSD is a good end: the client had closed first, and has now
// acknowledged our side's end too.
static void on_err(void *arg, err_t err) {
    slot_t *s = arg;
    s->pcb = NULL;
    s->lost = err != ERR_CLSD;
    loop_wake(WAKE_HTTPD);
}

static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err) {
    (void)arg;
    if (err != ERR_OK || !pcb)
        return ERR_VAL;
    slot_t *s = NULL;
    unsigned taken = 0, waiting = 0;
    for (unsigned i = 0; i < SLOTS; i++) {
        if (slots[i].use == FREE)
            s = &slots[i];
        taken += slots[i].use == TAKEN;
        waiting += slots[i].use == WAITING;
    }
    if (!s) {
        turned_away++;
        tcp_abort(pcb);
        return ERR_ABRT;
    }
    // One that must wait for a place counts in the listener's backlog until it has one. One the
    // loop will take in its next pass doesn't, so a browser's next connection can open meanwhile.
    if (taken + waiting >= places)
        tcp_backlog_delayed(pcb);
    *s = (slot_t){.use = WAITING, .pcb = pcb, .since = time_us_64()};
    tcpwnd_hold(pcb, RX_SIZE);
    tcp_nagle_disable(pcb);             // the end of a file doesn't wait for an acknowledgement
    tcp_arg(pcb, s);
    tcp_recv(pcb, on_recv);
    tcp_sent(pcb, on_sent);
    tcp_err(pcb, on_err);
    loop_wake(WAKE_HTTPD);
    return ERR_OK;
}

void httpd_tcp_places(unsigned n) {
    cyw43_arch_lwip_begin();
    places = n;
    cyw43_arch_lwip_end();
}

const char *httpd_tcp_open(void) {
    const char *why = NULL;
    cyw43_arch_lwip_begin();
    struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_ANY);
    if (!pcb) {
        why = "no TCP connection is free";
    } else {
        ip_set_option(pcb, SOF_REUSEADDR);      // though the last run's are still in TIME_WAIT
        struct tcp_pcb *l = NULL;
        if (tcp_bind(pcb, NULL, HTTPD_PORT) != ERR_OK)
            why = "the port is in use";
        else if (!(l = tcp_listen_with_backlog(pcb, HTTPD_WAITING)))
            why = "it can't listen on the port";
        if (why) {
            tcp_abort(pcb);
        } else {
            // Its connections inherit this and keep it: when lwIP has none left, an outgoing
            // connection (mail, fetch, time) takes one of these, never the other way round.
            tcp_setprio(l, TCP_PRIO_MIN);
            tcp_accept(l, on_accept);
            listener = l;
            turned_away = 0;
        }
    }
    cyw43_arch_lwip_end();
    return why;
}

// lwIP lock held: end it at once and give its memory back.
static void drop(slot_t *s) {
    struct tcp_pcb *pcb = s->pcb;
    if (pcb) {
        forget(s);
        tcp_abort(pcb);
    }
    heap_release(HEAP_HTTP, s->rx);
    memset(s, 0, sizeof(*s));
}

void httpd_tcp_close(void) {
    cyw43_arch_lwip_begin();
    if (listener)
        tcp_close(listener);            // a listener's close never fails
    listener = NULL;
    for (unsigned i = 0; i < SLOTS; i++)
        if (slots[i].use == WAITING)
            drop(&slots[i]);
    cyw43_arch_lwip_end();
}

unsigned httpd_tcp_waiting(uint64_t now, uint64_t *due) {
    unsigned n = 0;
    cyw43_arch_lwip_begin();
    for (unsigned i = 0; i < SLOTS; i++) {
        slot_t *s = &slots[i];
        if (s->use != WAITING)
            continue;
        // `since` can be later than `now`: it may have been accepted after the pass began.
        if (!s->pcb || now >= s->since + WAIT_US) {
            turned_away++;
            drop(s);
            continue;
        }
        n++;
        if (s->since + WAIT_US < *due)
            *due = s->since + WAIT_US;
    }
    cyw43_arch_lwip_end();
    return n;
}

void *httpd_tcp_take(uint64_t now) {
    slot_t *s = NULL;
    uint64_t due = UINT64_MAX;
    httpd_tcp_waiting(now, &due);
    cyw43_arch_lwip_begin();
    for (unsigned i = 0; i < SLOTS; i++)
        if (slots[i].use == WAITING && (!s || slots[i].since < s->since))
            s = &slots[i];
    if (s) {
        s->use = TAKEN;
        if (s->pcb)
            tcp_backlog_accepted(s->pcb);
    }
    cyw43_arch_lwip_end();
    return s;
}

bool httpd_tcp_receive(void *io) {
    slot_t *s = io;
    uint8_t *rx = heap_alloc_reserved_in(HEAP_HTTP, HEAP_INTERNAL, RX_SIZE);
    if (!rx)
        return false;
    cyw43_arch_lwip_begin();
    s->rx = rx;
    if (s->pcb && s->pcb->refused_data) // now, not at lwIP's next tick, up to 50 ms from here
        tcp_process_refused_data(s->pcb);
    cyw43_arch_lwip_end();
    return true;
}

uint32_t httpd_tcp_turned_away(void) {
    return turned_away;
}

// --- httpd_io_t ---------------------------------------------------------------------------------

static httpd_io_state_t io_poll(void *io) {
    slot_t *s = io;
    cyw43_arch_lwip_begin();
    httpd_io_state_t state = s->pcb ? HTTPD_IO_READY : s->lost ? HTTPD_IO_FAILED : HTTPD_IO_CLOSED;
    cyw43_arch_lwip_end();
    return state;
}

static int io_read(void *io, uint8_t *buf, size_t n) {
    slot_t *s = io;
    cyw43_arch_lwip_begin();
    size_t have = (size_t)(s->rx_len - s->rx_at);
    int got;
    if (!have) {
        got = s->eof ? -1 : 0;
    } else {
        if (n > have)
            n = have;
        memcpy(buf, s->rx + s->rx_at, n);
        s->rx_at = (uint16_t)(s->rx_at + n);
        if (s->pcb)
            tcp_recved(s->pcb, (u16_t)n);
        got = (int)n;
    }
    cyw43_arch_lwip_end();
    return got;
}

static void io_discard(void *io) {
    slot_t *s = io;
    cyw43_arch_lwip_begin();
    uint8_t *rx = s->rx;
    if (s->pcb && s->rx_len > s->rx_at)
        tcp_recved(s->pcb, (u16_t)(s->rx_len - s->rx_at));
    s->rx = NULL;
    s->rx_at = s->rx_len = 0;
    s->dropping = true;
    cyw43_arch_lwip_end();
    heap_release(HEAP_HTTP, rx);
}

// lwIP lock held: the size of s's segments, as tcp_write() works it out. 0 when it has no pcb, or
// they would be too small: then it is reset.
static uint32_t segment_size(slot_t *s) {
    if (!s->pcb)
        return 0;
    uint32_t seg = s->pcb->snd_wnd_max / 2;
    if (seg > s->pcb->mss)
        seg = s->pcb->mss;
    if (seg < SEG_MIN) {
        reset(s);
        return 0;
    }
    s->seg = (uint16_t)seg;
    return seg;
}

// lwIP lock held: what s has queued takes this much of lwIP's memory. Every segment with data has
// a whole one's buffer, however little is in it (LWIP_NETIF_TX_SINGLE_PBUF).
static uint32_t queued(const slot_t *s) {
    if (!s->pcb || s->acked == s->sent)
        return 0;
    return (uint32_t)(tcp_sndqueuelen(s->pcb) - s->fin) * (s->seg + SEG_EXTRA);
}

// lwIP lock held: what the last segment, not sent yet, still has room for.
static uint32_t space(const slot_t *s) {
    return s->pcb->unsent ? s->pcb->unsent_oversize : 0;
}

// lwIP lock held: may s queue n more bytes, in segments of this size?
static bool fits(const slot_t *s, size_t n, uint32_t seg) {
    if (tcp_sndbuf(s->pcb) < n)
        return false;
    uint32_t in = space(s), all = 0;
    uint32_t cost = n <= in ? 0 : (uint32_t)((n - in + seg - 1) / seg) * (seg + SEG_EXTRA);
    for (unsigned i = 0; i < SLOTS; i++)
        all += queued(&slots[i]);
    // With nothing on its way it may start whatever that takes: a long head, say.
    return all + cost <= SEND_ALL && (s->sent == s->acked || queued(s) + cost <= SEND_ONE);
}

// Whole segments, two at most, or the end: a client acknowledges every second full segment at
// once, but may take its time over a short one.
static size_t io_room(void *io, size_t n) {
    slot_t *s = io;
    size_t give = 0;
    cyw43_arch_lwip_begin();
    uint32_t seg = segment_size(s);
    for (int k = 2; seg && k >= 0 && !give; k--) {
        size_t some = space(s) + (uint32_t)k * seg;
        if (some > n)
            some = n;
        if (some && fits(s, some, seg))
            give = some;
    }
    cyw43_arch_lwip_end();
    return give;
}

// Less than a segment isn't sent yet: the start of the file fills the head's segment, and
// io_finish() sends what is last.
static bool io_write(void *io, const uint8_t *buf, size_t n) {
    slot_t *s = io;
    cyw43_arch_lwip_begin();
    uint32_t seg = segment_size(s);
    bool ok = seg && fits(s, n, seg) &&
              tcp_write(s->pcb, buf, (u16_t)n, TCP_WRITE_FLAG_COPY) == ERR_OK;
    if (ok) {
        s->sent += (uint32_t)n;
        if (n >= seg)
            tcp_output(s->pcb);         // if it fails lwIP's timer sends it
    }
    cyw43_arch_lwip_end();
    return ok;
}

static bool io_drained(void *io) {
    slot_t *s = io;
    cyw43_arch_lwip_begin();
    bool all = s->acked == s->sent;
    cyw43_arch_lwip_end();
    return all;
}

static uint32_t io_acked(void *io) {
    slot_t *s = io;
    cyw43_arch_lwip_begin();
    uint32_t n = s->acked;
    cyw43_arch_lwip_end();
    return n;
}

// Only the sending side: closing both would answer what still comes with a reset, and the client
// could lose what it was sent. Without memory for it lwIP tries again itself.
static bool io_finish(void *io) {
    slot_t *s = io;
    cyw43_arch_lwip_begin();
    if (s->pcb && !s->shut) {
        u16_t was = tcp_sndqueuelen(s->pcb);
        s->shut = tcp_shutdown(s->pcb, 0, 1) == ERR_OK;
        s->fin = tcp_sndqueuelen(s->pcb) > was;
    }
    bool done = s->shut || !s->pcb;
    cyw43_arch_lwip_end();
    return done;
}

static void io_abort(void *io) {
    cyw43_arch_lwip_begin();
    drop(io);
    cyw43_arch_lwip_end();
}

const httpd_io_t httpd_tcp_io = {
    .poll = io_poll,
    .read = io_read,
    .discard = io_discard,
    .room = io_room,
    .write = io_write,
    .drained = io_drained,
    .acked = io_acked,
    .finish = io_finish,
    .abort = io_abort,
};
