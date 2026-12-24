# A filter for incoming traffic: design note

Status (2026-12-24): draft for the user's decisions (§8). Nothing is built. Wanted by the user as a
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
| UDP | an answer to DNS, DHCP, NTP or WireGuard: no UDP service exists |
| anything else | fragments and packets with IP options are dropped by lwIP already |

The TCP services are SSH and the web server (`src/ssh/pico-sshd/server.c`, `src/httpd/httpd_tcp.c`).

## 3. Rules

    allow|deny   SERVICE   from ADDRESS[/LEN]|any   on INTERFACE|any

- SERVICE: `ssh`, `http`, `ping`, or `any`. Names, not ports, so that a rule stays right when a port
  changes. A service made later (a Lua server) registers its name and port.
- Read in order, and the first that fits decides. Up to 16.
- If none fits, the interface's policy decides: `open` or `closed`.
- **Closed also means silent.** On a closed interface a refused packet gets no answer, and neither
  does TCP that belongs to no connection or UDP to a port nobody uses; lwIP would answer with a
  reset or an ICMP error, and so say that a host is there. On an open one lwIP answers as today.
- A refusal is counted per rule and per interface. The log gets at most one line a minute.

A rule change applies to new connections. `fw close` ends the ones that the rules now refuse.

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

    fw deny ssh from any on wifi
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
- judge each interface by where the packet came in, not by the address it is for;
- allocate nothing and call nothing that sleeps. Rules are swapped as a whole under lwIP's lock.

The rules themselves are plain C with no lwIP in it (`src/net/fw.c`): headers in, a verdict out.

## 7. Commands and settings

    fw                                  policies, rules and what they refused
    fw test ssh from 10.1.2.3 on wg     what would happen, and by which rule
    fw policy wg closed                 (root)
    fw allow ssh from 192.168.1.0/24 on wifi    (root) at the end, or 'at 2'
    fw del 2                            (root)
    fw keep | close                     (root)

Saved in the feature record: 8 bytes a rule and 2 an interface, 140 at most.

## 8. Decisions wanted

1. **Wi-Fi stays open by default.** Recommended: yes. Closing it would cut off every board at its
   next update.
2. **Change on trial for 60 s** when it would refuse one's own session. Recommended: yes.
3. **An unreadable record closes everything but the console.** Recommended: yes. The cost: damage to
   that sector means a walk to the board.
4. **Incoming only.** Recommended: yes. What Lua scripts may reach is a question for their
   permissions, not for packets.

## 9. Phases

| | | Tests |
|---|---|---|
| 1 | rules and verdicts (`src/net/fw.c`) | host tests for every kind of packet; a fuzzer over raw packets |
| 2 | the hook, the policies; behaviour as today | the real lwIP on the host: both services, ping, DHCP, answers to every kind of request the board sends |
| 3 | `fw`, saved rules, changes on trial | host tests; a board: locked out and back |
| 4 | a scan from outside, on a closed interface | a board against `nmap`: no answer at all |

Each part gets an independent review, for security, before it is pushed.

Cost, estimated: 4 to 5 KB of flash, under 0.5 KB of RAM, and for each packet a few dozen
instructions unless it opens a connection.

## 10. Order

This and routing.md don't need each other until a tunnel gets the default route, which needs both.
The filter first: it is useful alone, and what comes after it can then be tried on a VPN safely.
