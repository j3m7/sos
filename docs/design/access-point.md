# A Wi-Fi network of the board's own: design note

Status (2026-12-27): issues 1 to 4 of §12 are built (`SOS_FEATURE_AP`, off by default): the network
runs, gives out addresses and answers for names. WPA3 and transition mode (#1809) were tried and are in
`wifi ap set security` (§3.3); WPA2 stays the default. 2026-12-27, earlier: the user chose plain forwarding over source NAT for stage 3
(§13). The same day the access point was tried on a board (§3.1), and five points that didn't fit
`main` or the driver were corrected. The defaults in §11 were put to the user with the plan and stand until the review of
this note changes them. Milestone 1 (§2) is the work of the four issues in §12 (#1805-#1808); the later stages in
§13 are sketches, each to get its own design pass.

## 1. What it is for

A board runs a Wi-Fi network that other boards join, and they reach each other by name. Uses:

- boards that work together where there is no network: in the field, on a bench away from the LAN;
- board to board without a cable: two Pico Plus 2 Ws can't do it over USB-C, since SOS is a USB
  device only (`tinyusb_device_base`, CMakeLists.txt) and neither end would power the cable;
- later, the board as the other boards' way to a network upstream, by forwarding without NAT, on
  networks planned for it (§13).

It is not a login: SSH keys and passwords stay as they are, and a name on this network proves
nothing about who answers it (§8).

## 2. Milestone 1 in short

- **The board runs only its network.** While it does, the station neither joins nor scans (§6).
- **WPA2 with AES**, and a random passphrase the board makes. WPA3 came after it (§3.3).
- **A DHCP server** hands out addresses, and gives the board's own as the DNS server.
- **A DNS server** answers for the names the clients sent with DHCP, and for the board's own.
  Nothing else: there is nothing upstream to ask.
- **An interface of its own, `ap`,** in the routing table and the filter. Its policy is closed;
  rules open SSH, DNS and DHCP on it, and `fw` shows them (§5).
- **A build option, `SOS_FEATURE_AP`, off by default,** and a setting that is off until root turns
  it on at the console: a board doesn't broadcast a network because its firmware could.

## 3. What the chip and the driver give

The Wi-Fi chip (CYW43439, on both boards) runs an access point beside its station, as a second
interface (`CYW43_ITF_AP`). The SDK starts it with `cyw43_arch_enable_ap_mode()`; the driver's part
is `cyw43_ll_wifi_ap_init()` in `lib/cyw43-driver/src/cyw43_ll.c`.

| Security | What the driver sets | Here |
|---|---|---|
| open | nothing | never |
| WPA with TKIP | WPA PSK | never |
| WPA2 (`CYW43_AUTH_WPA2_AES_PSK`) | AES, WPA and WPA2 PSK key management, no protected management frames | milestone 1 |
| WPA2/WPA mixed | AES and TKIP (`wsec` is the auth value, 0x00400006); the header calls it the same as WPA2 | never: it brings TKIP back |
| WPA3 (`CYW43_AUTH_WPA3_SAE_AES_PSK`) | SAE, protected management frames required | `wpa3` (§3.3) |
| WPA3/WPA2 transition | SAE and PSK, protected management frames offered | `wpa3-wpa2` (§3.3) |

- **WPA3 is in the driver's code but not in its documentation** for the access point
  (`cyw43.h`, `cyw43_wifi_ap_set_auth()`), which lists the first four. The firmware SOS loads
  (`w43439A0_7_95_49_00`, the one without Bluetooth: see `sos.elf.map`) names `idauth`, `sae` and `mfp`
  among its features, and does it (§3.3). Reported upstream (cyw43-driver #178): from 7.95.75 on the
  firmware no longer has `idauth`, so a newer one may need the host to do the key exchange.
- **The 802.11 side runs in the chip's closed firmware:** the four-way handshake, the keys, the
  ciphers. A fault there is fixed only by a newer firmware from Infineon.
- **How many clients** is the firmware's `maxassoc`, read with `cyw43_wifi_ap_get_max_stas()`: 10
  (§3.1). On the chip's predecessor one fewer fits while the station is also joined. Milestone 1
  reads it at start and logs it.
- **The chip passes frames between two clients itself** (§3.1). The board never sees them, so its
  filter has no say in what one client sends another.
- **Settings take effect at the next start:** `cyw43_ll_wifi_ap_init()` returns early while the
  network is up.

### 3.1 Tried on a board

2026-12-27: dev-3 (Pico Plus 2 W) as the access point, a small program outside SOS with the same SDK
and driver, WPA2 with AES on channel 3; dev-1 and dev-2 (Pico 2 W) as clients, on SOS with fixed
addresses.

| | |
|---|---|
| the driver given the passphrase (20 characters) | the clients associate and never come up, so the key exchange seems to fail: 0 of 6 joins, one client at a time |
| the driver given the key as 64 hex digits | 6 of 6, one client at a time |
| a client with the wrong passphrase, the driver given the key | refused, 2 of 2 |
| `maxassoc` | 10 |
| client to client | pings pass both ways, 16 of 16; the access point saw only the broadcast that asks for the address |
| both clients joining at the same moment, the driver given the key | in 2 of 3 tries one of them wasn't in after 11 s, and in an earlier one after 16 s |

- **So for WPA2 SOS works out the key itself** and gives the driver the 64 digits, not the passphrase:
  `src/net/wifi_psk.h` does it for the station's networks, in slices. Why the chip fails with the
  passphrase isn't known; `cyw43_ll_wifi_ap_init()` ignores what most of its requests to the chip return.
  WPA3 can't have it that way: SAE needs the passphrase (§3.3).
- **With an address set by `wifi mac`** the network uses that one on the air, and clients join and come back.
- **Clients that join at the same moment** are what a power cut gives. With SOS as the access point both
  were in after 5 s, 4 of 4, and after a restart too (§3.2).
- Not tried: clients other than SOS boards, the Pico 2 W as the access point.

What WPA2 leaves open, and why it is acceptable here:

- Anyone in range can record a handshake and try passphrases offline. The board's passphrase is 20
  random characters from a 32-letter alphabet (100 bits), so that is no way in.
- Every client holds the same passphrase. One that has it can read the others' traffic once it has
  seen their handshakes, and could pose as the board's network. SSH is what protects a session.
- Without protected management frames anyone can disconnect clients at will. A nuisance, not a way in.
- Taking one client off means a new passphrase for all.

### 3.2 When the network stops and starts again

Tried 2026-12-27 with the chip's events traced on both sides, SOS on all boards. Left to the driver, a
client never gets back: it shows "connected", and nothing goes through until it is told to join anew.

1. The client doesn't hear that the network stops. Once it is back, the client still sends, and the
   access point's chip tells it to go away (reason 7).
2. The client's chip then associates *again*, as one that was there before (event 10 at the access
   point, where a new client gives event 8). The access point's chip lets it in and never starts the key
   exchange. The driver tries the same every 5.6 s, without end.
3. The client's driver goes on calling its link up.

A client that leaves first and then joins is let in, its keys there after some 15 ms. So:

- **the access point sends a client that associates again away**, with reason 2, "the authentication from
  before holds no longer" (`wifi_ap.c`): the driver of an SOS client leaves at that, and joins anew;
- **an SOS client takes an association without keys for a lost link** after 3 s (`keys_lost()` in
  `wifi.c`), whatever access point it is.

| who has it | traffic after the network was back |
|---|---|
| nobody | never, in every try |
| the client | 10.6 to 13.2 s, 4 of 4 |
| the access point | 2.3 to 6.7 s, 4 of 4 |
| the access point, two clients at once (one with its own fix in the first 8) | 2.1 to 12.3 s, 20 of 20 |

**Clients aren't told when the network stops.** Tried with reason 2 to each before it went: they lose the
link, find the network gone and go to their next saved one, so none was back after a restart. A client
that isn't told waits, "connected", and the ways above bring it back. After `wifi ap off` it goes on
saying so until it is told to connect, or the network returns.

Not tried: phones and laptops. One that answers reason 2 by associating again as before would go round
in circles; the log then says once a minute that a client has to start over.

### 3.3 WPA3 and transition mode

Tried 2026-12-27 with a small program with the SDK's driver on both ends, dev-3 the access point, dev-2 the
client. Both ends have the same chip; no other device was tried with WPA3.

| | |
|---|---|
| WPA3 only | in with SAE, keys after 1.8 s; a wrong passphrase is refused |
| **a second WPA3 password without a reset of the chip** | **not taken: the client with the first one gets in, the one with the new one doesn't, 2 of 2** |
| tried to clear it: the chip down and up, an empty password, `wpa_auth` 0, a WPA2 network in between | the first one still, each time |
| the chip reset | the new one, and the first is refused |
| a second WPA2 key | taken |
| transition mode, the driver given the key for WPA2, the passphrase set after it | the chip wants the 64 digits as the WPA3 password: WPA3 clients are refused, 2 of 2 |
| transition mode, the driver given the passphrase, the key for WPA2 set after it | WPA2 clients get in; wrong keys and the 64 digits as a WPA3 password are refused |
| the network restarted under a joined client; the access point sends it away (§3.2), and it joins anew when its link is lost | data back after 7.3 to 8.3 s, 6 of 6 |
| a client that was on the network is back, the access point not restarted; it is sent away too, and tries again | after 10.5 to 11.6 s, 6 of 6 (transition mode) |

With SOS as the access point (dev-3):

| | |
|---|---|
| transition mode right after a restart: dev-2 with WPA3, then with WPA2, then with WPA3 | in after 1.8, 0.9 and 11.8 s, pings both ways |
| the 64 digits as a WPA3 password | refused |
| dev-1 (SOS, WPA2, its address from the board) and dev-2 (WPA3) joining a network just started | both in, 4 of 4 |
| `wifi ap key new` with WPA3, off and on | doesn't start, and says why; with `wpa2` it does |
| after the restart | the new passphrase gets in, the old one is refused |

- **The chip keeps its first WPA3 password until it is reset.** So the order in transition mode is the
  driver with the passphrase, then SOS with the key for WPA2 (`__wrap_cyw43_ll_wifi_ap_init()` in
  `wifi_ap.c`, before the network is on the air). A test that doesn't reset the chip first shows nothing.
- **A new passphrase needs a restart of the board** once the chip has had a WPA3 password. Until then the
  old one would go on letting its holders in, so the network doesn't start with it: `wifi ap` says to
  reboot. SOS doesn't reset the chip by itself: the station, its settings and the chip's firmware would all
  have to be set up again for something that is done once in a while.
- **If the chip doesn't answer** when the key for WPA2 is set, the network doesn't start. A refusal isn't
  seen, as the driver ignores the status in the chip's answers: WPA2 clients would then be turned away.
- **`bsscfg:wsec` must not be written after `mfp`:** that sets the protection of management frames back
  to 0, and a WPA3 client is refused (reason 31).
- **After a restart** a WPA3 client comes with the key it kept, is refused (reason 53) and associates
  again. It is let in without a key exchange, as in §3.2, and sending it away with reason 2 works here
  too, protected management frames or not. The client's own rule from §3.2 wasn't enough for WPA3 in this
  program: no data after 24 s, 2 of 2.
- **A client that comes back in transition mode** finds the access point holding its old, protected
  association, and is told to try later (status 30). The chip doesn't notice there that a client leaves,
  not even one that says so (nothing seen, 8 of 8); with WPA3 only it does, and the client is back after
  1.7 s. Some 6 s after the refusal the client's chip associates again and gets no keys, as after a restart,
  and is sent away. It then got in at its second or third join, however long it waited in between (0 to 6 s,
  8 of 8). SOS as the client, restarted 5 times: back after 6, 20 and 34 s, and twice not within 40 s, when
  the board went to its other saved network. Sending the old association away at once would be quicker, but
  then anyone could end another's with a forged request, which the protection is there for. Two SOS boards
  do better with `wpa3`.
- **The driver's `sae_max_pwe_loop` never gets to the chip:** its value and its interface are swapped in
  `cyw43_ll_wifi_ap_init()`. It made no difference seen here, with the chip's own 20 or with 5.
- **What WPA3 gives:** a passphrase learned later doesn't open what was recorded before, a client can't
  read another's traffic with it, and nobody outside can disconnect clients. In transition mode only
  the clients that use WPA3 have that. SOS's station joins both `wpa3` and `wpa3-wpa2` with WPA3
  (`src/net/README.md`, "WPA2 or WPA3").
- **Each client logs in anew every 12 hours**, by its own chip's clock from its own login; the same setting
  on the access point's chip did nothing (20 s, seen for 52 s). 1.4 s with `wpa3`, 7 s with `wpa3-wpa2`,
  where the old association is in the way as above.
- **WPA2 stays the default** (user, 2026-12-27) until a device that isn't an SOS board has joined. All
  three stay, so that such a test can go through them in one session.

## 4. Bringing the interface up and down

`cyw43_wifi_set_up()` (`cyw43_ctrl.c`) removes and adds the access point's netif again at every
start, and the driver removes both netifs on its own in other places too (`cyw43_ensure_up()`,
`cyw43_deinit()`). `cyw43_cb_tcpip_init()` (`cyw43_lwip.c`) adds it with:

- the address `192.168.4.1/24` and **itself as the gateway** (`CYW43_DEFAULT_IP_AP_ADDRESS`,
  `_GATEWAY`);
- the name `w1` (the station's is `w0`), a new netif number each time (`netif_add()`);
- the hostname `CYW43_HOST_NAME`;
- itself as `netif_default`, which SOS's `CYW43_CB_TCPIP_INIT_EXTRA` (`config/cyw43_sos.h`) undoes
  for both interfaces;
- the driver's DHCP server only with `CYW43_NETUTILS`, which is 0 in the SDK's build. SOS writes its
  own (§7).

The driver then starts the radio's network in the same call. So **SOS does its part in the
driver's hooks**, not after the call:

- **`CYW43_CB_TCPIP_INIT_EXTRA`** runs for both interfaces; SOS's tests `itf` and keeps
  `netif_set_default(NULL)` for both. **For the access point's netif:** set the address and mask from the
  settings, **the gateway to 0.0.0.0**, and the board's hostname; then make the two servers' sockets
  and bind them to this netif (`udp_bind_netif()`). This runs before the network is on the air.
- **`CYW43_CB_TCPIP_DEINIT_EXTRA`:** remove the two sockets. `udp_bind_netif()` keeps a netif's
  number, and `netif_remove()` doesn't clear it: a socket left over could answer on another netif
  that gets the number later, the tunnel's for one.

The gateway matters: the routing table takes a netif's gateway as a default route
(`route_find()`'s last loop, `src/net/route.c`), and with the driver's value everything off-link
would leave through `ap` to the board's own address.

## 5. The interface in routing and the filter

Today `route_out_number()` (`src/net/route_out.c`) calls every netif with `NETIF_FLAG_ETHARP`
"Wi-Fi", and the filter and the table know two interfaces (`fw_interface_t`: `FW_WIFI`, `FW_WG`).
The access point's netif is an Ethernet-like one too, so today it would be taken for Wi-Fi.

- **A third interface, `FW_AP`, named `ap`** in `fw`, told apart by its netif name `w1`, as the
  tunnel is by `wg`: the host tests (`tests/test_route_out.c`, `tests/test_fw_in.c`) run the real
  lwIP without the cyw43 driver. It gets its own policy, rules, rate limits and counters, and its
  own connected route.
- **Not a route target in milestone 1.** `route add … ap` is refused in `route_parse()`. The saved
  routes take only `wifi`, `wg` and `unreachable` (`routes_ok()`, `src/net/net_settings.c`), and a
  record with anything else is "newer" and closes the network. `route` and its texts, which name two
  interfaces (`src/net/route_cmd.c`), say so.
- **Each interface takes only its own address, as now** ([firewall.md](firewall.md) §2): a client
  of the access point doesn't reach the station's address or the tunnel's, and the other way round.
- **Sources on `ap` must be in its subnet.** No routers sit behind its clients. Today a source
  outside every known subnet passes (`route_source_ok()`); on `ap` it doesn't. The one exception is
  `0.0.0.0`, for UDP from port 68 to port 67 only (next point).
- **The DHCP server's first packets come from `0.0.0.0`,** which `source_ok()` refuses. One
  exception: UDP from port 68 to port 67, on `ap`, while the server runs, **skips only the source
  check** and then goes through the rules like any other packet. Unlike the DHCP client's exception
  (`asks_dhcp()`, which takes the packet before any rule), `fw drop dhcp on ap` stops it. lwIP
  itself takes such packets (`IP_ACCEPT_LINK_LAYER_ADDRESSING`, on with DHCP).
- **The servers are services, judged by the rules.** Today a UDP packet whose port has an
  unconnected socket counts as answering the board and passes on every interface, whatever the
  rules (`udp_socket()` in `src/net/fw_in.c`, `fw_decide()` in `src/net/fw.c`). firewall.md §2 rests
  on "there are no UDP services"; these are the first. So the servers' two sockets are marked as
  listening, like a TCP listener: their packets go through the rules. The rules get two names,
  `dns` and `dhcp`, as they have `ssh` and `http`. firewall.md §2 is changed to match.
- **Its policy is `closed`.** Today every interface's default is `open` and there are no default
  rules (`fw_live_defaults()`, `src/net/fw_live.c`); saved rules replace the list whole. So the
  openings are rules, where `fw` shows them and root can change them. `wifi ap on` puts
  `allow ssh on ap`, `allow dns on ap` and `allow dhcp on ap` first in the list, those of them that
  aren't there already. If the 16 rules (`FW_RULES`) leave no room, it refuses and says why.
- **Rules for `any` interface cover `ap` too,** as they cover the tunnel. `wifi ap on` lists the
  `allow` rules for `any`: one such as `allow http` opens the web server on `ap` as well.
- **The policy needs no new room:** the network record holds up to 4 (`NET_POLICIES`), and saves
  only those that differ from the default.
- **Its subnet must not overlap** the station's network or the tunnel's. An address left at the default
  moves out of the way ([ap-and-station.md](ap-and-station.md) §6). With one that root set the access
  point doesn't start while they overlap, and says why. The tunnel's check (`place()`, [wireguard.md](wireguard.md)
  §5.4) looks only at Wi-Fi today; it looks at `ap` too.
- **What the board sends to 255.255.255.255 or multicast** goes to Wi-Fi (`route_find()`,
  routing.md §3). The servers' sockets are bound to `ap`, which lwIP routes without the hook
  (`udp_sendto()`), so their broadcast answers leave through `ap`.
- **Nothing is forwarded:** `IP_FORWARD` stays 0 in milestone 1.

This part is base code, built with or without the option: the station, the tunnel and the later
stages all need interfaces told apart properly. It goes first (§12, issue 1).

## 6. The station while the access point runs

The station stays enabled: `wifi_start()` enables it (`src/net/wifi.c`), and `wifi_chip_up()` and
the health checks depend on it. But it does nothing that takes the radio off the access point's
channel, which would drop its clients:

- no joins, and no restarts of station mode before a join (`begin_attempt()`);
- no `wifi scan`, and no scan for Tab's completion of network names (`wifi_names_start()`);
- `wifi connect`, `wifi scan` and the rest say that the access point runs.

**lwIP has no DNS servers** while it runs. In SOS only `dns_servers_use()` (`src/net/dns_servers.c`)
writes lwIP's list, and it would undo a change made beside it, so that file gets one more state, "the access
point runs": no servers, whatever the default route, the tunnel's included. When the access point
stops, the usual ones come back. It is applied after the station is enabled, each time: the driver's
bring-up of the station writes Google's server there (`dns_setserver(0, 8.8.8.8)`, `cyw43_lwip.c`; `CYW43_DEFAULT_IP_DNS`), and every lookup of a name outside the
network waits for lwIP's timeout before it fails, since lwIP ignores a send that can't go out.

**What waits for the network.** `wifi_up()` means that the station has joined, and much of SOS waits
for it. With the access point alone it is never true, so SSH would never start, and the trial of an
installed update would go back after 5 minutes, as it waits for Wi-Fi and SSH (`state()` in
`src/core/updrun.c`). A second question, "is there a network?", is true for a joined station and for
an access point that is up:

| Asks "is there a network?" | Stays with `wifi_up()` |
|---|---|
| starting SSH (`src/main.c`) | time sync, NTS |
| an update's trial: `wifi_joined`; `wifi_wanted` also when the access point is on | the tunnel (`src/net/wg.c`) |
| the LED's `net_ok` | the station's own state in `wifi` and `net`, and in what scripts read of it (`src/script/script_health.c`) |
| `ping`, and what scripts ask (`src/script/script_net.c`) | |

A restart takes the access point down first, in `wifi_leave_for_restart()`. What clients make of it: §3.2.

**`wifi ap on` is for the console only**, like the commands that could lock root out. Over SSH on the
LAN it would end the session, and the board would come back on the access point only. With `on`
saved, the board starts its network at every boot and never joins the LAN; the console, or SSH
through the access point, is the way back.

## 7. DHCP server

A subset of RFC 2131, written for this: `src/net/dhcpd.c` has the answers and the leases, pure code and
fuzzed; `src/net/ap_dhcp.c` the socket; `src/net/wifi_ap.c` asks the chip who is there.

- **Messages:** DISCOVER, REQUEST, DECLINE, RELEASE, INFORM in; OFFER, ACK, NAK out. Others are
  dropped.
- **Options given:** subnet mask, lease time, server identifier, DNS server (the board's address),
  domain name `home.arpa` (RFC 8375) or the one set. No router while nothing is upstream: clients get no default
  route through the board.
- **Pool:** worked out from the prefix: the subnet's addresses without the network, broadcast and
  board addresses, from `.10` where the subnet is big enough, else its upper end, at most as many as
  the chip takes clients (10, §3.1), at most 16. An address that a client found in use comes last.
- **Only for clients the chip has let in.** `chaddr` must be the Ethernet source of the frame, and
  that address must be among the stations the chip reports (`cyw43_wifi_ap_get_stas()`). One client
  then holds one lease, whatever it writes into the message.
  - The Ethernet header is gone by the time the UDP callback runs, but its bytes are still in front
    of the IP header in the driver's pbuf (`cyw43_lwip.c`). Fragments are dropped.
  - **The chip is never asked from the callback.** `cyw43_wifi_ap_get_stas()` sends the chip a request
    and waits. While it waits, or while any other request does, the driver hands arriving packets to
    lwIP (`cyw43_do_ioctl()`), so the callback may run inside a request. A second one there takes the
    request's number, the first one's answer is then ignored, and it fails after its 1 s.
  - So the check uses a list kept from the last read. A message from a sender that isn't on it is kept,
    one at a time, and the main loop is woken: it reads the list again, at most once a second, and then
    answers or drops the message. A station that has just joined isn't refused, and the chip isn't asked
    for every packet. While one message waits another unknown sender's is dropped; clients ask again.
- **Leases of stations that left are freed.** The driver doesn't report a station leaving (its
  `DISASSOC_IND` handling is `#if 0`, `cyw43_ctrl.c`), so the main loop asks for the list every 30
  seconds and frees, after a minute, the lease of a station that isn't on it. Phones that come back
  with a new random address don't fill the pool.
- **DECLINE** takes an address out of the pool for 5 minutes, at most two at a time.
- **Leases in RAM,** one hour.
- **After the board restarts,** clients that join again ask for their old address (INIT-REBOOT).
  RFC 2131 §4.3.2 says a server with no record of the client stays silent; this one is the only
  server on its network, so it ACKs when the address is free. Names and addresses come back without
  anything stored.
- **Answers are broadcast to a client without an address,** which can't answer ARP. One that renews, or
  asks with an address set by hand, gets its answer there alone (RFC 2131 §4.1): systemd-networkd
  then listens on that address only, where Linux delivers no broadcast.
- **At most 20 log lines a minute** about addresses, then how many were left out: a client can cause any
  number.
- **The hostname option (12)** is kept with the lease when it is a valid name (§8). An invalid one
  is ignored, and the client still gets an address.
- **One message at a time**, in the network context, straight from its pbuf; the one that waits
  for the main loop keeps its own, and is answered under lwIP's lock. Each answer is a
  pbuf from lwIP's heap (`MEM_SIZE`), counted in §10.

## 8. DNS server

Authoritative for the board's network only. Not a resolver, not a cache. `src/net/dnsd.c` has the answers,
pure code and fuzzed; `src/net/ap_dns.c` the socket; `src/net/dns_local.c` the hook for the board's own
lookups.

- **Names:** each lease with a hostname, and the board's own name. Asked as `NAME` (lwIP's resolver
  has no search domain, so `ssh dev-1` asks for `dev-1`) or `NAME.home.arpa`. Case doesn't matter.
- **The ending is a setting** (`wifi ap set domain`, #1879), `home.arpa` by default, and counts from the next
  start. At most 30 characters, which the DHCP answer of 300 bytes has room for. A client picks its own
  name, so with the ending `com` one that calls itself `example` would be `example.com` for the board: one
  word alone is only for `lan`, `home` and `internal`, which aren't on the internet. Two or more are root's to
  answer for. Refused: `local` (mDNS), `localhost`, `onion`, and `arpa` but for `home.arpa` and what ends in it.
- **A valid name** follows the board's own hostname rule (`config_check_hostname()`,
  `src/core/config.c`): letters, digits and `-`, 1 to 32 characters, not starting or ending with
  `-`. A longer DNS label is valid elsewhere, but every SOS board's name fits, and the table's
  entries stay small. Never given to a client: `localhost`, `wpad` and `isatap` (Windows looks for a
  proxy and a router by them), and the board's own name, where a new hostname holds at once.
- **First claim wins:** a name held by a lease stays with it until the lease ends. A second client
  with the same name gets an address and no name, and the board logs it.
- **What it answers:**

| Question | Answer |
|---|---|
| A for a name it has | the address, TTL 60 s, authoritative |
| another type for a name it has | no records (NOERROR) |
| a name under its ending (`home.arpa`) it doesn't have | NXDOMAIN |
| PTR for an address of the subnet | the name, if the lease has one |
| anything else | REFUSED |

- **The zone is in the DHCP server's table** (`dhcpd_t`), which both servers and the lookup hook read. Forwarding
  (§13, stage 3) wants one of its own for each board: `board1.home.arpa` can be set, and whether it is made from
  the hostname then is for #1811.
- **UDP only.** Every answer fits in 512 bytes; no TCP, no EDNS, no recursion.
- **A name on this network proves nothing.** Anyone with the passphrase can claim a free one. SSH's
  host key check is what catches the wrong board, so clients must keep it on.

The board's own lookups (`ssh`, `ping` and the rest, through lwIP's `dns_gethostbyname()`) find
the network's names through lwIP's `DNS_LOOKUP_LOCAL_EXTERN` hook (`dns.c`): it asks the same table before lwIP's answer table. It answers only while the access point runs.
[dns.md](dns.md) §3.1 plans a cache on the same hook, and there is only one, so the hook is one
function of SOS's that asks each in turn. With lwIP's servers cleared (§6), every other name fails
at once.

## 9. Settings and commands

**Settings go in the network record** ([settings-store.md](settings-store.md)): it is read before
Wi-Fi starts. Its longest is 664 bytes of 4,036 (`NETWORK_LONGEST`, `src/net/net_settings.h`), and
512 must stay free (`SETTAB_ROOM`), so 2,860 more can be used. 131 of the 664 are the access point's:

| Setting | |
|---|---|
| on | off by default |
| network name | up to 32 bytes; default `sos-` and the board's hostname, cut to 32 |
| passphrase | 20 random characters, made at the first `wifi ap on`; **secret**, sealed with the record |
| security | `wpa2`, the default; `wpa3`; `wpa3-wpa2` (§3.3). One that was chosen is told from the default, which may change then |
| channel | 1 to 13, as the country allows; default 6 |
| address and length | the board's address in a private subnet, `/24` to `/28`; default `192.168.4.1/24`, on every board (or the next free one: [ap-and-station.md](ap-and-station.md) §6): it must be changed before a board forwards (§13, stage 3) |

- **The derived key (§3.1) isn't stored.** It is worked out from the name and the passphrase at each
  start, in slices of the main loop, as for a joined network (`src/net/wifi_psk.c`): half a second. Stored,
  it would be one more secret, and stale whenever the hostname, and with it the default name, changes.
- **The fields are in the table in every build,** as WireGuard's are (`src/net/net_settings.c`):
  the record has the same form with or without the option, so a board moved between builds doesn't
  find its record "newer" and close its network.
- **The access point's own fields get tags with `SETREC_TAG_OPTIONAL`** (`src/core/setrec.h`):
  firmware that doesn't know them ignores and keeps them (`settab_decode()`). The header of
  `src/net/net_settings.c` ("None of its fields may be ignored") is changed to say which may be:
  those that restrict nothing. settings-store.md §5 already allows them.
- **That protects only a board whose access point never ran.** `wifi ap on` writes rules naming
  `ap`, and older firmware finds those "newer" (`rules_ok()`): it closes the whole network record,
  filter, routes and tunnel, until `config reset` or newer firmware. Accepted while only development
  boards run SOS.

**Commands, under `wifi ap`** (root):

| | |
|---|---|
| `wifi ap` | on or off, name, channel, security, address, clients with address and name |
| `wifi ap on` / `off` | start or stop, and save; **console only** (§6) |
| `wifi ap set name NAME`, `channel N`, `address A/LEN`, `security wpa2`, `wpa3`, `wpa3-wpa2` | saved; applied at the next start |
| `wifi ap key` | show the passphrase; console only |
| `wifi ap key new` | a new passphrase: every client must be told it; with WPA3 after a restart of the board (§3.3) |

## 10. Build option

`SOS_FEATURE_AP` in `cmake/features.cmake`, OFF by default while it is new, on both boards. C code
tests `SOS_HAVE_AP` with `#if`; `version`, `health` and `sos.features()` show it.

| In the option | In every build |
|---|---|
| starting and stopping the access point, `wifi ap` | the `ap` interface in routing and the filter (§5), with `dns` and `dhcp` as rule names |
| the DHCP and DNS servers, their two UDP sockets, the DNS hook's table | the settings' fields (§9) |
| the access point's health checks | |

`MEMP_NUM_UDP_PCB` (`config/lwipopts.h`) is 8 today, 9 with WireGuard. The option adds 2.
RAM: the leases (at most 16 × about 60 bytes), the two message buffers, the two sockets, about 2.5 KB,
and one answer's pbuf at a time from lwIP's heap. Measured once built, on the Pico 2 W too.

## 11. Defaults put to the user

The user, 2026-12-27, before this note: the plan above, to be changed in review if need be.

1. Milestone 1 runs the access point alone; the station and forwarding come later.
2. WPA2 with a random passphrase; WPA3 only after a test (done, §3.3).
3. Names from the DHCP hostname; bare names and `home.arpa`; first claim wins; REFUSED for the rest.
4. The interface is closed but for SSH, DNS and DHCP, opened by rules that `fw` shows.
5. Leases in RAM.
6. `SOS_FEATURE_AP`, off by default; on in a build means nothing until `wifi ap on`; the settings'
   fields in every build.
7. Any device may join, not only SOS boards: the servers must take what laptops and phones send.

Added by the review, for the user to confirm with the note: `wifi ap on` from the console only
(§6); `ap` not yet a route target (§5).

## 12. Milestone 1: issues and tests

| | Issue | Tests |
|---|---|---|
| 1 (#1805) | `ap` as an interface of its own in routing and the filter; listening UDP sockets judged by rules, `dns` and `dhcp` as names; the DHCP exception; sources on `ap` in its subnet; the subnet checks, the tunnel's included | host tests with the real lwIP and three interfaces: nothing from `ap` reaches the station's address or the tunnel's; ports bound to `ap` answer nowhere else; `fw drop dns on ap` closes port 53; `fw drop dhcp on ap` stops a DISCOVER from 0.0.0.0; a source outside the subnet is dropped on `ap`; a netif with a gateway of 0 is no default route |
| 2 (#1806) | access point mode: settings, `wifi ap`, the option, the driver's hooks, the station kept quiet, lwIP without DNS servers, "is there a network?", the key worked out by SOS | two boards joined by fixed addresses: WPA2 works, a wrong passphrase fails, `maxassoc` logged, SSH over `ap`, no scan or join while it runs, **both clients get in after joining at the same moment**; whether they notice a restart at once; an update's trial is kept with the access point alone |
| 3 (#1807) | DHCP server | host tests; a fuzzer; Linux, macOS, a phone and an SOS board get addresses; a forged `chaddr` gets none; a board restart keeps them |
| 4 (#1808) | DNS server, and the DNS hook | host tests; a fuzzer; `ssh NAME` from one SOS board to another; `dig` from a laptop; `ping NAME.home.arpa` from a phone (phones may mark a network without a router as having no internet, and ask elsewhere) |

Whether two clients reach each other, which issues 3 and 4 waited for, is answered: they do (§3.1).

## 13. Later stages

Each gets its own design pass and issues when it comes; these are the questions known now.

1. **WPA3 and transition mode** (#1809): built (§3.3). SOS's station joins with
   it too (#1837). Left: laptops and phones; then whether transition mode becomes the default.
2. **The access point and the station at once** (#1810): designed in [ap-and-station.md](ap-and-station.md),
   not built.
3. **Forwarding without NAT** between the access point and the network upstream (#1811). The user
   chose it over source NAT on 2026-12-27: much less new code, and real addresses end to end. It
   works only on a network planned for it:

   - each access point has a subnet of its own, unique on the whole network (the LAN's, the
     tunnel's, the other boards'). The default is the same on every board, so turning forwarding on
     is refused while the address is still the default;
   - the board has a fixed address upstream (a DHCP reservation, or `net ip`);
   - the upstream router has a static route to the access point's subnet through that address;
   - routing goes one way round: the board reaches LAN hosts directly (their subnet is connected),
     and they answer through the router's static route. A router with a stateful firewall may drop
     such flows as invalid, and each answer crosses the radio once more. The router must allow it, or
     LAN hosts that talk to clients get a route of their own.

   On a network that isn't planned (a hotel, a phone's hotspot) there is no route back, and nothing
   but the board itself is reachable from the clients. Source NAT would cover that case, and is left
   for later, if ever.

   What lwIP gives: `IP_FORWARD` (0 today); `ip4_forward()`, which lowers the TTL and answers "time
   exceeded" (not to ICMP); `LWIP_HOOK_IP4_CANFORWARD`. `IP_FORWARD_ALLOW_TX_ON_RX_NETIF` stays 0:
   nothing goes back out the interface it came in on. Fragments never pass: the filter drops every
   fragment and every header with options (`fw_read()`), and with `IP_FRAG` 0 a packet too big for
   the way out is dropped: silently if DF is clear, otherwise with "fragmentation needed", which the
   route hook's fix below must cover too. Both sides have an MTU of 1,500, so that should not happen.

   What SOS has to change, and the questions for the design pass:

   - **SOS's route hook drops every forwarded packet today.** `ip4_forward()` asks
     `ip4_route_src()` with the packet's source, and `sos_ip4_route()` (`src/net/route_out.c`)
     picks by the interface that owns a non-zero source; for an address the board doesn't own it
     returns the sink, which loses the packet. lwIP's "time exceeded" (`icmp_send_response()`)
     goes the same way. The hook must pick by owner only for a source of the board's, and route
     every other source by destination. Its tests include the time-exceeded answer.
   - **A third verdict in the filter, decided in `fw_in()`.** The filter runs in lwIP's input hook
     (`LWIP_HOOK_IP4_INPUT`, `sos_ip4_input()`), before lwIP decides to forward, and today drops
     anything that isn't for the incoming interface's own address. That check is also what stops
     lwIP taking the board's other addresses, and the other subnets' broadcast addresses, as local
     (`ip4_input_accept()` over every netif). So a packet for any address of the board's, or any of
     its subnets' broadcast addresses, stays "for the board": on the wrong interface it is dropped,
     never passed through.
   - **Passing through is judged on its own**, by a function of its own, not `fw_decide()`: it never
     looks at the board's sockets (`udp_socket()` matches a port alone when the packet isn't for
     the board), and the DHCP client's exception (UDP 67 to 68, taken before any rule) applies
     only to packets for the board or a broadcast.
   - **Only between `ap` and `wifi`.** The forward hook gets the packet and its destination, not
     the interfaces (`ip_current_input_netif()` is not set yet). So `sos_ip4_input()` keeps the
     input interface for it (under the lwIP lock), and the hook works out the way out with
     `route_out_find()`. It returns only 0 or -1, never 1: any value of 0 or more skips lwIP's own
     refusal of broadcast, multicast, experimental and loopback destinations, and multicast nobody
     joined falls through to forwarding (mDNS and SSDP from clients onto the LAN). Never into or out
     of the tunnel.
   - **Keeping the LAN out of the clients.** With NAT the LAN can't start connections to them; with
     a route it can. The filter's state is lwIP's own sockets ([firewall.md](firewall.md) §2), and
     forwarded flows have none. Proposed: stateless rules.
     - From `ap` out: everything by default.
     - From `wifi` in: TCP segments that start no connection (not SYN without ACK). That still lets
       LAN hosts find which clients are up (an ACK scan: clients answer RST) and send resets that
       must guess sequence numbers; it doesn't let them open a connection.
     - ICMP in: destination unreachable (3) and time exceeded (11) only, with a quoted header that has
       no options and is no fragment (`read_quote()`), whose source is the outer destination, in the access point's subnet; echo replies.
       Not redirects, source quench or parameter problems. Every other protocol (GRE, ESP, IPv6 in
       IPv4) is dropped.
     - UDP in (DNS answers to clients, for one) needs a narrow rule or a small table of recent flows;
       the design pass decides which. A full connection table is not planned.
     - Explicit openings to a client, such as SSH from one LAN host. Today's rules can't say it:
       `fw_rule_t` has no destination, and `ssh` means the port of the board's own SSH. Rules for
       traffic passing through need a destination and ports of their own, a change to the saved rule
       format.
   - **Sources:** from `ap`, only its subnet (milestone 1). From `wifi`, nothing claiming the access
     point's subnet: `route_out_source_ok()` already refuses that once the subnet is a connected
     route, so no second check.
   - **DHCP hands out a router:** the board's address on `ap`, which milestone 1 leaves out. Phones
     then treat the network as one with a way out.
   - **Names both ways.** The clients need names from outside: the board's DNS server passes
     questions it can't answer to the upstream servers, which reverses milestone 1's REFUSED for
     the rest, or DHCP hands out the upstream resolver beside the board. A resolver pinned to the
     tunnel (`route_find()`, `route_source_ok()`) can't be given to clients while nothing passes the
     tunnel. LAN hosts that want the clients' names need the upstream router to send the board's
     zone to it (a zone of its own for each board, not one `home.arpa` for all).
   - **The notes change:** routing.md §1 says forwarding is not wanted, and firewall.md §2 rests on
     "the board forwards nothing". Both are rewritten with this stage's design.
   - Throughput is halved at best, since each packet crosses the one radio twice. The station and the
     access point at once (stage 2) come first.
   - Probably an option of its own, `SOS_FEATURE_FORWARD`, that needs `SOS_FEATURE_AP`, enforced at
     configure time as `PYTHON` needs `LUA`.

Not planned: the board as a WireGuard way in for its clients; source NAT, unless networks that
can't be planned turn out to matter; a caching DNS resolver.
