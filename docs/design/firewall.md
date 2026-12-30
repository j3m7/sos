# A filter for incoming traffic: design note

Status (2026-12-24): the design is agreed with the user (§8) and was reviewed against the code.
The filter and the `fw` command are built, and the rules are saved (§9). It is a general part of the
network code, for every interface. Its companion is [routing.md](routing.md).

## 1. What it is for

Who may start talking to the board, by interface and by address. Uses:

- a VPN as default route: nothing from the VPN's side may reach SSH or the web server;
- a Wi-Fi network that isn't trusted: SSH through the tunnel only;
- the web server for one network, SSH for one computer.

It is not a login: SSH keys and passwords stay as they are. Filtering what the board itself sends is
not part of this.

## 2. Why it can be small

What comes for the board itself is no other host's connection, and lwIP already keeps
a list of the board's own sockets (its PCBs). **So the filter needs no table of its own.** It looks
in lwIP's lists for what answers the board, and judges the rest by the rules. (What a board with forwarding
passes between its two Wi-Fi networks has a judge and a small table of its own: [forwarding.md](forwarding.md) §4.)

| What comes in | It answers the board if |
|---|---|
| TCP with SYN and without ACK | never: someone wants to connect |
| other TCP | a connection has its four values (active or in TIME_WAIT) |
| ICMP echo request | never |
| ICMP echo reply | it has the identifier of a `ping` that is running |
| ICMP errors | it quotes a request of a `ping` that is running |
| UDP | a socket has its destination port and, if that one is connected, its source |
| another IP protocol | never: nothing here speaks one |

- What answers the board passes on every interface, whatever the rules. lwIP goes on checking it:
  sequence numbers, and the server's address and id for DNS.
- Fragments are dropped, as today (`IP_REASSEMBLY` is 0).
- **Packets with IP options are dropped.** lwIP takes them today: `IP_OPTIONS_ALLOWED` is 1 unless
  `lwipopts.h` says otherwise. The filter drops any IPv4 header longer than 20 bytes itself.

The TCP services are SSH and the web server (`src/ssh/pico-sshd/server.c`, `src/httpd/httpd_tcp.c`).
The UDP services are DNS and DHCP on the board's own Wi-Fi network
([access-point.md](access-point.md)): their sockets are marked (`fw_in_serves()`), so that the rules
judge what comes for them. An unmarked socket that isn't connected waits for an answer, and gets it.

## 3. Rules

    allow|drop|reject   WHAT   from ADDRESS[/LEN]|any   [to ADDRESS[/LEN]|any]   on INTERFACE|any

- A rule with `to` is only about what the board passes on for others, one without only about the board
  ([forwarding.md](forwarding.md) §4).
- Read in order, and the first that fits decides. Up to 16, and 8 more with `to`.
- If none fits, the interface's policy decides: `open` or `closed` (§3.3).
- A refusal is counted per rule and per interface. The log gets at most one line a minute.

A rule change applies to new connections. `fw close` ends the ones that the rules now refuse.

### 3.1 What a rule can name

| WHAT | |
|---|---|
| `ssh`, `http` | a service by name, so that the rule stays right when its port changes |
| `dns`, `dhcp` | UDP to port 53, 67: the board's servers on its own network |
| `ping` | the same as `icmp echo` |
| `icmp`, `icmp TYPE` | all of ICMP, or `echo`, `unreachable`, `time-exceeded`, or a number |
| `tcp`, `tcp PORT` | connections to any port, or to one |
| `udp`, `udp PORT` | datagrams that answer nothing the board asked, to any port or to one |
| `proto N` | another IP protocol by its number |
| `any` | all of these |

### 3.2 What the board answers

Three verdicts: `allow` hands the packet to lwIP, `drop` says nothing, and `reject` refuses so that
the other side knows at once and doesn't wait for a timeout.

| Protocol | lwIP today | `allow` | `drop` | `reject` |
|---|---|---|---|---|
| TCP to a service | connects | connects | nothing | reset |
| TCP to another port, or to no connection | reset | reset | nothing | reset |
| ICMP echo to our address | reply | reply | nothing | unreachable, "prohibited" |
| ICMP echo to a broadcast or multicast address | nothing | nothing | nothing | nothing |
| ICMP echo replies and errors that answer no `ping` | nothing | nothing | nothing | nothing |
| Other ICMP: timestamp, redirect and so on | nothing | nothing | nothing | nothing |
| UDP to a port nobody uses | "port unreachable" | the same | nothing | "port unreachable" |
| Another IP protocol | "protocol unreachable" | the same | nothing | "protocol unreachable" |

- What answers the board isn't in this table: it passes (§2). So `ping` works from a closed interface,
  and tells "host unreachable" from silence. lwIP's TCP doesn't act on ICMP errors, so a forged one
  can't end a connection.
- **Redirects are never followed**, whatever the rules. A route changes by `route` or DHCP only.
- **Never an answer** to an ICMP error, to a broadcast or multicast address, or to a source that is
  none (RFC 1122 §3.2.2).
- **Answers are limited** for each interface: 10 a second for resets and ICMP errors together, 20 a
  second for echo replies, and after a rest a second's worth at once. lwIP has no limit, and a flood of small packets with a false source would
  have the board send as many to someone else. Most answers are lwIP's own, so the filter drops the
  packet that would draw one over the limit, and counts it. Resets that lwIP sends within a
  connection aren't limited.
- ARP isn't IP and isn't filtered: on Wi-Fi a host on the same network can always tell that the
  board is there.

### 3.3 Policies

`open`: as `allow` for everything, so as lwIP answers today, but for the limits. `closed`: as `drop`
for everything that isn't an answer to the board's own traffic, so that nothing says a host is there.

## 4. Defaults

| Interface | Policy | |
|---|---|---|
| Wi-Fi | open | as today |
| the tunnel, with its own subnet only | open | as today: the peer is one's own |
| the tunnel, with a default route or addresses outside its subnet | closed | `wg setup` and `route add` want it set by hand, open or closed: `fw policy wg closed`. It is saved also when it is the default, and `fw reset` keeps it |
| `ap`, the board's own Wi-Fi network | closed | anyone near may try to join it |
| a kind of interface that comes later | closed | |

- **Before the settings are read**, every interface is closed. The network record is read before
  Wi-Fi starts.
- **Settings that can't be read mean closed** on every interface: a board that can't read its rules
  must not open what they closed. The console isn't an interface and stays. The console, the log and
  `fw` say so. How damage is told from "never saved", what a newer format does, and what ends each
  is in [settings-store.md](settings-store.md) §5; a new owner starts with the defaults.
- `config reset` goes back to the defaults, for the rules in use too.

Damaged means that neither copy of the record can be used: with one good copy the rules are read, and
the other copy is written again. A board that never saved anything has the defaults.

One case is accepted: `setup` over a damaged identity erases the old network record first. If saving
then fails, or the power goes, the board counts as new and has the defaults, open. It has no Wi-Fi
network configured then, so nothing can come in.

## 5. Not locking oneself out

A rule can cut off the very session that set it. So, as on routers:

    fw drop ssh from any on wifi
    This would refuse new SSH sessions like yours. Applied for 60 s: log in again and
    type 'fw keep', or it goes back.

- Every change that would refuse the session's own address and interface is on trial and isn't
  saved. `fw keep` is only taken from a session that began after the change, or from the console.
- While a change is on trial, other changes to the rules are refused: saving one would save them all.
  So are changes to the routes, and the other way round (routing.md §7): there is one trial.
- When the time is up, or at a reboot, the last saved rules apply.
- The USB console is never filtered.

## 6. Where it runs

In `sos_ip4_input()` (`src/net/rxpool.c`), lwIP's hook for every IPv4 packet of every interface, under
lwIP's lock: in an interrupt for Wi-Fi, from the main loop for the tunnel. Today it returns at once
for interfaces that aren't Ethernet, the tunnel's among them; that goes. In this order:

1. **The header.** The hook runs before all of lwIP's checks, so version, header length (20), total
   length and checksum are checked here, and a packet that fails is dropped. Padding after the IP
   length isn't data.
2. **DHCP** passes, on interfaces whose DHCP client is running.
3. **The addresses** (routing.md §7). A source that is broadcast, multicast or 0.0.0.0 is dropped.
   On `ap` so is one outside its subnet. One exception: a client without an address asks the DHCP
   server, from 0.0.0.0 port 68 to 255.255.255.255 port 67, while that server runs. It skips this
   step only: the rules decide.
4. **Not for this interface's address, nor broadcast or multicast:** dropped, unanswered.
5. **What answers the board** passes (§2).
6. **The rules**, then the policy, then the limits.
7. **The ARP step of today**, for a ping from a host whose address isn't known. It comes last, or a
   ping that is dropped would still make the board ask for its sender.

- It judges by the interface the packet came in on, and `reject` answers on that one too.
- `reject` makes its own reset or ICMP error, in a buffer from lwIP, or none if there is none. It
  doesn't check the packet's TCP, UDP or ICMP checksum first, as lwIP does: a broken packet is refused
  too, within the limit.
- It reads headers from wherever they lie in the buffer chain, allocates nothing else, and calls
  nothing that sleeps. Rules are replaced as a whole under lwIP's lock.

The rules themselves are plain C with no lwIP in it (`src/net/fw.c`): a packet's fields in, a verdict
out. The search in lwIP's lists is a function it is given.

## 7. Commands and settings

    fw                                  policies, rules and what each refused
    fw test ssh from 10.1.2.3 on wg     what would happen, and by which rule
    fw policy wg closed                 (root)
    fw allow ssh from 192.168.1.0/24 on wifi    (root) at the end, or 'at 2'
    fw reject udp from any on wifi      (root)
    fw drop icmp from any on wg         (root)
    fw del 2                            (root)
    fw keep | close | reset             (root)

Changes are taken from the console and from SSH sessions, not from scripts, `watch` or `cron`: nobody would
be there to be locked out, or to type `fw keep`. `fw close` ends the connections to the board's services
that the rules in use wouldn't let in any more, and refuses if one's own is among them.

**What was refused.** The filter counts for each rule the packets it refused, answered or not, and for
each interface those that no rule fits; 4 bytes each, 108 in all. An `allow` rule refuses nothing, also
when lwIP's answer would be over the limit. The counts are zeroed with every set of rules the filter is
given (`fw_in_use()`): at a change, at a trial and when it goes back; `fw keep` changes no rule. So a
number never stands beside another rule.

The log has a line of it, from the main loop (`fw_poll()`); in lwIP's interrupt a refused packet costs a
count and a note of 16 bytes, the last one's. The first comes at once, the next after 1 minute, then 2,
4 and so on up to 64. When such a gap is over and an hour more passes without any, it begins again. The
log's history is 4 KB, about 45 lines, and a line every minute would soon be all of it. A line says how
many there were since the one before, and describes the last of them. Only packets to the board's own
address are logged, and of TCP only what opens a connection. Left out, and counted all the same:

- broadcast and multicast: NetBIOS, mDNS, SSDP, other hosts' DHCP. That is most of what a board hears;
- TCP without a SYN: what is left of a connection that is over, and scans that use such packets;
- what was to pass through to another host.

Saved in the network record (settings-store.md §4): 16 rules of 12 bytes, and 2 bytes of policy for
each of up to 4 interfaces; 208 bytes with the fields' headers. The 8 rules with `to` have a field of
their own, 17 bytes each ([forwarding.md](forwarding.md) §4).

## 8. Decisions

The user, 2026-12-24:

1. Wi-Fi stays open by default. Closing it would cut off every board at its next update.
2. A change that would refuse one's own session is on trial for 60 s.
3. An unreadable record closes everything but the console. The cost: damage to both its copies means
   a walk to the board. (Provisioning isn't such a case, §4.)
4. Incoming only. What Lua scripts may reach is a question for their permissions, not for packets.
5. Rules and answers by protocol, ICMP among them (§3.1, §3.2).

## 9. Phases

| | | Tests |
|---|---|---|
| 1 | rules and verdicts (`src/net/fw.c`) | host tests for every line of §3.2 and each verdict; a fuzzer over raw packets, IP options and bad lengths among them |
| 2 | the hook, the policies; behaviour as today, but for IP options and the limits | the real lwIP on the host: both services, ping, DHCP, answers to every kind of request the board sends, `ping`'s errors, the limits |
| 3a | `fw`, changes on trial | host tests; a board: locked out and back |
| 3b | saved rules (settings-store.md) | host tests: never saved, damaged, newer; a board: damaged, provisioned |
| 4 | a scan from outside, on a closed interface | a board against `nmap`: no answer at all |

Each part gets an independent review, for security, before it is pushed.

Cost, estimated: 6 to 8 KB of flash, under 0.5 KB of RAM. A packet costs a checksum of 20 bytes and a
walk over at most 18 connections, and the rules only if it answers nothing.

**Phase 4, run on 2026-12-24** on a Pico Plus 2 W with main 1d70ddc1: `nmap` through the tunnel, and
from Wi-Fi plain connections and datagrams, which passed a NAT router on the way.

| | From Wi-Fi | Through the tunnel |
|---|---|---|
| open, no rules | of 2069 TCP ports only 22 open | of 1025 TCP ports only 22 open; no UDP port of 7 tried |
| closed | no answer to 2069 TCP ports, 34 UDP ports, pings | no answer to SYN, ACK, FIN, UDP, any of 256 IP protocols, or echo, timestamp and netmask requests |
| closed, with rules | not tried | the allowed port open, the refused TCP and UDP ports refused, the rest silent |

- With Wi-Fi closed, the board's own ping and HTTPS were answered. SSH stayed usable from the other side
  throughout: the slowest answer to a command took 1.4 s.
- Open, many ports look filtered to a scanner too: that is the limit on refusals (§3.2).
- The Wi-Fi chip answers no pings, TCP or UDP by itself. ARP wasn't seen, because of the router.

## 10. Order

This and routing.md don't need each other until a tunnel gets the default route, which needs both.
The filter's phases 1 to 3 first: it is useful alone, and what comes after it can then be tried on a
VPN safely. Then routing.md §9.
