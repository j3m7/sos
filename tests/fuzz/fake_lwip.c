// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The fake lwIP (see fake_lwip.h). Where lwIP 2.2 has a choice to make, the comment names the
// lwIP function whose behaviour is copied.

#include "fake_lwip.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/cyw43_arch.h"
#include "pico/stdlib.h"

static void die(const char *why) {
    fprintf(stderr, "fake lwIP: %s\n", why);
    abort();
}

// --- the heap, and interrupt context ---------------------------------------------------------------

static bool in_irq;                     // a callback is running (interrupt context)

#ifdef FAKE_LWIP_WRAP_MALLOC
// Linked with -Wl,--wrap=malloc,--wrap=free,--wrap=calloc,--wrap=realloc: every allocation in
// the target's own objects (server.c, wolfSSH, wolfSSL) comes here. server.c must not use the
// heap in interrupt context. The fake's own allocations (pcbs, pbufs: a real lwIP takes those
// from its pools in interrupt context) call __real_* directly.
void *__real_malloc(size_t n);
void __real_free(void *p);
void *__real_calloc(size_t n, size_t sz);
void *__real_realloc(void *p, size_t n);
void *__wrap_malloc(size_t n);
void __wrap_free(void *p);
void *__wrap_calloc(size_t n, size_t sz);
void *__wrap_realloc(void *p, size_t n);

void *__wrap_malloc(size_t n) {
    if (in_irq)
        die("malloc in an lwIP callback (interrupt context)");
    return __real_malloc(n);
}
void __wrap_free(void *p) {
    if (in_irq && p)
        die("free in an lwIP callback (interrupt context)");
    __real_free(p);
}
void *__wrap_calloc(size_t n, size_t sz) {
    if (in_irq)
        die("calloc in an lwIP callback (interrupt context)");
    return __real_calloc(n, sz);
}
void *__wrap_realloc(void *p, size_t n) {
    if (in_irq)
        die("realloc in an lwIP callback (interrupt context)");
    return __real_realloc(p, n);
}
#define RAW_MALLOC  __real_malloc
#define RAW_FREE    __real_free
#define RAW_REALLOC __real_realloc
#else
#define RAW_MALLOC  malloc
#define RAW_FREE    free
#define RAW_REALLOC realloc
#endif

// --- state ------------------------------------------------------------------------------------------

#define MAX_CONNS   64
#define POLL_TICK_US (2 * TCP_TMR_INTERVAL * 1000ull)  // lwIP's slow timer
#define MAX_SLEEPS  10000               // per service pass

struct fake_conn {
    bool used;
    bool listener;
    struct tcp_pcb *pcb;                // NULL once lwIP has freed it
    bool closed;                        // the server called tcp_close() or tcp_abort()
    bool free_at_irq;                   // closed "later": freed at the next interrupt point
    bool close_later;                   // the next tcp_close() frees later
    void *arg;
    tcp_accept_fn accept;
    tcp_recv_fn recv;
    tcp_sent_fn sent;
    tcp_err_fn err;
    tcp_poll_fn poll;
    uint8_t poll_interval;
    uint64_t poll_next;
    bool poll_now;
    uint8_t *rx;                        // the client's data not yet delivered
    size_t rx_len, rx_cap;
    unsigned pieces;
    struct pbuf *held;                  // refused with ERR_MEM: lwIP's, delivered again
    bool fin_pending;
    bool rst_pending;
    size_t wnd;                         // receive window open (mirrored in pcb->rcv_wnd)
    size_t wnd_max;                     // the most it may be: TCP_WND, or what accept held it to
    bool closed_with_rst;               // tcp_close() with less than TCP_WND open: lwIP resets
    bool aborted;                       // the server called tcp_abort(): a reset, pcb freed
    bool shut;                          // tcp_shutdown() of our side: a FIN queued
    bool fin_seen;                      // the client's FIN has been given to the server
    bool left_closing;                  // tcp_close() before it
    size_t unacked, ack_pending;
    size_t seg[TCP_SND_QUEUELEN + 1];   // the send queue's writes, oldest first
    unsigned nseg, segs;                // writes queued; segments they take
    uint8_t *out;
    size_t out_len;
    unsigned fail[FAKE_FAIL_N];
};

static struct fake_conn conns[MAX_CONNS];
static struct fake_conn *listener;
static uint64_t now_us;
static uint16_t client_mss = TCP_MSS, client_wnd = 65535;
static int lock_depth;
static unsigned sleeps;
static unsigned live_pcbs, live_pbufs;

uint64_t time_us_64(void) {
    return now_us;
}

bool fake_lwip_locked(void) {
    return lock_depth > 0;
}

// The size of the segments tcp_write() cuts into (lwIP's: the MSS, or half the largest window
// offered where that is less and not 0).
static size_t seg_size(const struct fake_conn *c) {
    size_t half = c->pcb->snd_wnd_max / 2, mss = c->pcb->mss;
    return half && half < mss ? half : mss ? mss : TCP_MSS;
}

static unsigned segs_for(const struct fake_conn *c, size_t len) {
    return (unsigned)((len + seg_size(c) - 1) / seg_size(c));
}

static void need_lock(void) {
    if (!in_irq && lock_depth <= 0)
        die("lwIP called from thread context without the lwIP lock");
}

static struct fake_conn *conn_of(const struct tcp_pcb *pcb) {
    if (!pcb)
        die("NULL pcb");
    struct fake_conn *c = pcb->fake;    // a freed pcb: ASan reports the read
    if (!c || c->pcb != pcb)
        die("pcb lwIP doesn't know");
    return c;
}

// --- pbufs ------------------------------------------------------------------------------------------

static struct pbuf *new_chain(const uint8_t *data, size_t len, unsigned pieces) {
    if (pieces < 1)
        pieces = 1;
    if (pieces > len)
        pieces = (unsigned)len;
    struct pbuf *head = NULL, **tail = &head;
    size_t off = 0;
    for (unsigned i = 0; i < pieces; i++) {
        size_t n = i + 1 == pieces ? len - off : len / pieces;
        struct pbuf *p = RAW_MALLOC(sizeof(*p) + n);
        if (!p)
            abort();
        p->next = NULL;
        p->payload = p + 1;
        memcpy(p->payload, data + off, n);
        p->len = (u16_t)n;
        p->tot_len = (u16_t)(len - off);
        p->ref = 1;
        live_pbufs++;
        *tail = p;
        tail = &p->next;
        off += n;
    }
    return head;
}

u8_t pbuf_free(struct pbuf *p) {        // lwIP pbuf_free()
    u8_t freed = 0;
    while (p) {
        if (p->ref == 0)
            die("pbuf freed twice");
        if (--p->ref)
            break;
        struct pbuf *next = p->next;
        RAW_FREE(p);
        live_pbufs--;
        freed++;
        p = next;
    }
    return freed;
}

u16_t pbuf_clen(const struct pbuf *p) {
    u16_t n = 0;
    for (; p; p = p->next)
        n++;
    return n;
}

void pbuf_cat(struct pbuf *h, struct pbuf *t) {   // lwIP pbuf_cat()
    if (!h || !t)
        die("pbuf_cat with NULL");
    struct pbuf *p = h;
    for (; p->next; p = p->next)
        p->tot_len = (u16_t)(p->tot_len + t->tot_len);
    p->tot_len = (u16_t)(p->tot_len + t->tot_len);
    p->next = t;
}

// --- pcbs -------------------------------------------------------------------------------------------

static struct fake_conn *new_conn(void) {
    for (int i = 0; i < MAX_CONNS; i++) {
        if (!conns[i].used) {
            memset(&conns[i], 0, sizeof(conns[i]));
            conns[i].used = true;
            conns[i].wnd = conns[i].wnd_max = TCP_WND;
            return &conns[i];
        }
    }
    return NULL;
}

static struct tcp_pcb *new_pcb(struct fake_conn *c) {
    struct tcp_pcb *pcb = RAW_MALLOC(sizeof(*pcb));
    if (!pcb)
        abort();
    memset(pcb, 0, sizeof(*pcb));
    pcb->fake = c;
    pcb->rcv_wnd = pcb->rcv_ann_wnd = (tcpwnd_size_t)c->wnd;
    c->pcb = pcb;
    live_pcbs++;
    return pcb;
}

// lwIP frees the pcb (tcp_free) and with it the data it held (tcp_pcb_purge: refused data).
static void free_pcb(struct fake_conn *c) {
    if (!c->pcb)
        return;
    RAW_FREE(c->pcb);
    c->pcb = NULL;
    live_pcbs--;
    if (c->held) {
        pbuf_free(c->held);
        c->held = NULL;
    }
    c->rx_len = 0;
    c->closed = true;
    c->free_at_irq = false;
}

struct tcp_pcb *tcp_new_ip_type(u8_t type) {
    (void)type;
    need_lock();
    struct fake_conn *c = new_conn();
    return c ? new_pcb(c) : NULL;
}

err_t tcp_bind(struct tcp_pcb *pcb, const ip_addr_t *ipaddr, u16_t port) {
    (void)ipaddr; (void)port;
    need_lock();
    conn_of(pcb);
    return ERR_OK;
}

// lwIP tcp_listen_with_backlog_and_err(): a smaller listen pcb replaces the one given, which is
// freed.
struct tcp_pcb *tcp_listen_with_backlog(struct tcp_pcb *pcb, u8_t backlog) {
    (void)backlog;
    need_lock();
    struct fake_conn *c = conn_of(pcb);
    RAW_FREE(pcb);
    live_pcbs--;
    c->pcb = NULL;
    c->listener = true;
    listener = c;
    return new_pcb(c);
}

void tcp_arg(struct tcp_pcb *pcb, void *arg) { need_lock(); conn_of(pcb)->arg = arg; }
void tcp_accept(struct tcp_pcb *pcb, tcp_accept_fn f) { need_lock(); conn_of(pcb)->accept = f; }
void tcp_recv(struct tcp_pcb *pcb, tcp_recv_fn f) { need_lock(); conn_of(pcb)->recv = f; }
void tcp_sent(struct tcp_pcb *pcb, tcp_sent_fn f) { need_lock(); conn_of(pcb)->sent = f; }
void tcp_err(struct tcp_pcb *pcb, tcp_err_fn f) { need_lock(); conn_of(pcb)->err = f; }

void tcp_poll(struct tcp_pcb *pcb, tcp_poll_fn f, u8_t interval) {
    need_lock();
    struct fake_conn *c = conn_of(pcb);
    c->poll = f;
    c->poll_interval = interval;
    c->poll_next = now_us + interval * POLL_TICK_US;
}

void tcp_nagle_disable(struct tcp_pcb *pcb) { need_lock(); conn_of(pcb); }
// The listener's too, which isn't a connection: only recorded, no pool to reclaim from here.
void tcp_setprio(struct tcp_pcb *pcb, u8_t prio) {
    need_lock();
    if (!pcb)
        die("NULL pcb");
    pcb->prio = prio;
}

static size_t snd_buf = TCP_SND_BUF;       // fake_snd_buf()

err_t tcp_write(struct tcp_pcb *pcb, const void *data, u16_t len, u8_t flags) {
    (void)flags;
    need_lock();
    struct fake_conn *c = conn_of(pcb);
    if (c->closed || c->shut)
        die("tcp_write after tcp_close");
    if (c->fail[FAKE_FAIL_WRITE]) {
        c->fail[FAKE_FAIL_WRITE]--;
        return ERR_MEM;
    }
    if (!len)
        return ERR_OK;
    unsigned need = segs_for(c, len);
    if (len > snd_buf - c->unacked || c->segs + need > TCP_SND_QUEUELEN)
        return ERR_MEM;                 // lwIP tcp_write_checks()
    if (c->out_len < FAKE_OUT_MAX) {
        size_t n = len < FAKE_OUT_MAX - c->out_len ? len : FAKE_OUT_MAX - c->out_len;
        if (!c->out && !(c->out = RAW_MALLOC(FAKE_OUT_MAX)))
            abort();
        memcpy(c->out + c->out_len, data, n);
        c->out_len += n;
    }
    c->unacked += len;
    c->seg[c->nseg++] = len;
    c->segs += need;
    return ERR_OK;
}

err_t tcp_output(struct tcp_pcb *pcb) {
    need_lock();
    struct fake_conn *c = conn_of(pcb);
    if (c->fail[FAKE_FAIL_OUTPUT]) {
        c->fail[FAKE_FAIL_OUTPUT]--;
        return ERR_MEM;
    }
    return ERR_OK;
}

void tcp_recved(struct tcp_pcb *pcb, u16_t len) {
    need_lock();
    struct fake_conn *c = conn_of(pcb);
    c->wnd += len;
    // An SFTP session grows its window past what accept held it to (pico-sshd's
    // ssh_session_grow_windows()); lwIP never opens one past TCP_WND.
    if (c->wnd > TCP_WND)
        die("tcp_recved() reopened more than was delivered");
    if (c->wnd > c->wnd_max)
        c->wnd_max = c->wnd;
    pcb->rcv_wnd = (tcpwnd_size_t)c->wnd;
}

u16_t tcp_sndbuf(const struct tcp_pcb *pcb) {
    const struct fake_conn *c = conn_of(pcb);
    return (u16_t)(snd_buf - c->unacked);
}

u16_t tcp_sndqueuelen(const struct tcp_pcb *pcb) {
    return (u16_t)conn_of(pcb)->segs;
}

// lwIP tcp_close(): a listen pcb, or a connection with unread data (it sends a RST), is freed
// at once; otherwise once the close has finished. The script picks which for a connection.
err_t tcp_close(struct tcp_pcb *pcb) {
    need_lock();
    struct fake_conn *c = conn_of(pcb);
    if (c->closed)
        die("tcp_close twice");
    if (c->fail[FAKE_FAIL_CLOSE]) {
        c->fail[FAKE_FAIL_CLOSE]--;
        return ERR_MEM;
    }
    // lwIP tcp_close_shutdown(): an open connection whose window isn't all open (TCP_WND) is
    // reset, as one with data the application never took. pcb->rcv_wnd is the fake's count
    // plus whatever the caller gave back before closing.
    if (!c->listener && !c->fin_seen)
        c->left_closing = true;
    if (!c->listener && !c->shut)
        c->closed_with_rst = pcb->rcv_wnd != TCP_WND;
    if (c->listener || !c->close_later) {
        if (c->listener)
            listener = NULL;
        free_pcb(c);
    } else {
        c->closed = true;
        c->free_at_irq = true;
    }
    return ERR_OK;
}

// lwIP tcp_shutdown(pcb, 0, 1): a FIN behind what is queued (one byte of the sequence space, a
// segment of its own here); the receive side stays open.
err_t tcp_shutdown(struct tcp_pcb *pcb, int shut_rx, int shut_tx) {
    need_lock();
    struct fake_conn *c = conn_of(pcb);
    if (shut_rx || !shut_tx)
        die("tcp_shutdown: only our side is modelled");
    if (c->closed || c->shut)
        die("tcp_shutdown after tcp_close");
    if (c->fail[FAKE_FAIL_CLOSE]) {
        c->fail[FAKE_FAIL_CLOSE]--;
        return ERR_MEM;
    }
    c->shut = true;
    c->unacked++;
    c->seg[c->nseg++] = 1;
    c->segs++;
    return ERR_OK;
}

// lwIP tcp_abandon(): the pcb is freed, then the err callback gets ERR_ABRT.
void tcp_abort(struct tcp_pcb *pcb) {
    need_lock();
    struct fake_conn *c = conn_of(pcb);
    c->aborted = true;
    tcp_err_fn errf = c->err;
    void *arg = c->arg;
    if (c->listener)
        listener = NULL;
    free_pcb(c);
    if (errf)
        errf(arg, ERR_ABRT);
}

char *ipaddr_ntoa_r(const ip_addr_t *addr, char *buf, int buflen) {
    uint32_t a = addr->addr;
    snprintf(buf, (size_t)buflen, "%u.%u.%u.%u", a & 0xff, (a >> 8) & 0xff, (a >> 16) & 0xff,
             a >> 24);
    return buf;
}

char *ip4addr_ntoa(const ip_addr_t *addr) {
    static char buf[IPADDR_STRLEN_MAX];
    return ipaddr_ntoa_r(addr, buf, sizeof(buf));
}

// --- the lock and the interrupt points --------------------------------------------------------------

static unsigned lock_takes;

unsigned fake_lwip_lock_takes(void) {
    return lock_takes;
}

void cyw43_arch_lwip_begin(void) {
    lock_takes++;
    lock_depth++;
}

void cyw43_arch_lwip_end(void) {
    if (lock_depth <= 0)
        die("cyw43_arch_lwip_end() without begin");
    if (--lock_depth == 0)
        fake_irq();
}

void (*fake_sleep_hook)(void);

void sleep_us(uint64_t us) {
    if (++sleeps > MAX_SLEEPS)
        die("a service pass keeps sleeping: a spin inside one call");
    now_us += us;
    if (fake_sleep_hook)
        fake_sleep_hook();
    fake_irq();
}

void fake_pass_begin(void) {
    sleeps = 0;
}

// The data callback, as lwIP tcp_input()/tcp_process_refused_data() calls it. New data closes
// the window as it arrives, before the callback (which may reopen it from inside); data held
// from an earlier refusal was counted then.
static void deliver(struct fake_conn *c, struct pbuf *p, size_t n, bool fresh) {
    if (fresh) {
        c->wnd -= n;
        c->pcb->rcv_wnd = (tcpwnd_size_t)c->wnd;
    }
    if (!c->recv) {                     // lwIP tcp_recv_null(): taken, the window reopened
        c->wnd += n;
        c->pcb->rcv_wnd = (tcpwnd_size_t)c->wnd;
        pbuf_free(p);
        return;
    }
    err_t r = c->recv(c->arg, c->pcb, p, ERR_OK);
    if (r == ERR_ABRT) {
        if (c->pcb)
            die("recv returned ERR_ABRT without aborting the pcb");
        return;                         // the chain went with the pcb or to the server
    }
    if (r == ERR_OK)
        return;
    // Refused (ERR_MEM or another error): lwIP keeps it. The server mustn't have freed it.
    if (p->ref != 1)
        die("a refused pbuf chain was freed or kept");
    c->held = p;
}

void fake_irq(void) {
    if (in_irq || lock_depth > 0)
        return;
    in_irq = true;
    for (int i = 0; i < MAX_CONNS; i++) {
        struct fake_conn *c = &conns[i];
        if (!c->used || c->listener || !c->pcb)
            continue;
        if (c->free_at_irq) {
            free_pcb(c);
            continue;
        }
        if (c->closed)
            continue;
        if (c->rst_pending) {           // lwIP tcp_input(): RST, pcb freed, then err
            tcp_err_fn errf = c->err;
            void *arg = c->arg;
            free_pcb(c);
            if (errf)
                errf(arg, ERR_RST);
            continue;
        }
        if (c->poll && (c->poll_now || (c->poll_interval && now_us >= c->poll_next))) {
            c->poll_now = false;
            c->poll_next = now_us + (c->poll_interval ? c->poll_interval : 1) * POLL_TICK_US;
            c->poll(c->arg, c->pcb);
            if (!c->pcb || c->closed)
                continue;
        }
        if (c->ack_pending) {
            size_t n = c->ack_pending;
            c->ack_pending = 0;
            c->unacked -= n;
            for (size_t left = n; left && c->nseg;) {   // the oldest writes go first
                size_t take = c->seg[0] < left ? c->seg[0] : left;
                c->seg[0] -= take;
                left -= take;
                if (!c->seg[0]) {
                    memmove(c->seg, c->seg + 1, --c->nseg * sizeof(c->seg[0]));
                }
            }
            c->segs = 0;
            for (unsigned k = 0; k < c->nseg; k++)
                c->segs += segs_for(c, c->seg[k]);
            if (c->sent)
                c->sent(c->arg, c->pcb, (u16_t)n);
            if (!c->pcb || c->closed)
                continue;
        }
        // Both FINs in and ours acknowledged, the client's first (LAST_ACK): lwIP frees the pcb
        // and, its receive side not closed, says so with ERR_CLSD.
        if (c->shut && c->fin_seen && !c->unacked) {
            tcp_err_fn errf = c->err;
            void *arg = c->arg;
            free_pcb(c);
            if (errf)
                errf(arg, -15 /* ERR_CLSD */);
            continue;
        }
        if (c->held) {
            struct pbuf *p = c->held;
            c->held = NULL;
            deliver(c, p, p->tot_len, false);
            if (!c->pcb || c->closed || c->held)
                continue;
        }
        if (c->rx_len && c->wnd) {
            size_t n = c->rx_len < c->wnd ? c->rx_len : c->wnd;
            if (n > 0xffff)
                n = 0xffff;
            struct pbuf *p = new_chain(c->rx, n, c->pieces);
            memmove(c->rx, c->rx + n, c->rx_len - n);
            c->rx_len -= n;
            deliver(c, p, n, true);
            if (!c->pcb || c->closed)
                continue;
        }
        if (c->fin_pending && !c->held && !c->rx_len) {
            c->fin_pending = false;
            c->fin_seen = true;
            if (c->recv)
                c->recv(c->arg, c->pcb, NULL, ERR_OK);
        }
    }
    in_irq = false;
}

// --- the client side --------------------------------------------------------------------------------

void fake_forget_closed(void) {
    for (int i = 0; i < MAX_CONNS; i++) {
        struct fake_conn *c = &conns[i];
        if (c->used && !c->listener && !c->pcb) {
            RAW_FREE(c->rx);
            RAW_FREE(c->out);
            memset(c, 0, sizeof(*c));
        }
    }
}

fake_conn_t *fake_connect(uint32_t ip, uint16_t port) {
    if (!listener || !listener->accept || !listener->pcb)
        return NULL;                    // nothing listens: a reset
    struct fake_conn *c = new_conn();
    if (!c)
        return NULL;
    struct tcp_pcb *pcb = new_pcb(c);
    pcb->remote_ip.addr = ip;
    pcb->local_ip.addr = lwip_ntohl(0x0a000001);
    pcb->remote_port = port;
    pcb->mss = client_mss;
    pcb->snd_wnd_max = client_wnd;
    in_irq = true;
    err_t r = listener->accept(listener->arg, pcb, ERR_OK);
    // A window the accept callback held lower, before any data (lwIP takes the handshake's
    // data only after accept): from now on the most it may reopen to.
    if (c->pcb && pcb->rcv_wnd < c->wnd)
        c->wnd = c->wnd_max = pcb->rcv_wnd;
    // lwIP tcp_process(): an accept that fails (not ERR_ABRT) aborts the new pcb.
    if (r != ERR_OK && r != ERR_ABRT && c->pcb) {
        tcp_err_fn errf = c->err;
        void *arg = c->arg;
        free_pcb(c);
        if (errf)
            errf(arg, ERR_ABRT);
    }
    in_irq = false;
    return c;
}

void fake_client_segments(uint16_t mss, uint16_t window) {
    client_mss = mss;
    client_wnd = window;
}

void fake_set_segments(fake_conn_t *c, uint16_t mss, uint16_t window) {
    if (c && c->pcb) {
        c->pcb->mss = mss;
        c->pcb->snd_wnd_max = window;
    }
}

void fake_data(fake_conn_t *c, const uint8_t *data, size_t len, unsigned pieces) {
    if (!c || !c->pcb || c->closed || c->fin_pending || !len)
        return;
    if (c->rx_len + len > c->rx_cap) {
        size_t cap = (c->rx_len + len) * 2;
        uint8_t *rx = RAW_REALLOC(c->rx, cap);
        if (!rx)
            abort();
        c->rx = rx;
        c->rx_cap = cap;
    }
    memcpy(c->rx + c->rx_len, data, len);
    c->rx_len += len;
    c->pieces = pieces;
}

void fake_fin(fake_conn_t *c) {
    if (c && c->pcb && !c->closed)
        c->fin_pending = true;
}

void fake_reset(fake_conn_t *c) {
    if (c && c->pcb && !c->closed)
        c->rst_pending = true;
}

void fake_ack(fake_conn_t *c, size_t bytes) {
    if (!c || !c->pcb)
        return;
    size_t room = c->unacked - c->ack_pending;
    c->ack_pending += bytes < room ? bytes : room;
}

void fake_poll_now(fake_conn_t *c) {
    if (c && c->pcb)
        c->poll_now = true;
}

void fake_fail(fake_conn_t *c, unsigned call, unsigned count) {
    if (c && call < FAKE_FAIL_N)
        c->fail[call] = count;
}

void fake_close_later(fake_conn_t *c, bool later) {
    if (c)
        c->close_later = later;
}

void fake_time(uint64_t us) {
    now_us += us;
}

bool fake_conn_closed_with_rst(const fake_conn_t *c) {
    return c->closed_with_rst;
}

bool fake_conn_shut(const fake_conn_t *c) {
    return fake_conn_open(c) && c->shut;
}

bool fake_conn_left_closing(const fake_conn_t *c) {
    return c->left_closing;
}

bool fake_conn_aborted(const fake_conn_t *c) {
    return c->aborted;
}

size_t fake_conn_window_max(const fake_conn_t *c) {
    return c->wnd_max;
}

bool fake_conn_open(const fake_conn_t *c) {
    return c && c->pcb && !c->closed;
}

size_t fake_conn_unacked(const fake_conn_t *c) {
    return c ? c->unacked : 0;
}

const uint8_t *fake_conn_output(const fake_conn_t *c, size_t *len) {
    *len = c ? c->out_len : 0;
    return c ? c->out : NULL;
}

void fake_all_hang_up(void) {
    for (int i = 0; i < MAX_CONNS; i++) {
        struct fake_conn *c = &conns[i];
        if (!c->used || c->listener)
            continue;
        memset(c->fail, 0, sizeof(c->fail));
        fake_fin(c);
        fake_ack(c, c->unacked);
    }
}

void fake_snd_buf(size_t bytes) {
    snd_buf = bytes;
}

void fake_all_ack(void) {
    for (int i = 0; i < MAX_CONNS; i++)
        if (conns[i].used && !conns[i].listener)
            fake_ack(&conns[i], conns[i].unacked);
}

unsigned fake_live_pcbs(void) {
    return live_pcbs;
}

void fake_lwip_reset(bool force) {
    if (!force && (live_pcbs || live_pbufs)) {
        fprintf(stderr, "fake lwIP: %u pcbs and %u pbufs still held\n", live_pcbs, live_pbufs);
        abort();
    }
    for (int i = 0; i < MAX_CONNS; i++) {
        struct fake_conn *c = &conns[i];
        if (c->pcb) {
            RAW_FREE(c->pcb);
            if (c->held)
                pbuf_free(c->held);
        }
        RAW_FREE(c->rx);
        RAW_FREE(c->out);
        memset(c, 0, sizeof(*c));
    }
    listener = NULL;
    client_mss = TCP_MSS;
    client_wnd = 65535;
    now_us = 0;
    lock_depth = 0;
    sleeps = 0;
    live_pcbs = 0;
    live_pbufs = 0;
    in_irq = false;
}
