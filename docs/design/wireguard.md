# WireGuard: design note

Status (2026-12-23): phases 1 to 3 are written and host tested. The firmware has the tunnel
unless built with `-DSOS_FEATURE_WIREGUARD=OFF`, and it has run on one board, a Pico Plus 2 W (§3.4). The queue
results come from a host prototype, the CPU figures from instruction counts; §3 says how far each
can be trusted. §8 lists what the user has decided and still has to.

## 1. Goal and scope

Reach the board (SSH, SFTP) from anywhere without a forwarded port, and let its own connections
reach hosts behind the tunnel. SOS is a WireGuard peer, not a gateway.

In version 1: one peer, IPv4, one tunnel subnet, the board starts the handshakes, an optional
preshared key, keepalives, built as `SOS_FEATURE_WIREGUARD` (off means no code and no RAM).

Not in version 1: sending all traffic through the tunnel (it came later: §5.4), several peers, forwarding for
other devices, IPv6, Tailscale's control protocol.

## 2. What SOS has already

- X25519 (Thumb-2 assembly), ChaCha20-Poly1305 and the DRBG are in use. BLAKE2s and
  XChaCha20-Poly1305 are in `lib/wolfssl` and need turning on.
- lwIP takes a second interface as configured (`LWIP_SINGLE_NETIF` is 0), and picks it by subnet.
- The SSH server listens on every address, so it answers on the tunnel's without a change.
- Records in flash are sealed with a key from the root secret, so a private key can be stored.
  The configuration record itself is full (§5.5).

## 3. What was tried on the host

### 3.1 Interoperation

`tools/test/wg-interop.py` (ctest `wg_interop`) runs `wg_proto.c` against Linux's own WireGuard
in a private network namespace, without root. On Linux 7.3:

| Case | Result |
|---|---|
| 20 minutes of the protocol's time, a ping a second of 0 to 1,392 bytes | all answered, through 10 sessions |
| The board restarts, and Linux starts the handshake | dropped; ours is taken, and Linux's packets arrive |

A first prototype on the same primitives also showed: a changed packet is dropped by Linux, a wrong
preshared key gives no session, and a handshake with the clock 1 h behind the previous one gets
**no answer at all** (§5.3).

`tests/test_wg_proto.c` has the rest: an exchange recorded with Linux, replays, forged responses,
cookies, the timers. Cookies were tried only against the tests' own responder, not a busy server.

### 3.2 CPU

Instructions, counted in an emulator from the sources built with the Plus 2 W release flags:

| Operation | Instructions | Time at 150 MHz |
|---|---|---|
| Seal a 1,424-byte packet, C (as built today) | 44,167 | 0.29-0.40 ms |
| The same, Thumb-2 assembly | 35,668 | 0.24-0.32 ms |
| Seal 64 bytes, C | 4,343 | about 0.03-0.04 ms |
| X25519, shared secret | 448,502 | 3.0-4.0 ms |
| X25519, public key | 165,094 | 1.1-1.5 ms |
| A whole handshake (1 public key, 3 shared secrets, about 21 HMACs) | about 1.75 million | 12-16 ms |

The times assume 1.0 to 1.35 cycles an instruction. That comes from #219's 4 ms of X25519 per TLS
handshake: 1.0 if it covers both of a handshake's operations, 1.35 if only the shared secret.
Flash cache misses, copies and lwIP's own work are not in it. The assembly saves about 19 %:
worth having later, not needed first.

### 3.3 Queues and throughput

SOS's `config/lwipopts.h` in lwIP on the host, through the kernel's tunnel, with 20 ms of round
trip and 20 Mbit/s. "Pass" is how long the main loop is away between turns; each packet was
charged 0.35 ms. One run per cell, KB/s received:

| Receive queue | Window | pass 1 ms | pass 5 ms | pass 20 ms |
|---|---|---|---|---|
| 4 | 8 segments | 473 | 363 | 111 |
| 8 | 8 segments | 465 | 428 | 312 |
| 16 | 8 segments | 474 | 434 | 349 |
| 4 | 16 segments | 443 | 118 | 149 |
| 8 | 16 segments | 908 | 816 | 155 |
| 16 | 16 segments | 939 | 851 | 651 |

- **The receive queue must hold a TCP window.** One that is smaller collapses when the loop is
  busy. The window every connection but `fetch` uses (`SOS_TCP_WND_SMALL`) is 11,680 bytes: 9 of
  the tunnel's 1,380-byte segments, not 8. With `src/net/wg_if.c` and no delay on the network,
  1.5 MB from Linux at a pass of 1 ms took 1.0 to 3.8 s with 8 packets of queue, some of them
  dropped, and 0.92 to 0.97 s with 10, none dropped (three runs each). 12 were no better.
- Sending is less sensitive: 4 and 8 packets both gave about 410 KB/s at 5 ms, 235 and 375 at
  20 ms. lwIP keeps what the queue refuses and tries again.
- The host's Wi-Fi, SD card and TLS costs are zero, so these compare settings; they do not
  predict the board's speed.

### 3.4 On a board

A Pico Plus 2 W at 218 MHz, Release build with the test commands, 2026-12-23, against Linux's
WireGuard on the same LAN:

| Case | Result |
|---|---|
| Ping, 200, tunnel and direct | 7.8 ms and 7.0 ms on average; none and 2 lost |
| `httpd` sends 2 MB, two runs each | tunnel 111 and 144 KB/s, direct 161 and 129 KB/s |
| `fetch` of 2 MB to the card through the tunnel, one run | about 360 KB/s, hash right |
| The main loop during that `fetch` | the tunnel took 20 % of it, 2.0 ms a pass, 8.0 ms at most |
| Packets lost to a full queue | none |
| Heap while on | 21.9 KB more |
| Main stack peak | 3,700 of 8,192 bytes |
| Two new sessions during 165 pings, one a second | 1 ping lost, not beside a new session |
| Wi-Fi link dropped; `wifi connect` | answered again after 4.8 s; 5.6 s |
| Reboot | answered again about 13 s later, 1 s after Wi-Fi joined |
| Settings, the board's configuration too | kept over a reboot |

A Pico 2 W at 150 MHz, the same day, against the same kind of peer; 3 MB files by SFTP, 2 to 3 MB by
`fetch`:

| Case | Tunnel | Direct |
|---|---|---|
| Ping, 30 | 12 ms on average, none lost | |
| SFTP to the board | 179 KB/s | 284 KB/s |
| SFTP from the board | 143 KB/s | 185 KB/s |
| `fetch` to the card | 82 KB/s | 85 KB/s |

Files and hashes were right, no packet was refused or lost to a full queue, and the tunnel took
21.5 KB of heap. `fetch` is slow there without the tunnel too: 444 KB/s into a pipe, so the card's
writes take the time. With the tunnel's subnet set to the LAN's own, the board got its lease after a
reboot and was reached by SSH (§5.4).

Both boards with a peer across the internet, about 35 ms away, 2026-12-24. The Pico Plus 2 W lost 7 %
of its packets on the way to the access point that day, with the tunnel or without:

| Case | Pico 2 W | Pico Plus 2 W |
|---|---|---|
| Tunnel up after | 6 s | 8 s; 26 s |
| Ping, 50 | 40 ms on average, none lost | 75 ms, most answered |
| SFTP to the board and back, same file | 86 and 58 KB/s | 65 and 23 KB/s |
| `fetch` of 2 MB, hash right | 184 KB/s | 122 KB/s |
| Peer restarted while the board sends: back after | 15 s | 15 s |
| Peer restarted while the board is idle | | called after 97 s, up after 122: the packet that opens the session was missing in the trace, the next keepalive did it |

SSH logins and SFTP through the tunnel work on both boards. Not tried: a run of many hours. The longest renewal test is the host's 20 minutes (§3.1).

## 4. Cost

| | |
|---|---|
| Static RAM | under 0.5 KB |
| Heap while the tunnel is on | about 22 KB, taken at the start and the same idle or busy: 21 KB for 10 packets in and 4 out, 1 KB of state |
| Heap left on a Pico 2 W, tunnel on, one SSH session | 287 KB of 372. A TLS connection needs 64 KB free to start |
| Heap while it is down | none |
| Stack | crypto peaks at about 0.8 KB below its caller |
| Flash | 31 KB (debug build) |
| CPU, 100 KB/s | about 2-3 % of core 0 for the crypto |
| CPU, 400 KB/s | about 8-12 % of core 0 for the crypto |

## 5. Design

### 5.1 Our own protocol code on wolfCrypt

Decided 2026-12-23. `src/net/wg_proto.c`: handshake, key derivation, packets, the replay window.
No lwIP and no SDK in it, so the host tests and a fuzzer run it as it is.

The alternative is [wireguard-lwip](https://github.com/smartalock/wireguard-lwip) (BSD-style
terms, active). It does its crypto inside lwIP's callbacks, which in SOS are interrupts, and
brings its own copies of primitives SOS has. Its interface half would be rewritten and its crypto
replaced; what is left is small. It stays useful as a reference.

### 5.2 Where the work happens

- **Receive callback (interrupt):** check type, length and the index the message names
  (`wg_expected()`), copy into the receive queue, wake the loop. What doesn't fit there, or can't
  be the peer's, is dropped and counted.
- **Interface output (thread or interrupt):** copy into the send queue, or `ERR_MEM` when full.
- **`wg_if_poll()` (main loop, after `wifi_poll()`):** opens and seals packets, hands the inner ones
  to lwIP under its lock, runs the timers. A handshake does one X25519 a pass. It returns when it
  wants to be called next: at once, or in 250 ms for the timers.

This is `src/net/wg_if.c`. Packets wait in the send queue while a handshake is under way, and are
dropped when the peer is given up or Wi-Fi is down, not sent late. The interface stays up without
a session (§5.4).

The crypto can't run in an interrupt even if the time were acceptable: with
`WOLFSSL_SMALL_STACK`, wolfCrypt allocates from the heap for every packet.

### 5.3 The clock

A peer remembers the newest handshake timestamp and ignores older ones without saying so
(§3.1). So:

- no handshake before `timesync_clock_checked()`;
- NTS, and the lookup of its server and of the peer's name, always go outside the tunnel;
- a timestamp is never lower than the last one sent since boot, `wg off` and `wg on` between them
  or not; `config reset` forgets it;
- `wg` says "waiting for the clock", and names the clock when handshakes go unanswered.

A clock that was far ahead and is then corrected locks the board out until the time catches up or
the peer is reset. The remedy is on the server; the man page must say so.

### 5.4 Routing

The tunnel's subnet goes to the tunnel, everything else to Wi-Fi: lwIP does this with no hook.
WireGuard's own UDP is tied to the Wi-Fi interface (`udp_bind_netif`).

The interface is there from `wg on`, before there is a network, the peer's address or memory for
the tunnel (`wg_if_claim()`): what is for the tunnel's subnet goes through the tunnel or is lost,
never out over Wi-Fi.

**When the Wi-Fi network has addresses of that subnet itself, they are that network's.** The
interface is taken away, or no host there could reach the board, at every boot. Connections through
the tunnel end then, and `wg` says why it is stopped. It comes back when the networks are apart
again (`place()`, looked at in every pass of the main loop). The same goes for the board's own Wi-Fi
network, `ap`.

The tunnel holds one of lwIP's UDP sockets and the lookup of its peer over Wi-Fi another
(`MEMP_NUM_UDP_PCB`).

More than the subnet goes through the tunnel by a route, all of it too. That is a general part of
the network code: [routing.md](routing.md) and [firewall.md](firewall.md). The address can be a `/32`
then, as providers give it: there is no subnet, and nothing goes there without a route.

The interface's MTU is 1,420. lwIP derives the segment size from it (1,380), and there are no
fragments in or out (`IP_FRAG`, `IP_REASSEMBLY` are 0), as today.

### 5.5 Configuration

| Field | Bytes with tag and length |
|---|---|
| private key (SECRET) | 36 |
| peer's public key | 36 |
| preshared key (SECRET) | 36 |
| endpoint host, up to 63 | 67 |
| endpoint port | 6 |
| tunnel address, prefix | 8 + 5 |
| keepalive | 6 |
| flags | 5 |
| **Total** | **205** |

**This doesn't fit the configuration record.** Its longest payload is 4,020 of 4,032 bytes since
groups and the clock settings: 12 are free. The web server's paths were kept out of it for the
same reason (httpd.md, decision 8), so whatever comes next has the problem too. The ways out:

| Option | Room | Cost |
|---|---|---|
| A. A second pair of records for features, WireGuard its first user | 4,032 bytes | 8 KB of flash below the lowest store; no more static RAM if it shares `config.c`'s buffers; the configuration record and its readers stay as they are |
| B. Two sectors for each configuration slot | 4,096 more | 8 KB of flash, about 8 KB more static RAM for the two slot buffers, and stores that move |
| C. Keep less for a newer firmware's fields (`CONFIG_CARRY_MAX` 1,024 to 512) | 512 | one line, but it only puts the question off, and a downgrade past many new fields leaves the board unconfigured sooner |

**Decided: A** (the user, 2026-12-23). It has the same sealing, A/B slots and tag list, and is
read only by the feature that needs it, so the keys aren't in `settings()` for everyone. `config
reset` has to erase it too. It would also hold several peers later. Settings that belong together
must stay in one record, as the two aren't written at once. C stays available as a stopgap.

**Replaced:** since step 4 of [settings-store.md](settings-store.md) the board's own key is in the
identity record and the rest of the tunnel in the network record. The rest of this section is how it
was until then.

Built: `src/core/featrec.c`, the slots and the field list, and `src/core/featstore.c`, this
board's side: the two sectors below the lowest store, and the key, made from the root secret and
the owner secret. `config reset` erases the record, and without the old owner secret one that
survived doesn't open. Both are in every build, so that a build without the tunnel erases them
too. Fields this firmware doesn't know stay in the list as they are.

**What else belongs there** (checked 2026-12-23). A setting can move if the provisioning tool
doesn't write it (it writes plain records, and this store takes only sealed ones), boot doesn't
need it early, and no login or key depends on it.

| Setting | Bytes | |
|---|---|---|
| the web server's start at boot (`FEATREC_HTTPD_ON`) | 5 | there from the start: the second user |
| write grouping (`ext4_group_*`) | 22 | can move; read when the card is mounted |
| log rotation | 12 | can move |
| `cron_off` | 5 | can move; a record that doesn't open must not turn cron on unasked |
| groups | 264 | stay: they name users and share `next_uid`, so both must be saved at once |
| more Wi-Fi networks | 400 | stay: the way back to a board, beside the first network |
| time zone, approved roots' hash, NTS server, static addresses | 110, 36, 67, 33 | stay: provisioned |
| clocks | 21 | stay: `clocks_boot()` runs right after the settings load |

Moving the three that can move frees 39 bytes, and each needs a migration. Not worth doing now.

The board makes the private key itself and shows only the public one. `config reset` destroys it.

### 5.6 Commands

`src/net/wg_cmd.c`: `wg` (state, last handshake, bytes, drops), `wg setup`, `wg on`, `wg off`,
`wg key` (the public key). Changes are root's, as for the other network settings (users.md §8.1).
`wg on` holds across restarts.

`src/net/wg.c` runs the tunnel: it waits for Wi-Fi, looks the peer's name up, takes the memory
(kept off the heap's reserve; without it, it says so and tries again every 30 s) and starts the
interface. A peer that hasn't answered 6 handshakes is looked up again, at most every 2 minutes.

### 5.7 Security

- The tunnel is one more way in for packets, not a login: SSH keys are still required.
- lwIP takes a packet for any interface's address from any interface, so anyone on the Wi-Fi network
  could reach the tunnel's address without the key, and was answered in the clear.
  `sos_ip4_input()` (`src/net/rxpool.c`) drops those, and what arrives over Wi-Fi from an address
  of the tunnel's.
- An inner packet must come from the tunnel's subnet or one of the networks named as behind the peer
  (at most 4), and be for the board's address.
- Anything that isn't a valid packet from the peer is dropped silently. The board answers no
  handshake it didn't start, so a stranger can't make it do X25519.
- What reaches the parser before authentication is a fixed header and a length. It gets a fuzzer.
- Optional: refuse SSH that doesn't come through the tunnel. It must not be able to lock out the
  console.

**After the peer restarts** it knows no session, and the board has to call again. It does so 15 s
after a packet of its own goes unanswered; with nothing but keepalives to send, when the session is
due for renewal: about 2 minutes with a keepalive of 25 s, up to 3 with a longer one. With a
keepalive of 0 an idle board doesn't call until it has something to send. A call from the peer doesn't hurry it: it can't
be told from a stranger's without the X25519 this design refuses them, and a peer set up as in `man
wg` has no address to call until the board has called. Kept so, and in the man page.

Keys that are too old to be used are wiped in every pass, with or without a network.

## 6. Risks

| Risk | How it is settled |
|---|---|
| Cycles per instruction, flash cache misses | §3.4 at 218 MHz; not timed per packet |
| Main loop held for tens of ms by other work | §3.4: no packet lost during a `fetch`; §3.3 shows the effect |
| 22 KB beside three SSH sessions and `mail sync` | it takes its memory at the start and leaves the heap's reserve, or waits |
| lwIP's 12 receive buffers and 32 KB heap shared with TCP | `wifi stats` in phase 4 |

## 7. Phases

| Phase | Content | Board |
|---|---|---|
| 0 | A test build that times a packet and an X25519, and reads the stack | yes |
| 1 | `wg_proto.c`, host tests, the kernel interoperation test, a fuzzer: **written** | no |
| 2 | Queues, interface, `wg_if_poll()`; host test with lwIP and the kernel: **written** | no |
| 3 | The feature records (§5.5), `wg` command, memory check, man page: **written** | done |
| 4 | Board runs: login, reconnects, renewals **done** (§3.4); SFTP and a Pico 2 W to do. No overnight run (the user, 2026-12-23) | yes |

Phases 1 and 2 don't depend on phase 0: its numbers affect the queue sizes and whether the
assembly goes in, not the structure.

## 8. Decisions

1. Our own protocol code, not wireguard-lwip: **decided** (the user, 2026-12-23).
2. The settings go into a second pair of sealed records for features (§5.5): **decided** (the
   user, 2026-12-23).

3. Version 1 with one peer and one subnet, not all traffic through the tunnel: **decided** (the
   user, 2026-12-23). The rest is in [routing.md](routing.md).
4. `fetch` through the tunnel is held to the 8-segment window: **decided** (the user, 2026-12-23).
5. Built by default: **decided** (the user, 2026-12-23). The tunnel itself starts only after
   `wg setup` and `wg on`; until then it costs about 640 bytes of static RAM and 31 KB of flash
   (Pico 2 W, Release).

Wanted:

6. "SSH only through the tunnel": later (recommended), or in version 1. It will be a rule of the
   filter's ([firewall.md](firewall.md)).
