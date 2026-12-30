// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The web server whole (httpd.c, httpd_tcp.c and what they use) over the SDK's own lwIP, built with
// config/lwipopts.h, and a card in memory. The clients are the test's: they make their own segments,
// so they can do what a browser never would (docs/design/httpd.md §7).

#include <stdlib.h>
#include <string.h>

#include "lwip/inet_chksum.h"
#include "lwip/init.h"
#include "lwip/ip4.h"
#include "lwip/memp.h"
#include "lwip/netif.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/prot/ip4.h"
#include "lwip/prot/tcp.h"
#include "lwip/stats.h"
#include "lwip/sys.h"
#include "lwip/tcp.h"

#include "test.h"
#include "fw_open.h"

#include "core/board.h"
#include "core/heaptag.h"
#include "core/loopwake.h"
#include "core/settings.h"
#include "httpd/httpd.h"
#include "httpd/httpd_tcp.h"
#include "httpd_card.h"

// --- what the server and lwIP need around them -------------------------------------------------

uint64_t fake_now = 1000000;
int lwip_locked;
u32_t sys_now(void) { return (u32_t)(fake_now / 1000); }
sys_prot_t sys_arch_protect(void) { return 0; }
void sys_arch_unprotect(sys_prot_t p) { (void)p; }
void sos_sntp_set_time(unsigned int sec, unsigned int us) { (void)sec; (void)us; }
void sos_sntp_get_time(unsigned int *sec, unsigned int *us) { *sec = *us = 0; }
unsigned int sos_net_rand(void) { return (unsigned int)rand(); }
unsigned int sos_tcp_isn(unsigned int a, unsigned short b, unsigned int c, unsigned short d) {
    return a ^ c ^ ((unsigned int)b << 16) ^ d;
}

static char logged[128];
static int log_lines;
void log_msg(int pri, const char *fmt, ...) {
    (void)pri;
    log_lines++;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(logged, sizeof(logged), fmt, ap);
    va_end(ap);
}

static bool radio = true;
bool board_radio_ok(void) { return radio; }
static sos_config_t config = {.hostname = "sos"};
static const char *unread;              // the settings can't be read or saved
static int saves;
const char *settings_unread(unsigned id) {
    CHECK_EQ(id, SETREC_SYSTEM);
    return unread;
}
const char *settings_set_bytes(size_t offset, const void *from, size_t len) {
    if (unread)
        return unread;
    memcpy((uint8_t *)&config + offset, from, len);
    saves++;
    return NULL;
}
const sos_config_t *settings(void) { return &config; }
static settings_owner_gone_fn on_reset;
void settings_on_owner_gone(settings_owner_gone_fn fn) {
    CHECK(!on_reset);                                   // added once, however often it starts
    on_reset = fn;
}

static int blocks, fail_at;                             // blocks held; the allocation to refuse
void *heap_alloc_reserved_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    (void)tag;
    (void)cls;
    CHECK_EQ(lwip_locked, 0);
    if (fail_at && --fail_at == 0)
        return NULL;
    blocks++;
    return malloc(n);
}
void *heap_alloc_reserved(heap_tag_t tag, size_t n) {
    return heap_alloc_reserved_in(tag, HEAP_FAST, n);
}
void heap_release(heap_tag_t tag, void *p) {
    (void)tag;
    blocks -= p != NULL;
    free(p);
}

// --- the clients --------------------------------------------------------------------------------

typedef struct {
    uint16_t port, mss, wnd;
    uint32_t isn, sent;                 // what it has sent, after the SYN
    uint32_t next;                      // the board's next byte, by its own count
    bool open, fin, rst, quiet;         // quiet: it acknowledges nothing by itself
    unsigned owes;                      // segments that came and aren't acknowledged
    unsigned lag;                       // passes an acknowledgement takes to the board, more than 0
    bool each;                          // acknowledges every segment at once
    uint64_t ack_at;
    uint64_t first_at, last_at;         // when the first and the last of the data came
    char data[70000];
    size_t len;
} client_t;
static client_t cl[8];
static struct netif nif;
static ip4_addr_t me, peer;
static unsigned lost_frames;

static err_t nif_output(struct netif *n, struct pbuf *p, const ip4_addr_t *dst) {
    static u8_t f[1600];
    (void)n;
    (void)dst;
    u16_t len = pbuf_copy_partial(p, f, sizeof(f), 0);
    struct tcp_hdr *th = (struct tcp_hdr *)(void *)(f + IP_HLEN);
    if (len < IP_HLEN + TCP_HLEN || IPH_PROTO((struct ip_hdr *)(void *)f) != IP_PROTO_TCP)
        return ERR_OK;
    client_t *c = NULL;
    for (size_t i = 0; i < sizeof(cl) / sizeof(*cl); i++)
        if (cl[i].port && lwip_ntohs(th->dest) == cl[i].port)
            c = &cl[i];
    if (!c)
        return ERR_OK;
    u8_t flags = TCPH_FLAGS(th);
    u16_t head = (u16_t)(IP_HLEN + TCPH_HDRLEN_BYTES(th));
    uint32_t seq = lwip_ntohl(th->seqno);
    if (flags & TCP_RST) {
        c->rst = true;
        return ERR_OK;
    }
    if (flags & TCP_SYN) {
        c->next = seq + 1;
        c->open = true;
        return ERR_OK;
    }
    u16_t n_data = (u16_t)(len - head);
    // A second full segment, or the end, is acknowledged at once; anything else 40 ms later.
    if (n_data || (flags & TCP_FIN)) {
        bool full = n_data >= (c->mss < c->wnd / 2 ? c->mss : c->wnd / 2);
        c->owes += full ? 1 : 0;
        uint64_t at = fake_now + (c->owes >= (c->each ? 1 : 2) || (flags & TCP_FIN) ? 0 : 40000) + c->lag * 5000;
        if (!c->ack_at || at < c->ack_at)
            c->ack_at = at;
    }
    if (seq != c->next)
        return ERR_OK;                                  // sent again
    CHECK(c->len + n_data < sizeof(c->data));
    memcpy(c->data + c->len, f + head, n_data);
    c->len += n_data;
    if (n_data) {
        c->last_at = fake_now;
        if (c->len > 1000 && !c->first_at)
            c->first_at = fake_now;                     // the body, not only the head
    }
    c->next += n_data;
    if (flags & TCP_FIN) {
        c->fin = true;
        c->next++;
    }
    return ERR_OK;
}
static err_t nif_init(struct netif *n) {
    n->output = nif_output;
    n->mtu = 1500;
    n->flags = NETIF_FLAG_UP | NETIF_FLAG_LINK_UP;
    memcpy(n->name, "wg", 2);              // one the filter knows (src/net/fw_in.c)
    return ERR_OK;
}

// A segment with n bytes, `off` past what the client has sent.
static void segment(client_t *c, uint32_t off, u8_t flags, const char *data, u16_t n) {
    static u8_t f[1600];
    u16_t opt = (flags & TCP_SYN) ? 4 : 0, tot = (u16_t)(IP_HLEN + TCP_HLEN + opt + n);
    memset(f, 0, IP_HLEN + TCP_HLEN);
    struct ip_hdr *ih = (struct ip_hdr *)(void *)f;
    IPH_VHL_SET(ih, 4, 5);
    IPH_LEN_SET(ih, lwip_htons(tot));
    IPH_TTL_SET(ih, 64);
    IPH_PROTO_SET(ih, IP_PROTO_TCP);
    ih->src.addr = peer.addr;
    ih->dest.addr = me.addr;
    IPH_CHKSUM_SET(ih, inet_chksum(ih, IP_HLEN));
    struct tcp_hdr *th = (struct tcp_hdr *)(void *)(f + IP_HLEN);
    th->src = lwip_htons(c->port);
    th->dest = lwip_htons(HTTPD_PORT);
    th->seqno = lwip_htonl(c->isn + ((flags & TCP_SYN) ? 0 : 1 + c->sent + off));
    th->ackno = lwip_htonl((flags & TCP_ACK) ? c->next : 0);
    TCPH_HDRLEN_FLAGS_SET(th, 5 + opt / 4, flags);
    th->wnd = lwip_htons(c->wnd);
    if (opt) {
        u8_t *o = f + IP_HLEN + TCP_HLEN;
        o[0] = 2;
        o[1] = 4;
        o[2] = (u8_t)(c->mss >> 8);
        o[3] = (u8_t)c->mss;
    }
    if (n)
        memcpy(f + IP_HLEN + TCP_HLEN + opt, data, n);
    struct pbuf *s = pbuf_alloc(PBUF_RAW, (u16_t)(tot - IP_HLEN), PBUF_RAM);
    CHECK(s != NULL);
    pbuf_take(s, f + IP_HLEN, (u16_t)(tot - IP_HLEN));
    th->chksum = ip_chksum_pseudo(s, IP_PROTO_TCP, (u16_t)(tot - IP_HLEN), &peer, &me);
    pbuf_free(s);
    struct pbuf *p = pbuf_alloc(PBUF_RAW, tot, PBUF_POOL);      // as the Wi-Fi driver takes it
    if (!p) {
        lost_frames++;
        return;
    }
    pbuf_take(p, f, tot);
    ip4_input(p, &nif);
}

// These clients send nothing twice, as a real one would, so what must not be dropped waits for a
// pass: while lwIP keeps a refused segment it drops the next.
static uint16_t next_port = 10000;
static client_t *dial(int i, uint16_t mss, uint16_t wnd) {
    client_t *c = &cl[i];
    memset(c, 0, sizeof(*c));
    c->port = next_port++;
    c->mss = mss;
    c->wnd = wnd;
    c->isn = c->port * 1000u;
    segment(c, 0, TCP_SYN, NULL, 0);
    if (c->open)
        segment(c, 0, TCP_ACK, NULL, 0);
    return c;
}
static void say(client_t *c, const char *s) {
    segment(c, 0, TCP_ACK | TCP_PSH, s, (u16_t)strlen(s));
    c->sent += (uint32_t)strlen(s);
}
static void hang_up(client_t *c) {
    segment(c, 0, TCP_ACK | TCP_FIN, NULL, 0);
    c->sent++;
}

static unsigned seg_most, mem_base, mem_most;
static void measure(void) {
    if (memp_pools[MEMP_TCP_SEG]->stats->used > seg_most)
        seg_most = memp_pools[MEMP_TCP_SEG]->stats->used;
    if (lwip_stats.mem.used > mem_most)
        mem_most = (unsigned)lwip_stats.mem.used;
}

// Passes of the main loop, 5 ms each: the server's poll, then the clients' acknowledgements, and
// lwIP's timer every 50 ms.
static void passes(unsigned n) {
    while (n--) {
        fake_now += 5000;
        (void)loop_pass_begin();
        httpd_poll();
        CHECK_EQ(lwip_locked, 0);
        httpd_status_t now;
        httpd_status(&now);
        CHECK(fs_mem_open_files() <= now.open);         // each the file it sends
        measure();
        for (size_t i = 0; i < sizeof(cl) / sizeof(*cl); i++) {
            if (cl[i].ack_at && cl[i].ack_at <= fake_now && !cl[i].quiet && !cl[i].rst) {
                cl[i].owes = 0;
                cl[i].ack_at = 0;
                segment(&cl[i], 0, TCP_ACK, NULL, 0);
            }
        }
        if (fake_now % 50000 == 0)
            tcp_tmr();
    }
}
static void seconds(unsigned n) {
    passes(n * 200);
}

static char big[60001];
static void begin(void) {
    card_new();
    for (size_t i = 0; i < sizeof(big) - 1; i++)
        big[i] = (char)('!' + i % 89);
    card_file("/home/alice/public_html/big.txt", big, ALICE_UID, 0644);
    memset(cl, 0, sizeof(cl));
    lost_frames = seg_most = mem_most = 0;
    mem_base = (unsigned)lwip_stats.mem.used;
    CHECK(httpd_start() == NULL);
}
// Nothing is left behind: no memory, no connection but lwIP's own remains of closed ones.
static void end(void) {
    httpd_stop();
    CHECK_EQ(fs_mem_open_files(), 0);
    CHECK_EQ(blocks, 0);
    CHECK_EQ(lwip_locked, 0);
    CHECK_EQ(memp_pools[MEMP_PBUF_POOL]->stats->used, 0);
    CHECK_EQ(memp_pools[MEMP_TCP_SEG]->stats->used, 0);
    CHECK(tcp_active_pcbs == NULL);
}

static bool got(const client_t *c, const char *start, const char *body) {
    const char *b = strstr(c->data, "\r\n\r\n");
    bool ok = !strncmp(c->data, start, strlen(start)) && b && !strcmp(b + 4, body);
    if (!ok)
        fprintf(stderr, "got %zu bytes, fin %d rst %d: %.40s\n", c->len, c->fin, c->rst, c->data);
    return ok;
}
#define GET_BIG "GET /~alice/big.txt HTTP/1.1\r\nHost: sos\r\n\r\n"
#define GET_PAGE "GET /~alice/ HTTP/1.1\r\nHost: sos\r\n\r\n"

// The 4 x 1,540 bytes config/lwipopts.h adds for the server's data, and each connection's FIN. The
// host's pbufs are 8 bytes larger.
#define SEND_MEM (6160 + 4 * 80 + 14 * 8)

static httpd_status_t now_is(void) {
    httpd_status_t s;
    httpd_status(&s);
    return s;
}

// --- the tests ----------------------------------------------------------------------------------

// A request that came before its connection had a place doesn't wait for lwIP's next timer, 50 ms away.
TEST(no_wait_for_the_timer) {
    begin();
    while (fake_now % 50000)
        passes(1);
    client_t *c = dial(0, 1460, 65535);
    say(c, GET_PAGE);
    CHECK_EQ(c->len, 0);
    passes(8);
    CHECK(!strncmp(c->data, "HTTP/1.1 200 ", 13));
    passes(20);
    hang_up(c);
    passes(2);
    // The client's end is in the same segment.
    while (fake_now % 50000)
        passes(1);
    c = dial(1, 1460, 65535);
    segment(c, 0, TCP_ACK | TCP_PSH | TCP_FIN, GET_PAGE, sizeof(GET_PAGE) - 1);
    c->sent = sizeof(GET_PAGE);
    passes(8);
    CHECK(!strncmp(c->data, "HTTP/1.1 200 ", 13));
    passes(20);
    CHECK(c->fin && !c->rst);
    CHECK_EQ(now_is().open, 0);
    end();
}

// The request's head is given back once the response head is written: a client that takes its time
// holds the chunk buffer, shared, and the file's record only.
TEST(the_requests_head_is_given_back) {
    begin();
    client_t *c = dial(0, 1460, 65535);
    c->quiet = true;
    passes(10);
    int held = blocks;                  // among them the request's head and the receive buffer
    say(c, GET_BIG);
    passes(20);
    CHECK(c->len > 0);
    CHECK_EQ(blocks, held - 2);         // both given back
    end();
}

TEST(a_download) {
    begin();
    client_t *c = dial(0, 1460, 65535);
    say(c, GET_BIG);
    passes(200);
    CHECK(got(c, "HTTP/1.1 200 ", big));
    CHECK(c->fin && !c->rst);
    CHECK(blocks > 0);
    hang_up(c);
    passes(2);
    CHECK_EQ(blocks, 0);
    CHECK_EQ(now_is().open, 0);
    CHECK_EQ(now_is().since.cut, 0);
    CHECK(!c->rst);
    CHECK(mem_most - mem_base <= SEND_MEM);
    // One that has finished sending when it asks still gets its answer, and no reset.
    c = dial(1, 1460, 65535);
    passes(1);
    say(c, GET_PAGE);
    hang_up(c);
    passes(20);
    CHECK(got(c, "HTTP/1.1 200 ", "alice's"));
    CHECK(c->fin && !c->rst);
    CHECK_EQ(now_is().open, 0);
    end();
}

// A body nobody reads: the refusal arrives, not a reset (§7, Closing).
TEST(a_refused_post) {
    begin();
    client_t *c = dial(0, 1460, 65535);
    passes(1);
    say(c, "POST / HTTP/1.1\r\nHost: sos\r\nContent-Length: 9000\r\n\r\n");
    static char junk[1401];
    memset(junk, 'j', 1400);
    for (int i = 0; i < 6; i++) {
        say(c, junk);
        passes(1);
    }
    passes(20);
    CHECK(got(c, "HTTP/1.1 405 ", "405 Method Not Allowed\n"));
    CHECK(c->fin && !c->rst);
    hang_up(c);
    passes(3);
    CHECK_EQ(now_is().open, 0);
    end();
}

TEST(never_closing) {
    begin();
    client_t *c = dial(0, 1460, 65535);
    say(c, GET_PAGE);
    seconds(4);
    CHECK(c->fin && !c->rst);
    CHECK_EQ(now_is().open, 1);
    seconds(2);
    CHECK(c->rst);
    CHECK_EQ(now_is().open, 0);
    end();
}

TEST(more_than_there_are_places) {
    begin();
    for (int i = 0; i < 4; i++)
        dial(i, 1460, 65535);                           // opened ahead of need, as browsers do
    passes(1);
    client_t *a = dial(4, 1460, 65535), *b = dial(5, 1460, 65535), *d = dial(6, 1460, 65535);
    CHECK(a->open && b->open && !d->open);              // the third isn't answered: it tries again
    say(a, GET_PAGE);
    say(b, GET_BIG);
    passes(1);
    CHECK_EQ(now_is().waiting, 2);
    seconds(2);                                         // the idle ones gave way
    CHECK(got(a, "HTTP/1.1 200 ", "alice's"));
    CHECK(got(b, "HTTP/1.1 200 ", big));
    CHECK_EQ(now_is().since.cut, 0);
    end();
}

// All places held by clients that take a segment now and then: who waits is reset after 30 s.
TEST(waiting_too_long) {
    begin();
    for (int i = 0; i < 4; i++) {
        dial(i, 1460, 65535)->quiet = true;
        say(&cl[i], GET_BIG);
    }
    passes(1);
    client_t *w = dial(4, 1460, 65535);
    say(w, GET_PAGE);
    for (int s = 0; s < 28; s += 4) {
        seconds(4);
        for (int i = 0; i < 4; i++)
            segment(&cl[i], 0, TCP_ACK, NULL, 0);
    }
    CHECK(!w->rst && !w->len);
    seconds(3);
    CHECK(w->rst);
    CHECK_EQ(now_is().turned_away, 1);
    CHECK(mem_most - mem_base <= SEND_MEM);
    end();
}

// A waiting client keeps one packet buffer at most.
TEST(waiting_with_many_buffers) {
    begin();
    for (int i = 0; i < 4; i++)
        dial(i, 1460, 65535);
    passes(1);
    for (int i = 0; i < 4; i++)
        say(&cl[i], "G");
    passes(1);
    for (int i = 4; i < 6; i++) {
        client_t *c = dial(i, 1460, 65535);
        for (uint32_t k = 1; k <= 6; k++)
            segment(c, k, TCP_ACK, "x", 1);
        segment(c, 0, TCP_ACK, "x", 1);
        CHECK(c->rst);
        CHECK_EQ(memp_pools[MEMP_PBUF_POOL]->stats->used, 0);
    }
    CHECK_EQ(lost_frames, 0);
    passes(1);
    CHECK_EQ(now_is().waiting, 0);
    // One that waits with its request in one piece is served as ever.
    client_t *c = dial(6, 1460, 65535);
    say(c, GET_PAGE);
    CHECK_EQ(memp_pools[MEMP_PBUF_POOL]->stats->used, 1);
    seconds(17);                                        // the four: 10 s, a 408, and 5 to close
    CHECK(got(c, "HTTP/1.1 200 ", "alice's"));
    end();
}

// Segments down to 536 bytes are served, within the budget; below, the client is reset.
TEST(small_segments) {
    static const struct { uint16_t mss, wnd; bool served; } how[] = {
        {536, 65535, true}, {535, 65535, false}, {122, 65535, false}, {64, 65535, false},
        {1460, 1072, true}, {1460, 1000, false}, {1460, 100, false},
    };
    for (size_t k = 0; k < sizeof(how) / sizeof(*how); k++) {
        begin();
        for (int i = 0; i < 4; i++) {
            dial(i, how[k].mss, how[k].wnd)->quiet = !how[k].served;
            say(&cl[i], GET_BIG);
        }
        seconds(8);
        for (int i = 0; i < 4; i++) {
            if (how[k].served)
                CHECK(got(&cl[i], "HTTP/1.1 200 ", big));
            else
                CHECK(cl[i].rst && !cl[i].len);
        }
        CHECK(seg_most <= 16);                          // of the board's 48
        CHECK(mem_most - mem_base <= SEND_MEM);
        end();
    }
}

// Clients of every kind at once, acknowledging at their own times: none waits for another's end.
TEST(everybody_gets_a_turn) {
    static const uint16_t mss[][4] = {{1460, 1460, 1440, 536}, {1460, 1460, 1380, 1460},
                                      {536, 536, 536, 1460}, {1440, 1440, 1440, 1440}};
    for (size_t k = 0; k < sizeof(mss) / sizeof(*mss); k++) {
        begin();
        for (int i = 0; i < 4; i++) {
            if (i == 2)
                passes(10);                             // two downloads are well on their way
            dial(i, mss[k][i], 65535)->lag = 1 + (unsigned)i % 3;
            passes(1);
            say(&cl[i], GET_BIG);
        }
        uint64_t asked = fake_now;
        seconds(10);
        for (int i = 0; i < 4; i++)
            CHECK(got(&cl[i], "HTTP/1.1 200 ", big));
        for (int i = 2; i < 4; i++) {
            CHECK(cl[i].first_at < asked + 300000);
            CHECK(cl[i].first_at < cl[0].last_at && cl[i].first_at < cl[1].last_at);
        }
        CHECK(mem_most - mem_base <= SEND_MEM);
        end();
    }
}

// The one that asks last sits among three that keep their share full, in each place, with each
// timing, and with clients that acknowledge every segment or every second: its turn comes soon.
TEST(the_last_to_ask_gets_its_turn) {
    static const uint16_t mss[][3] = {{1460, 1460, 1460}, {1460, 1460, 536}, {1460, 536, 536}};
    for (unsigned k = 0; k < 2 * 3 * 4 * 27; k++) {
        unsigned last = k / 3 % 4, lags = k / 12 % 27;
        begin();
        for (int i = 0; i < 4; i++)
            dial(i, i == (int)last ? 1460 : mss[k % 3][(i - (i > (int)last)) % 3], 65535);
        passes(1);
        for (int i = 0; i < 4; i++) {
            if (i == (int)last)
                continue;
            cl[i].lag = 1 + lags % 3;
            lags /= 3;
            cl[i].each = k >= 3 * 4 * 27;
            say(&cl[i], GET_BIG);
            passes(1);
        }
        passes(8);
        say(&cl[last], GET_BIG);
        uint64_t asked = fake_now;
        passes(120);
        if (!cl[last].first_at || cl[last].first_at > asked + 150000)
            fprintf(stderr, "case %u: %d ms\n", k,
                    cl[last].first_at ? (int)((cl[last].first_at - asked) / 1000) : -1);
        CHECK(cl[last].first_at && cl[last].first_at <= asked + 150000);
        end();
    }
}

// Alone, no client waits for its own delayed acknowledgement but at the end of the file, and not
// after the head either: 60 KB in passes of 5 ms, a chunk in each.
TEST(no_waiting_for_late_acknowledgements) {
    static const uint16_t mss[] = {1460, 1440, 1380, 1000, 536};
    for (size_t k = 0; k < sizeof(mss) / sizeof(*mss); k++) {
        begin();
        dial(0, mss[k], 65535);
        passes(1);
        uint64_t t0 = fake_now;
        say(&cl[0], GET_BIG);
        seconds(5);
        CHECK(got(&cl[0], "HTTP/1.1 200 ", big));
        uint64_t chunks = sizeof(big) / (2u * mss[k]) + 1;
        if (cl[0].last_at - t0 > chunks * 5000 + 30000)
            fprintf(stderr, "mss %u: %u ms\n", mss[k], (unsigned)((cl[0].last_at - t0) / 1000));
        CHECK(cl[0].last_at - t0 <= chunks * 5000 + 30000);
        end();
    }
}

// One client went away in the middle: the others go on.
TEST(one_gone_away) {
    begin();
    dial(0, 1460, 65535)->quiet = true;
    say(&cl[0], GET_BIG);
    passes(5);
    for (int i = 1; i < 4; i++)
        say(dial(i, 1460, 65535), GET_BIG);
    seconds(5);
    for (int i = 1; i < 4; i++)
        CHECK(got(&cl[i], "HTTP/1.1 200 ", big));
    CHECK(mem_most - mem_base <= SEND_MEM);
    seconds(12);
    CHECK(cl[0].rst);
    CHECK_EQ(now_is().since.cut, 1);
    end();
}

// Each allocation refused in its turn: a 503 or, once there are none left to refuse, the page.
TEST(no_memory) {
    for (int k = 1; k <= 5; k++) {
        begin();
        fail_at = k;
        client_t *c = dial(0, 1460, 65535);
        say(c, GET_PAGE);
        passes(30);
        fail_at = 0;
        if (k <= 4)
            CHECK(got(c, "HTTP/1.1 503 ", "503 Service Unavailable\n"));
        else
            CHECK(got(c, "HTTP/1.1 200 ", "alice's"));
        CHECK(!c->rst);
        hang_up(c);
        passes(3);
        CHECK_EQ(blocks, 0);
        end();
    }
}

TEST(stopping) {
    begin();
    CHECK(httpd_start() == NULL);                       // already on: nothing to do
    for (int i = 0; i < 6; i++) {
        dial(i, 1460, 65535)->quiet = true;
        say(&cl[i], i % 2 ? GET_BIG : "GET /");
        passes(i < 4);
    }
    on_reset();                                         // `config reset`
    CHECK(!httpd_running());
    for (int i = 0; i < 6; i++)
        CHECK(cl[i].rst);
    CHECK_EQ(blocks, 0);
    client_t *c = dial(6, 1460, 65535);
    CHECK(c->rst && !c->open);
    end();
    begin();                                            // and on again, on the same port
    c = dial(0, 1460, 65535);
    say(c, GET_PAGE);
    passes(20);
    CHECK(got(c, "HTTP/1.1 200 ", "alice's"));
    end();
    radio = false;
    CHECK(httpd_start() != NULL);
    CHECK(!httpd_running());
    radio = true;
}

TEST(at_boot) {
    CHECK(!httpd_running());
    logged[0] = '\0';
    httpd_boot();                                       // nothing saved: off, and nothing said
    CHECK(!httpd_running() && httpd_at_boot() == HTTPD_BOOT_OFF && !logged[0]);
    CHECK(httpd_set_at_boot(false) == NULL && saves == 0);              // as it is: no write
    CHECK(httpd_set_at_boot(true) == NULL);
    CHECK(httpd_at_boot() == HTTPD_BOOT_ON && !httpd_running() && saves == 1);
    CHECK(httpd_set_at_boot(true) == NULL && saves == 1);
    radio = false;
    httpd_boot();
    CHECK(!httpd_running());
    CHECK(strstr(logged, "not started at boot: the Wi-Fi chip") != NULL);
    radio = true;
    httpd_boot();
    CHECK(httpd_running());
    CHECK(strstr(logged, "started at boot") != NULL);
    begin();                                            // the card; the server runs already
    client_t *c = dial(0, 1460, 65535);
    say(c, GET_PAGE);
    passes(20);
    CHECK(got(c, "HTTP/1.1 200 ", "alice's"));
    end();
    // They can't be read: it isn't known whether it starts, and nothing is saved.
    unread = "the saved settings are damaged";
    CHECK(httpd_at_boot() == HTTPD_BOOT_UNKNOWN);
    CHECK(httpd_set_at_boot(false) == unread && saves == 1);
    unread = NULL;
    CHECK(httpd_set_at_boot(false) == NULL && httpd_at_boot() == HTTPD_BOOT_OFF && saves == 2);
    CHECK(httpd_set_at_boot(true) == NULL);
    // `config reset`: the setting is gone (core/settings.c), and the server stops.
    httpd_boot();
    CHECK(httpd_running());
    config.httpd_on = 0;
    on_reset();
    CHECK(!httpd_running() && httpd_at_boot() == HTTPD_BOOT_OFF);
    CHECK_EQ(blocks, 0);
}

#define CONF "/var/conf/httpd.conf"
static void rules_file(const char *text) {
    if (fs_mkdir(&FS_SYSTEM, "/var/conf") == FS_OK)
        card_own("/var/conf", 0, 0755);
    card_file(CONF, text, 0, 0644);
}

// A file that is wrong: no start. Then `reload`: good rules count from then on, wrong ones not.
TEST(the_rules_file) {
    card_new();
    rules_file("gzip on\nnonsense\n");
    const char *why = httpd_start();
    CHECK(why && strstr(why, CONF " line 2: ") == why && !httpd_running());
    CHECK(httpd_why_not() == why);
    httpd_stop();                                       // asked for: no reason left to give
    CHECK(httpd_why_not() == NULL);
    CHECK(httpd_start() != NULL);
    CHECK_EQ(blocks, 0);
    rules_file("connections 3\n");
    fs_mem_fail(FS_MEM_READ, 1, FS_IO);
    CHECK(httpd_start() != NULL && !httpd_running());   // from the shell: said, not tried again
    fs_mem_fail(FS_MEM_READ, 0, FS_OK);
    CHECK(httpd_start() == NULL);
    CHECK(now_is().rules == HTTPD_FROM_FILE && httpd_rules()->connections == 3);
    CHECK(httpd_why_not() == NULL);
    end();
    begin();                                            // a new card, without one
    CHECK_EQ(now_is().rules, HTTPD_FROM_DEFAULTS);
    CHECK_EQ(blocks, 0);
    rules_file("host sos.lan\nconnections 2\n");
    CHECK(httpd_reload() == NULL);
    CHECK_EQ(now_is().rules, HTTPD_FROM_FILE);
    CHECK_EQ(blocks, 1);
    client_t *c = dial(0, 1460, 65535);
    say(c, "GET /~alice/ HTTP/1.1\r\nHost: sos.lan\r\n\r\n");
    passes(20);
    CHECK(got(c, "HTTP/1.1 200 ", "alice's"));
    hang_up(c);
    passes(2);
    rules_file("connections 9\n");
    CHECK(httpd_reload() != NULL && httpd_rules()->connections == 2);
    fail_at = 1;
    CHECK(httpd_reload() != NULL && httpd_rules()->connections == 2);
    fail_at = 0;
    CHECK_EQ(blocks, 1);
    CHECK_EQ(fs_remove(&FS_SYSTEM, CONF), FS_OK);
    CHECK(httpd_reload() == NULL && httpd_rules()->connections == 4);
    end();
}

// Two at once: the third waits for a place. With more again, or fewer while more are open, nobody
// is cut off.
// A list over the real lwIP: whole, ended by our side's FIN, and its memory back; also when the
// server is stopped in the middle.
TEST(a_listing) {
    begin();
    rules_file("listings on\n");
    CHECK(httpd_reload() == NULL);
    char path[80];
    for (int i = 0; i < 60; i++) {
        snprintf(path, sizeof(path), "/home/alice/public_html/plots/file-%02d.txt", i);
        card_file(path, "x", ALICE_UID, 0644);
    }
    client_t *c = dial(0, 1460, 65535);
    say(c, "GET /~alice/plots/ HTTP/1.1\r\nHost: sos\r\n\r\n");
    passes(200);
    int n = 0;
    for (const char *s = c->data; (s = strstr(s, "<tr>")) != NULL; s++)
        n++;
    CHECK_EQ(n, 61);
    CHECK(strstr(c->data, "</html>\n") && c->fin && !c->rst);
    hang_up(c);
    passes(3);
    CHECK_EQ(blocks, 1);                                // the rules
    CHECK(mem_most - mem_base <= SEND_MEM);
    c = dial(1, 1460, 65535);
    say(c, "GET /~alice/plots/ HTTP/1.1\r\nHost: sos\r\n\r\n");
    for (int i = 0; i < 50 && !c->len; i++)
        passes(1);
    CHECK(c->len > 0 && !c->fin && blocks > 3);
    httpd_stop();
    CHECK(c->rst && !c->fin);                           // so the browser sees that it is cut
    CHECK_EQ(blocks, 0);
    end();
}

TEST(fewer_connections) {
    begin();
    rules_file("connections 2\n");
    CHECK(httpd_reload() == NULL);
    for (int i = 0; i < 3; i++) {
        dial(i, 1460, 65535);
        say(&cl[i], i < 2 ? "GET /" : GET_PAGE);        // two that never finish asking
        passes(1);
    }
    passes(20);
    CHECK_EQ(now_is().open, 2);
    CHECK_EQ(now_is().waiting, 1);
    CHECK_EQ(cl[2].len, 0);
    CHECK(dial(3, 1460, 65535)->open);                  // the second that waits; no more than two
    CHECK(!dial(4, 1460, 65535)->open);
    CHECK_EQ(fs_remove(&FS_SYSTEM, CONF), FS_OK);
    CHECK(httpd_reload() == NULL);
    passes(20);
    CHECK(got(&cl[2], "HTTP/1.1 200 ", "alice's"));
    CHECK_EQ(now_is().open, 4);
    rules_file("connections 2\n");
    CHECK(httpd_reload() == NULL);
    passes(1);
    CHECK_EQ(now_is().open, 4);
    CHECK_EQ(now_is().since.cut, 0);
    end();
}

// Started without a card: the rules are read when there is one.
TEST(the_card_comes_later) {
    for (int bad = 0; bad <= 1; bad++) {
        card_new();
        rules_file(bad ? "gzip on\nx\n" : "connections 3\n");
        config.httpd_on = 1;
        logged[0] = '\0';
        fs_unmount();
        httpd_boot();
        CHECK(httpd_running() && now_is().rules == HTTPD_FROM_NOTHING_YET);
        CHECK(httpd_reload() != NULL);
        passes(3);
        CHECK(httpd_running() && now_is().rules == HTTPD_FROM_NOTHING_YET);
        fs_init(&fs_mem_backend);                       // it has an id, and can't be read yet
        passes(1);
        CHECK(httpd_running() && now_is().rules == HTTPD_FROM_NOTHING_YET);
        CHECK_EQ(fs_mount(NULL, NULL, NULL), FS_MOUNTED);
        log_lines = 0;
        for (int k = 0; k < 3; k++) {                   // reads that fail: tried again, said once
            fs_mem_fail(FS_MEM_READ, 1, FS_IO);
            seconds(1);
        }
        CHECK_EQ(log_lines, 1);
        CHECK(httpd_running() && now_is().rules == HTTPD_FROM_NOTHING_YET);
        CHECK(strstr(logged, "httpd: the defaults for now: " CONF ": ") == logged);
        fs_mem_fail(FS_MEM_READ, 0, FS_OK);
        seconds(1);
        CHECK_EQ(httpd_running(), !bad);
        if (bad)
            CHECK(strstr(logged, "httpd: stopped: " CONF " line 2: ") == logged &&
                  strstr(httpd_why_not(), CONF " line 2: ") == httpd_why_not());
        else
            CHECK(now_is().rules == HTTPD_FROM_FILE && httpd_rules()->connections == 3);
        config.httpd_on = 0;
        end();
    }
}

static void net_up(void) {
    lwip_init();
    fw_open();
    ip4_addr_t mask;
    IP4_ADDR(&me, 10, 0, 0, 1);
    IP4_ADDR(&peer, 10, 0, 0, 2);
    IP4_ADDR(&mask, 255, 255, 255, 0);
    netif_add(&nif, &me, &mask, &me, NULL, nif_init, ip4_input);
    netif_set_default(&nif);
    netif_set_up(&nif);
}

TEST_MAIN(
    net_up();
    RUN(a_download);
    RUN(the_requests_head_is_given_back);
    RUN(a_refused_post);
    RUN(never_closing);
    RUN(more_than_there_are_places);
    RUN(waiting_too_long);
    RUN(waiting_with_many_buffers);
    RUN(small_segments);
    RUN(everybody_gets_a_turn);
    RUN(the_last_to_ask_gets_its_turn);
    RUN(no_waiting_for_late_acknowledgements);
    RUN(one_gone_away);
    RUN(no_memory);
    RUN(stopping);
    RUN(at_boot);
    RUN(the_rules_file);
    RUN(a_listing);
    RUN(fewer_connections);
    RUN(the_card_comes_later);
    RUN(no_wait_for_the_timer);
)
