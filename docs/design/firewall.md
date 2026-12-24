# A filter for incoming traffic: design note

Status (2026-12-24): the design is agreed with the user (§8). Nothing is built. Wanted by the user as a
general part of the network code, for every interface. Its companion is [routing.md](routing.md).

## 1. What it is for

Who may start talking to the board, by interface and by address. Uses:

- a VPN as default route: nothing from the VPN's side may reach SSH or the web server;
- a Wi-Fi network that isn't trusted: SSH through the tunnel only;
- the web server for one network, SSH for one computer.

It is not a login: SSH keys and passwords stay as they are. Filtering what the board itself sends is
not part of this.

## 2. Why it can be small

The board forwards nothing, so there are no other hosts' connections to follow. lwIP itself knows
every connection the board opened, and takes a packet for one only if addresses, ports and
sequence numbers fit. **So the filter needs no table of connections.** It only judges what isn't an
answer:

| What comes in | What it is |
|---|---|
| TCP with SYN and without ACK | someone wants to connect |
| other TCP | belongs to a connection lwIP knows, or to none |
| ICMP echo request | a ping |
| ICMP errors | about something the board sent, or claiming so (§3.2) |
| UDP | an answer to DNS, DHCP, NTP or WireGuard: no UDP service exists |
| another IP protocol | nothing here speaks one |
| fragments, packets with IP options | dropped by lwIP already, unanswered |

The TCP services are SSH and the web server (`src/ssh/pico-sshd/server.c`, `src/httpd/httpd_tcp.c`).

## 3. Rules

    allow|drop|reject   WHAT   from ADDRESS[/LEN]|any   on INTERFACE|any

- Read in order, and the first that fits decides. Up to 16.
- If none fits, the interface's policy decides: `open` or `closed` (§3.3).
- A refusal is counted per rule and per interface. The log gets at most one line a minute.

A rule change applies to new connections. `fw close` ends the ones that the rules now refuse.

### 3.1 What a rule can name

| WHAT | |
|---|---|
| `ssh`, `http` | a service by name, so that the rule stays right when its port changes. One made later (a Lua server) registers its name and port |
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
| ICMP errors | read by `ping`, else ignored | the same | nothing | nothing |
| Other ICMP: timestamp, redirect and so on | nothing | nothing | nothing | nothing |
| UDP to a port nobody uses | "port unreachable" | the same | nothing | "port unreachable" |
| Another IP protocol | "protocol unreachable" | the same | nothing | "protocol unreachable" |

- **ICMP errors that belong to something the board sent** get in on any interface, closed ones too:
  `ping` tells "host unreachable" from silence by them. An error quotes the packet it is about. It
  belongs if that packet is from our address and from a ping or a connection that exists; others
  are dropped. lwIP's TCP doesn't act on them, so a forged one can't end a connection.
- **Redirects are never followed**, whatever the rules. A route changes by `route` or DHCP only.
- **Never an answer** to an ICMP error, to a broadcast or multicast address, or to a source that is
  none (RFC 1122 §3.2.2).
- **Answers are limited** to 10 a second for each interface, resets and errors together, echo replies
  20 a second. lwIP has no limit, and a flood of small packets with a false source would have the
  board send as many to someone else. What is over the limit is dropped and counted.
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
| the tunnel, with a default route or addresses outside its subnet | closed | must be set, or `route add` refuses |
| a kind of interface that comes later | closed | |

- An unreadable record means closed on every interface but the console, which isn't one. A board
  that can't read its rules must not open what they closed. The console and the log say so.
- `config reset` goes back to the defaults.

## 5. Not locking oneself out

A rule can cut off the very session that set it. So, as on routers:

    fw drop ssh from any on wifi
    This would refuse new SSH sessions like yours. Applied for 60 s: log in again and
    type 'fw keep', or it goes back.

- Every change that would refuse the session's own address and interface is on trial and isn't
  saved. `fw keep` is only taken from a session that began after the change, or from the console.
- When the time is up, or at a reboot, the last saved rules apply.
- The USB console is never filtered.

## 6. Where it runs

In `sos_ip4_input()` (`src/net/rxpool.c`), lwIP's hook for every IPv4 packet of every interface, in
interrupt context: after the check on source addresses (routing.md §7) and before lwIP sees the
packet. It has to:

- read the headers from wherever they lie in the buffer chain, and check every length itself, as
  lwIP hasn't yet;
- let DHCP through, whatever the rules, on interfaces that use it;
- send its own resets and ICMP errors for `reject`, from a buffer lwIP can give or not at all;
- judge each interface by where the packet came in, not by the address it is for;
- allocate nothing and call nothing that sleeps. Rules are swapped as a whole under lwIP's lock.

The rules themselves are plain C with no lwIP in it (`src/net/fw.c`): headers in, a verdict out.

## 7. Commands and settings

    fw                                  policies, rules and what they refused
    fw test ssh from 10.1.2.3 on wg     what would happen, and by which rule
    fw policy wg closed                 (root)
    fw allow ssh from 192.168.1.0/24 on wifi    (root) at the end, or 'at 2'
    fw reject udp from any on wifi      (root)
    fw drop icmp from any on wg         (root)
    fw del 2                            (root)
    fw keep | close                     (root)

Saved in the feature record: 12 bytes a rule and 2 an interface, 210 at most.

## 8. Decisions

The user, 2026-12-24:

1. Wi-Fi stays open by default. Closing it would cut off every board at its next update.
2. A change that would refuse one's own session is on trial for 60 s.
3. An unreadable record closes everything but the console. The cost: damage to that sector means a
   walk to the board.
4. Incoming only. What Lua scripts may reach is a question for their permissions, not for packets.
5. Rules and answers by protocol, ICMP among them (§3.1, §3.2).

## 9. Phases

| | | Tests |
|---|---|---|
| 1 | rules and verdicts (`src/net/fw.c`) | host tests for every line of §3.2 and each verdict; a fuzzer over raw packets |
| 2 | the hook, the policies; behaviour as today | the real lwIP on the host: both services, ping, DHCP, answers to every kind of request the board sends, `ping`'s errors, the limits |
| 3 | `fw`, saved rules, changes on trial | host tests; a board: locked out and back |
| 4 | a scan from outside, on a closed interface | a board against `nmap`: no answer at all |

Each part gets an independent review, for security, before it is pushed.

Cost, estimated: 5 to 7 KB of flash, under 0.5 KB of RAM, and for each packet a few dozen
instructions unless it opens a connection.

## 10. Order

This and routing.md don't need each other until a tunnel gets the default route, which needs both.
The filter first: it is useful alone, and what comes after it can then be tried on a VPN safely.
