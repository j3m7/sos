// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `ping`: ICMP echo requests from a shell job, over an lwIP raw PCB. See ping.h; the packets,
// arguments and statistics are in ping_msg.c (pure, host tested).
//
// One request at a time: request n goes out, then the run waits up to INTERVAL_US for its reply,
// or for an ICMP error about it (destination unreachable, time exceeded). Request n+1 goes out
// INTERVAL_US after request n, so a missing reply costs no extra time. A reply or error that
// comes later than that is dropped, not counted.

#include "net/ping.h"
#include "net/resolve.h"

#include <stdio.h>
#include <string.h>

#include "pico/cyw43_arch.h"
#include "pico/time.h"
#include "lwip/dns.h"
#include "lwip/netif.h"
#include "lwip/ip_addr.h"
#include "lwip/pbuf.h"
#include "lwip/raw.h"

#include "core/heaptag.h"
#include "core/loopwake.h"
#include "net/fw_in.h"
#include "net/ping_msg.h"
#include "net/wifi.h"
#include "ssh/ssh_limits.h"
#include "time/time_cmd.h"

// A shell each (the console and the SSH shells), and one that had been a script's. lwipopts.h has as many raw PCBs
// (MEMP_NUM_RAW_PCB) for them, and nothing else uses raw PCBs.
#define PING_MAX_RUNS   (2 + SOS_SSH_MAX_SHELLS)
#define INTERVAL_US     1000000     // between requests, and so how long a reply is waited for
#define DNS_TIMEOUT_US  20000000    // lwIP's own retries give up sooner; this is a backstop

typedef enum {
    P_RESOLVING,    // waiting for DNS
    P_WAITING,      // request `seq` is out; waiting for its reply
    P_SETTLED,      // request `seq` was answered, timed out or not sent: next one, or the end
} ping_state_t;

typedef enum {
    ANSWER_NONE,
    ANSWER_REPLY,   // an echo reply
    ANSWER_ERROR,   // an ICMP error about the request
} ping_answer_t;

struct ping_run {
    uint32_t id;                    // for the DNS callback, which can come after the run ended
    struct raw_pcb *pcb;
    uint16_t icmp_id;               // the requests' identifier: this run's replies carry it
    uint16_t count;
    bool literal;                   // the host was an address: don't print it twice
    uint64_t start_us;
    uint64_t sent_us;               // request `seq`
    ping_stats_t stats;
    // Shared with the lwIP callbacks (interrupt context): changed and read under
    // cyw43_arch_lwip_begin() on this side.
    ping_state_t state;
    uint16_t seq;                   // the latest request's sequence number (the first is 1)
    bool dns_done, dns_ok;
    bool dns_refused;                   // lwIP took no lookup (net_resolve_refused())
    ip_addr_t addr;
    ping_answer_t answer;           // what came back for request `seq`:
    uint64_t reply_us;              //   when a reply arrived
    uint8_t reply_ttl;              //   a reply's TTL
    uint8_t error_type, error_code; //   an error's
    ip_addr_t reply_from;           //   who sent it
    char host[PING_HOST_MAX + 1];
    const char *failure;            // why it ended without pinging (DNS), or NULL
};

// Runs in progress, for the DNS callback to find its run by id. Changed under the lwIP lock.
static ping_run_t *runs[PING_MAX_RUNS];
static uint32_t next_id = 1;
static uint16_t next_icmp_id;
static bool icmp_id_seeded;

// --- lwIP side (interrupt context: no heap, no logging, no shell output) ------------------------

static ping_run_t *find_run(uint32_t id) {
    for (unsigned i = 0; i < PING_MAX_RUNS; i++)
        if (runs[i] && runs[i]->id == id)
            return runs[i];
    return NULL;
}

static void dns_found(const char *name, const ip_addr_t *addr, void *arg) {
    (void)name;
    ping_run_t *r = find_run((uint32_t)(uintptr_t)arg);
    if (!r)
        return;                                 // ended while resolving
    if (addr)
        r->addr = *addr;
    r->dns_ok = addr != NULL;
    r->dns_done = true;
    loop_wake(WAKE_NET);
}

// For the filter (net/fw_in.h): what answers a run passes it, whatever the rules.
static bool is_ours(uint16_t id, uint32_t to) {
    for (unsigned i = 0; i < PING_MAX_RUNS; i++)
        if (runs[i] && runs[i]->icmp_id == id &&
            (!to || ip_2_ip4(&runs[i]->addr)->addr == lwip_htonl(to)))
            return true;
    return false;
}

// Every ICMP packet the board receives comes here first (p starts at the IP header). Take the
// replies to this run's requests; leave everything else to lwIP (return 0), which answers pings
// to the board and passes other ICMP on. An ICMP error about the request in flight is recorded
// but still left to lwIP, which counts it. The pcb is removed before the run is freed, under the
// lock, so `arg` is always alive here.
static u8_t recv_cb(void *arg, struct raw_pcb *pcb, struct pbuf *p, const ip_addr_t *addr) {
    (void)pcb;
    uint64_t now = time_us_64();
    ping_run_t *r = arg;
    uint8_t buf[PING_RECV_MAX];                 // longer packets are neither (RFC 4884
    uint16_t seq;                               // extensions included: they show as a timeout)
    uint8_t ttl;
    ping_error_t e;
    if (p->tot_len > sizeof(buf) || pbuf_copy_partial(p, buf, p->tot_len, 0) != p->tot_len)
        return 0;
    if (ping_parse_reply(buf, p->tot_len, r->icmp_id, &seq, &ttl)) {
        if (seq == 0 || seq > r->seq)
            return 0;
        if (r->state == P_WAITING && seq == r->seq && r->answer == ANSWER_NONE) {
            r->answer = ANSWER_REPLY;
            r->reply_us = now;
            r->reply_ttl = ttl;
            r->reply_from = *addr;
            loop_wake(WAKE_NET);
        }
        pbuf_free(p);                           // ours, also when late or repeated
        return 1;
    }
    if (ping_parse_error(buf, p->tot_len, r->icmp_id, &e) && r->state == P_WAITING &&
        e.seq == r->seq && r->answer == ANSWER_NONE) {
        r->answer = ANSWER_ERROR;
        r->error_type = e.type;
        r->error_code = e.code;
        r->reply_from = *addr;
        loop_wake(WAKE_NET);
    }
    return 0;
}

// --- shell side ----------------------------------------------------------------------------------

static void run_free(ping_run_t *r) {
    cyw43_arch_lwip_begin();
    for (unsigned i = 0; i < PING_MAX_RUNS; i++)
        if (runs[i] == r)
            runs[i] = NULL;
    if (r->pcb)
        raw_remove(r->pcb);
    cyw43_arch_lwip_end();
    heap_release(HEAP_PING, r);
}

static void summary(shell_t *sh, ping_run_t *r) {
    char line[160];
    ping_summary(&r->stats, line, sizeof(line));
    shell_printf(sh, "--- %s: %s\n", r->host, line);
}

static const char *send_error(err_t err) {
    switch (err) {
    case ERR_RTE:
        return "no route (see 'route')";
    case ERR_MEM:
    case ERR_BUF:
        return "out of memory";
    default:
        return NULL;
    }
}

// Send the next request. Its sequence number and the state change under the lock, so a reply
// can't be matched against the old ones.
static void send_next(shell_t *sh, ping_run_t *r) {
    uint16_t seq = r->seq + 1;
    uint8_t icmp[PING_ICMP_SIZE];
    ping_build_request(icmp, r->icmp_id, seq);
    err_t err = ERR_MEM;
    cyw43_arch_lwip_begin();
    r->seq = seq;
    r->answer = ANSWER_NONE;
    r->sent_us = time_us_64();
    struct pbuf *p = pbuf_alloc(PBUF_IP, PING_ICMP_SIZE, PBUF_RAM);
    if (p) {
        memcpy(p->payload, icmp, PING_ICMP_SIZE);   // PBUF_RAM: one piece
        err = raw_sendto(r->pcb, p, &r->addr);
        pbuf_free(p);
    }
    r->state = err == ERR_OK ? P_WAITING : P_SETTLED;
    cyw43_arch_lwip_end();
    if (err == ERR_OK) {
        r->stats.sent++;
        return;
    }
    r->stats.not_sent++;
    if (!sh)
        return;
    const char *why = send_error(err);
    if (why)                                // a message; the replies and timeouts are output
        shell_eprintf(sh, "seq=%u not sent: %s\n", seq, why);
    else
        shell_eprintf(sh, "seq=%u not sent: error %d\n", seq, (int)err);
}

// Request `seq` is out: has its reply or an error about it come, or its time run out?
static void check_reply(shell_t *sh, ping_run_t *r, uint64_t now) {
    ping_answer_t answer;
    uint64_t reply_us;
    uint8_t ttl, type, code;
    ip_addr_t from;
    cyw43_arch_lwip_begin();
    answer = r->answer;
    reply_us = r->reply_us;
    ttl = r->reply_ttl;
    type = r->error_type;
    code = r->error_code;
    from = r->reply_from;
    if (answer != ANSWER_NONE || now - r->sent_us >= INTERVAL_US)
        r->state = P_SETTLED;                   // a later reply or error is dropped
    cyw43_arch_lwip_end();
    char ip[IPADDR_STRLEN_MAX];
    if (answer != ANSWER_NONE)
        ipaddr_ntoa_r(&from, ip, sizeof(ip));
    if (answer == ANSWER_REPLY) {
        uint32_t rtt = (uint32_t)(reply_us - r->sent_us);
        ping_stats_reply(&r->stats, rtt);
        if (sh) {
            char ms[16];
            ping_ms_text(rtt, ms);
            shell_printf(sh, "reply from %s: seq=%u ttl=%u time=%s ms\n", ip, r->seq, ttl, ms);
        }
    } else if (answer == ANSWER_ERROR) {
        r->stats.icmp_errors++;
        if (sh) {
            char what[40];
            ping_error_text(type, code, what);
            shell_printf(sh, "error from %s: seq=%u %s\n", ip, r->seq, what);
        }
    } else if (r->state == P_SETTLED && sh) {
        shell_printf(sh, "seq=%u timeout\n", r->seq);
    }
}

// Move the run on; output to sh if there is one. False once it has finished: all requests
// done, or DNS failed (r->failure, also printed).
static bool advance(shell_t *sh, ping_run_t *r) {
    uint64_t now = time_us_64();
    if (r->state == P_RESOLVING) {
        bool done, ok;
        ip_addr_t addr;
        cyw43_arch_lwip_begin();
        done = r->dns_done;
        ok = r->dns_ok;
        addr = r->addr;
        cyw43_arch_lwip_end();
        if (!done && now - r->start_us < DNS_TIMEOUT_US) {
            if (sh)                 // the answer wakes the loop (WAKE_NET); the backstop doesn't
                shell_job_wait_event(sh, WAKE_NET, r->start_us + DNS_TIMEOUT_US);
            return true;
        }
        if (!done || !ok) {
            r->failure = !done ? "DNS lookup timed out"
                       : r->dns_refused ? net_resolve_refused() : "DNS lookup failed";
            if (sh) {
                if (r->dns_refused)
                    shell_eprintf(sh, "ping: %s: %s\n", r->host, r->failure);
                else
                    shell_eprintf(sh, "ping: DNS lookup of %s %s\n", r->host,
                                  done ? "failed" : "timed out");
                shell_job_failed(sh);
            }
            return false;
        }
        if (sh) {
            char ip[IPADDR_STRLEN_MAX];
            ipaddr_ntoa_r(&addr, ip, sizeof(ip));
            if (r->literal)
                shell_printf(sh, "ping %s: ", r->host);
            else
                shell_printf(sh, "ping %s (%s): ", r->host, ip);
            shell_printf(sh, "%u request%s of %u data bytes, one a second\n", r->count,
                         r->count == 1 ? "" : "s", PING_DATA_SIZE);
        }
        send_next(sh, r);
        return true;
    }
    if (r->state == P_WAITING) {
        check_reply(sh, r, now);
        if (r->state == P_WAITING) {
            if (sh)                 // its reply or error wakes the loop (recv_cb)
                shell_job_wait_event(sh, WAKE_NET, r->sent_us + INTERVAL_US);
            return true;
        }
    }
    // P_SETTLED: request `seq` is done with.
    if (r->seq >= r->count)
        return false;
    if (time_us_64() - r->sent_us >= INTERVAL_US)
        send_next(sh, r);
    else if (sh)                // nothing before the next request (wake-on-event.md §3.4; Lua's
        shell_job_wait_until(sh, r->sent_us + INTERVAL_US);    // has no job)
    return true;
}

static bool ping_step(shell_t *sh, void *arg, bool cancel) {
    ping_run_t *r = arg;
    if (cancel) {               // Ctrl-C, or the session ended (output then goes nowhere)
        if (r->state != P_RESOLVING)
            summary(sh, r);
        if (!r->stats.received)     // no answer until then: failed, as on Linux
            shell_job_failed_whole(sh);
        run_free(r);
        return false;
    }
    if (advance(sh, r))
        return true;
    if (!r->failure) {
        summary(sh, r);
        if (!r->stats.received)     // no answer at all: failed, as on Linux
            shell_job_failed_whole(sh);
    }
    run_free(r);
    return false;
}

ping_run_t *ping_begin(const char *host, unsigned count, const char **err) {
    // Any shell, SSH included: SSH users are the device's trusted owners, and `http` already
    // connects to any host they name. Scripts too, for the same reason.
    if (!wifi_network()) {
        *err = "Wi-Fi is not connected";
        return NULL;
    }
    if (!host[0] || strlen(host) > PING_HOST_MAX || count < 1 || count > PING_COUNT_MAX) {
        *err = "bad host or count";
        return NULL;
    }
    ping_run_t *r = heap_zalloc(HEAP_PING, sizeof(*r));
    if (!r) {
        *err = "out of memory";
        return NULL;
    }
    strcpy(r->host, host);
    r->count = (uint16_t)count;
    r->start_us = time_us_64();
    ip_addr_t literal;
    r->literal = ipaddr_aton(host, &literal);
    r->state = P_RESOLVING;

    const char *refused = NULL;
    cyw43_arch_lwip_begin();
    unsigned slot = 0;
    while (slot < PING_MAX_RUNS && runs[slot])
        slot++;
    if (slot == PING_MAX_RUNS || !(r->pcb = raw_new(IP_PROTO_ICMP))) {
        refused = "too many pings at once";
    } else {
        if (!icmp_id_seeded) {                  // not the same identifiers after every boot
            next_icmp_id = (uint16_t)LWIP_RAND();
            icmp_id_seeded = true;
        }
        r->id = next_id++;
        r->icmp_id = next_icmp_id++;
        raw_recv(r->pcb, recv_cb, r);
        runs[slot] = r;
        fw_in_pings(is_ours);
        err_t e = net_resolve(r->host, &r->addr, dns_found, (void *)(uintptr_t)r->id);
        if (e == ERR_OK)
            r->dns_ok = r->dns_done = true;     // an address, or a name in lwIP's cache
        else if (e != ERR_INPROGRESS)
            r->dns_done = r->dns_refused = true;    // dns_ok stays false
    }
    cyw43_arch_lwip_end();
    if (refused) {
        *err = refused;
        run_free(r);
        return NULL;
    }
    return r;
}

bool ping_advance(ping_run_t *r) {
    return advance(NULL, r);
}

const char *ping_failure(const ping_run_t *r) {
    return r->failure;
}

const ping_stats_t *ping_run_stats(const ping_run_t *r) {
    return &r->stats;
}

void ping_run_address(const ping_run_t *r, char *out, size_t n) {
    out[0] = '\0';
    if (r->state != P_RESOLVING && n >= IPADDR_STRLEN_MAX)
        ipaddr_ntoa_r(&r->addr, out, (int)n);
}

void ping_end(ping_run_t *r) {
    if (r)
        run_free(r);
}

void ping_command(shell_t *sh, char *args) {
    char *host;
    unsigned count;
    const char *bad = ping_parse_args(args, &host, &count);
    if (bad) {
        shell_eprintf(sh, "%s\n", bad);
        shell_job_misused(sh);
        return;
    }
    const char *err;
    ping_run_t *r = ping_begin(host, count, &err);
    if (!r) {
        shell_eprintf(sh, "ping: %s\n", err);
        shell_job_failed(sh);
        return;
    }
    shell_run_job(sh, ping_step, r);
}

// `ping <host>`: the NTS servers and the gateway, while Wi-Fi is up.
static void tab_ping_hosts(shell_t *sh, shell_value_fn fn, void *arg) {
    (void)sh;
    time_nts_servers(fn, arg);
    if (!wifi_up())
        return;
    char gw[IP4ADDR_STRLEN_MAX] = "";
    cyw43_arch_lwip_begin();
    const ip4_addr_t *a = netif_ip4_gw(&cyw43_state.netif[CYW43_ITF_STA]);
    if (!ip4_addr_isany(a))
        ip4addr_ntoa_r(a, gw, sizeof(gw));
    cyw43_arch_lwip_end();
    if (gw[0])
        fn(gw, "gateway", arg);
}

const shell_values_t ping_hosts = SHELL_VALUES_INIT(tab_ping_hosts);
