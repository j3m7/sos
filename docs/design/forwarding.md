# Passing packets on between the board's own network and the joined one: design note

Status (2026-12-29): built (#1811), as an option, on in the release builds since 2027-01-01. It is stage 3 of
[access-point.md](access-point.md) §13, whose questions it answers, and needs both networks at once
([ap-and-station.md](ap-and-station.md)). The choices are in §10.

## 1. What it is for

The clients of a board's own Wi-Fi network reach the network that the board has joined, and its hosts can
answer them: a board out of the LAN's reach is on it through another board, with an address of its own.

**There is no address translation** (user, 2026-12-27). Real addresses end to end and much less code, but it
works only on a network planned for it (§2). In a hotel or on a phone's hotspot it doesn't.

## 2. What the network needs

- **A subnet of its own for each board**, one that nothing else on the network uses. The default is the same
  on every board, so forwarding is refused while the address is the default.
- **A fixed address for the board on the LAN**: a reservation in the router, or `net ip`.
- **A route back**: on the LAN's router, the board's subnet through the board's LAN address. Without it the
  clients' packets arrive, and the answers go nowhere. A host that alone is to talk to clients can have the
  route itself: `route add 192.168.7.0/24 192.168.1.20` on a SOS board.
- The router sees one direction only, since the board reaches LAN hosts directly and they answer through the
  router. A router with a strict stateful firewall may drop that; then the hosts need the route themselves.
- For the internet the router must also translate addresses for that subnet. Not every home router does it
  for a subnet that isn't its own.

## 3. The way of a packet

`fw_in()` runs in lwIP's input hook, before lwIP looks at who a packet is for. A packet for the board goes to
`fw_decide()` as before. Any other was dropped there; with forwarding on it may pass if all of this holds
(`between()`, `fw_in.c`):

- it came in on `ap` or `wifi`, and its way out (`route_out_find()`) is the other one. Never the tunnel, in
  neither direction, also when the tunnel is the default route; never back out where it came from;
- its source is one that this interface may have, and the way back to it is this interface: from `ap` only the
  board's subnet there. With the tunnel as the default route nothing from the internet passes, so no error of
  lwIP's about it can go into the tunnel;
- its destination is no address of the board's on any interface, no broadcast address of any of its networks,
  and not loopback, link-local, multicast or above;
- it isn't UDP to a DHCP port;
- it wasn't sent to everybody on the link.

Then the judge of §4 decides. Only the packet it let through is marked, and lwIP's own hook
(`sos_ip4_canforward()`) refuses every other. The route hook takes a source that isn't the board's only for
that packet and for the error lwIP may send about it.

## 4. The judge

`fw_pass()` (`fw_pass.c`) is pure code with a clock and a table given to it. It never looks at the board's own
sockets, and the board's own rules say nothing about it.

**Without rules:** what clients begin passes, and from the LAN only what answers it.

| | From `ap` | From `wifi` |
|---|---|---|
| TCP that opens a connection (SYN without ACK) | passes | dropped |
| other TCP with ACK or RST | passes | passes |
| TCP with neither | dropped | dropped |
| UDP | passes | answers only |
| ping | passes | dropped |
| echo reply | answers only | answers only |
| ICMP unreachable, time exceeded | about something that passed | the same |
| other ICMP, other protocols, fragments, IP options | dropped | dropped |

- **TCP has no table.** A LAN host can so find out which clients are up (an ACK gets a reset), and could
  end a connection whose sequence numbers it guesses. It can't open one.
- **A new rule doesn't end TCP connections that are running**, for the same reason.
- **UDP and pings have a table of flows**: 48, of which one address gets 16, each for 120 s after its last packet.
  A full table loses the oldest. A client that takes several addresses can fill it: others then lose answers, no
  more. The side that began is judged by the rules at each packet, and any change of rules empties the table, so
  that it counts at once.
- **An error must quote** a packet of the host it is for. For UDP and pings that flow must be in the table.
- **Refusals and "time exceeded"** count against the filter's limit of 10 a second for each interface.
- A packet that arrives with a time to live of 0 is dropped: lwIP would count on from 255.

**Rules** get a destination:

    fw allow tcp 22 from 192.168.1.5 to 192.168.7.12 on wifi
    fw drop udp to any on ap

- A rule with `to` is only about what passes through, one without it only about the board itself. `to any` is
  every host.
- What: `tcp`, `udp`, with a port or without, `ping`, `any`. The services by name are the board's own.
- They come after the board's own rules in the list, and have 8 places of their own. They are saved in a list of
  their own (tag 24, optional), so that older firmware reads the board's own rules as before, and may add to them:
  with shared places the two lists might not fit together later, and the board would close.
- `fw` counts what the filter let through (lwIP may still drop one, for want of a hardware address, say), and what
  was dropped is in the interface's counters.

## 5. DHCP

The board names itself as the router (option 3) only while it forwards. Else clients would send everything to
a board that drops it.

## 6. DNS

The board's server answers for its own names as before. What it would refuse it passes to the joined network's
servers (`dns_relay.c`): the clients know no other server, and only the board knows both.

- To all of the servers at once; the first good answer ("no such name" is one) goes back as it came.
- Only while Wi-Fi is the default route: with the tunnel there, the LAN's servers aren't to see the names.
  Then it refuses as without forwarding.
- 16 questions wait at most, 6 of one address, 5 s each. Each has a random number of its own, the socket has a
  random port for as long as somebody waits, and an answer must come from a server that was asked, with the
  same question. The same question again keeps its number, as the first answer may be on its way.
- UDP only, no cache. Of a client that takes long answers (EDNS) the size is cut to 1,232 bytes, as the filter drops
  fragments. A longer answer comes back cut, and TCP to the board's port 53 isn't there. A client that needs more can ask the LAN's server itself.
- Names under the board's own ending never go out. So where the LAN uses `home.arpa` too, clients don't find its
  hosts by those names: give one of the two another ending (`wifi ap set domain`).
- LAN hosts can't ask the board for its clients' names. Left out.

## 7. What lwIP needed

- **Checksums.** lwIP 2.2.1's `ip4_forward()` clears the IP, TCP, UDP and ICMP checksums of what it passes on
  exactly where software makes them, and keeps them where the hardware does. Everything would have been
  thrown away at the other end. Fixed in SOS's patch of `ip4.c`.
- **The receive pool.** A packet whose next hop's hardware address isn't known waits in lwIP. It is copied, so
  that it doesn't hold a buffer of the pool, and only up to 256 bytes: a larger one is dropped after asking
  for the address (`may_wait()`, `rxpool.c`). Four addresses at a time are asked for each way: each takes a place
  in lwIP's table of 20, and somebody who tries every address would push out the hosts that are known. While that goes on, packets to
  other hosts whose address isn't known yet are dropped.
- `IP_FORWARD_ALLOW_TX_ON_RX_NETIF` stays 0, and so does `IP_FRAG`: both sides have an MTU of 1,500.

## 8. Option and setting

- **`SOS_FEATURE_FORWARD`**, on in the release presets and off elsewhere, needs `SOS_FEATURE_AP`. Without it `IP_FORWARD` is 0, and none of
  this is in the image.
- **`wifi ap set forward on|off`**, off by default, from the network's next start on. It works with `join on`
  only. Refused while the address is one that boards have by default, typed in or not, and it can't become one while
  forwarding is on.
- The setting and the rules are in the settings record of every build. One without the option keeps them and
  passes nothing.

## 9. Tests

Host tests: the judge alone (`test_fw_pass.c`) and with a fuzzer that keeps a table which forgets nothing; the
way through real lwIP, both directions, everything that must not pass, and the checksums (`test_fw_in.c`); the
router option, DNS and packets that wait for an address (`test_ap_dhcp.c`); rules and settings.

On boards, 2026-12-29, three of them: one forwards, one is its client (a Pico 2 W), one is a host in the LAN that
has the route back itself. First a Pico Plus 2 W forwarded, then a Pico 2 W, with the same results where nothing
else is said:

| Case | Result |
|---|---|
| Forwarding off, both ends with a route through the board | no ping or SSH passes, in neither direction |
| Client to the host | 10 of 10 pings, SSH |
| Host to the client, without a rule | no ping, no SSH |
| `allow tcp 22 from HOST to CLIENT on wifi`; then `allow ping to any on wifi` | SSH and still no ping; then pings too |
| `drop`, `reject tcp 22 to any on ap` | the client's SSH gives up after 6 s; is refused at once |
| Client to the board's LAN address, host to its address on `ap` | nothing |
| Client to the LAN's router, which has no route back | no answer |
| Names from outside; a name that isn't there | found; "failed" at once |
| Restart of the board | the rules and the setting are back, and so is the client |
| Own network with WPA3, the LAN with WPA2 | the client reaches the host |
| 4 MB from the host's web server to the client, on the Pico 2 W | 107 to 119 KB/s through the board (4 times), 146 to 158 straight over the LAN (3 times); as many bytes as were sent, no pool ran short |
| Core 0's stack | 4.8 of 8 KB at most |

With WPA3 on the own network of the Pico 2 W, pings through it were lost in two runs: 5 of 10 in one, and in the
other 2 of the first 20, none of the next 40. In the second the client's Wi-Fi link dropped at about that time, 26 s
after it had joined, and was back 4 s later. The first run didn't keep the client's log. The Pico Plus 2 W lost none
of 10.

Not run: UDP other than DNS, "time exceeded", the tunnel beside it, and a change of rules under load (host tests have
those); clients on the internet, which takes a route in the router; phones and laptops; speed with the Pico Plus 2 W
forwarding.

## 10. Choices

The user decided: no address translation (2026-12-27). The rest was chosen while building it, 2026-12-29:

| | Chosen | Not chosen |
|---|---|---|
| 1 | an option of its own, off by default | part of `SOS_FEATURE_AP` |
| 2 | clients reach the LAN without a rule; the LAN reaches clients only by rule | closed both ways until a rule opens it |
| 3 | a small table for UDP and pings, none for TCP | rules only; a table of all connections |
| 4 | `to` in the rules of `fw` | a command of its own |
| 5 | the board passes clients' DNS questions on | DHCP names the LAN's server beside the board |
| 6 | nothing to or from the tunnel | clients through the tunnel |
