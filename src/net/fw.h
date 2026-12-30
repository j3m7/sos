// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The filter for incoming traffic (docs/design/firewall.md): what a packet is, which rule it falls
// under, and whether the answer it would draw is one too many. The caller has the packets, the
// sockets and the clock.
//
// Allocates nothing, blocks on nothing and keeps nothing of its own: it runs in lwIP's interrupt,
// on a set of rules that is replaced as a whole.
//
// No Pico SDK or lwIP dependency, host tested and fuzzed. Addresses are numbers: 10.0.0.1 is
// 0x0a000001.

#ifndef SOS_FW_H
#define SOS_FW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FW_RULES        16u                 // about what is for the board
#define FW_PASS_RULES   8u                  // about what passes through: in every list as many as were saved fit
#define FW_NOT_JUDGED   (-2)                // in place of a rule's number: it didn't come to the rules
#define FW_RULE_LEN     12u                 // a rule as saved
#define FW_PASS_LEN     (FW_RULE_LEN + 5u)  // one about what passes through
#define FW_RULE_TEXT    96u                 // the longest rule as text, and its end
#define FW_HEAD         56u                 // of a packet, fw_read() looks at no more

// The interfaces, by number: saved, so never renumber one.
// FW_AP: the board's own Wi-Fi network (docs/design/access-point.md §5).
typedef enum { FW_WIFI, FW_WG, FW_AP, FW_INTERFACES, FW_ANY_INTERFACE = 0xff } fw_interface_t;

// --- packets ------------------------------------------------------------------------------------

enum { FW_ICMP = 1, FW_TCP = 6, FW_UDP = 17 };
enum { FW_TCP_FIN = 1, FW_TCP_SYN = 2, FW_TCP_RST = 4, FW_TCP_ACK = 16 };
enum { FW_ECHO_REPLY = 0, FW_UNREACHABLE = 3, FW_ECHO = 8, FW_TIME_EXCEEDED = 11 };

typedef struct {
    uint8_t interface;                      // the one it came in on
    uint8_t protocol;
    uint32_t from, to;
    uint16_t len;                           // all of it, without padding after it
    uint16_t from_port, to_port;            // TCP and UDP
    uint8_t tcp_flags;
    uint8_t icmp_type;
    uint16_t icmp_id;                       // echo requests and replies
    uint8_t ttl;
    bool passes;                            // the caller's: it is for another host (net/fw_pass.h)
    // An ICMP error quotes the packet it is about. quoted_protocol: 0: nothing that can be read; TCP or UDP
    // with these ports; ICMP: an echo request or reply, with this id.
    uint8_t quoted_protocol;
    uint16_t quoted_from_port, quoted_to_port;
    bool quotes_echo;                       // it is an echo request, and these are its:
    uint32_t quoted_from, quoted_to;
    uint16_t quoted_id;
} fw_packet_t;

// Read a packet's headers. head: its first `have` bytes, all of it or FW_HEAD at least; total: the
// bytes that came, padding included. False: drop it, whatever the rules: not IPv4, a header with
// options or a wrong checksum, a fragment, or too short for what it says it is.
bool fw_read(fw_packet_t *p, uint8_t interface, const uint8_t *head, size_t have, size_t total);

// --- rules --------------------------------------------------------------------------------------

#define FW_DNS_PORT         53u
#define FW_DHCP_PORT        67u
#define FW_DHCP_CLIENT_PORT 68u

typedef enum { FW_DROP, FW_REJECT, FW_ALLOW } fw_verdict_t;

// What a rule is about. Saved, so never renumber one.
typedef enum {
    FW_ANY,
    FW_SSH, FW_HTTP,                        // TCP to the port that service has now
    FW_ICMP_ANY, FW_ICMP_TYPE,              // number: the type
    FW_TCP_ANY, FW_TCP_PORT,                // number: our port
    FW_UDP_ANY, FW_UDP_PORT,
    FW_PROTOCOL,                            // number: IP's
    FW_DNS, FW_DHCP,                        // UDP to the port of a server of the board's
    FW_WHATS
} fw_what_t;

typedef struct {
    uint8_t verdict, what;
    uint16_t number;
    uint32_t from;                          // the bits past the prefix are 0
    uint8_t prefix;                         // 0: from any address
    uint8_t interface;                      // or FW_ANY_INTERFACE
    // About what the board passes on between its networks, not about what is for itself; and to where.
    bool passes;
    uint32_t to;
    uint8_t to_prefix;
} fw_rule_t;

typedef struct {
    fw_rule_t rule[FW_RULES + FW_PASS_RULES];
    uint8_t rules;
    bool open[FW_INTERFACES];               // the policy, for what no rule fits. False: closed
    bool chosen[FW_INTERFACES];             // root set it, so it isn't just the default
    uint16_t ssh_port, http_port;           // 0: that service isn't running
} fw_set_t;

// A set of all zeros is closed on every interface, with no rules.

// What decides about a packet that answers nothing of the board's: the rules in their order, then
// the interface's policy. *rule: the one that did, or -1. For one that passes only the rules about
// those count, and then: from the board's own network it may, from the others not.
fw_verdict_t fw_judge(const fw_set_t *s, const fw_packet_t *p, int *rule);

// --- what to do ---------------------------------------------------------------------------------

// What the board's sockets have to do with a packet. The caller looks.
typedef enum {
    FW_NO_SOCKET,
    FW_LISTENS,                             // no more than that its port listens
    FW_ANSWERS,                             // it belongs to something the board or a peer that was
                                            // let in has begun: docs/design/firewall.md §2
} fw_socket_t;

// How many answers an interface may still send: a second's worth at once, after a rest.
typedef struct {
    uint32_t at_ms;
    uint16_t echoes, refusals;              // in 1/1000 of an answer
    bool started;
} fw_limit_t;
#define FW_ECHOES_PER_S     20u
#define FW_REFUSALS_PER_S   10u

typedef enum {
    FW_TAKE,                                // lwIP's
    FW_SILENT,                              // drop it
    FW_LIMITED,                             // drop it: the answer would be over the limit
    FW_RESET,                               // drop it, and send a TCP reset
    FW_NO_PORT, FW_NO_PROTOCOL,             // or an ICMP error: unreachable, by this code
    FW_PROHIBITED,
} fw_action_t;

// May one more refusal go out? Counts it.
bool fw_limit_refusal(fw_limit_t *l, uint32_t now_ms);
// The refusal of a packet from its sender's view; FW_SILENT: it draws none.
fw_action_t fw_refusal(const fw_packet_t *p);

// All of it. for_us: the packet is for the address of the interface it came in on, not for a
// broadcast or multicast address, which never draw an answer. *rule as fw_judge(), and
// FW_NOT_JUDGED if it didn't come to that.
fw_action_t fw_decide(const fw_set_t *s, fw_limit_t *l, const fw_packet_t *p, fw_socket_t socket,
                      bool for_us, uint32_t now_ms, int *rule);

// --- as text, and as saved ----------------------------------------------------------------------

// "drop ssh from 10.0.0.0/8 on wg". `from` and `on` may be left out: any. With `to`, any or an address, it is
// about what passes through: "allow tcp 22 from 192.168.1.5 to 192.168.7.12 on wifi". NULL, or what is wrong.
const char *fw_rule_parse(fw_rule_t *r, const char *text);
void fw_rule_text(const fw_rule_t *r, char out[FW_RULE_TEXT]);
const char *fw_interface_name(unsigned interface);          // NULL: there is none
int fw_interface_number(const char *name);                  // -1: there is none

void fw_rule_save(const fw_rule_t *r, uint8_t out[FW_RULE_LEN]);
// len bytes of rules into s. False if one isn't a rule this firmware knows, as leaving it out could
// open what it closed: then s has no rules and is closed on every interface.
bool fw_rules_load(fw_set_t *s, const uint8_t *in, size_t len);
// Is there no room for one more like r?
bool fw_rules_full(const fw_set_t *s, const fw_rule_t *r);

// The rules about what passes through are saved apart: firmware that passes nothing on doesn't miss them.
void fw_pass_save(const fw_rule_t *r, uint8_t out[FW_PASS_LEN]);
bool fw_pass_load(fw_set_t *s, const uint8_t *in, size_t len);      // added to s, after fw_rules_load()

// Put rule r at place `at` (0: the first); there is room. The two kinds are kept apart, those about the board
// first, as they are saved. Returns its place.
unsigned fw_rule_put(fw_set_t *s, const fw_rule_t *r, unsigned at);

#endif
