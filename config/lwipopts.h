#ifndef SOS_LWIPOPTS_H
#define SOS_LWIPOPTS_H

// lwIP configuration for SOS (pico_cyw43_arch_lwip_threadsafe_background).
// Based on pico-examples/pico_w/wifi/lwipopts_examples_common.h.
// See https://www.nongnu.org/lwip/2_1_x/group__lwip__opts.html

#define NO_SYS                      1
#define LWIP_SOCKET                 0
#define LWIP_NETCONN                0

#include "../src/ssh/ssh_limits.h"      // SOS_SSH_MAX_SESSIONS, by board

// MEM_LIBC_MALLOC is incompatible with the threadsafe_background arch.
#define MEM_LIBC_MALLOC             0
#define MEM_ALIGNMENT               4
// Heap for outgoing TCP data (tcp_write copies): sized for one connection queuing TCP_SND_BUF
// (fetch, mail, http) beside the SSH sessions, each held to PICO_SSHD_TCP_SND_BUF (below).
// The web server's connections may have 4 segments queued, all together (httpd/httpd_tcp.c):
// 4 x (1460 + 80) = 6,160 more when it is built.
// 32,000 with 3 sessions, and each one more its 3 segments (PICO_SSHD_TCP_SND_BUF, below).
#define SOS_MEM_SSH                 ((SOS_SSH_MAX_SESSIONS - 3) * 3 * (1460 + 80))
#if SOS_HAVE_HTTPD
#define MEM_SIZE                    (32000 + SOS_MEM_SSH + 6160)
#else
#define MEM_SIZE                    (32000 + SOS_MEM_SSH)
#endif

#define MEMP_NUM_TCP_SEG            48
// Active TCP connections, one pool for all (about 200 bytes each): SSH sessions (3) and the
// ones still being refused (2), connections being opened to port 22 (at most 3, below; with more
// sessions, one more of each for each), the
// board's own (fetch/http, mail, NTS-KE, tls roots add: up to 4, TLS_MAX_CONNS), and recently closed ones in
// TIME_WAIT, which lwIP reuses when the pool runs out. It must not shrink without revisiting
// #486: with 8, a SYN every 2.5 s to port 22 filled it with half-open connections (each lives
// 20 s in SYN_RCVD), and nothing else could connect.
// The web server adds its own: 4 served and 2 waiting or half-open (httpd/httpd_tcp.h).
#define SOS_PCB_SSH                 (2 * (SOS_SSH_MAX_SESSIONS - 3))
#if SOS_HAVE_HTTPD
#define MEMP_NUM_TCP_PCB            (19 + SOS_PCB_SSH)
#else
#define MEMP_NUM_TCP_PCB            (13 + SOS_PCB_SSH)
#endif
// Half-open connections per listener capped at its backlog (the SSH server's: its sessions):
// without this lwIP ignores the backlog, and every SYN takes a pcb from the pool above (#486).
#define TCP_LISTEN_BACKLOG          1
#define MEMP_NUM_ARP_QUEUE          10
// Buffers for received frames, about 1.5 KB each. A frame is copied out of its buffer and the
// buffer freed as soon as it is delivered, so few are in use at once: 2 or 3 under SSH and SFTP
// tests on dev-1, 7 during 10 MB fetches (`wifi stats` shows it). They pile up only when lwIP
// must hold segments that arrived out of order, capped below (6 per connection, the fetch
// peak fits that cap and a frame in flight). 12 covers it with room for the rest in passing;
// when the pool is empty a received frame is dropped and TCP sends it again (`wifi stats`
// counts it as a failure).
// lwIP's own sanity check wants a buffer per segment of TCP_WND (fetch's 16), which SOS's
// copy-out receive paths don't need: SOS removes that one check from lwIP's init.c,
// src/net/patches/lwip-init-pool-check.patch (#789), whose comment says why and when to revisit
// it, e.g. if a receive path starts keeping pbufs or the windows or the cap below change.
#define PBUF_POOL_SIZE              12
// What could otherwise pin most of the pool:
// - Segments queued out of order are capped, per connection and for all of them together, and
//   lower for connections others open and haven't logged in on (src/net/rxpool.h). Past the
//   cap a segment is dropped and sent again, which a loss needs anyway.
#define TCP_OOSEQ_MAX_PBUFS         6
struct tcp_pcb;
unsigned short sos_ooseq_limit(const struct tcp_pcb *pcb);
#define TCP_OOSEQ_PBUFS_LIMIT(pcb)  sos_ooseq_limit(pcb)
// - A reply waiting for its host's link address: a ping from a host not yet known is left
//   unanswered and the address asked for (src/net/rxpool.h).
struct pbuf;
struct netif;
int sos_ip4_input(struct pbuf *p, struct netif *inp);
#define LWIP_HOOK_IP4_INPUT(p, inp) sos_ip4_input(p, inp)
// Which interface a packet leaves through, and by which gateway: SOS's table of routes
// (src/net/route_out.h). lwIP's own choice is never used.
struct ip4_addr;
struct netif *sos_ip4_route(const struct ip4_addr *src, const struct ip4_addr *dest);
#define LWIP_HOOK_IP4_ROUTE_SRC(src, dest) sos_ip4_route(src, dest)
const struct ip4_addr *sos_ip4_gateway(const struct netif *n, const struct ip4_addr *dest);
#define LWIP_HOOK_ETHARP_GET_GW(n, dest) sos_ip4_gateway(n, dest)
// The DNS servers of a lease (src/net/dns_servers.h). lwIP's DHCP client calls it in place of
// dns_setserver() (src/net/patches/lwip-dhcp-dns.patch).
void sos_dhcp_dns(const struct ip4_addr *servers, unsigned n);
#if SOS_HAVE_FORWARD
// Packets for other hosts, between the board's own Wi-Fi network and the joined one: those that the filter let
// through (src/net/fw_in.h, docs/design/forwarding.md), never back out of the interface they came in on.
#define IP_FORWARD                  1
#define IP_FORWARD_ALLOW_TX_ON_RX_NETIF 0
int sos_ip4_canforward(struct pbuf *p);
#define LWIP_HOOK_IP4_CANFORWARD(p, addr) sos_ip4_canforward(p)
// One that waits for its next hop's hardware address leaves the receive pool (src/net/rxpool.c, may_wait()).
#define PBUF_NEEDS_COPY(p)          (((p)->type_internal & PBUF_TYPE_FLAG_DATA_VOLATILE) || \
                                     pbuf_match_allocsrc(p, PBUF_POOL))
#endif
// What the removed lwIP check is traded for (src/net/patches/lwip-init-pool-check.patch, #789):
// out-of-order segments capped, and one connection's cap within half the pool.
#if TCP_OOSEQ_MAX_PBUFS == 0 || 2 * TCP_OOSEQ_MAX_PBUFS > PBUF_POOL_SIZE
#error "the packet pool no longer covers out-of-order segments: revisit lwip-init-pool-check.patch"
#endif
// - No IP fragments, in or out. Pieces of an unfinished fragmented datagram are held in pool
//   buffers for up to 15 s (lwIP's default allows 10), and anyone on the network can send
//   one. Nothing here needs fragments: SSH and TLS are TCP, and DNS, NTP and ping fit a frame.
#define IP_REASSEMBLY               0
#define IP_FRAG                     0

#define LWIP_ARP                    1
#if SOS_HAVE_AP
#define ARP_TABLE_SIZE              20      // the clients of the board's own network, and the one joined
#endif
#define LWIP_ETHERNET               1
#define LWIP_ICMP                   1
#define LWIP_RAW                    1
#define LWIP_IPV4                   1
#define LWIP_TCP                    1
#define LWIP_UDP                    1
#define LWIP_DNS                    1
#if SOS_HAVE_AP
// The names of the board's own Wi-Fi network, before a server is asked (src/net/dns_local.h).
// It returns an err_t, which isn't known yet here.
#include <stddef.h>
struct ip4_addr;
signed char sos_dns_local(const char *name, size_t n, struct ip4_addr *address);
#define DNS_LOOKUP_LOCAL_EXTERN(name, n, address, type) sos_dns_local(name, n, address)
#endif
#define LWIP_DHCP                   1
#define DHCP_DOES_ARP_CHECK         0
#define LWIP_DHCP_DOES_ACD_CHECK    0

#define TCP_MSS                     1460
// Receive windows (#678). One connection takes at most window / round-trip time: with 8 segments
// about 119 KB/s at 96 ms, which is what held fetch back. TCP_WND, lwIP's ceiling, is fetch's
// window. Every other connection (SSH sessions, http, mail, NTS-KE, Lua) is held to
// SOS_TCP_WND_SMALL by net/tcpwnd.h right after it is set up (the SSH server holds its sessions
// smaller still, below), so its receive buffer stays 8 segments. Only fetch's TLS receive buffer grows, while a
// fetch runs.
#ifndef SOS_TCP_WND_FETCH_SEGS
#define SOS_TCP_WND_FETCH_SEGS      16
#endif
#define SOS_TCP_WND_SMALL           (8 * TCP_MSS)
#define TCP_WND                     (SOS_TCP_WND_FETCH_SEGS * TCP_MSS)
// TCP's window scaling, offered with a shift of 0: our windows fit in 16 bits and go out as they
// are. Offered all the same, because servers of deb.debian.org (Fastly) leave many connections
// without the option unanswered: they acknowledge the request, then only probe our window as if it
// were closed, though every packet of ours states it open (2026-12-31: 4 of 7 without the option
// failed, none of 8 with it). A peer's own window counts as 64 KB at most, more than
// TCP_SND_BUF lets us queue. TCP_WND must stay below 64 KB too: our patch counts on it
// (src/net/patches/lwip-tcp-in-window.patch).
#define LWIP_WND_SCALE              1
#define TCP_RCV_SCALE               0
#if TCP_WND > 0xffff
#error "TCP_WND needs a shift (TCP_RCV_SCALE), and lwip-tcp-in-window.patch another look"
#endif
// When a window update is sent as the application takes data: 2 segments, lwIP's default for an
// 8-segment TCP_WND (TCP_WND / 4), kept for the small windows now that TCP_WND is larger.
#define TCP_WND_UPDATE_THRESHOLD    (2 * TCP_MSS)
// The SSH server's sessions (src/ssh/pico-sshd): the small window and its TCP input buffer.
#define PICO_SSHD_TCP_WND           SOS_TCP_WND_SMALL
// A session's window until it is known to be SFTP (pico-sshd.h): a shell keeps this one, and its
// rb_tcp_in (heap) is this size. CMakeLists.txt sets the segments (SOS_SSH_TCP_WND_INITIAL_SEGS).
#ifndef SOS_SSH_TCP_WND_INITIAL_SEGS
#define SOS_SSH_TCP_WND_INITIAL_SEGS 2
#endif
#define PICO_SSHD_TCP_WND_INITIAL   (SOS_SSH_TCP_WND_INITIAL_SEGS * TCP_MSS)
#define TCP_SND_BUF                 (8 * TCP_MSS)
// What one SSH session may have queued for sending (pico-sshd.h). Each queued segment takes its
// data from the heap (MEM_SIZE), plus 80 bytes: the heap's header (8), and the pbuf (16) with
// room for the TCP, IP and Ethernet headers (54), 72 aligned. The sizing assumes one other
// connection sending at TCP_SND_BUF (fetch, mail or http) beside 3 sessions, in full segments:
//   a connection at TCP_SND_BUF                          8 x (1460 + 80) = 12,320
//   3 SSH sessions at 3 segments each              3 x 3 x (1460 + 80) = 13,860
//                                                                 total  26,180 of 32,000
// which leaves 5,820 for the rest: ACKs and other segments without data, DNS, DHCP, and SSH
// output written in pieces smaller than a segment (80 more for each). Beyond that, say mail and
// a fetch both sending at once (2 x 12,320 + 13,860 = 38,500), tcp_write() gets ERR_MEM: TLS
// and SSH try again once acknowledgements free some, and nothing is lost. The sessions' share
// stays bounded by this either way; at TCP_SND_BUF each, 3 sessions alone could take 36,960.
// With 6 sessions (the Pico Plus 2 W) the heap has 13,860 more, their share: 40,040 of 45,860.
#define PICO_SSHD_TCP_SND_BUF       (3 * TCP_MSS)
#define TCP_SND_QUEUELEN            ((4 * (TCP_SND_BUF) + (TCP_MSS - 1)) / (TCP_MSS))
#define LWIP_TCP_KEEPALIVE          1
// SOF_REUSEADDR exists (#903): the SSH server's listener sets it, so a restart (`config reset`)
// binds port 22 at once instead of waiting out its old connections' TIME_WAIT (2 min). Nothing
// else sets it, and lwIP relaxes a bind's checks only for a pcb that has it.
#define SO_REUSE                    1
// First retransmission timeout of a connection, as in RFC 6298 (lwIP's default is 3 s). It
// stays near this value for a connection's first few round trips. Wi-Fi drops the odd packet,
// and servers don't wait: time.cloudflare.com closes an NTS key exchange that stalls for 2 s,
// which the default's ~2.5 s resend always missed.
#define LWIP_TCP_RTO_TIME           1000
// TCP timer tick: 50 ms (lwIP's default is 250). lwIP counts retransmission timeouts in ticks of
// twice this, so a lost packet now waits 100 ms steps instead of 500 ms ones. Wi-Fi here loses
// a few percent of packets, and with the small windows of an SSH session there are rarely the
// three duplicate ACKs that would trigger a fast retransmit, so nearly every loss ended in a
// timeout: SFTP ran at 40-70 KB/s, half of it waiting. With lwIP's variance term the timeout
// bottoms out at 3 ticks, so a resend comes 200-300 ms after sending (was 0.5-1 s). Also on this
// tick: the delayed ACK (50 ms instead of 250), tcp_poll() (pico-sshd converts its intervals),
// and how long unacknowledged data or unanswered zero-window probes are retried before the
// connection is dropped (about 4-5 and 1.5 minutes instead of about 15 and 7.5). Timeouts given
// in milliseconds (keepalive, FIN_WAIT, TIME_WAIT, the first RTO) are unchanged. The timer only
// runs while a TCP connection is open.
#define TCP_TMR_INTERVAL            50

#define LWIP_NETIF_STATUS_CALLBACK  1
#define LWIP_NETIF_LINK_CALLBACK    1
#define LWIP_NETIF_HOSTNAME         1
#define LWIP_NETIF_TX_SINGLE_PBUF   1
#define LWIP_CHKSUM_ALGORITHM       3

// lwIP's random numbers (DNS ids and ports, DHCP transaction ids, first local ports, ping ids):
// a keystream keyed from wolfCrypt's DRBG (src/net/netrand.h), not the SDK's get_rand_32(), whose
// generator's state seeds the DRBG and shouldn't show on the wire.
unsigned int sos_net_rand(void);
#define LWIP_RAND()                 sos_net_rand()
// TCP initial sequence numbers as RFC 6528 gives them (src/net/netrand.h). Expanded in lwIP's
// tcp.c, where ip_addr_t is known.
#if defined(LWIP_IPV6) && LWIP_IPV6
#error "sos_tcp_isn takes IPv4 addresses: LWIP_HOOK_TCP_ISN needs another form with IPv6"
#endif
unsigned int sos_tcp_isn(unsigned int local_ip, unsigned short local_port, unsigned int remote_ip,
                         unsigned short remote_port);
#define LWIP_HOOK_TCP_ISN(local_ip, local_port, remote_ip, remote_port)                         \
    sos_tcp_isn(ip4_addr_get_u32(local_ip), (local_port), ip4_addr_get_u32(remote_ip),         \
                (remote_port))

// SNTP (src/time/timesync.c): only on request (`timectl sync sntp`, console only); the clock is
// synced over NTS (#513, audit F134).
#define SNTP_SERVER_DNS             1
#define SNTP_CHECK_RESPONSE         2   // reply must come from the server and echo our timestamp
#define SNTP_COMP_ROUNDTRIP         1   // correct for network delay (when the clock is roughly set)
void sos_sntp_set_time(unsigned int sec, unsigned int us);
void sos_sntp_get_time(unsigned int *sec, unsigned int *us);
#define SNTP_SET_SYSTEM_TIME_US(sec, us)  sos_sntp_set_time((sec), (us))
#define SNTP_GET_SYSTEM_TIME(sec, us) do {                                                      \
        unsigned int s_, u_;                                                                    \
        sos_sntp_get_time(&s_, &u_);                                                            \
        (sec) = s_;                                                                             \
        (us) = u_;                                                                              \
    } while (0)
// The SNTP client's timer isn't counted in lwIP's default, nor is the one of the lookups over Wi-Fi
// (src/net/dns_wifi.c).
#define MEMP_NUM_SYS_TIMEOUT        (LWIP_NUM_SYS_TIMEOUT_INTERNAL + 2)

// Counters for `wifi stats`: packets per protocol, TCP retransmissions (MIB2), and the pools
// (a full packet pool drops received frames silently in the driver).
#define MEM_STATS                   1
#define SYS_STATS                   0
#define MEMP_STATS                  1
#define LINK_STATS                  0
#define MIB2_STATS                  1

// Raw PCBs: one per ping run (src/net/ping.c: a shell each and a Lua script).
#define MEMP_NUM_RAW_PCB            (2 + SOS_SSH_MAX_SHELLS)
// lwIP's resolver, one per lookup under way (DNS_TABLE_SIZE), DHCP, SNTP, NTS, a lookup over Wi-Fi
// (src/net/dns_wifi.c), the WireGuard tunnel's, and the DHCP and DNS servers' of the board's own
// Wi-Fi network, and its questions passed on (src/net/dns_relay.c).
#define MEMP_NUM_UDP_PCB            (4 + 4 + (SOS_HAVE_WIREGUARD ? 1 : 0) + (SOS_HAVE_AP ? 2 : 0) + \
                                     (SOS_HAVE_FORWARD ? 1 : 0))

#endif /* SOS_LWIPOPTS_H */
