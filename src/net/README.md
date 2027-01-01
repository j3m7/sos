# net: Wi-Fi, HTTP(S) and ping

`wifi.c` keeps the station connection up, without ever blocking the main loop. lwIP and the
CYW43 driver come from the Pico SDK (`pico_cyw43_arch_lwip_threadsafe_background`: network
processing runs in interrupt context). Their options are in `config/lwipopts.h`.

## Receive buffers

Received frames go into a pool of 12 buffers (`PBUF_POOL_SIZE`), and nearly all are free again
once the frame has been handled. `rxpool.c` bounds what stays, through two lwIP hooks:

| Held in the pool | All connections | One |
|---|---|---|
| segments out of order | 8 | 6 |
| of those, on connections others opened and haven't logged in on | 3 | 2 |

A connection is in the second row if it was accepted by a listener and its priority is
`TCP_PRIO_NORMAL` or lower; sshd raises it at the login, so uploads over SFTP are in the first,
as downloads are. Data a connection has refused counts against both totals, but isn't bounded
itself: lwIP keeps it until the connection takes it. A segment over the bound is dropped and sent again. A ping from a host whose
link address isn't known is left unanswered and the address asked for, so that no reply waits in
its buffer for it.

## Which way a packet goes

`route_out.c` answers for lwIP, through two more hooks: which interface a packet leaves through and by
which gateway, from the table of `route.c`. A packet that has an address of the board's leaves by the
interface with that address; the rest go by the longest prefix. What has no way is lost with "no
route", never sent another way. Root's own routes (`route_cmd.c`, `man/route.txt`) are saved with the
network's settings; without any it is the interfaces' own subnets, and Wi-Fi's gateway for everything
else. lwIP has no default interface (`docs/design/routing.md`).

A change to the routes or to the filter that could cut off the session that makes it is on trial for a
minute. The two share that trial (`net_trial.c`), and the questions around it (`net_change.c`).

## Connection state machine

`wifi_poll()` moves through `W_OFF → W_SCANNING → W_CONNECTING → W_UP`, or `→ W_WAIT` after a
failure, then back to `W_SCANNING`. It logs each change.

- **Several networks:** up to 5 are saved (`wifi[0]` to `wifi[4]` in the configuration), in
  the order they are preferred. Each attempt's scan looks for all of them, and `wifi_pick.c` (pure C,
  host-tested) chooses: the first saved network the scan saw that hasn't failed in this round,
  else the first not seen (hidden, or out of reach: the chip looks for it by name). So a hidden
  network is tried only when no other saved network is in sight. A network is given up for the
  round after 3 failed attempts, or, with others to try, at once on a wrong password or if the
  scan didn't see it. Once all have failed, the next round starts after 15 s. With one network
  this is the same timing as before. A connected device doesn't move to a preferred network
  that comes into reach until the link drops or `wifi connect`.
- **Names for Tab:** while an SSID question is pending (`wifi set`, `wifi add`, `setup`),
  `wifi_names_start()` keeps the names of all networks every scan hears, on the heap (tag
  `wifi`, 16 at most, strongest first: `wifi_names.c`, pure C, host-tested), and starts a scan
  unless one is running. The scan callback is shared: the connection's own scans feed the names
  too, and while the names' scan runs a connection attempt joins by name, unscanned. The names'
  scan also records the saved networks' access points in `scan_rx`, like any scan (more readings
  of the same networks, bounded by `SCAN_MAX_APS`; `begin_attempt()` clears them before its own
  scan). The answer
  frees them (`wifi_names_stop()`), and so does `wifi_poll()` 10 minutes after their last use.
- **`wifi scan`:** every access point a scan hears, one a line with its channel, signal, address
  and name: [A scan](#a-scan).
- **Configuration copies:** the scan callback runs in interrupt context, and the console edits
  the live configuration in place. So each attempt copies the saved networks (under the
  driver's lock), and the callback and the join use only the copy. The callback writes its
  results to its own table, which the main loop clears and copies, also under the lock: past
  the scan deadline a scan may still be running.
- **Strongest access point:** a network may have several (a mesh, repeaters). Joining by name,
  the chip took one at -66 dBm with another at -34 dBm in reach in 8 of 12 boots. So:
  - Each attempt scans first (about 0.5 s) and logs the network's access points with their
    signal. The chip then joins by name.
  - Once connected, the one it joined is compared with the scan. If another of the same
    network was stronger by
    10 dB (`SWITCH_MARGIN_DB`), the device leaves and joins that one by address, about 3 s
    more. At most twice per connection (`SWITCH_TRIES`).
  - A scan can miss an access point. If it found fewer than two, a second scan runs after
    connecting, before the comparison (`W_VERIFY`).
  - Joining by address from the start isn't used: the first such join after boot failed
    every time (the retry worked). Passing the scan's channel as well made the join never
    complete.
  - The choice is made when connecting. A device that is moved while connected stays where
    it is until the link drops.
- **Connecting:** each attempt has 30 s. While the network isn't found, the join is re-issued
  every 3 s.
- **Retries:** the first 2 failed attempts on a network are retried after 1 s, because some
  access points drop authentication frames now and then and an immediate retry usually works;
  moving on to the next network also waits 1 s. Once every network has failed, the retry delay
  is 15 s. The counts reset once connected.
- **Link lost:** a new attempt starts straight away.
- **Wrong password:** the driver also reports `CYW43_LINK_BADAUTH` for a moment when an
  authentication frame times out, and clears it ~10 ms later when the retry succeeds. So it
  counts as a wrong password only after it lasts 3 s (`BADAUTH_GRACE_MS`).
- **Hostname:** the configured hostname is sent with DHCP requests.

`wifi_up()` (associated, with an IP address) is what the rest of the system waits for: the
SSH server starts, and NTS syncs, once it's true. `wifi set` and `wifi connect` on the console
call `wifi_reconnect()`, and so do `wifi add` when not connected and `wifi remove` of the
network in use. `wifi_ssid()` names the network connected to. A changed hostname applies at the next connect.

`wifi_network()` asks less: is there any network, that one or the board's own? SSH, an update's trial,
the LED and `ping` go by it.

## The board's own network

`wifi_ap.c`, in builds with `SOS_FEATURE_AP` (`docs/design/access-point.md`): `wifi_ap_poll()` starts it
when `wifi ap on` was saved, and stops it when it wasn't. It works the key out first, in slices, since
the chip lets nobody in when it is given the passphrase. WPA3 has no such key and takes the passphrase;
with both on offer the driver has one field for the two, so it gets the passphrase and
`__wrap_cyw43_ll_wifi_ap_init()` sets the WPA2 key after it, before the network is on the air. The chip
keeps its first WPA3 password until it is reset, so a new passphrase then waits for a restart.
The driver's interface gets its address, and no gateway, in the driver's own hook (`config/cyw43_sos.h`), before anything is on the air. Meanwhile the
station stays enabled with nothing to do (`be_quiet()` in `wifi.c`): no address, no join, no scan, as
each would take the radio off the channel. lwIP then has no DNS servers (`dns_servers_off()`).

With no channel set, `A_SCAN` comes before the start: a scan with `wifi scan`'s list
(`wifi_scan_start_for_ap()`), from which `ap_channel.c` takes 1, 6 or 11. It has 8 s, and 6 is the channel
if it fails.

With `wifi ap set join on` (`docs/design/ap-and-station.md`) the station works as on any board, and
`wifi_ap_alone()` is false. `ap_order.h` says when the network may start: never during a scan or a join, and
at boot after the station. The chip then keeps it on the joined network's channel by itself. `look_around()`
follows what changes meanwhile: the channel, lwIP's DNS servers, and an address that another network has now,
for which it starts again (`start_again()`) with what it had but the address.

`ap_refused.c` says which WPA3 client is sent away once more after its login, as the chip would forget it
(`docs/design/access-point.md` §3.3).

`ap_dhcp.c` is its DHCP server's socket, `dhcpd.c` what that says: only clients that are on the chip's list
get an answer, and that list is read by the main loop (`poll_clients()`), never in a callback.
Its tables are on the heap from the network's start to its stop (`ap_dhcp_alloc()`).
`ap_dns.c` and `dnsd.c` are the same for the DNS server, which takes its names from the leases;
`dns_local.c` gives them to the board's own lookups, before lwIP asks a server.

With `SOS_FEATURE_FORWARD` and `wifi ap set forward on` (`docs/design/forwarding.md`) packets pass between that
network and the joined one. `fw_in.c` says which may at all, `fw_pass.c` judges them, `rxpool.c` answers lwIP's
hook, and `dns_relay.c` passes the clients' questions on.

With a network joined they are asked for full names only, `NAME.home.arpa`: a client picks its own name.
`wifi_ap_cmd.c` is the command; `ap_conf.c` has the defaults, what may be set, and which address is free
(`ap_conf_place()`). `wifi_events.h` keeps what clients do out of the driver's one join state, the station's.

## Leaving before a restart

A restart that was asked for (`reboot`, an update's install, a script's `sos.reboot()`:
everything that goes through `before_reset()` in `core/wdog.c`) ends with
`wifi_leave_for_restart()`: if the board is on a network or joining one, the chip is asked to
leave it (`cyw43_wifi_leave()`, the same request as `poweroff --halt`'s `wifi_stop()`; the board's own
network is taken down before that), and the restart waits 100 ms for that frame to go out. It comes last, after the log files and the card,
because nothing goes over the network once the board has left. It can't keep a restart from
happening: there is one request to the chip, the driver waits at most 1 s to send it and 1 s for
the answer, and the restart follows whatever the answer; the watchdog is fed just before. A hard
fault, a panic and the watchdog's own reset don't pass here and leave nothing. Nor does the
restart of a clock setting that failed: it comes before Wi-Fi starts, or with the chip down.

Why. An access point that isn't told keeps the board's connection after the restart. Measured in
December 2026 on a Pico 2 W and one access point (a home mesh model): for some seconds after
the restart it went on sending to the board, which the chip answered with deauthentication
frames (reason 7), and it left the new start's first authentication unanswered. The chip gave up
3.2 s after the join was asked for, and the second attempt, about 5 s later, worked.

| before the restart | starts | first attempt | connected, after the start |
|---|---:|---|---|
| nothing (as before this) | 34 | failed in 30 | 12.4 to 16.4 s as a rule, 21 s at times |
| the board left the network | 18 | worked in 18 | 7.3 to 8.9 s in 12, later in 6 (below) |

After a leave the authentication was answered every time, 2.9 s after the join was asked for, and
no deauthentication frame was seen where the chip's events were traced. Waiting 10 s before the
first attempt also worked (3 of 3) and costs more than it saves; a lower transmit power changed
nothing (3 of 3 failed).

The leave doesn't mend a second fault, which the same starts showed: after the authentication
and the association the key exchange doesn't complete, the chip gives it up after 5 s and joins
again by itself, 6.5 s a round. That is what made 6 of the 18 starts later: five were connected
at 12.8 to 15.3 s and one, after three rounds, at 28.9 s (three of the six were traced; the others
fit by their time). It comes without a leave as well, where it makes the 21 s. A longer wait
after the leave doesn't remove it: with 0.6 s in place of 0.1 s, in turn, three of five starts
had it against none of five. [The wait for the key exchange](#the-wait-for-the-key-exchange)
has what was found about it since, and what is done.

Not covered: a restart nobody asked for (a crash, the watchdog, a power cut shorter than the
access point's memory) and a flash over USB; after those the first attempt may fail as before,
and the second works. Tried with one access point model only; with one that drops the old
connection by itself the leave changes nothing but the 100 ms.

## The wait for the key exchange

After the association the access point starts the key exchange, and the chip, which does the
exchange itself, waits for its first message. The driver sets that wait to 5 s with every join
request (`bsscfg:sup_wpa_tmo`, its `CYW_EAPOL_KEY_TIMEOUT`); when it runs out the chip reports
the round given up and the driver asks it to join again, which takes another 1.5 s.

Measured in December 2026 on a Pico 2 W and one access point (a home mesh model, WPA2, no
management frame protection): after about one association in three the first message never
came. Of 20 traced starts 6 had one such round. In each of them the access point had accepted
the association (status 0); during the 5 s the chip received 36 to 44 of its 46 or so beacons and
3 to 8 management frames addressed to it, and not one data frame; and the driver's second round
worked. In a good round the keys were there 14 to 36 ms after the association. Asking for
management frame protection or not made no difference (3 of 10 starts each). Whether the access
point sends the message at all in such a round isn't known: that takes a capture over the air.
Nothing on the board removes it, so the board waits less.

`wifi.c` sets the wait to 1 s after each join request, for that request's first round, and puts
the driver's 5 s back for every round after it (`wifi_keywait.c` decides, `wifi_keywait.h` has
the rules). An access point that is honestly slow with its first message gets through in the
second round, as before; with 1 s in every round two access points never got through, which is
where the driver's 5 s come from (its pull request 38, 2022). The chip is taken to use the
value for every message of the exchange, so the first round's later messages have 1 s as well.

The same board and access point with it, 20 traced starts by `reboot` and three `wifi connect`:

| | with the driver's 5 s | with 1 s in the first round |
|---|---|---|
| a round given up: from the association to giving up | 5.0 s | 1.0 s (1004 and 1005 ms) |
| from that association to the next round's | 6.5 s | 2.5 s (2490 and 2491 ms) |
| connected after the start, with one such round | 15.3 s | 11.3 s (both) |
| connected after the start, without | 8.8 s | 8.75 to 8.90 s in 17 of 18 |

Two of the 20 starts had such a round (6 of 20 and 6 of 18 in the runs before: the wait doesn't
change how often, and the count is chance). The second round worked both times. The eighteenth
good start was connected at 12.8 s through a slow second scan, which this doesn't touch. Read
back from the chip, the wait was 1000 ms 1.5 s after each `wifi connect` and 5000 ms once
connected. Not seen in the run: a second round given up (that it has the 5 s rests on the value
set and read back, not on a round timed).

A wrong password is still reported, about one round later. Tried once each way on the same
board, with a wrong passphrase: "wrong password" came 12.2 s after the join was asked for with
1 s in the first round, and 9.9 s after with the driver's 5 s there. With 5 s the access point
refused the first round, 3.1 s after the association. With 1 s the first round was given up
after its 1 s, still waiting for the first message, and the access point refused the second
round 3.1 s after that one's association. (A first round that ends so is what the fault above
looks like, so this one may have been the fault by chance. A first round that gets the first
message and then runs out of its 1 s before the access point refuses wasn't seen; it should
cost the same one round.)

- A join request is each `cyw43_arch_wifi_connect_*()` call: every attempt, `wifi connect`, the
  join after a dropped link, the move to a stronger access point, and the request repeated while
  the network isn't found. The driver's own rejoin after a round given up is not one.
- The chip has no event for SOS here. While joining, `wifi_poll()` looks at the driver's join
  state every 100 ms: associated without the keys, then neither that nor the link, is a round
  given up. (Two flags the driver keeps to itself; `CMakeLists.txt` stops the build if their
  values change.)
- The wait is only set while the chip isn't waiting: after the join request (the association is
  0.7 s away with the stored key, 2.9 s without), when a round has just been given up (the
  next begins about 1.5 s later), and once the link is up, so that a join the chip makes by
  itself later has the 5 s too. Whether the chip keeps a running wait when the value changes
  under it isn't known, and isn't tried: a main loop that looks more than 0.8 s late leaves
  the wait alone and watches the next round, which is then short as well.

Also measured there: of the 2.9 s between a join request and the authentication, 2.2 s are the
chip working the key out of the passphrase, at every request (0.73 s when it is handed the
key). [The stored key](#the-stored-key) is what is done about that.

**While connected** the driver goes on calling the link up whatever happens to the keys. An access point
that has started over tells a board that still sends to it to go away (reason 7), and the chip associates
again at once, as one that was there before. An access point that then starts no key exchange leaves the
board without a way out: the driver tries the same again every 5.6 s, nothing gets through, and `wifi`
says "connected". SOS's own access point was one, December 2026 (`docs/design/access-point.md`), at each of
its restarts. So `keys_lost()` takes an association that has had no keys for 3 s for a lost link: the
board leaves and joins anew. Tried against that access point, traffic was back 10.6 to 13.2 s after
it was, 4 of 4; without this, never. An open network has no keys to miss.

A network that changes its security, from WPA2 to WPA3 say, is joined anew: the chip reports that the access
point isn't what it was told to join, and `wifi_watch_event()` (`wifi_sec.c`) takes that for a lost link when it
is about the access point the board was on, or comes after that sent the board away. The scan then says what is on
offer. The same report about another access point with the network's name is ignored.

## WPA2 or WPA3

`wifi_sec.c` reads what each access point offers from the elements of its beacon, which the chip's scan
record ends with (the driver says "WPA2" of both), and chooses for the network picked, by what all its
access points offer together:

| on offer | joined with |
|---|---|
| WPA2 | WPA2 |
| WPA3 | WPA3 |
| only WPA or WEP | not at all (December 2026): `wifi scan` marks it, the log says so once, and the next saved network gets its turn |
| WPA beside WPA2 | WPA2, with AES |
| both | WPA3; if that fails and never worked there, WPA2 in the same turn (some access point's may not work with this chip), and from then on until that fails too, a restart, `wifi connect` or a change of the saved networks |
| not known: hidden, or not seen by the scan | WPA2, and after the tries of a round WPA3, in turn |
| anything, for a network joined with WPA3 before | WPA3; not at all if it isn't on offer |

- **A new login every 12 hours** (`chip_logs_in()`, `wifi_sec_relogin()`): the station's chip gives the key
  of a WPA3 connection 43,200 s (its variable `sae_pmk_expiry_timeout`; the user keeps that, December 2026),
  then ends the connection and logs in again by itself. The driver clears its join state at the end and
  never counts the login (georgerobotics/cyw43-driver issue 161, fixed there in #176, which isn't in our
  SDK): SOS lost the link after 43,120 s in a run of 13 hours, and joined anew in 3 s. Now it keeps the
  state going, the address and the network's "connected", and joins anew only if no login has begun after
  2.5 s, it isn't through after 5 s, it is refused, or it is in for 3 s without keys (`keys_lost()`). A
  board that the access point sends away joins anew at once: the chip doesn't log in by itself then, and
  `__wrap_cyw43_cb_process_async_event()` sees the message. Tried with a life of 20 s (`wifi iovar`, before the
  join): 1.3 to 1.5 s without network, 8 of 8, and downloads of 12 MB ran on across it (one that began in
  that moment failed: no route). An SOS access point
  with `wpa3-wpa2` doesn't let the chip's own login in; the join anew came after 4 s and the network was
  back after 7, 5 of 5, the downloads whole there too. The key can't be renewed while connected: a second
  join leaves the old key's end where it was, and the chip's reassociation loses the link. Lives over
  43,200 s aren't taken.
- **Never WPA:** the driver would ask for it by itself whenever the chip reports that an access point's security
  isn't what was asked for. `wifi_watch_event()` keeps that report from it, while joining and while connected.
  That is the protection; not joining a network with only WPA gives the message and the quick turn to the next
  one. A stranger's access point with the name and only WPA keeps the board waiting only while the scan sees none
  of the real ones.
- **Never back to WPA2:** whoever sets up an access point with the network's name and WPA2 gets, from a
  board that joins it, enough to try passphrases against at leisure. So 3 s after a connection with WPA3
  that is saved with the network, and from then on it isn't joined with less; `wifi` says so. The first
  connection isn't protected by that. `wifi set`, or `wifi remove` and `wifi add`, forgets it.
- **Refused once, asked twice** (`wpa3_once_more()`): the chip keeps the key of its last WPA3 connection
  with an access point and comes with that first. One that has started over since refuses it (reason 53);
  the chip then associates without a login and never gets keys, with the right password. That makes it
  forget the key: the next join got in, 4 of 4. Nothing found makes it forget before (`pmkid_info`, the
  chip down and up). So a wrong password is reported after two joins, some 13 s.
  A network that was joined with WPA3 before took this password, so a refusal there counts as a passing
  failure, with more tries before another network gets its turn: an access point that hasn't noticed that
  the board was gone refuses it for a while (`docs/design/access-point.md` §3.3).
- **Access points that don't fit** the choice are left out when the strongest is looked for
  (`wifi_sec_keep()`), or the board would move to one it can't join.

## The stored key

A WPA2 network's key is PBKDF2-HMAC-SHA1 of the passphrase with the network's name as the salt,
4096 iterations, 32 bytes. Given a passphrase the chip works that out at every join request,
which takes it 2.2 s. So the board works it out once (`wifi_psk.c`), saves it with the network,
and hands the chip the key in the passphrase's place, as 64 hex digits.

- **When:** a few seconds after a connection made with the passphrase, in slices of the main
  loop. So a key is only ever saved for a passphrase the access point has taken, and the first
  join of a new network or a new passphrase is as slow as before. While the settings can't be
  saved (new firmware on trial) none is worked out, nor when there is no memory for the work
  (560 bytes for half a second; the log says so): the connection is as it was, and the
  next connection tries again.
- **Where:** in the system settings record, sealed like the passphrase, in a field of its own
  that firmware from before it ignores and keeps (it joins with the passphrase). Never in the
  unsealed record that provisioning writes: a provisioned board works its keys out itself.
  `config reset`, `wifi remove` and a new passphrase for the name remove it; `wifi` says "key
  stored" and nothing more. It is in RAM where the passphrase is. (A network removed by
  firmware from before the field leaves its key in the sealed record, unused, until this
  firmware next saves the settings.)
- **Whose it is:** with each key a check value is saved, made from the board's owner secret, the
  name, the passphrase and the key. A key whose check value doesn't fit is not used and is
  worked out again: older firmware changed the passphrase and kept the field, or the settings
  have a new owner. Without the owner secret the value says nothing about the passphrase.
- **Refused:** the access point answers a wrong key as it answers a wrong passphrase. The key
  is then removed and the passphrase tried once, at once; if that is refused too, it is "wrong
  password" as before, one join later than without a key.
- **Which networks:** those joined with WPA2. A join with WPA3 takes the passphrase itself, and once a
  network was joined that way its key goes ([WPA2 or WPA3](#wpa2-or-wpa3)).

Measured in December 2026 on a Pico 2 W and the access point of the sections above, 40 starts
by `reboot`, with the stored key and with the passphrase in turn (one image with a switch):

| | passphrase | stored key |
|---|---|---|
| from the join request to the association | 2.91 to 2.93 s | 0.73 to 0.75 s |
| connected after the start, middle value | 7.42 s | 5.25 s |
| the address more than 2.5 s after the key exchange | none of 19 | none of 20 |

19 of the 20 starts with the key were connected between 5.25 and 5.30 s, one at 6.72 s (five
requests for the address unanswered). The key itself took 0.53 s to work out, in 256 passes of
the main loop. A join asked for by `wifi connect` on a board that was up took 2.1 s with the
key and 3.6 s without. Tried once each on the same board, in memory only: with the passphrase
changed, the key wasn't used and "wrong password" came as it does without a key; with the key
changed, the access point's refusal was acted on 10.1 s after the join request and the board
was connected with the passphrase 13.9 s after it; with no memory for the work then, the log
said so 3 s later, the board stayed connected without a key, and the next connection stored
one. (Before the address was asked for again, below, starts with the key
had their address late more often than not: the request that the access point doesn't answer
went out while more of its frames were being lost. That is why the two came in this order.)

## Asking for the address again

With the link up, lwIP asks for an address at once (the DHCP discover) and repeats the request
2 s later, then 4, 8 and 16 s after that, while no answer comes. Its repeats go out on a 500 ms
tick, so the first is 1.5 to 2 s after the request.

Measured in December 2026 on a Pico 2 W and the access point of the section above: in 40 of 40
starts that first request, sent within a few milliseconds of the key exchange's end, was never
answered. The chip counted it sent and acknowledged on the air. The address came with lwIP's
first repeat, 1.5 to 2.0 s after the key exchange, in every start that had it early; so each
start waited that long for nothing. And when the repeat, or the request that follows the
offer, was lost (the chip then counts a frame given up after 6 or 7 tries; 9 of 30 starts on
one evening, 2 of 41 on another afternoon), the next came 4 s later or more: addresses 3.6 to
13.9 s after the key exchange.

How soon the access point answers, 9 starts with requests sent again at chosen times: sent 57
to 60 ms after the key exchange it was answered in 4 of 5 starts, and so at 104, 213 and 805
ms; the address was there 30 to 41 ms after the request each time. Three such requests of
eleven went unanswered (at 67, 118 and 412 ms). Why the very first is hardly ever answered isn't
known; an access point that doesn't pass a station's frames on for some milliseconds after the
key exchange would look so.

So `wifi.c` sends the request again while it is joining, the link is up, DHCP is asking and
there is no address: 50 ms after it first sees that, and then after twice the time each, at
50, 150, 350, 750, 1550 and 3150 ms (`wifi_addrask.c` decides, `wifi_addrask.h` has the rules).
After these six nothing more is sent here.

The same board and access point, 40 starts by `reboot`, without and with it in turn (one
image with a switch; the wait is from the key exchange's end to the address, seen by a look
that comes every 100 ms):

| | without | with |
|---|---|---|
| the wait for the address, middle value | 1.63 s | 0.20 s |
| at most 0.5 s | 3 of 19 | 19 of 20 |
| more than 2.5 s (lwIP's first repeat didn't bring it) | 4 of 19: 3.6, 4.0, 5.6, 7.6 s | none; the longest 0.86 s |
| connected after the start, middle value | 8.90 s | 7.41 s |

Of the 20 starts with it, 17 had the address after the first request sent again, two after the
third and one after the fourth. The twentieth start without it isn't in the table: its first
two attempts ended before the association ("connection failed"), which the address has no part
in. Three starts without it had the address within 0.1 s, so the access point does answer the
first request now and then (two of the three followed a round of the key exchange given up).
The connected times are of the starts without such a round.

- The request is lwIP's own repeat, brought forward (`dhcp_again.c`): under lwIP's lock its
  DHCP timer is set to run out and its tick is called, then the timer and the repeat count are
  put back. So a discover is repeated as lwIP would repeat it, an answer to any of them counts,
  and lwIP's own repeats come at the times they have without this. No lwIP source is changed.
- With an offer taken and the request for it unanswered, it is that request which is sent
  again, while any of the six are left: the offer is kept. The six aren't counted anew for it.
- Nothing is sent once there is an address or the link is gone, with a fixed address (DHCP is
  off), while DHCP asks to keep the address it had on this network (the address stays on the
  interface then), or once connected: renewing a lease is lwIP's alone.
- `wifi_poll()` looks every 100 ms while joining, so the first of them goes out 50 to 150 ms
  after the link is up; the main loop is told when the next is due.
- A join request starts the six over, and so does a link that a look saw down and up again;
  lwIP's own request starts over then as well. A lease refused by the server doesn't.

## Country

`wifi_country_code()` gives the saved country (`wifi_country`, two letters) to
`cyw43_arch_init_with_country()` in `main()`, so it takes effect at boot. Empty means the
chip's worldwide set, which is allowed everywhere; the SDK notes it may perform worse. With
`US`, measured against worldwide on one network, nothing changed that could be told from
run-to-run variation.

The driver doesn't check that the chip accepted the country. A code the chip doesn't know (`UK`
for `GB`, say) is ignored and the chip stays on its default (`US` here), so `wifi_start()` reads
the chip's country back and logs a warning when it differs from the saved one.

## MAC address

The driver reads the chip's own address when the chip starts, and lwIP's interface copies it when
station mode does. `sta_mode()` in `wifi.c` stands between the two: with an address saved (`wifi mac`,
`wifi_mac`, all 0 for none) it writes the chip's `cur_etheraddr`, reads it back, and gives the driver
what the chip then has, so the three always agree. That is only done before the radio is up, so a
change waits for a restart. A chip that doesn't take the address keeps its own, with a warning in the
log.

## Power saving

`wifi_apply_power()` sets the radio's power mode from the configuration (`wifi_powersave`):

- **Off (default):** `CYW43_NONE_PM`, the radio stays awake.
- **On:** `CYW43_PERFORMANCE_PM`, the SDK's default (PM2: the radio sleeps between beacons
  after 200 ms without traffic).

`wifi_start()` applies the setting after enabling station mode, which resets the driver to its
default. `wifi power on|off` and `config reset` apply it straight away.

## Tries of a frame

`wifi_apply_retries()` gives the chip the saved tries of a frame (`wifi retries`, 1 to 32; 15
unless set): its `ampdu_retry_limit`, how often it sends a frame of an aggregate before it gives
it up. The chip's own figure is 5. `wifi.c` sets it each time the link comes up, and
`wifi retries <n>` at once; the value is read back, since the chip answers one it doesn't take
with success, and a chip that didn't take it is logged and otherwise left alone.

Why 15. A frame the chip gives up is lost. For an SSH session, which has at most three segments on
their way, that is nearly always a retransmission timeout, 200 to 300 ms
(`TCP_TMR_INTERVAL`, `config/lwipopts.h`). Measured in December 2026 on two Pico 2 W, near
the access point at -32 to -41 dBm on channel 4, 5 and 15 tries in turn in one run, each sample
125 KB that a Lua script prints over SSH or a 3 MB HTTPS download:

| | board 1, 5 tries | 15 tries | board 2, 5 tries | 15 tries |
|---|---:|---:|---:|---:|
| frames given up (`txfail`), of those sent | 2.9 to 3.7 % | 0.2 to 0.3 % | 2.0 to 3.2 % | 0.1 to 0.2 % |
| TCP segments sent again, all print samples | 30 in 18 | 3 in 18 | 10 in 24 | 1 in 24 |
| the print, median | 0.53 s | 0.52 s | 0.43 s | 0.42 s |
| the print, slowest | 1.74 s | 0.79 s | 1.22 s | 0.46 s |
| the download, median | 6.75 s (6 samples) | 6.33 s | 5.67 s (8 samples) | 5.77 s |

So the stalls go, and nothing gets faster otherwise. The price is that the frames behind one the
chip keeps trying wait: a ping every 200 ms beside the downloads on board 2 had a median of 4.8
and 5.0 ms, a 95th percentile of 11.9 and 14.5 ms, a 99th of 20 and 36 ms and a worst of 28 and
53 ms, with 2 of 292 lost at 5 tries and none of 282 at 15. Not measured: values between 5 and
15, a weak signal, power saving on, a Pico Plus 2 W (which gave up 0.2 % of its frames at 5 tries
in the same room). The same loss with a lower transmit power, and with the other boards idle.

`time`'s `cpu:` line is what to compare two builds by on such a network: it was the same to 3 %
in every run, while the time on the clock moved by 20 to 30 % for a download and up to four
times for the print.

## A scan

`wifi scan` lists every access point around, where the connection's scans keep only those of
the saved networks and Tab's names one entry a name. `wifi_scan_start()` allocates the list (tag
`wifi`, 48 entries of 44 bytes, the strongest: `wifi_names.c`, pure C, host-tested), the
command's job calls `wifi_scan_step()` every 50 ms, and `wifi_scan_stop()` frees it.

- **A scan of its own.** It waits for a scan that already runs (a connection attempt's, Tab's)
  to end and then starts one, since the list of a scan joined half way would miss channels. It
  waits 5 s at most and then starts its own all the same: the driver takes a scan for running
  until the chip reports its end, also one the chip never took. Its own may take 10 s
  (`SCAN_TIMEOUT_MS`). Only one list at a time: a second `wifi scan` meanwhile is refused. The
  driver can't end a scan, so after Ctrl-C the chip finishes its pass and nothing keeps what it
  hears. `wifi_poll()` moves the scan on as well as the job, so a job stopped with Ctrl-Z stops
  collecting when its scan ends; it keeps its list, and others are refused, until it is
  continued or ended.
- **Other scans meanwhile.** The callback and the chip's one scan are shared, as before this
  command: Tab's names or `sos.wifi.scan()` asked for while a scan runs join it half way and get
  the channels still to come, and a connection attempt that starts meanwhile works from what
  the running scan still hears. `wifi scan` adds one more scan that this can happen beside.
- **The channel.** The driver passes on the low byte of the chip's `chanspec`, which is where
  the signal is centred: for an access point 40 MHz wide the middle of its two channels (6 for
  one on 4 that also uses 8), a channel nobody is on and not the one `wifi stats` shows once
  connected. The chip's record goes on behind the driver's struct in the same event, and
  `scan_result()` reads the primary channel there (`ctl_ch`, with `n_cap`), only from a record
  of the version this chip firmware sends (109, which the driver's struct describes) and long
  enough; a firmware with another version gets the middle shown until the places are checked.
  `wifi_station_channels()` believes the primary channel only if it lies 2 from the middle, and
  the list shows `4+8`. Each new driver version needs a
  look at `cyw43_scan_result_internal_t` (`cyw43_ll.c`): the two places are fixed numbers here.
- **Names** are a stranger's 0 to 32 bytes. `wifi_station_name()` turns control characters and
  DEL into '.', so a name can't start a line of the list, and so does what else a terminal could act on (the
  C1 controls as bytes or as UTF-8, broken UTF-8, invisible characters: `termtext_line()`), also
  into a pipe, a file or `ssh board wifi scan`. A hidden network sends no name or NUL bytes; if another reading
  of the same access point has the name, the entry takes it.
- **Who:** any user. The names are what every device near hears, `wifi` shows the access point
  connected to, and a script may scan too (`sos.wifi.scan()`).

What a scan costs, on a Pico 2 W connected at -32 dBm (dev-2): the command takes 0.67 s (11
runs, all within 1 ms), and the chip leaves the connection's channel for each other one in turn.
A ping every 100 ms from a machine on the same network, with six scans in 40 s, two runs:

| | beside a scan | otherwise |
|---|---:|---:|
| median | 7 to 9 ms | 5 to 6 ms |
| 95th percentile | 110 to 125 ms | 16 to 31 ms |
| slowest | 150 to 200 ms | 40 to 66 ms |

In the second run 1 ping of 83 beside a scan was lost and 1 of 317 otherwise (the first run
lost 3 of 400, not placed). The SSH sessions stayed through some 30 scans. Not measured: a scan
while not connected, a download's speed beside scans, and a Pico Plus 2 W. One scan heard 4 to
8 access points where the next heard others: the weak ones come and go.

## Keepalive

While connected, `wifi_poll()` sends a gratuitous ARP (a broadcast saying "this IP address is at this MAC address") every 60 s.

Without it, the device became unreachable after about 20 idle minutes, with power saving on
or off, and before and after resetting the access points. The device still showed itself as
connected. Clients got "no route to host": the router's ARP entry had expired, and the
device didn't answer the router's ARP queries. Anything the device sent brought it back.

lwIP's ARP counter (shown by `net`) showed why. With no traffic of its own, the device
received no ARP packets at all, from a minute or two after it stopped sending until the end,
including queries sent straight at it with `arping`. So broadcasts stop reaching the device,
either at the access point or in the Wi-Fi chip, while unicast to it still works. With the
announcement every minute, broadcasts kept arriving and the device stayed reachable through
26 idle minutes. Reports of Pico W boards becoming unreachable when idle (e.g. MicroPython
issue #9455) look like the same problem.

`wifi keepalive off` (console, until reboot) turns the announcement off to test this.

### Packet loss and `wifi stats`

`wifi stats` is for telling where packets go missing. It shows the radio's state (`wifi_radio()`:
signal, noise floor, channel, access point, transmit rate) and lwIP's counters, which
`config/lwipopts.h` turns on: packets per protocol, TCP segments resent (`MIB2_STATS`), and
how full the pools got (`MEMP_STATS`). The pools matter because the driver drops a received
frame silently when the packet pool (`PBUF_POOL_SIZE`) is empty. The pool holds 12 frames.
In normal use 2 or 3 are in use at most, since a frame is freed as soon as it is delivered;
a 10 MB fetch reaches 7, which fits its out-of-order segments (at most 6) and a frame in
flight.
That is also why lwIP's own check that one TCP window fits in the pool is removed (#789,
`src/net/patches/lwip-init-pool-check.patch`, which says why and when to revisit it).
What can fill it is held back: a connection queues at most 6 segments that arrived out of
order (`TCP_OOSEQ_MAX_PBUFS`), and IP fragments are not accepted at all (`IP_REASSEMBLY 0`),
since an unfinished fragmented datagram would otherwise sit in the pool for 15 s.

lwIP's `src/core/tcp_in.c` also carries two receive-window fixes from lwIP's master branch,
made after the 2.2.1 release the SDK pins (`src/net/patches/lwip-tcp-in-window.patch`, which
names the commits and says when to drop it); `tests/test_lwip_tcp_in.c` runs them on the real
lwIP with SOS's options.

To find the direction of a loss, ping the board and compare: `icmp received` counts the
requests that arrived and `icmp sent` the replies handed to the chip. `wifi stats chip` adds
the chip's own counters (`wifi_chip_counters()`). Firmware 7.95.49 answers `wl_cnt_t` version
10, laid out as `wl_cnt_ver_ten_t` in Infineon's `whd_wlioctl.h`: the command names the few
that locate a loss (#750), then shows all of them raw. `tools/board/echo-latency.py` measures
SSH echo times and ping loss, and decodes the deltas of every counter by name. `wifi iovar`
(console) reads and sets chip variables, e.g. to fix the transmit rate for a test.

Measured in December 2026 (#750): the chip never dropped a frame for want of buffers, FIFO
room or DMA (`rxnobuf`, `rxoflo`, `rxf0ovfl` and `dmade` stayed 0), so the host drains it fast
enough. The losses were on the air. A ping's lost replies matched `txfail`, the frames the chip
gave up on after its retries.

Measured in November 2026: about 1% of pings lost (bursts up to 5%), all of them replies; no
pool failures; noise floor about -95 dBm. Moving the board from -70 to -35 dBm changed
nothing, and neither did a fixed 12 Mbit/s rate, turning aggregation off, or lower transmit
power. By the chip's counters a third to a half of its transmissions went unacknowledged, so
the loss is in the air at the access point's end (the network was on channel 5, which
overlaps channels 1 and 6). `LWIP_TCP_RTO_TIME` (1 s) is what keeps TCP working through it.

### The driver's errors (`wifistat.c`) and the `wifi` health check

The CYW43 driver counts nothing itself, but leaves two macros to its port: `CYW43_FAIL_FAST_CHECK`,
which wraps every error it returns at its origin, and `CYW43_WARN`. `config/cyw43_sos.h`, which
`CMakeLists.txt` names as the driver's configuration file (`CYW43_CONFIG_FILE`; it includes the
SDK's own first), points them at `wifistat.c`, so nothing in the driver is changed:

- **Error returns** are counted by code: timeouts (an ioctl's reply, or the chip's transmit
  credit, not within 1 s), I/O errors (`F2 not ready`), other.
- **Warnings** are counted by the function they come from, never by their text
  (`core/countcheck_names.h`): bus errors and corrupt frame headers, a frame not sent, or other
  (a timeout's warning counts nothing more: its error return was counted). They go to the log at
  warning (`wifi: driver: ...`), at most one line per site every 10 s, the next line saying how
  many were held back; before, they were `printf`ed raw onto the serial console, even while it
  was locked. They can come from the driver's background context: `log_msg()` only stores a line
  logged from an interrupt.

`wifi.c` adds the link drops nobody asked for (the `W_UP` path's `link lost`; `wifi_reconnect()`
doesn't pass there), since when the link has been down, and the chip's `ver` line, read once by
`wifi_start()`. `wifi stats` shows the counts, and the `wifi` health check judges them
(docs/design/health.md §9.9). In test builds `wifi fault drop` drops the link with
`cyw43_wifi_leave()` behind `wifi.c`'s back: the chip's `DISASSOC` event takes the link down in
the driver, and `wifi_poll()` sees an ordinary link loss, counts it and reconnects.

### The health checks' reads: `net_check.c`

`wifi_check_step()` and `pools_check_step()` are the `wifi` and `net-pools` health checks'
steps (docs/design/health.md §9.9; `core/health_board.c` lists them; moved here from `core/`
by #287). Both run in the background every 10 minutes,
read counters already in RAM and hand them to `core/countcheck.c` to judge, in microseconds:
no ioctl to the chip, no gate held.

- **`wifi`:** `wifi_counts()` (configured, running, up, down since when, the link drops'
  times, the chip's `ver` line) and `wifistat_get()` (the driver's errors above). The timeout,
  I/O and bus counts are judged over a window of about an hour (`countcheck_window()`), the
  drops over 24 hours.
- **`wifi-ap`** (`ap_check_step()`, builds with the access point): `wifi_ap_status()`, that is whether
  it runs, why its last start failed, and whether its DHCP and DNS servers have their sockets.
- **`net-pools`:** lwIP's `lwip_stats`, copied under `cyw43_arch_lwip_begin()`: the failures
  of the packet pool, the TCP segment pool and lwIP's heap over the same kind of window, and the
  packet pool's peak against its size. lwIP's counters are 16 bits (`STAT_COUNTER`), so each
  step carries them into 32-bit totals (`pools_total`); a window across a wrap still counts
  right as long as the check runs once per 65536 failures.
- **Test builds** (`SOS_TEST_COMMANDS`): `wifi_check_fault()` is `health fault wifi
  timeout|bus <n>` (counts n driver errors through `wifistat_inject()`, 1 to 1000), and
  `wifi_check_dump()` and `pools_check_dump()` give `health state-dump` its lines, read from a
  copy of the window so a dump adds no sample.

## HTTP client

`http.c` makes one HTTPS request per connection (HTTP/1.1, `Connection: close`) over `tls/`, or
a plain http one for a caller that opts in (`fetch`).
It's the base for talking to web services (issue #17): notifications, JSON APIs, and later
Lua's networking.

```
http_start() → HTTP_CONNECTING (tls/: DNS, TCP, handshake) → HTTP_SENDING → HTTP_WAITING
             → HTTP_BODY (http_read()) → HTTP_DONE           any step can end in HTTP_FAILED
```

- **Non-blocking:** `http_poll()` advances the request from the main loop. Once the headers
  are in, `http_read()` hands over the body as it arrives.
- **Pull, not push:** the body is read from TLS only when the caller asks for it. A slow
  consumer (an SSH client reading the output, say) leaves data in lwIP, whose receive window
  then closes, so the server slows down rather than memory filling up. Each request holds
  about 6 KB besides its TLS connection.
- **Requests:** the options are copied (body up to 16 KB). The client always sends `Host`,
  `User-Agent: sos`, `Accept-Encoding: identity` and `Connection: close`. A caller that sets
  `http_opts_t.gzip` (scripts: `sos.http`'s `gzip` option) gets `Accept-Encoding: gzip` when a
  decoder's memory can be taken before the request goes out, and `http_read()` then gives a
  gzip answer's data, decoded by `files/unz.c` ([docs/design/http-gzip.md](../../docs/design/http-gzip.md)).
  Extra headers can't override those or the framing headers, and can't contain control
  characters, so a header value can't inject a line.
- **Responses** are parsed by `http_msg.c` (pure C, host tested). It's incremental: any split
  of the input gives the same result. It hands the body back as slices of the input without
  copying, whether sized by `Content-Length`, chunked, or running to the close. It keeps
  4 KB of headers: a line that doesn't fit is read and left out (counted in `left_out`,
  #1146), `Content-Length` and `Transfer-Encoding` are acted on whether kept or not, and a
  redirect follows the first `Location` or fails if that one was left out. The headers read
  in all (32 KB), chunk-size lines and trailers are size-limited, `1xx` responses are skipped, and framing
  that could be read two ways (both `Content-Length` and chunked, conflicting lengths, other
  transfer codings) is refused.
- **End of the body:** a body without a length is trusted only if the server ends TLS with
  `close_notify`. Otherwise the request fails, since an attacker could cut it short by closing
  the TCP connection. On plain http it ends at the TCP close (FIN); a reset fails it. Which
  ending completes which body is `http_resp_end()` (`http_msg.c`, host tested and fuzzed).
- **Transport:** a `tls_conn_t` from `tls/`: `tls_open()` for https, `tls_open_plain()` for
  http, both read and written through `tls_read()`/`tls_write()` with the same states, flow
  control, timeouts and connection slots (two user requests at once, plain ones included).
- **Plain http, opt-in:** with `allow_plain`, `http_url_parse_any()` takes `http://` (port 80)
  and redirects may go to http (from https only with `allow_downgrade` too: `fetch -k`). Nothing
  protects the bytes or the end of a body without a length (`http_resp_t.ended_by_close`), so
  only `fetch` opts in, where the printed hash is the check; `http get|head|post` and `sos.http`
  refuse `http://` as before (docs/design/archives.md §3.3). `http_plain()` says whether the
  current hop is plain; `http_tls_stats()` is NULL for it.
- **Timeout:** `timeout_ms` (default 30 s) runs until the headers arrive, then between pieces
  of the body.
- **Redirects, opt-in:** with `max_redirects` set (at most 5), a `301`, `302`, `303`, `307` or
  `308` with a `Location` is followed inside `http.c`: the 3xx's body is dropped, the
  connection closed, and the same request (GET or HEAD only) made to the new URL on a new
  connection, with its own certificate check and timeout. `http_msg.c` resolves the `Location`
  against the request's URL (RFC 3986, dots removed) and refuses a target that isn't https (or
  http with `allow_plain`, from https only with `allow_downgrade` as well), one with
  `user:password@`, or one longer than the URL parser takes (`HTTP_URL_MAX`). Requests with
  extra headers or a body can't opt in, so a header such as `Authorization` never goes to a
  host a server names. `http_redirects()` and `http_url()` tell the caller each hop. Without
  the option (`http get`, `sos.http`) the caller sees the `3xx` and `Location`, as before.
- **Untrusted roots:** when the handshake fails because no trusted root signs the chain,
  `tls/` notes the issuer it couldn't verify (`tls_stats_t.untrusted_issuer`), for messages
  that say which root to add. When the card's approved list wasn't used, the error says so and
  why, and `fetch` doesn't advise `tls roots add`.
- **Not done yet:** keep-alive, compression other than gzip, proxies.

`http get|head|post` (any shell, `docs/commands.md`) runs a request as a shell job, for
testing. Lua scripts use the client through `sos.http` (`src/lua/README.md`), from any shell.

`fetch.c` runs `fetch [-f] [-k] <url> [<file>]` (docs/design/archives.md §3), a shell job like
`cp`: it follows redirects (printing `-> <url>` per hop), writes a `2xx` body through a 4 KB
buffer to `<file>.part`, hashing it with wolfCrypt's SHA-256 as it writes, and renames the
`.part` only when `http.c` says the response is complete (`HTTP_DONE`: the `Content-Length`
reached, the last chunk, `close_notify`, or the FIN on plain http). Any failure or Ctrl-C
deletes the `.part`. For an `http://` URL or hop it prints `http: not encrypted; check its hash`,
and after a plain body without a length `size not known: check its hash`; `-k` lets a redirect
go from https to http. Writes
go through the file layer (`src/fs`), which checks owner and mode, as the shell's
`files_cred()`, kept in the job; the job holds the card (`files_hold()`) and syncs once a second
(`files_sync_if_due()`). The progress line is drawn only on the console (`io->console`) and not
into a pipe. One archive job runs at a time (`files/bigjob.h`). The pure parts (Location,
the name a URL suggests, `path_name_check()`) are host tested and fuzzed (`fuzz_http`).

## Ping

`ping.c` runs `ping [-c <count>] <host>` (`docs/commands.md`) as a shell job, from any shell.
`ping_msg.c` holds the parts without lwIP: the arguments, the echo request and the check of a
reply, and the statistics and their text (pure C, host tested).

- **Raw PCB:** each run opens its own raw ICMP PCB (`LWIP_RAW`). lwIP's
  `contrib/apps/ping/ping.c` isn't used: it reports only through `LWIP_DEBUGF`, keeps a single
  static target, and paces itself with `sys_timeout`, of which none is spare.
- **Interrupt context:** lwIP hands every incoming ICMP packet to the raw PCBs before its own
  ICMP code, in interrupt context. The callback copies the packet (at most 168 bytes) to the
  stack and takes it only if it is an echo reply of exactly our size, with the run's
  identifier, a sequence number already sent, our data and a correct checksum. It records the
  arrival time, TTL and sender for the request in flight, and nothing more: no heap, no
  logging, no output. Everything else goes back to lwIP (return 0), so the board keeps
  answering pings and other ICMP isn't lost.
- **ICMP errors:** a destination unreachable or time exceeded (correct checksum) that quotes an
  echo request with the run's identifier is recorded for the request in flight, like a reply,
  with its type, code and sender, and the job prints it instead of a timeout. It still goes back
  to lwIP, which counts it in its statistics. Routers quote at least the original IP header and
  8 bytes of ICMP, which hold the identifier and sequence number; the parser reads no more. 168
  bytes holds the longest error about our request (both IP headers with options, all of the
  request quoted). A longer one, as with RFC 4884 extensions (MPLS labels on some ISP routers),
  isn't read and shows as a timeout. A host on the LAN that doesn't answer ARP produces no error
  at all (lwIP drops the queued packet), so that stays a timeout too. "Time exceeded" needs the
  TTL to run out, and lwIP sends with 255.
- **Several at once:** every run gets its own ICMP identifier (a counter, seeded at random once
  per boot), so runs in different shells don't take each other's replies. lwIP has a raw PCB
  per shell (the console and the SSH shells) and one for a Lua script; a run more is refused.
- **Names over Wi-Fi:** `net_resolve_wifi()` for the time servers and the tunnel's peer, which can't
  follow the routes: SOS's own query (`dns_wifi.c`, `dns_msg.c`) to Wi-Fi's servers. `dns_servers.c`
  owns lwIP's list of servers (`docs/design/routing.md` §6).
- **Names:** `net_resolve()` (`resolve.c`, lwIP's resolver, counted for `net`: #616), as `tls/`
  does. The DNS callback gets the run's id, not a
  pointer, and looks the run up: a run can be cancelled and freed before DNS answers. The raw
  PCB's callback can take a pointer, because the PCB is removed (under the lwIP lock) before the
  run is freed.
- **Timing:** one request at a time. Each waits up to 1 s for its reply or an error, and the
  next goes out 1 s after it, so a lost reply costs no extra time; a reply or error after that
  is dropped. The send
  time is taken under the lwIP lock just before `raw_sendto()`, and the arrival time in the
  callback, so the main loop's pace (5 ms) doesn't count in the round trip.
- **Ctrl-C** prints the summary. The same cancel ends a run when its SSH session goes away;
  its output then goes nowhere (`ssh_session_write()` refuses a closed session), as with `chat`.

## Commands

`wifi_cmd.c` holds the `wifi` and `net` commands (`wifi_command()`, `net_command()`, and their
Tab words); `ping.c` holds `ping` and the hosts Tab offers for it. `shell/shell.c` lists them in
its command table, which keeps the order Tab shows (docs/design/build-features.md §4.1).
`wifi_show()` and `wifi_ask_ssid()` are also used by `config` and `setup`.
