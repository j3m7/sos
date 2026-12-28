# Name resolution: design note (#610, #616)

Status (2026-12-16): a record of the assessment, with the user's decisions. Both issues that
came out of it are built and closed: #616 (count lookup outcomes, so the resolver's table is
judged on evidence; PR #648) and #610 (show the resolvers, static resolvers, static IP settings:
`net dns`, `net ip`; PR #649). Encrypted DNS and an SOS-side cache were assessed and set aside;
the reasons are here so the question isn't reopened from scratch. §1 describes the board before
those two changes.

## 1. What the board does today

Name resolution is lwIP's stub resolver, used as it comes. SOS has no resolver module, cache,
configuration or command of its own.

- lwIP's DNS client is on (`LWIP_DNS`, config/lwipopts.h:56). Every other setting is the lwIP
  2.2.1 default: a 4-entry answer table (`DNS_TABLE_SIZE`), 2 servers, 4 retries per query,
  names up to 256 bytes, TTLs capped at 7 days (`DNS_MAX_TTL`), and the "secure" set on:
  random transaction ID, random source port, one outstanding query per name.
- The server addresses come only from the DHCP lease (`LWIP_DHCP_PROVIDE_DNS_SERVERS`, two).
  Nothing calls `dns_setserver`, no configuration field holds servers, and no command shows
  them: `net` (src/net/wifi_cmd.c, `cmd_net`) prints ip, gw and host.
- The interface address, mask and gateway likewise come only from DHCP (`dhcp_start`,
  src/net/wifi.c:233). The board's hostname goes out with the DHCP request
  (src/net/wifi.c:302), which is how the LAN's router resolves `sos` (docs/development.md,
  "The board's name from inside the VM").
- IPv4 only: URL parsing refuses a bracketed IPv6 host (src/net/http_msg.c:100) and lwIP's IPv6
  is off. No mDNS, no local host list.

Every caller uses the same pattern: one `dns_gethostbyname()` under the lwIP lock, an id as the
callback argument so a late answer to an abandoned lookup is ignored, then a done/ok flag read
by the caller's poll:

| Caller | Where | Note |
|---|---|---|
| TLS and plain TCP | src/tls/tls.c:795 | the path for `http`, `fetch`, `tls roots add`, mail (IMAP and SMTP), the time-zone bundle and NTS-KE; the lookup counts against the connection's timeout and shows as "DNS lookup" in the step timings |
| `ping` | src/net/ping.c:342 | 20 s backstop |
| Lua `sos.net.resolve(host)` | src/script/script_net.c:79 | one lookup at a time, 20 s backstop, the address as text |
| NTS time query | src/time/nts.c:354 | the NTP server the key exchange named |
| SNTP fallback | lwIP's SNTP client | resolves its own server (`SNTP_SERVER_DNS`, lwipopts.h:91) |

`dns_gethostbyname()` returns `ERR_OK` at once for an IP literal or a name in the table,
`ERR_INPROGRESS` when a query goes out, and another error (`ERR_MEM` when all four slots hold
queries in flight) otherwise. The callers only distinguish "done" from "not yet"; every failure
reads "DNS lookup failed".

### 1.1 lwIP's answer table

What the 4-entry table does, from lwIP 2.2.1's `core/dns.c`:

- One IPv4 address per name: the first A record after any CNAME chain; the rest of the answer
  is dropped, so there is no failover to a second address.
- Hits are by exact name, case-insensitive. The answer's TTL is counted down once a second and
  capped at 7 days; a TTL of 0 is not cached.
- No negative caching: a name that fails (NXDOMAIN, or a timeout after 4 retries) frees its slot
  and the next caller asks again.
- Replacement is by insertion age, not last use: with no free slot, the oldest completed entry
  is overwritten even if it was just hit. If all four slots are queries in flight, a fifth
  lookup fails at once with `ERR_MEM`.
- Duplicate lookups of a name already being asked attach to the same query.
- The table is never flushed: a Wi-Fi reconnect, a DHCP renewal or a move to another network
  keeps old answers until their TTL runs out. That matters only for split-horizon names.
- Each entry is about 272 bytes (the 256-byte name buffer dominates): the table is just over
  1 KB.

Nothing in SOS caches above this. Mail resolves its server at every sync, which hits only if
the previous answer's TTL is still alive; Gmail's TTLs are a few minutes, so an hourly sync
nearly always sends a query.

## 2. Securing DNS: assessed, set aside

### 2.1 What a forged answer can do here

- Nothing against the TLS callers. Every one verifies the server certificate against the host
  name, so a wrong address ends in a failed handshake: a denial of service, not an
  impersonation. Mail is implicit TLS only (993, 465), nothing to downgrade. The NTP server named
  by NTS-KE is authenticated by the cookies, so spoofing it is also only a denial of service.
- Unprotected answers: plain `http://` fetches, `ping`, Lua `sos.net.resolve`, and the SNTP
  fallback (unauthenticated regardless).
- Privacy: every name the board looks up crosses the LAN and reaches the resolver in clear. For
  a board that polls one mail provider that is little.
- Off-path poisoning needs a 32-bit guess (transaction ID and source port), with one query
  outstanding per name: lwIP's defaults.

So encrypted DNS would buy privacy and resistance to spoof-induced failures, not authentication.

### 2.2 The options and their cost on this board

| Option | Cost | Verdict |
|---|---|---|
| DNS over TLS (RFC 7858) to a configured resolver | a TLS connection per cold lookup: `TLS_HEAP_NEEDED` (64 KB) free at the handshake peak and hundreds of ms added to every cold `http` or mail connection; or one of the three TLS slots (`TLS_MAX_CONNS`) and its heap held permanently for a kept-alive connection. Our own DNS wire-format code and cache, since lwIP's resolver is UDP-only and internal. Verification works with the current wolfSSL setup by dialing the resolver's address and checking the certificate against its name; Quad9 and Cloudflare chain to DigiCert and Google to a GTS root, each to be approved on the board (`tls roots add`). | not now |
| DNS over HTTPS | the same TLS cost; the existing HTTP client already does POST with a body, so the smaller implementation. Quad9, Cloudflare and Google accept HTTP/1.1 with `application/dns-message`. | the one to pick if ever |
| DNSSEC validation on the board | chain building, EDNS0 with TCP fallback for large answers, trust-anchor rollover (RFC 5011); most names the board visits are unsigned; TLS already gives the authentication DNSSEC would | no |
| DNSCrypt, oblivious DoH | niche | no |

Any encrypted option has a bootstrap problem: a fresh boot with no RTC time cannot verify a
resolver's certificate, and getting the time needs a lookup of the NTS server. The rule would
have to be "plain DNS while the clock is unverified", which belongs in the clock-trust design
([time-trust.md](time-trust.md), #488), not bolted on later.

**Decision (the user, 2026-12-01): leave DNS plain.** #610 covers the part with value: choosing
which resolver the board trusts and seeing which one it uses. If encrypted DNS is ever wanted,
shape #610's resolver setting as an address plus an optional name or URL so DoH needs no second
field.

## 3. Caching: measure before building

### 3.1 How lwIP could use a cache of ours

lwIP 2.2.1 gives two compile-time wiring points in lwipopts.h; no patch to lwIP is needed, but
neither is a full takeover:

- `DNS_LOOKUP_LOCAL_EXTERN(name, namelen, addr, type)`: a function lwIP calls at the top of
  every lookup, before its own table, under the lwIP lock. Return the address with `ERR_OK` and
  the caller gets a synchronous hit (the same path as "an IP address or a cached name", which
  every caller handles). It is read-only: lwIP never reports answers to it. Filling our cache
  means one SOS wrapper around `dns_gethostbyname()` whose found-callback inserts the result.
  The callback carries name and address but no TTL, so our cache would use a lifetime of its
  own (a few minutes), and lwIP's table behind it would still honour the real TTL unless
  `DNS_MAX_TTL` is set to 1 so lwIP forgets after a second. The hook must be a quick scan of a
  static table, no allocation. What it buys: a table of the size we want, negative entries for
  failed names, a flush on Wi-Fi reconnect, a listing for `net`, hit and miss counters. Still
  one address per name.
- `DNS_LOCAL_HOSTLIST` with `DNS_LOCAL_HOSTLIST_IS_DYNAMIC`: a runtime name-to-address list
  (`dns_local_addhost`/`removehost`/`iterate`), consulted first, no expiry. An /etc/hosts, not a
  cache: about twenty lines to expose as `net hosts add <name> <addr>` saved in config, for a
  LAN device without a DNS name or to pin a name. Allocates from lwIP's own memory pool.

The asynchronous hook that lets an external resolver take over a whole lookup
(`LWIP_HOOK_DNS_EXTERNAL_RESOLVE`) is in lwIP's development branch, not in 2.2.1. Without it,
full control means not calling lwIP's resolver at all: our own UDP DNS client (about 400 lines)
using the DHCP-provided servers from `dns_getserver()`. That is the only route to real TTLs,
several addresses per name with failover, and negative caching with the right lifetime. lwIP's
SNTP client would keep using lwIP's resolver, which is fine.

### 3.2 What the evidence would most likely show

The board's own periodic lookups (mail sync, NTS sync) are spaced further apart than the TTLs
they get back (about five minutes from Gmail and Cloudflare), so they miss whatever the table's
size. The cache matters only inside bursts: a sync touching IMAP then SMTP, a redirect chain,
`tls roots add` following an AIA chain, a Lua script looping over hosts. Four slots fall short
only when more than four distinct names are used within their TTLs, e.g. two mail accounts plus
NTS in the same five minutes. The prediction: a day of normal use shows evictions in the single
digits and no refusal.

### 3.3 Observing the table

Three ways, in order of cost:

1. **Count outcomes at the call sites** (#616): classify each `dns_gethostbyname()` result as
   hit (`ERR_OK` for a name), miss (`ERR_INPROGRESS`) or refused (anything else); three counters
   in `net`; a ring of the last names with the time of their last answer, and a debug-level log
   line when a name is asked again soon after its last answer. Read against the names' TTLs
   (from `dig` on the development machine), a miss inside the TTL is an eviction. The refused
   case gets its own message instead of "DNS lookup failed". About fifty lines, no lwIP change.
2. lwIP's `DNS_DEBUG` output ("found", "flush", "use DNS entry n", "table is full"): an eviction
   is "use DNS entry n" for a slot that held an answer. SOS routes lwIP's diagnostics nowhere
   and lwIP's stats module has no DNS counters, so this is a debug build with diagnostics on
   the console. More noise, less information.
3. Count queries at the resolver: every query the board sends is a miss. Needs a router that
   logs DNS queries; the VM cannot see the board's traffic (libvirt NAT, board on Wi-Fi).

**Decision (the user, 2026-12-01): instrument first (#616), decide on the table or an SOS-side
cache from a day's numbers on dev-1.** A larger lwIP table costs about 272 bytes per entry and
nothing else; the SOS-side cache through the hook is worth it only for the flush and the
listing, since its fixed lifetime serves an address at most a few minutes stale, harmless where
TLS verifies the peer. Writing our own resolver needs a real need for TTL correctness or
multi-address failover, not seen on this board.

## 4. Resolvers and addresses by hand (#610)

Three pieces, the first independent and small:

1. `net` shows the resolvers in use and their source: `dns:   192.168.1.1 (dhcp)` or
   `dns:   9.9.9.9, 149.112.112.112 (static)`.
2. Static resolvers: up to two addresses (`DNS_MAX_SERVERS`) in the configuration (new TLV tags,
   src/core/config_tlv.c), `net dns <addr> [<addr>]` / `net dns auto`. When set they win over the
   lease: lwIP's `dhcp_bind` overwrites the servers on every bind, so the override is re-applied
   from wherever wifi.c learns the link is up, and once at startup in static-IP mode.
3. Static IP settings: address, prefix and gateway in the configuration, `net ip
   <addr>/<prefix> <gateway>` / `net ip auto`. When set, wifi.c does not start DHCP but calls
   `netif_set_addr` before the join, and requires the static resolvers (or falls back to the
   gateway with a note). Takes effect at the next `wifi connect`, like `hostname`. Validation on
   set: valid dotted quads, prefix 8..30, not the network or broadcast address, gateway inside
   the subnet, no 0.0.0.0 resolver. A wrong static address locks SSH out; the console still
   works and `net ip auto` or `config reset` recovers. A static address is not registered with
   the router's DNS, so the `sos` name stops resolving on the LAN.

Both overrides are plain (not secret) fields, exported and provisioned like `ntp_server`. The
hosts list of §3.1 fits here too if wanted. The issue carries the acceptance list.

## 5. Not changed by any of this

- IPv4 only, as the rest of the stack.
- #490 (IP-literal hosts for TLS, [tls-roots-add.md](tls-roots-add.md)) is about what is
  resolved, not which resolver answers.
- The audit (2026-11-30) touched DNS only through #490 and F155 (a card change during a
  download's DNS and handshake steps).
