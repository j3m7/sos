# Routing: design note

Status (2026-12-24): draft for the user's decisions (§8). Nothing is built. Wanted by the user as a
general part of the network code, not one of the WireGuard tunnel's ([wireguard.md](wireguard.md)).
Its companion is the filter for incoming traffic, [firewall.md](firewall.md).

## 1. What it is for

Which interface a packet leaves through, and what happens when that one isn't there. Uses:

- all internet traffic through a tunnel: a commercial VPN, or a server of one's own;
- other networks behind the tunnel's peer (`10.0.0.0/8` at home, the internet over Wi-Fi);
- a network behind another router on the LAN;
- later interfaces: Ethernet, USB networking, a second tunnel.

Not wanted: forwarding between interfaces. The board stays an end point (`IP_FORWARD` is 0).

## 2. What there is today

- lwIP picks the interface whose subnet has the destination, else `netif_default`, which the Wi-Fi
  driver sets to itself. The gateway is the one from DHCP or `net ip`: one per interface.
- lwIP looks the route up again for every packet, by the connection's own address and the
  destination. A source hook (`LWIP_HOOK_IP4_ROUTE_SRC`) is asked first; without an answer from
  it the rule above applies. Another (`LWIP_HOOK_ETHARP_GET_GW`) can name another gateway.
- `tcp_connect()` takes the address of the interface it is routed to, so from then on a connection
  has a source address of its own. It fails at once with `ERR_RTE` if there is no route.
- WireGuard's own UDP is tied to Wi-Fi (`udp_bind_netif()`), and the tunnel's subnet never goes out
  over Wi-Fi (wireguard.md §5.4).

## 3. The table

| Part of a route | |
|---|---|
| destination | a prefix, `0.0.0.0/0` for the default |
| target | an interface by name (`wifi`, `wg`), with a gateway on it if it has any; or `unreachable` |
| from | `connected` (an interface's subnet), `dhcp`, or `static` (set by root, saved) |

- The longest prefix wins. For the same prefix, `static` comes before `dhcp`.
- `connected` and `dhcp` routes come and go with their interface. Up to 8 static ones, saved.
- **A static route stays when its interface is down, and what it covers is then lost.** That is
  what keeps traffic meant for a tunnel from leaving in the clear. It is today's rule for the
  tunnel's subnet, made general.

## 4. The rules

1. **A socket tied to an interface** uses that one, whatever the table says (§5).
2. **A connection that has an address** leaves through the interface with that address. So SSH from
   the LAN, or through its router, still works when the default route is a tunnel's, and a
   connection never moves to another interface when a route changes.
3. **Everything else** goes by the table. Its first packet picks the interface and so the address.
4. **No route:** `ERR_RTE` at once, "no route to host" to the user, not a timeout.

The hook does 2 and 3. For 4, `netif_default` has to stay unset, as lwIP falls back to it when
the hook has no answer; the driver sets it whenever Wi-Fi starts. `ping` reads it for the
gateway's address, and would ask the table.

Lookups run in lwIP's context, for every packet: a walk over at most a dozen entries in RAM.

## 5. What must not follow the table

| Traffic | Goes by | Why |
|---|---|---|
| WireGuard's UDP | Wi-Fi | it would go into itself |
| DHCP | its interface | |
| time sync (NTS key exchange, NTP) | Wi-Fi | the tunnel waits for a checked clock |
| the lookup of the tunnel's peer | Wi-Fi's servers | there is no tunnel yet |

An owner of traffic asks for it by an argument (`net_open(..., NET_VIA_WIFI)`), not by an address in
the table. Time sync needs that in `src/tls/tls.c` and `src/time/nts.c`. `timectl` says which way it
went.

## 6. DNS

Queries carry no name of who asked, so the servers have to belong to the route:

- Each interface has its servers: Wi-Fi's from DHCP or `net dns`, a tunnel's from its settings.
- The servers in use are those of the interface that has the default route.
- lwIP has one list of servers and one table of answers. Both are swapped and emptied when the
  default route's interface comes or goes. Every lookup already passes through `net_resolve()`,
  and is refused there while the default route is down, but for those of §5.
- Those two lookups are needed only while the tunnel is down, so the two lists are never wanted at
  once. The NTS server's name may be looked up through the tunnel while it is up; its packets go
  over Wi-Fi all the same.

To prove first: that lwIP's table can be emptied without changing lwIP, with queries in flight.

## 7. Commands and settings

    route                               the table, and what is in use
    route get 1.1.1.1                   which route that takes, and why
    route add 10.0.0.0/8 wg             (root)
    route add 172.16.0.0/12 192.168.1.2 (root) through another router on the LAN
    route add default wg                (root)
    route del 10.0.0.0/8                (root)

- Saved in the feature record (`FEATREC_ROUTES`, the next free tag): 10 bytes a route, 80 at most.
- An unreadable record leaves no static routes, and traffic meant for the tunnel would go over
  Wi-Fi. So if the record is there and doesn't open, there is no default route until root says so.
- `config reset` erases them.
- **WireGuard** gets a list of what its peer may send, like `AllowedIPs`; today it is the subnet.
  Packets from outside it are dropped, and a route to `wg` outside it is refused with the reason.
- `route add default wg` is refused until the firewall has rules for `wg` (firewall.md §4).

**The check on incoming addresses** becomes general too. Today `sos_ip4_input()` drops what comes
over Wi-Fi from an address of the tunnel's. The rule: a source covered by a connected or static
route, other than the default one, must come in through that route's interface. The default
route is left out, or SSH from behind the LAN's router would stop with a tunnel as default.

## 8. Decisions wanted

1. **Traffic is lost, not sent over Wi-Fi, while a route's interface is down.** Recommended: always.
   The alternative is a second choice per route, `route add default wg else wifi`; it can be added
   later.
2. **Gateways on the LAN** in the first version? Recommended: yes. It is one more hook and 4 bytes.
3. **Time sync always over Wi-Fi.** Recommended: yes. The local network then sees that the board
   asks for the time, and from whom.

## 9. Phases

| | | Tests |
|---|---|---|
| 1 | the table and the lookup, no SDK or lwIP in them (`src/net/route.c`) | host tests, a fuzzer for the text form |
| 2 | the hooks, no default interface, the check on incoming addresses; behaviour as today | the real lwIP on the host, two interfaces; both boards |
| 3 | `route`, saved routes | host tests |
| 4 | traffic tied to Wi-Fi, DNS per interface | host tests; packets recorded on a board's LAN: nothing but WireGuard, DHCP, ARP, time and the peer's lookup |
| 5 | WireGuard: allowed addresses, `/32`, a provider's file (`wg import`) | against Linux; then a provider |

Cost, estimated: 4 to 6 KB of flash, under 0.5 KB of RAM.
