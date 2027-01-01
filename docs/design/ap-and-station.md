# The board's own network and a joined one at once: design note

Status (2026-12-29): built (#1810), all three steps of §9, with the board run's results. The chip was tried
the same day and does both at once (§2). It is stage 2 of
[access-point.md](access-point.md) §13, and builds on what that note describes. The user's decisions are in
§10.

## 1. What it is for

Today a board either joins a network or runs its own ([access-point.md](access-point.md) §6). With both:

- boards on a bench or in the field reach each other by name through one of them, which keeps its clock,
  mail, updates and tunnel through the network it has joined;
- a board can be reached from the LAN and from its own network;
- it is what forwarding ([forwarding.md](forwarding.md)) needs first.

**Nothing passes between the two networks** unless forwarding is built in and on. Each interface takes only its own
address. A client reaches the board and the other clients, not the LAN or the internet; the LAN reaches the
board, not the clients.

## 2. One radio: what the driver does, and what the chip did

The CYW43439 has one 2.4 GHz radio, so both networks are on one channel, the joined network's. The driver
turns the mode on at every start (`apsta`, `cyw43_ll_wifi_on()`), and SOS has the station enabled beside the
access point already. These come from reading the driver (SDK 2.3.1) and SOS:

- **`cyw43_ll_wifi_ap_init()` sets the channel on the station's interface** (`WLC_SET_CHANNEL`) and ignores
  the answer. With a network joined, a channel other than its own must never be asked for.
- **It sets `ampdu_ba_wsize` to 2 on the station's interface**, where `cyw43_ll_wifi_on()` and every join
  set 8. It made no difference to the joined network's speed (below), so SOS leaves it alone.
- **The driver applies most of the chip's events to the station's join state,** whichever interface they are
  for (`cyw43_cb_process_async_event()`, `cyw43_ctrl.c`); only the link events look. With the station idle
  that does no harm. Now it would (§5).
- **Both netifs have the same hardware address** in lwIP (`cyw43_wifi_get_mac()` ignores the interface).
  They are separate networks, so that is fine.

**Tried on boards, 2026-12-29:** a small program from RAM, outside SOS, with the same SDK and driver. dev-1
(Pico 2 W) ran both networks, dev-2 (Pico 2 W) was the client, the network joined was a home mesh with WPA2
on channel 4. A ping every 50 ms each way.

| | |
|---|---|
| joined, then the access point started on the same channel | both carry traffic: 238 of 240 pings on the joined side, all on the other |
| the access point on channel 10, 1 or 8 with a client, then the station joins on channel 4 | **the chip moves the access point by itself and the client stays**, gap 1.2 to 1.3 s with WPA2 (3 of 3), 1.5 s with WPA3 (1 of 1) |
| the station leaves and joins again, the client pinging | the client stays, gap 0.3 to 1.3 s, 5 of 5, WPA2 and WPA3 (in one of them the station wasn't back after 20 s). It gets event 80 (a channel switch) while the station looks for its network. In an earlier run a WPA3 client stopped getting answers before the station left (3 of 16 pings) and stayed out through two of these; it had come back after a refused try, and the cause isn't known |
| a scan of all channels | 0.65 s, gap 0.17 s on both sides |
| a join by name that finds nothing | gap 0.17 s |
| the access point (WPA2) stopped and started, the station joined | the station stays, gap 0.34 s, of which 0.3 s is the program's own pause; the client is back after 2.2 s, 3 of 3 |
| `maxassoc` with a network joined | 10, as alone |
| power saving (PM2), a ping every 1.1 s so that the radio sleeps in between, 15 s each: on neither, either and both boards | the client lost none, 14 of 14 each time; the round trip from the board to the router went from 6 to about 40 ms with it on, and one ping of 14 was lost there in two of the four |
| TCP over the joined network, `ampdu_ba_wsize` 2 and 8 in turn, 8 times each | medians 1,108 and 1,067 KB/s from the board, 1,060 and 1,078 to it: no difference |
| `WLC_GET_CHANNEL` during a scan | the hardware channel strays, the target channel doesn't |
| WPA3 on both sides with different passphrases, either one first | each takes its own and refuses the other's and a wrong one |
| WPA3 clients that leave and come back, retrying as SOS does | all in, after 1.6 to 15 s. Longer than 4 s: 6 of 18 with a network joined, 3 of 18 with the access point alone, too few to tell apart |
| the same with one try each | often refused, and in at the next try or the one after. With the access point alone and with a network joined the same, 4 of 8 each, whether the client left first or its chip was just reset. So it isn't the joined network; why WPA3 alone refuses a client that comes back isn't known (access-point.md §3.3 has it for transition mode) |
| two boards that each join the other's network | the second one never gets in: 4 of 4 combinations of WPA2 and WPA3 with one try, and with WPA2 20 tries in 25 s, twice. The cause wasn't looked for |

All but the power saving row ran with power saving off, SOS's default.

Not tried: a router that changes its channel while the board is joined; a client on a WPA3 access point
while the station is on a WPA3 network (the passphrases were tried with the station just gone from it, as
that takes a third board; it is in the board run of §9); a Pico Plus 2 W; clients that aren't SOS boards;
the driver without the event filter of §5, which the program had. The mesh also offers WPA3, and the program
didn't get in with it in 40 s, with no access point running; what SOS does there is a question of its own.

## 3. The setting

**`wifi ap set join on|off`**, off by default: with the access point on, does the board join its saved
networks too? Like the other settings of `wifi ap` it is saved and applied at the next start.

- **Off is today's behaviour**, and right for a board in the field: with no saved network in reach it would
  look for one for ever, on the radio its clients use, at 0.2 s a time.
- A field of its own in the network record, tag 22 with `SETREC_TAG_OPTIONAL`, in every build. Not a third
  value of `ap_on`: firmware from before would find the value out of range.
- **Firmware from before ignores the field** and runs the access point alone, so a board that goes back to
  it leaves the LAN. The console, or the board's own network, is the way in then. Accepted while only
  development boards run SOS.
- `wifi ap on` and `off` stay console only: they open a network, or end the sessions on it. With `join on`
  they don't call `wifi_reconnect()` as today, so the station stays joined and sessions from the LAN go on;
  their messages say so.

In the code, `wifi_ap_on()` answers two questions today, and they part:

| Question | Asked by |
|---|---|
| does the board run its network? `wifi_ap_on()` | `wifi_ap_poll()`, `wifi ap`, an update's trial |
| is the station to stay quiet? `wifi_ap_alone()`: on, and `join` off | `begin_attempt()`, `wifi_names_start()`, `wifi_scan_start()`, `wifi_state()`, `wifi_counts()`, `wifi connect`, the "no network configured" message, `timesync_network_possible()` in `src/main.c` (or the clock would count as checked before the network had its chance) |

## 4. Who sets the channel, and when

**The joined network does, and the chip sees to it.** When the station joins on another channel the chip
takes the access point along, and its clients stay (§2). SOS restarts nothing for that.

**The station goes first at boot,** so that the usual start costs nobody even that gap:

1. At boot, and after `wifi ap on`, the access point waits until the station is connected (about 5 s as a
   rule), or its first round of saved networks has failed. After 25 s it waits only for a scan or a join under way to end (so about 33 s from power-on with one saved network that isn't there, as a try for it takes 30 s), and for a scan 60 s at most: the driver takes one that the chip never took for running for ever.
2. Connected: it starts on the joined network's channel, read from the chip (`WLC_GET_CHANNEL`).
3. Not connected: it starts on its own channel (`wifi ap set channel`), as today, and the station goes on
   looking. If the board is to choose the channel it scans first ([access-point.md](access-point.md) §9), and
   then asks for its turn again, as the station may have begun to join meanwhile. When it starts again by
   itself it stays on the channel it was on, also if that was the joined network's.

**It never starts during a scan or a join:** the driver sets the channel on the station's interface at the
start, and a station that waits for its keys or its address is on one already, though `wifi_up()` is false.
So the access point starts only with the station connected (`W_UP`) or idle between two attempts (`W_WAIT`,
`W_OFF`), no scan running (`cyw43_wifi_scan_active()`: a scan of root's or a script's comes in any state),
and no new attempt or scan begins while it is starting. The channel is read right before the start, after
the key is worked out.

**The channel shown** by `wifi ap` is the chip's target channel, read with each look at the client list,
with "the joined network's" beside it. The hardware channel strays during a scan. A saved channel then waits
for a start without a network.

**A channel the country doesn't allow** (12 or 13, `ap_conf_channel()`): with the joined network there, the
access point doesn't start and says why. If the chip takes it there later, SOS stops it at the next look at
the channel, which comes after each connection and every 30 s. The joined network stays.

**The station works as on any board.** Its rounds, joins by name, the second scan and the move to a stronger
access point stay as they are, and hidden networks are found. What was measured of it cost the clients 0.2
to 1.5 s; the move itself, and a join by name repeated for 30 s, are part of the board run (§9). `wifi
scan`, Tab's completion of network names and a script's scan work. `wifi connect`, `set`, `add` and `remove`
leave the access point up.

**WPA3 on both at once** is offered, as the passphrases are kept apart. If the board run shows that a client
doesn't get in with WPA3 while the station is on a WPA3 network, the access point is WPA2 only then: `wifi
ap` says so, and a saved `wpa3` doesn't start, never something weaker than was chosen.

**What still restarts the access point by itself** is an address that collides (§6), and the driver starting
the chip again. Such a restart changes the address and nothing else: what root has set since (`wifi ap set`,
`key new`) waits for a start that root asks for, as `wifi ap` says. Otherwise a new lease would put a new
passphrase on the air unannounced, and with WPA3, where the chip takes that only after a reboot, the network
wouldn't come back at all. So the running name, passphrase and security are kept, the passphrase as a secret
in RAM that is wiped when the network stops for good. That holds for a restart that follows at once. A
network that is down because it couldn't start (its address overlaps, no memory) reads the saved settings at
each new try, as today (`begin()`, `src/net/wifi_ap.c`), so that `wifi ap set address` is a remedy.

## 5. Keeping the two apart in the driver

- **Events for the access point's interface don't reach the station's state.** SOS wraps
  `cyw43_cb_process_async_event()` already (`src/net/wifi.c`). The wrapper passes on, for `CYW43_ITF_AP`,
  only the link events, and handles its own (a client that associates again); the rest stops there. A client
  that comes or goes must not change whether the board counts as joined. A host test feeds it every event
  type for both interfaces. This can go in now: with the station idle it changes nothing.
- **A restart leaves both networks.** `wifi_leave_for_restart()` returns after stopping the access point
  today; it has to leave the joined network too, or its access point refuses the board after the restart
  (`src/net/README.md`, "Leaving before a restart").
- **The chip's own new login after 12 hours** (WPA3) stays on the channel; the access point keeps running.
- **If the driver starts the chip again** both netifs go. Each side notices by itself already; the order of
  §4 holds again.
- **ARP:** lwIP's table has 10 entries (`ARP_TABLE_SIZE`'s default) for both networks together. Nine clients
  and a router fill it, and then entries push each other out. 20 with `SOS_FEATURE_AP`, some 200 bytes.

## 6. Addresses that collide

Every board's network has `192.168.4.1/24` by default. Some home routers use that subnet, and so does every
other SOS board: **a board that joins another's network and runs its own always collides** with the
defaults. The joined network's address comes from outside and can't be chosen; the board's own can.

- **Address left at the default:** the board takes the first of these that is free: `192.168.4.1/24`,
  `172.22.4.1/24`, `10.214.4.1/24`. One in each private range, so that one network, however wide, takes only
  one of them. `wifi ap` and the log show which, and `wifi ap` doesn't call it a change that waits for the
  next start. None free: the access point doesn't start, and says why. Free means that it overlaps none of:
  - the joined network's subnet, and the tunnel's;
  - a static route other than the default, or a network the tunnel's peer is allowed (`wg_allowed`),
    prefixes of /1 and shorter aside: the connected `/24` would win over a wider route and take its traffic.
    An `unreachable` route has none to lose and doesn't count;
  - the DNS servers in use, which may be outside the joined network's subnet.
- **Address set by root:** it isn't changed behind root's back. The access point doesn't start while it
  overlaps the joined network's or the tunnel's subnet, and says so with the remedy (`wifi ap set address`),
  as with the tunnel today.
- **Checked** when the access point starts and, with `join on`, whenever the station's address or netmask
  changes: a new lease, another network, `net ip`; and whenever the tunnel's address, the routes or the DNS
  servers change. If they overlap then, the board's network stops at once and starts again by the rules
  above, its clients with new addresses. The joined network never yields: it may be how root is connected.
  The tunnel is off while it overlaps `ap` (`place()`, `src/net/wg_if.c`), and comes up when `ap` has moved.
  With `join off` a running network stays as it is, and the tunnel off: root may be connected through it,
  and has no other way in.
- Until the main loop gets there both interfaces have the subnet. No packet crosses over: an answer leaves
  by the interface that has its source address, and a source is taken only from where its route leads
  (`route_source_ok()`).

## 7. Routes, filter, names

**Routes and filter need no change.** The table and the filter know `ap` with its own policy, rules and
connected route. The station has the default route, broadcast and multicast; `ap` has no gateway. Tests with
both live are added (§9).

**`ap` doesn't become a route target.** The first sketch of this stage had it. A route into `ap` would lead
to networks behind a client, and the filter refuses their packets: "no routers are behind its clients"
(`route_source_ok()`). It would be a route with no way back, so it is left out until something needs it.

**DNS servers:** `dns_servers_off()` holds while the access point is up and no network is joined. With a
network joined lwIP has that network's servers, or the tunnel's, as on any board.

**Names.** The board's own lookups ask the table of clients first (`sos_dns_local()`), for `NAME` and
`NAME.home.arpa`. With a LAN beside it that is wrong: a client picks its own name, so one that calls itself
`nas` would take the place of the LAN's `nas` in everything the board does. So:

- **the zone stays `home.arpa`** (user, 2026-12-29). It is meant for home networks (RFC 8375), so a joined
  network may use it as well, and a client could then take the full name of a host there, for the board's
  own lookups only. Accepted for the default; `wifi ap set domain` sets another (#1879,
  [access-point.md](access-point.md) §8);
- **while a network is joined, the board's own lookups take only full names from the table**: `ssh
  dev-1.home.arpa`. A bare name goes to the joined network's servers. With no network joined, `join` on or
  off, bare names work as today, and lwIP has no servers: the last lease's would only make a lookup wait;
- the DNS server itself answers as before, for its own network and only that: REFUSED for the rest. Only
  with forwarding on does it pass other questions on ([forwarding.md](forwarding.md) §6).

## 8. What waits for a network

| | With both |
|---|---|
| SSH, the LED, `ping`, scripts | `wifi_network()`, as today: either is enough |
| time sync, NTS, the tunnel, its lookups | `wifi_up()`, as today |
| an update's trial | below |
| health check `wifi` | the station, as on a board without an access point; `wifi-ap` is the board's own network's |

**An update's trial** takes any network for joined today (`wifi_network()`, `src/core/updrun.c`). With both,
an update that can't join any more would be kept, and a board that root reaches over the LAN would be gone.
Asking for the joined network always is wrong too: a board in the field would never keep an update. So with
`join on` the record made before the restart (`UPDTRIAL_HAD_WIFI`) says whether the board **was joined**,
not whether a network is saved, and if it was, the trial waits for `wifi_up()`.

**Memory:** the setting, the state of §4 and the ARP entries, under 0.5 KB. No new sockets.

## 9. Steps and tests

| | Step | Tests |
|---|---|---|
| 1 | The trial of §2: done, 2026-12-29 | the results are in §2; §4 follows them |
| 2 | Groundwork, useful without the rest (done, 2026-12-29): events kept apart (§5), a restart leaves both, `wifi_ap_alone()`, choosing an address (§6), full names (§7) | host tests: every event type for both interfaces; the choice of an address against networks and tunnels of every width; names with a network joined and without |
| 3 | `wifi ap set join` (done, 2026-12-29), the order and the channel (§4), the check on addresses while running, DNS servers, the update's trial, full names also during the second scan after a join (`W_VERIFY`, where `wifi_up()` is false) | host tests: the order as pure code with a clock and a chip of its own (joined in time, late, never, lost); filter and routes with both live, nothing from one side reaching the other's address; the trial's cases. On a board: below |

Board run for step 3, minutes not hours: SSH from the LAN and from a client at the same time; nothing passes
between the networks (a client and a LAN host each get a route to the other's subnet through the board, or
no packet would come to it; `fw`'s counters show the drops); the joined network taken away and brought back,
a client that stays through it; the board joined to a WPA3 network with a WPA3 client on its own (three
boards); a saved network that isn't there, for a minute, with a client; a board that joins another board's
network with the defaults on both, and a new passphrase waiting: the old one still gets in after the address
has moved; restart, and both are back.

Done on 2026-12-29 with two Pico 2 Ws, one with both networks and one as its client:

| Case | Result |
|---|---|
| SSH from the LAN and from the client | both get in |
| The client, with a route to the LAN through the board | no answer from the board's LAN address or the router; `fw` counts 6 packets dropped on `ap` |
| A host in the LAN, with a route to the board's network through the board | no answer to pings or SSH from the board's own address there (no client was in it: that takes a third board); `fw` counts 9 packets dropped on `wifi` |
| The board joins its LAN again; `wifi scan` | the client gets 19 of 20 and 8 of 8 replies |
| The saved network isn't there, for a minute | the client gets 60 of 60 replies |
| The LAN comes later: channel 6 to 4 | 23 of 25 replies, never 2 lost in a row |
| Restart with the LAN there | the board's network is up 0.3 s after the join in the first run; a WPA2 client is back in about 3 s, a WPA3 client in about 12 s |
| Restart without the LAN | the board's network is up 33 s after power-on |
| A board with the defaults joins another's network | its own moves to 172.22.4.1; after a restart both are back, with that address |
| A new passphrase waits, and a route makes the address move | the client gets back in with the old passphrase, and has an address of the new network |
| The same with an address that root set | its own stays off and `wifi ap` says why; the join stays |
| `join off` while both run | from the next `wifi ap on`; then the board has no address or route on the LAN |

A board that joined with WPA3 doesn't come back when the network is set to WPA2 only: that is how a client
is meant to act ([README.md](../../src/net/README.md), "WPA2 or WPA3").

Two things were seen once each and not explained. In the `join off` case, one SSH attempt from the LAN was
answered right after the board had left it; 36 more, the same steps among them, were not. And while the board
joined the LAN with its own network up, the chip left one request of the driver unanswered (`do_ioctl(2, 263,
16): timeout`); it was connected 2 s later.

WPA3 on both networks at once, the same day with three boards: a Pico Plus 2 W joined one Pico 2 W's network with
WPA3 and had the other as a WPA3 client on its own. The board got as far as the login of the network it had
joined, and the client as far as the board's, also after the client joined anew, after the board joined anew, and
after its restart. A host in the LAN that reaches for a client that is there, with forwarding off, gets no answer
([forwarding.md](forwarding.md) §9).

Not run: a router that changes its channel;
phones and laptops.

No soak is planned.

Left out: the station and the access point on different channels (the chip has one radio); joining 5 GHz
networks (the radio has none); two boards that each join the other's network (the second doesn't get in,
§2); forwarding, which has a note of its own ([forwarding.md](forwarding.md)).

## 10. Decisions

All six are decided as proposed (user, 2026-12-29). For 4, #1879 is to make the zone a setting.

| | Decided | Not chosen |
|---|---|---|
| 1 | `join` is off by default: turning the access point on means that alone, as today | on by default: both whenever a network is saved |
| 2 | the access point follows the joined network's channel, and its clients have a gap: 1.2 to 1.5 s, without dropping, as the trial showed later | join only networks on the access point's channel, and mostly none |
| 3 | an address left at the default moves out of the way by itself; one that root set doesn't | never by itself: root sets another |
| 4 | zone `home.arpa`, as today; with a network joined, the board's own lookups need the full name | bare names go to the LAN first, then to the clients: shorter to type, but a name missing on the LAN falls to whoever claims it |
| 5 | no route target `ap` until something needs it | build it now, for later |
| 6 | an update must join again only if the board was joined before it | either network is enough, as today |
