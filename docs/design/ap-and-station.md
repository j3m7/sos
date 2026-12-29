# The board's own network and a joined one at once: design note

Status (2026-12-29): a design, nothing built (#1810). It is stage 2 of [access-point.md](access-point.md)
§13, and builds on what that note describes. What the Wi-Fi chip does with both at once hasn't been tried on
a board: §2 lists what the design needs to know, and §9 starts with that trial. The decisions in §10 wait
for the user.

## 1. What it is for

Today a board either joins a network or runs its own ([access-point.md](access-point.md) §6). With both:

- boards on a bench or in the field reach each other by name through one of them, which keeps its clock,
  mail, updates and tunnel through the network it has joined;
- a board can be reached from the LAN and from its own network;
- it is what forwarding (#1811) needs first.

**Nothing passes between the two networks.** `IP_FORWARD` stays 0, and each interface takes only its own
address. A client reaches the board and the other clients, not the LAN or the internet; the LAN reaches the
board, not the clients.

## 2. One radio: what is known, and what has to be tried

The CYW43439 has one 2.4 GHz radio, so both networks are on one channel, the joined network's. The driver
turns the mode on at every start (`apsta`, `cyw43_ll_wifi_on()`), and SOS has the station enabled beside the
access point already. These come from reading the driver (SDK 2.3.1) and SOS:

- **`cyw43_ll_wifi_ap_init()` sets the channel on the station's interface** (`WLC_SET_CHANNEL`) and ignores
  the answer. With a network joined, a channel other than its own must never be asked for.
- **It sets `ampdu_ba_wsize` to 2 on the station's interface**, where `cyw43_ll_wifi_on()` and every join
  set 8. So the joined network may get slower once the access point starts, and every later join sets the
  value back under the access point.
- **The driver applies most of the chip's events to the station's join state,** whichever interface they are
  for (`cyw43_cb_process_async_event()`, `cyw43_ctrl.c`); only the link events look. With the station idle
  that does no harm. Now it would (§5).
- **Both netifs have the same hardware address** in lwIP (`cyw43_wifi_get_mac()` ignores the interface).
  They are separate networks, so that is fine.

| To try on a board | Decides |
|---|---|
| 1. Join on channel A, then start the access point given A: do both carry traffic? | everything |
| 2. The station then moves to a network on channel B: does the access point move by itself, and does it tell its clients (a channel switch announcement)? | whether SOS has to restart it (§4) |
| 3. A scan, a join that finds nothing, and the station told to leave (`cyw43_wifi_leave()`, which SOS does after every failed join and lost link), with a client pinging: how long is the gap, does the client drop? | how often to look for networks (§4), `wifi scan` |
| 4. WPA3 on both with different passphrases, and each after the other: is each network's own passphrase taken, and is the other's refused? | whether `wpa3` can be offered here. The chip keeps its first WPA3 password for the access point until it is reset (access-point.md §3.3); whether that is one place for both interfaces isn't known |
| 5. The station joins anew while a WPA3 client is on the access point: does the client stay, and does a new one get in? | the same: a join sets `wsec` and `mfp` for the station, and the order of these two mattered before |
| 6. `maxassoc` with a network joined | the DHCP pool; one fewer on the chip's predecessor |
| 7. Throughput of the joined network with `ampdu_ba_wsize` 2 and 8, the access point up, and with 8 the clients' too | whether SOS sets it back to 8 after the start |
| 8. Power saving on (PM2) with both: does a client lose beacons or packets? | whether power saving is off meanwhile |
| 9. The joined network's own channel changes (a router that picks a new one) | the same as 2 |
| 10. The access point stopped and started again while the station is joined and carries traffic | whether §4 and §6 may restart it: it writes `bss`, `ampdu_ba_wsize` and `WLC_SET_GMODE` |
| 11. `WLC_GET_CHANNEL` during a scan: what do its hardware and target channels say? | how a changed channel is told from a scan (§4) |

**The trial program keeps the events apart as §5 describes,** and logs each with its interface. In the plain
driver a client that comes or goes can end the station's join, and trials 1, 4 and 5 would fail for a reason
that has a remedy.

If 1 fails, this stage ends there. If 4 or 5 fails, the access point is WPA2 only while the board joins
networks, `wifi ap` says so, and a saved choice of `wpa3` doesn't start: never something weaker than was
chosen.

## 3. The setting

**`wifi ap set join on|off`**, off by default: with the access point on, does the board join its saved
networks too? Like the other settings of `wifi ap` it is saved and applied at the next start.

- **Off is today's behaviour**, and right for a board in the field: with no saved network in reach it would
  look for one for ever, on the radio its clients use.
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

**The station goes first.** Its scans, its join and its move to a stronger access point all leave the
channel, so they are done before the board's network is on the air.

1. At boot, and after `wifi ap on`, the access point waits until the station is connected (about 5 s as a
   rule), or its first round of saved networks has failed. After 40 s it doesn't wait for the rest of the
   round: a scan that runs is waited out (10 s at most), a join under way is ended (`cyw43_wifi_leave()`),
   and the attempt counts as failed.
2. Connected: it starts on the joined network's channel, read from the chip (`WLC_GET_CHANNEL`). `wifi ap
   set channel` doesn't count then, and `wifi ap` shows whose channel it is.
3. Not connected: it starts on its own channel, as today, and the station goes on looking.

**It never starts during a scan or a join.** A station that waits for its keys or its address is on a
channel already, though `wifi_up()` is false. So the access point starts only with the station connected
(`W_UP`) or idle between two attempts (`W_WAIT`, `W_OFF`), and no new attempt begins while it is starting.
The channel is read right before the start, after the key is worked out.

**A channel the country doesn't allow** (12 or 13, `ap_conf_channel()`): the access point doesn't start and
says why. The joined network stays.

**When the station connects later, or comes back on another channel,** the access point has to follow. SOS
compares the chip's channel with the one it started on after each connection, at the chip's event 80 (a
channel switch has ended), and with each look at the client list (30 s), but not during a scan, when the
chip may name the channel it is looking at. If they differ it takes its network down and starts it again on
the new one, unless trial 2 shows that the chip does this properly by itself. Clients then come back as
after any restart (2 to 13 s for SOS boards, access-point.md §3.2). When the joined network is lost, the
access point stays where it is.

**A restart that SOS makes by itself changes the channel or the address and nothing else.** What root has
set since (`wifi ap set`, `key new`) waits for a start that root asks for, as `wifi ap` says. Otherwise a
router's new channel would put a new passphrase on the air unannounced, and with WPA3, where the chip takes
that only after a reboot, the network wouldn't come back at all. So the running name, passphrase and
security are kept, the passphrase as a secret in RAM that is wiped when the network stops for good.
That holds for a restart that follows at once. A network that is down because it couldn't start (its address
overlaps, no memory) reads the saved settings at each new try, as today (`begin()`, `src/net/wifi_ap.c`), so
that `wifi ap set address` is a remedy.

**Looking for a network with clients on the air** costs them a gap, so while the access point is up:

- the rounds keep their delays, 15 s doubling to 5 minutes (`wifi_pick_round_delay_ms()`): one scan of about
  half a second each;
- **only a network that the scan saw is joined.** Today one that wasn't seen is asked for by name, again
  every 3 s for 30 s, which would keep the radio away from the clients. So a hidden network is joined only
  before the access point starts: at boot, or with `wifi connect`;
- the second scan after a join (`W_VERIFY`) and the move to a stronger access point are left out;
- `wifi scan` works, and says that clients may notice. Tab's completion of network names shows only what is
  saved: a key press shouldn't cost the clients anything. A script's scan (`src/script/script_net.c`) was
  asked for, so it works too. Tab and the script both use `wifi_names_start()`, which gets to know who asks.

**What makes the station join anew** (`wifi_reconnect()`) differs in what it does to the access point:

| | The access point |
|---|---|
| `wifi connect` | goes down first, and the order above starts again: the way to a hidden network. Root who is logged in through the access point is told that the session ends |
| `wifi set`, `add`, `remove`, `setup` | stays up; the station leaves and looks again as after a lost link |
| a lost link | stays up |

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
    prefixes of /1 and shorter aside: the connected `/24` would win over a wider route and take its traffic;
  - the DNS servers in use, which may be outside the joined network's subnet.
- **Address set by root:** it isn't changed behind root's back. The access point doesn't start while it
  overlaps the joined network's or the tunnel's subnet, and says so with the remedy (`wifi ap set address`),
  as with the tunnel today.
- **Checked** when the access point starts and whenever the station's address or netmask changes: a new
  lease, another network, `net ip`; and whenever the tunnel's address, the routes or the DNS servers change.
  The tunnel goes off today when it overlaps `ap` (`place()`, `src/net/wg_if.c`); with an address left at
  the default `ap` moves instead. If they overlap then, the board's network stops at once and starts again
  by the rules above, its clients with new addresses. The joined network never yields: it may be how root is
  connected.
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
  network may use it as well, and a client could then take the full name of a host there, for the board's own
  lookups only. Accepted until the zone can be set (#1879);
- **while a network is joined, the board's own lookups take only full names from the table**: `ssh
  dev-1.home.arpa`. A bare name goes to the joined network's servers. With no network joined, `join` on
  or off, bare names work as today, and lwIP has no servers: the last lease's would only make a lookup wait;
- the DNS server itself answers as before, for its own network and only that: REFUSED for the rest. Passing
  questions on belongs to #1811, and so does a zone for each board.

## 8. What waits for a network

| | With both |
|---|---|
| SSH, the LED, `ping`, scripts | `wifi_network()`, as today: either is enough |
| time sync, NTS, the tunnel, its lookups | `wifi_up()`, as today |
| an update's trial | below |
| health check `wifi` | the station, as on a board without an access point; `wifi ap`'s own state beside it |

**An update's trial** takes any network for joined today (`wifi_network()`, `src/core/updrun.c`). With both,
an update that can't join any more would be kept, and a board that root reaches over the LAN would be gone.
Asking for the joined network always is wrong too: a board in the field would never keep an update. So with
`join on` the record made before the restart (`UPDTRIAL_HAD_WIFI`) says whether the board **was joined**,
not whether a network is saved, and if it was, the trial waits for `wifi_up()`.

**Memory:** the setting, the state of §4 and the ARP entries, under 0.5 KB. No new sockets.

## 9. Steps and tests

| | Step | Tests |
|---|---|---|
| 1 | The trial of §2: the small program from the WPA3 work, extended to join as well. dev-3 or dev-1 runs both, a second board is the client, the LAN the joined network. No change to SOS | the table in §2; results go into this note, and §4 is corrected |
| 2 | Groundwork, useful without the rest: events kept apart (§5), a restart leaves both, `wifi_ap_alone()`, choosing an address (§6), full names (§7) | host tests: every event type for both interfaces; the choice of an address against networks and tunnels of every width; names with a network joined and without |
| 3 | `wifi ap set join`, the order and the channel (§4), the check on addresses while running, DNS servers, the update's trial | host tests: the order as pure code with a clock and a chip of its own (joined in time, late, never, lost, another channel); filter and routes with both live, nothing from one side reaching the other's address; the trial's cases. On a board: below |

Board run for step 3, minutes not hours: SSH from the LAN and from a client at the same time; nothing passes
between the networks (a client and a LAN host each get a route to the other's subnet through the board, or
no packet would come to it; `fw`'s counters show the drops); the joined network taken away and brought back,
also on another channel, with a new passphrase waiting: the old one still gets in; a board that joins
another board's network with the defaults on both; restart, and both are back.

No soak is planned.

Left out: the station and the access point on different channels (the chip has one radio); joining 5 GHz
networks (the radio has none); two boards that each join the other's network; forwarding (#1811).

## 10. Decisions for the user

1 to 4 are decided as proposed (user, 2026-12-29); for 4 the zone stays, and #1879 is to make it a setting.
5 and 6 are open.

| | Proposed | Instead |
|---|---|---|
| 1 | `join` is off by default: turning the access point on means that alone, as today | on by default: both whenever a network is saved |
| 2 | clients drop for some seconds when the joined network has another channel | join only networks on the access point's channel, and mostly none |
| 3 | an address left at the default moves out of the way by itself; one that root set doesn't | never by itself: root sets another |
| 4 | zone `home.arpa`, as today; with a network joined, the board's own lookups need the full name | bare names go to the LAN first, then to the clients: shorter to type, but a name missing on the LAN falls to whoever claims it |
| 5 | no route target `ap` until something needs it | build it now, for later |
| 6 | an update must join again only if the board was joined before it | either network is enough, as today |
