# A filter for incoming traffic: design note

Status (2026-12-24): the design is agreed with the user (§8) and was reviewed against the code.
Nothing is built. It is a general part of the network code, for every interface. Its companion is
[routing.md](routing.md).

## 1. What it is for

Who may start talking to the board, by interface and by address. Uses:

- a VPN as default route: nothing from the VPN's side may reach SSH or the web server;
- a Wi-Fi network that isn't trusted: SSH through the tunnel only;
- the web server for one network, SSH for one computer.

It is not a login: SSH keys and passwords stay as they are. Filtering what the board itself sends is
not part of this.

## 2. Why it can be small

The board forwards nothing, so there are no other hosts' connections to follow, and lwIP already keeps
a list of the board's own sockets (its PCBs). **So the filter needs no table of its own.** It looks
in lwIP's lists for what answers the board, and judges the rest by the rules:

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
There are no UDP services.

## 3. Rules

    allow|drop|reject   WHAT   from ADDRESS[/LEN]|any   on INTERFACE|any

- Read in order, and the first that fits decides. Up to 16.
- If none fits, the interface's policy decides: `open` or `closed` (§3.3).
- A refusal is counted per rule and per interface. The log gets at most one line a minute.

A rule change applies to new connections. `fw close` ends the ones that the rules now refuse.

### 3.1 What a rule can name

| WHAT | |
|---|---|
| `ssh`, `http` | a service by name, so that the rule stays right when its port changes |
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
| the tunnel, with a default route or addresses outside its subnet | closed | `route add` wants it set by hand, open or closed: `fw policy wg closed` |
| a kind of interface that comes later | closed | |

- **Before the settings are read**, every interface is closed. They are read after `featstore_init()`
  and before Wi-Fi starts.
- **Settings that can't be read mean closed** on every interface, for whatever reason: damage, no
  memory, a newer format. A board that can't read its rules must not open what they closed. The
  console isn't an interface and stays. The console, the log and `fw` say so. A lack of memory is
  tried again. A newer format lasts until newer firmware is back or until `config reset`, as nothing
  may be saved over it. The rest lasts until root types `fw reset` at the console.
- **Damage has to be told from "nothing saved".** Today `featrec_load()` takes a damaged slot for an
  empty one, as a save cut by a power failure looks the same, and goes on with the other slot, which
  is older, or with none. So:
  - a change to rules, policies or routes is saved twice, into both slots. One damaged slot then
    changes nothing, whichever it is. (After a save that was cut only one slot has the newest rules,
    until the next save.);
  - with neither slot whole, it is damage, and closed, if **slot 1** has something in it, and else the
    defaults. A first save writes slot 0 only, and so does the save that replaces a damaged record,
    so a power cut in either leaves slot 1 telling which it was. `featrec_erase()` has to erase slot
    1 first.
- **Another feature's save must not end that.** Rules, routes and the tunnel's settings share the
  feature record, and `featstore_change()` replaces one that will never open, so `httpd on` would
  leave a record without rules, and the board open at the next boot. A record made that way gets a
  field, `FEATREC_NET_LOST`, that means the same as unreadable. `fw reset` and `route reset` each
  clear their half of it.
- **A new owner has the defaults.** Provisioning and a first `setup` make a new owner, whose secret
  doesn't open the old record, and a routine step mustn't close the board to the network. So whatever
  makes a new owner erases the feature record first: in `save_with_owner()` (`src/core/settings.c`),
  before the secret is made. After a power cut between the two it runs again. This also covers a
  `config reset` that was cut halfway, and whatever else the flash held there before SOS.
  `featstore_init()` has to move before `settings_init()` for it, or `featstore_erase()` does
  nothing. Only who has the console or can write the flash can make a new owner.
- `config reset` goes back to the defaults, for the rules in use too.

## 5. Not locking oneself out

A rule can cut off the very session that set it. So, as on routers:

    fw drop ssh from any on wifi
    This would refuse new SSH sessions like yours. Applied for 60 s: log in again and
    type 'fw keep', or it goes back.

- Every change that would refuse the session's own address and interface is on trial and isn't
  saved. `fw keep` is only taken from a session that began after the change, or from the console.
- While a change is on trial, other changes to the rules are refused: saving one would save them all.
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

    fw                                  policies, rules and what they refused
    fw test ssh from 10.1.2.3 on wg     what would happen, and by which rule
    fw policy wg closed                 (root)
    fw allow ssh from 192.168.1.0/24 on wifi    (root) at the end, or 'at 2'
    fw reject udp from any on wifi      (root)
    fw drop icmp from any on wg         (root)
    fw del 2                            (root)
    fw keep | close | reset             (root)

Saved in the feature record: `FEATREC_FW_RULES`, 16 of 12 bytes, and `FEATREC_FW_POLICY`, 2 bytes for
each of up to 4 interfaces; 208 bytes with the fields' headers. `FEATREC_NET_LOST` (§4) is 5 more.

## 8. Decisions

The user, 2026-12-24:

1. Wi-Fi stays open by default. Closing it would cut off every board at its next update.
2. A change that would refuse one's own session is on trial for 60 s.
3. An unreadable record closes everything but the console. The cost: damage to both its sectors means
   a walk to the board. (Provisioning isn't such a case, §4.)
4. Incoming only. What Lua scripts may reach is a question for their permissions, not for packets.
5. Rules and answers by protocol, ICMP among them (§3.1, §3.2).

## 9. Phases

| | | Tests |
|---|---|---|
| 1 | rules and verdicts (`src/net/fw.c`) | host tests for every line of §3.2 and each verdict; a fuzzer over raw packets, IP options and bad lengths among them |
| 2 | the hook, the policies; behaviour as today, but for IP options and the limits | the real lwIP on the host: both services, ping, DHCP, answers to every kind of request the board sends, `ping`'s errors, the limits |
| 3 | `fw`, saved rules, changes on trial, the lost and the damaged record, provisioning | host tests, with a power cut after every write; a board: locked out and back, provisioned |
| 4 | a scan from outside, on a closed interface | a board against `nmap`: no answer at all |

Each part gets an independent review, for security, before it is pushed.

Cost, estimated: 6 to 8 KB of flash, under 0.5 KB of RAM. A packet costs a checksum of 20 bytes and a
walk over at most 18 connections, and the rules only if it answers nothing.

Not known yet: whether the Wi-Fi chip's own firmware answers anything (ARP or others). Phase 4 shows.

## 10. Order

This and routing.md don't need each other until a tunnel gets the default route, which needs both.
The filter's phases 1 to 3 first: it is useful alone, and what comes after it can then be tried on a
VPN safely. Then routing.md §9.
