# Routing: design note

Status (2026-12-27): built, all six phases of §9. The design is agreed with the user (§8) and was
reviewed against the code. The table is `src/net/route.c`, lwIP's hooks around it are
`src/net/route_out.c`, and the `route` command with saved routes is `src/net/route_cmd.c`. Routes into
the tunnel and `wg import` were tested with a commercial provider, with the packets on the LAN
recorded (#1803).
It is a general part of the network code, not one of the WireGuard tunnel's ([wireguard.md](wireguard.md)). Its companion is the
filter for incoming traffic, [firewall.md](firewall.md).

## 1. What it is for

Which interface a packet leaves through, and what happens when that one isn't there. Uses:

- all internet traffic through a tunnel: a commercial VPN, or a server of one's own;
- other networks behind the tunnel's peer (`10.0.0.0/8` at home, the internet over Wi-Fi);
- a network behind another router on the LAN;
- later interfaces: Ethernet, USB networking, a second tunnel.

Forwarding between interfaces isn't part of this: the board is an end point. The one exception, between its own
Wi-Fi network and the joined one, is an option ([forwarding.md](forwarding.md)); the tunnel has no part in it.

## 2. What there is today

- lwIP picks the interface whose subnet has the destination, else `netif_default`, which the Wi-Fi
  driver sets to itself. The gateway is the one from DHCP or `net ip`: one per interface.
- `ip_route()` runs again for every packet a socket sends, with the connection's own address and the
  destination. It can ask a hook first (`LWIP_HOOK_IP4_ROUTE_SRC`). **If the hook answers NULL,
  `ip4_route()` goes on to the subnets, the hook again, and `netif_default`.** Another hook
  (`LWIP_HOOK_ETHARP_GET_GW`) can name another gateway; NULL from it means the interface's own.
- Echo replies, and resets for no connection, leave by the interface the packet came in on.
- `tcp_connect()` takes the address of the interface it is routed to, so from then on a connection
  has a source address of its own. When an interface goes or its address changes, lwIP ends the
  connections with that address.
- WireGuard's own UDP is tied to Wi-Fi (`udp_bind_netif()`). While the tunnel is on and the networks
  are apart, the tunnel's subnet never goes out over Wi-Fi (wireguard.md §5.4).

## 3. The table

| Part of a route | |
|---|---|
| destination | a prefix, `0.0.0.0/0` for the default |
| target | an interface by name (`wifi`, `wg`), with a gateway on it if it has any; or `unreachable` |
| from | `connected` (an interface's subnet), `dhcp` (`net ip`'s too), or `static` (root's, saved) |

- The longest prefix wins. For the same prefix, `static` comes before the others.
- `connected` and `dhcp` routes come and go with their interface. Up to 8 static ones.
- **A static route stays when its interface is down or gone, and what it covers is then lost.** That
  keeps traffic meant for a tunnel from leaving in the clear.
- A route with a gateway is in use only while the gateway is in the interface's subnet. Otherwise,
  as on another Wi-Fi network, what it covers is lost too. For addresses in the interface's own
  subnet lwIP asks for no gateway: they are reached directly, whatever a route says.
- `route add … wifi`, without a gateway, uses the interface's own. Without that one it is lost.
- **Wi-Fi's subnet can't take public addresses from a static route.** The netmask comes from whoever
  runs the Wi-Fi network. For an address that a static route sends elsewhere, the default or any
  other, Wi-Fi's subnet counts only if it is inside private, shared or link-local space (RFC 1918,
  6598, 3927). A wider or public one is logged, and those addresses follow the static route. The
  same holds while the saved routes can't be read. Hosts there still reach the board (§4, rule 2).
  Private addresses that a network claims do go to it: a provider's servers with such addresses
  need a route of their own.
- **The board's own Wi-Fi network (`ap`)** has its connected route only. No static route leads there,
  it is never the default, and only its subnet's hosts may send to the board there
  ([access-point.md](access-point.md) §5).
- An interface without an address counts as down.
- `127.0.0.0/8` has no route. Link-local addresses (RFC 3927) that no other route has are reached on
  Wi-Fi directly.
- A tunnel's own address is the tunnel's whatever the routes, also if Wi-Fi is given the same one.
  Wi-Fi's own is looked up like any other, as the network picks it. Broadcast (255.255.255.255) and multicast go over Wi-Fi, as today.

The table is replaced as a whole under lwIP's lock, as it is read in interrupts. A lookup walks at
most a dozen entries in RAM.

## 4. The rules

1. **A socket tied to an interface** uses that one, whatever the table says (§5).
2. **A connection that has an address** leaves through the interface with that address. So SSH from
   the LAN, or through its router, still works when the default route is a tunnel's, and a
   connection never moves to another interface when a route changes.
3. **Everything else** goes by the table. Its first packet picks the interface and so the address.
4. **No route:** "no route to host" to the user, at once, not a timeout.

**The hook never answers NULL.** For no route, `unreachable`, an interface that is down, and a source
address no interface has, it answers with a sink: a `netif` of our own that is never in lwIP's list,
has no address, and whose output returns `ERR_RTE`. lwIP would otherwise fall back to its own
choice (§2). So that nothing passes the hook, `netif_default` is unset too, right after the driver
sets it (`CYW43_CB_TCPIP_INIT_EXTRA`). `ping`'s Tab completion offers Wi-Fi's own gateway.

`tcp_connect()` to the sink may still return `ERR_OK`, so what opens connections (`src/tls/tls.c`, and
with it `fetch`, mail and Lua) asks the table first and reports rule 4. `ping` and UDP get the sink's
`ERR_RTE` at once.

The gateway hook takes the best route among those of the interface the packet is leaving by, else that
interface's own gateway. So an answer sent over Wi-Fi by rule 2 uses Wi-Fi's gateway while the
default route is the tunnel's.

The answer to a ping is prepared before lwIP sees it (`sos_ip4_input()`, `src/net/rxpool.c`), which
asks for the gateway's hardware address: it has to take the same gateway as the hook.

ICMP redirects don't change the table: lwIP ignores them, and that stays so (firewall.md §3.2).

**What it costs:** less than this test can see. SFTP downloads from a Pico Plus 2 W, 2026-12-24, a 3 MB
file again and again for about 66 s an image, each image linked in one of several layouts of its code
in flash:

| Image | Core 0, ms a KB | Median KB/s |
|---|---|---|
| without the hooks, three layouts | 1.60, 1.62, 1.70 | 203, 183, 147 |
| with them, two layouts | 1.70, 1.57 | 169, 187 |
| before the packet filter ([firewall.md](firewall.md)) | 1.67 | 198 |

The averages agree, 1.64 and 1.64 ms, but images that should cost the same differ by up to 8 %, so a
cost smaller than that could hide. The speed says little: it follows the air, and single downloads
that day gave from 76 to 330 KB/s.

## 5. What must not follow the table

| Traffic | Goes by | Why |
|---|---|---|
| WireGuard's UDP | Wi-Fi | it would go into itself |
| DHCP | its interface | |
| time sync: NTS key exchange, NTP | Wi-Fi | the tunnel waits for a checked clock |
| looking up the tunnel's peer, and the servers of NTS | Wi-Fi's DNS servers, over Wi-Fi | the same two reasons |

- A field in `tls_opts_t` asks for it for the key exchange, its lookup (`net_resolve_wifi()`) as well as its connection, and `udp_bind_netif()` does it for NTP.
  `timectl` says so while the default route is another interface's.
- An answer to a socket tied to the interface it came in on passes the check on incoming addresses
  (§7), if it is from the host that socket is connected to.
- `timectl sync sntp`, the unauthenticated sync root can ask for, uses lwIP's client, whose socket
  and lookup are private. It is refused while the default route isn't Wi-Fi's, and says why.

## 6. DNS

A tunnel's interface is there from `wg on`, with or without a peer that answers. So the lookups the
tunnel needs in order to start can't depend on lwIP's servers, which may be in the tunnel:

- **SOS makes those lookups itself**, one at a time, a second one waiting for the first: a small query for an A record over its own
  socket tied to Wi-Fi, to Wi-Fi's servers (`src/net/dns_wifi.c`). Random id and port, the answer
  only from the server asked, 3 tries within 5 s, the servers in turn, a parser of its own with a fuzzer. Nothing is kept. It needs
  one more UDP socket (`MEMP_NUM_UDP_PCB`).
- **Everything else uses lwIP's**, whose servers are those of the interface with the default route:
  Wi-Fi's from the lease or `net dns`, a tunnel's from its settings. They change when the default
  route is set or removed, not when a tunnel's session comes or goes. While the tunnel is down its
  lookups are lost like the rest. With no default route there are no servers.
- A tunnel can't be the default route without DNS servers in its settings.
- **One function owns lwIP's list of servers.** It is `dns_servers_use()`
  (`src/net/dns_servers.c`). lwIP's DHCP client wrote it at every renewal, which would put the LAN's
  servers back. A patch (`src/net/patches/lwip-dhcp-dns.patch`) makes it hand them to that file, which keeps the lease's
  servers for when lwIP's list holds the tunnel's.
- **The tunnel's servers are asked through the tunnel, whatever Wi-Fi's subnet is.** The longest
  prefix wins, so a Wi-Fi network that claims their addresses would get every lookup. While the
  tunnel has the default route they are in the table as routes of their own (`pinned`), before
  everything else, and nothing from their addresses gets in over Wi-Fi.
- Answers lwIP holds stay until they expire, and a query under way when root changes the default
  route goes on to the new servers. Both are accepted: names, asked for just before a change.

## 7. Commands and settings

    route                               the table, and what is in use
    route get 1.1.1.1                   which route that takes, and why
    route add 10.0.0.0/8 wg             (root)
    route add 172.16.0.0/12 192.168.1.2 (root) through another router on the LAN
    route add default wg                (root)
    route del 10.0.0.0/8                (root)
    route keep | reset                  (root)

- **A change that would cut off the session that made it is on trial**, as for the filter's rules
  (firewall.md §5): 60 s, then back, unless `route keep` comes from a new session or the console.
  It is one trial for both (`src/net/net_trial.c`): while a route is on trial, `fw` takes no change
  either. A change cuts off if a packet from the session's address would be dropped on its interface
  (below), or if the answers would take another gateway than now, as nobody knows whether that one
  works. For a session through the tunnel the same is asked of the way to its peer.
- A session through the tunnel may change the default route too: after a restart the tunnel waits
  for the time servers and its peer's address, and neither follows the table (§5). One change is
  refused to it: another default router on the LAN while the peer has a route of its own. The tunnel
  would go on, a new session would prove nothing, and with a wrong router it wouldn't start again.
- **Loaded before Wi-Fi starts**, from the network record. Until then nothing has a route.
- **If the saved settings can't be read**, for whatever reason, there is no default route: traffic
  meant for a tunnel must not go over Wi-Fi. SSH from the LAN isn't affected by that, but the filter
  is closed then too (firewall.md §4, which also says how it ends).
- `config reset` erases them, and the ones in use. After damage `fw reset` replaces the whole record,
  the routes too, and the default route is back without a restart.

**WireGuard** gets a list of the addresses its peer may send from, like `AllowedIPs`: up to 4
prefixes besides the tunnel's subnet. Packets from others are dropped, and a route to `wg` outside
the list is refused with the reason. `route add default wg` also needs DNS servers for the tunnel,
and any route to a network behind the peer needs an explicit policy of the filter's for `wg`.
`wg setup` asks for that policy before it takes such networks, as their hosts can send to the board
from then on, with or without a route. `fw reset` keeps it. Two prefixes of /1 are taken as `/0`.
When `wg setup` takes away what a saved route needs, the route stays and is named: what it covers
goes into the tunnel, or is lost, and not over Wi-Fi.

**`wg import <file>`** takes a standard WireGuard file and nothing else (`src/net/wg_file.c`, with a
fuzzer): no provider's own form is known to the firmware (the user, 2026-12-27, #1803). A script makes
the file from those, `apps/vpnconf`. All of the file is checked before anything is saved, in one record.
Its private key goes into that record beside the board's own, which stays for `wg key own`. What the
board doesn't take is left out and named; a second peer or address, and a setting WireGuard doesn't
have, are errors. It adds no route: what goes to a provider is root's to say.

**The check on incoming addresses** becomes general, on every interface, the tunnel's too. Today
`sos_ip4_input()` drops what comes over Wi-Fi to or from an address of the tunnel's.

1. A packet for an address of another interface than the one it came in on is dropped, as today.
2. The longest route for the source is looked up. If it is a connected or static one to another
   interface, up or down, the packet is dropped. `unreachable` counts as another interface. A host in
   the subnet of the interface it came in on passes if that subnet is the longest, also when §3
   doesn't count it. So a Wi-Fi network can still pass for a part of a tunnel's range: a rule of the
   filter's that allows by address should name the interface too.
3. The default route doesn't count in this, nor do prefixes of /1, which some providers write in its
   place. Otherwise SSH from behind the LAN's router would stop with a tunnel as default.
4. DHCP passes, and so does what answers a socket tied to the interface it came in on: WireGuard's,
   NTP's, §6's and the key exchange's, whose servers may be inside a route to the tunnel.

`wg_covers()`, by which a `fetch` through the tunnel takes a smaller window, asks the table.

| In the network record (settings-store.md §4) | Bytes, with the 4 of each field's header |
|---|---|
| the routes: 8 of 10 bytes | 84 |
| the networks behind the peer: 4 of 5 bytes | 24 |
| the tunnel's DNS servers: 2 of 4 bytes | 12 |

## 8. Decisions

The user, 2026-12-24:

1. Traffic is lost, not sent over Wi-Fi, while a route's interface is down. A second choice per route
   (`route add default wg else wifi`) can be added later.
2. Gateways on the LAN are in the first version.
3. Time sync always goes over Wi-Fi. The local network sees that the board asks for the time, and
   from whom; and by §6 also the name of the tunnel's peer.

## 9. Phases

The filter's phases 1 to 3 come first (firewall.md §9).

| | | Tests |
|---|---|---|
| 1 | the table and the lookup, no SDK or lwIP in them (`src/net/route.c`) | host tests, a fuzzer for the text form |
| 2 | the hooks, the sink, no default interface, the check on incoming addresses; behaviour as today | the real lwIP on the host with two interfaces: a route longer than the LAN's subnet with its interface gone, a wide netmask; both boards |
| 3 | `route` and saved routes, for Wi-Fi and its gateways; changes on trial | host tests, a board |
| 4 | traffic tied to Wi-Fi, SOS's own lookup, one owner of the DNS servers | host tests: a renewal, a peer by name with the tunnel as default, a clock not yet checked |
| 5 | routes to `wg`, the default among them; its allowed addresses, `/32`, its DNS servers | against Linux. Packets recorded on a board's LAN: nothing but WireGuard, DHCP, ARP, and what §5 names |
| 6 | a provider's file (`wg import`) | a provider |

Cost, estimated: 6 to 9 KB of flash, about 1.5 KB of RAM, 1 KB of it for the names of the lookups in §6.
