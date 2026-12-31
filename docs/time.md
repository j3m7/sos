# Timekeeping

The Adalogger's PCF8523 RTC (I2C0: SDA GP4, SCL GP5), kept running by its CR1220 coin cell,
is the source of truth for wall-clock time. At boot SOS sets the system clock (`time()`,
`gettimeofday()`) from it and turns on the chip's battery switch-over, which is off by default.
Everything kept is UTC. With a time zone set, times shown to a person are local and name the
zone (see [Time zones](#time-zones)).

Network time comes from **NTS** (Network Time Security, RFC 8915): NTP whose replies are
authenticated. SOS does a TLS key exchange with the NTS server (TCP port 4460), then sends
NTP requests that carry a single-use cookie and an AES-SIV tag, and accepts only replies that
check out under the server's key. Each sync sends 4 queries and uses the one with the shortest
round trip, which keeps Wi-Fi power-saving delays out of the result. The server is set on the
console with `timectl server <name>`; the default is the build-time `SOS_NTS_SERVER`
(`time.cloudflare.com`). The server's certificate chain must end at a root approved on the
card: SSL.com Root Certification Authority ECC for Cloudflare, ISRG Root X1 for Let's Encrypt, which
most other NTS servers use. **A new board trusts no root**, so its first sync fails until one is
added (see [A new board has no roots](tls.md#a-new-board-has-no-roots)). Without the card, or with
its roots file changed, only periodic syncs (`timectl auto`) go on, with the keys of the exchange
already made and not after a restart. Every other sync makes a new exchange, as the keys are freed when
no further sync is due: the RTC alone keeps the time then.

SOS syncs in five cases:

- **The RTC has no valid time:** no chip, a first power-up, or a coin cell that ran out while
  the board was unpowered. A failed sync is retried after 30 s, then with doubling delays up to
  30 minutes, until one works.
- **Once more after that**, with certificate dates checked (below).
- **The RTC's time disagrees with the floor at boot** (see [Trusting the clock](#trusting-the-clock)):
  retried the same way until one works.
- **`timectl sync`**, typed in any shell, SSH included. For everyone but root, and for scripts
  (`sos.clock_sync()`), one sync in 5 minutes at most, whoever of them asked.
- **Periodically, if turned on** with `timectl auto <hours>` (root; 1 to 720; default off).
  It syncs one interval after the last successful sync, whatever started it, or after boot if
  there has been none: a restart doesn't sync by itself when the RTC had the time, so a board
  that restarts often doesn't keep asking the server. This corrects RTC drift (see
  [RTC calibration](#rtc-calibration)) on a board that stays up. Without it, or on a board that restarts more
  often than the interval, run `timectl sync` now and then.

A successful sync sets the system clock and the RTC. NTS time is authenticated, so a sync may
move the clock any distance; a correction of more than 5 minutes is logged as a warning. Any
time earlier than the firmware's configure time is rejected.

Without the RTC's time, a warm restart (`reboot`, an update) goes on from the time before it. Nothing
has confirmed that time, so the clock still counts as not set; it only dates files until the sync.
After a power cut there is none, and files are dated 1970.

While the clock isn't set, certificate dates can't be checked, so that first key exchange
accepts certificates whatever their dates (signatures and the host name are still checked) and
logs `certificate dates not checked (clock not set)`. The keys from that exchange serve only the
sync that sets the clock: they're then dropped. A second sync follows at once, with a new exchange
and dates checked, because only such a sync moves the *floor* (see
[Trusting the clock](#trusting-the-clock)). It is tried once; if it fails the clock stays set. Once the clock is set, dates are checked as usual, but for one retry while it isn't
verified (see [Trusting the clock](#trusting-the-clock)).

That exception is NTS's alone. Everything else that uses TLS (`fetch`, `http`, Lua's
`sos.http`, a program's connections, `tls roots add`) is refused while the clock isn't set, with `the clock isn't
set, so certificates can't be checked; run 'timectl sync'`. Plain `http://` isn't affected.

There is no automatic fallback to plain, unauthenticated NTP: if the NTS server can't be
reached (for example because the network blocks port 4460) and the RTC has no time, the clock
stays unset until NTS works. `timectl sync sntp` (root) does one plain SNTP sync on request,
from the build-time `SOS_NTP_SERVER` (`pool.ntp.org`); `timectl` then shows the time as
unauthenticated. `timectl set` (root) sets it by hand, the last resort (see
[Setting the time by hand](#setting-the-time-by-hand)).

- `timectl` shows the date and time and where it came from (RTC, NTS, SNTP or the console) and
  whether it is verified, the RTC's reading,
  backup-battery state and crystal load (`rtc:    2026-11-28 12:31:02 UTC; crystal load 12.5 pF`),
  the RTC calibration, the drift the last sync measured (below), the
  last sync with its correction and round trip, a failed attempt and when it's retried, and the
  server and periodic settings.
- `timectl auto`, `timectl server` and `timectl cal` (without a value) show those settings; `config`
  lists all three.
- `nts` shows the NTS state (cookies, last key exchange and query). `nts ke [host]` and
  `nts query` run the two steps by hand, for diagnosis; they don't set the clock. Naming another
  host and `nts query` are root only. Without root, `nts ke` counts as a `timectl sync` for the limit of one in 5
  minutes.

## Trusting the clock

A clock with a time isn't necessarily right: the RTC can hold a wrong but plausible time (drift
on the coin cell, a bad SNTP answer, a mistake by hand). With dates checked, such a clock would
refuse the NTS server's certificate, and so lock out the one source that could correct it
(#488; design: [time-trust.md](design/time-trust.md)).

**Verified or not.** The clock is *verified* once an NTS sync has been accepted in this boot. The
RTC, SNTP and `timectl set` give a set clock, but an unverified one, and `timectl` says so:

```
time:   2031-03-02 10:11:12 UTC (from rtc, not verified since boot)
time:   2026-12-01 14:30:00 UTC (set by hand, not verified since boot)
time:   2026-12-01 14:31:07 UTC (from nts, authenticated)
```

**Strict first, then relaxed once.** Every NTS key exchange on a set clock checks certificate
dates. When one is refused on certificate dates alone (not yet valid, or expired, by the board's
clock) and the clock isn't verified, the sync tries once more at once with dates unchecked, for
that one connection: the chain's dates and the roots' own. A root whose dates don't fit the clock is
left out otherwise, so a server without a trusted root counts as refused on dates while one is. (So the
first sync after a boot also accepts a root that really has expired; later ones don't.) Signatures and the host name are
still checked. It happens at most once per sync, and is logged every time:

```
nts: certificate dates refused with the clock unverified (from rtc, 2031-03-02); retrying with dates unchecked
nts: key exchange with time.cloudflare.com:4460, certificate dates unchecked
nts: certificate dates not checked (retry with the clock unverified)
nts: large correction (-134077265 s); the RTC was off
```

The keys from that exchange serve that one sync and are then dropped, as after a first sync with
no time. Only the system's own connection can relax dates: `fetch`, `http`, `sos.http`, programs and
`tls roots add` always check them once the clock is set.

**The floor.** No NTS sync may take the clock more than a day before the *floor*: the
newest time a strict NTS sync, dates checked, verified. It is kept in the history sector of
flash (`uptime history` shows it as `nts verified (floor)`), written when it moves a day or
more, and copied back when the sector is erased. A board that has never had a strict sync has
the firmware's build time as its floor. A time before that is refused, the clock stays
unverified, and the log says why:

```
nts: sync with time.cloudflare.com failed: time 2023-05-01 refused: more than a day before the last verified time (2026-11-30); retrying in 30 s
```

Only a strict sync moves the floor. A relaxed sync that passes it sets the clock and counts as
verified for the rest of the boot, but doesn't move it. So someone holding an expired certificate
for the NTS server can set the clock back by a day at most.

An NTS sync also never gives a time at which the server's certificates aren't valid (`the time is outside the dates of the server's
certificates`).

`timectl floor` shows the floor. If it is ever wrong (later than the real time), every NTS sync is
refused with `more than a day before the last verified time`. Then root's `timectl floor reset`
forgets it, after a question, and logs it; the next strict sync sets a new one.

**A sync at boot when the RTC disagrees.** At boot, when the network first comes up, an RTC
time before the floor, or more than the periodic interval after it (`timectl auto`'s hours, or
7 days with periodic sync off, plus a day because the floor is written a day at a time), starts
an NTS sync, retried like a clock with no time until one works:

```
time: the RTC's 2031-03-02 10:11:12 UTC is more than 8 d after the last verified time (2026-11-30); checking it with NTS
nts: getting the time from time.cloudflare.com (checking the RTC)
```

A healthy board that restarts often stays inside that window and asks the server nothing at
boot, as before. A board that was off for longer asks once.

Older firmware doesn't know the floor's record kind: its history scan counts those records as
damaged.

### Setting the time by hand

`timectl set` (root) is the last resort when no sync works:

```
timectl set 2026-12-01 14:30:00   (UTC; seconds optional, a T may stand for the space)
timectl set 1796135400            (Unix seconds)
```

- The time must be from the firmware's build to 2099-12-31. Integers only: no fractions, no
  time zone.
- It sets the clock and the RTC, unverified: `timectl` shows `set by hand, not verified since
  boot`, and TLS checks certificate dates against it strictly. The next NTS sync may correct
  it, through the relaxed retry if the certificate dates disagree with it.
- It isn't a drift measurement: it ends the RTC's drift baseline (`uptime history` shows `rtc
  set by hand`), and the next sync starts a new one.
- The floor never refuses it, and it never moves the floor. Before the floor it warns:
  `warning: earlier than the last time NTS verified (2026-11-30 UTC); a sync will move the clock
  forward again`.
- It is refused while a sync is running, since the sync's result is an offset from the clock as
  it was.
- It is logged at notice: `time: set by hand to 2026-12-01 14:30:00 UTC (was 2031-03-02
  10:11:12 UTC)`.

Test images (`SOS_TEST_COMMANDS`) also have `timectl rtc-set <time>` (root's: the console, or `ssh root@<host>`), which writes
the RTC alone, for the board run of the design: the next boot reads it. It logs `rtc: set to
... UTC by test command (the clock is unchanged)`.

## RTC crystal load

A quartz crystal runs at its marked frequency only with the load capacitance it is made for; with
less it runs fast. The PCF8523 has the load built in, in two sizes chosen by the CAP_SEL bit of
its Control_1 register: 7 pF (the chip's power-on default) or 12.5 pF. The Adalogger's
32.768 kHz crystal is a 12.5 pF part, so at the default it runs fast: dev-1 measured 70 to 92 ppm
fast that way (issue #275).

At boot SOS sets CAP_SEL to the board's crystal if the chip has the other, and logs it once:
`rtc: crystal load set to 12.5 pF (was 7 pF)`. The board's crystal is a build setting,
`SOS_RTC_LOAD_PF` (`12.5` by default, or `7`; see
[building.md](building.md#the-boards-rtc-crystal)), not a device setting. `timectl` shows the load in
force on its `rtc:` line, with `(the board's is 12.5 pF)` if the chip didn't take it.

CAP_SEL is kept in the RTC while its coin cell lasts, like the time, so the next boot finds it set
and logs nothing; older firmware, which leaves the bit as it finds it, keeps the load set too.
A coin cell that runs out with the board unpowered resets it to 7 pF, and the next boot sets it
again.

A change of load changes the RTC's rate, so it starts a new drift measurement, as a change of
calibration does (below). Set the load first and calibrate after: a calibration measured at the
wrong load is wrong at the right one.

## RTC calibration

The RTC's crystal isn't trimmed, and an uncalibrated one can be well off: the board this was
developed on ran 92 ppm fast, about 8 s a day. The PCF8523 can correct its own rate, and
`timectl cal` (root) sets that:

1. **Measure.** Run `timectl sync`, leave the board for a day or more (restarting it in between
   is fine), and run `timectl sync` once more. `timectl`'s `drift:` line then shows the RTC's rate,
   for example `rtc +92.0+-13 ppm in 22 h (no cal, 12.5 pF)`: positive means fast, and the figure after
   `+-` is how far off the measurement may be. The RTC counts whole seconds, so each
   measurement is good to about a second: the longer the wait, the better (about 15 hours
   for 20 ppm).
2. **Set it:** `timectl cal 92`. The RTC is slowed by the nearest step it can do (4.34 ppm each,
   here 91.1 ppm), and `timectl` shows `cal: slowed by 91.1 ppm`. A slow RTC takes a negative
   value. The `rtc-drift` health check's warning suggests the value.

The value isn't added to the one before: after measuring again with a calibration set, give
the rate `timectl` shows on its `cal:` line (91.1 here, not the 92 that was typed) plus the new
drift. A change of calibration starts a new measurement at the next sync. `timectl cal off`
removes it. The calibration is a saved
setting (`rtc_cal_ppm` when provisioning), written into the RTC at boot if the chip doesn't
already have it, so it survives a dead coin cell. The RTC applies it as a few short
corrections every two hours.

### How the drift is measured

Every sync that sets the RTC reads it first, at the second boundary it is about to be set on,
and compares the reading with the time it was set to at the sync before. That time, with the
calibration and the crystal load then in force, is kept in the history sector of flash
(`src/core/history.h`), so the measurement survives restarts and power cuts; a change of
calibration or load, or an RTC that lost its time, starts again (`timectl` then says
`rtc measured after the next sync (crystal load changed)`, or `calibration changed`). The uncertainty is the RTC's whole second, plus 32 ms per calibration step
(the PCF8523 applies the correction once every two hours, so in between it runs at its own rate),
plus the sync's round trip.

When the sync before was in the same uptime, the step that sync makes also measures the board's
own 12 MHz crystal (`xosc`), which the clock runs on between syncs; that is the one measurement
of the crystal against an outside reference (the `clocks` health check compares the clocks with
each other, all made from the same crystal).

The `rtc-drift` health check (`health`) judges both: WARN when the RTC is surely more than 20 ppm
off (a 32.768 kHz crystal is typically good to 20 ppm), or the crystal more than 65 ppm (its
tolerance, temperature and first year's aging); FAIL beyond 1000 ppm, the chip's clock margin. It
never judges while the uncertainty straddles a line.

After running older firmware: an older image's sync sets the RTC without recording it, so the
first measurement back reads too small (nearer zero) once; that sync starts a new baseline. Sync
twice after running older firmware before trusting the figure. A baseline recorded by firmware
from before the crystal load was kept (#275) has no load, and counts as another load: the first
sync back is a new baseline.

## Time zones

The board stores UTC and converts only for display (#672). With a zone set, a time printed for
a person is local, with the zone's abbreviation: `14:03 CET` in winter, `15:03 CEST` in summer.
With none set it is UTC and says `UTC`, as before. Every time shown names its zone.

Shown in the zone:

| Where | Example |
|---|---|
| `chat` and `wall` stamps | `[14:03 CET] ana/1: hello` |
| `ls -l` | `-rw-r--r-- ana ana 6 Nov 27 18:42 CET notes.txt` (`Nov 27  2025 CET` for a date over six months old or to come) |
| `tar tf` | `-        10000  2026-03-04 06:06 CET     dir/lines.txt` |
| `fetch`/`http` certificate line, `tls roots`, `certadd` | `valid until 2027-03-01 CET` |
| `sd test` | `test file dated 2026-11-27 18:42 CET` |
| `uptime history` | `   41  2026-11-27 18:42:05 CET     power-on  …` |

The columns of `tar tf` and `uptime history` leave room for a 6-character
abbreviation (`CET`, `ChST`, `+0530`); a longer one moves the rest of its line along.

Old times are shown with the zone's rule of today: the board keeps a zone's current rule, not
its history (below), so a file from before a country changed its rules shows with today's offset.
The abbreviation always matches the offset shown, so the time named is the right instant. A date
whose local year would leave 0-9999 (a certificate's "no expiry", 9999-12-31 23:59:59 UTC, seen
east of UTC) is shown in UTC, labelled.

Still UTC, and saying so:

- `timectl` shows UTC first, with the local time on a line of its own:

  ```
  time:   2026-11-27 13:03:05 UTC (from nts, authenticated)
  local:  2026-11-27 14:03:05 CET (UTC+01:00, Europe/Madrid)
  ```
- `rtc`, which shows what the chip holds.
- **Log rotation** (decided 2026-12-01): `log rotate at HH:MM` takes and stores a UTC time, so
  rotation doesn't move with daylight saving time, and `log`, `config` and the command itself
  say `UTC` (`every 1 day at 00:00 UTC`).
- What is stored: the clock, the RTC, file times on the card and over SFTP, log files (`…Z`)
  and log messages, certificate checks, the configuration, and the date in a root's comment
  that `certadd` writes into `/certs/roots.pem`.
- Durations stay durations: `dmesg` (seconds since boot), `uptime`, `who` and the ages of
  detached sessions.

- **`timectl zone <name>`** (root) sets it by IANA name (`Europe/Madrid`,
  `America/New_York`). Case doesn't matter, and a space can stand for `_`. The name is looked up
  in `/sys/tz/zones.bundle` on the card. A name that isn't there gets the closest ones (`madrid`
  offers `Europe/Madrid`). In a root shell, Tab completes zone names from the card's bundle:
  `timectl zone Europe/Ma` and Tab offers `Europe/Madrid`, `Europe/Malta` and `Europe/Mariehamn`.
  Case matters there, as in the bundle. Each Tab reads the bundle, about 100 ms. The name and the zone's rule, a POSIX TZ string such as
  `CET-1CEST,M3.5.0,M10.5.0/3`, are saved in the configuration, so local time shows with the
  card out too.
- **`timectl zone utc`** (root) clears it.
- **`timectl zone`** shows the zone, its rule, local time, and the tzdata release of the card's
  bundle. If the card's rule for the zone differs from the saved one (the card has a newer
  release), it says so, and `timectl zone <name>` again takes the card's rule.
- **`timectl zone list [<prefix>]`** lists the card's zones with their rules. `timectl zone list
  europe/ | more` pages them.
- **`timectl zone install`** downloads `tz/zones.bundle.gz` (the bundle gzipped, about 5 KB) from
  this repository on GitHub at the firmware's own commit, and nowhere else (#498: a push to
  `main` can't change what a board installs). The firmware carries that file's SHA-256 and
  refuses a download that differs (#994). A newer tzdata comes with a newer firmware, or from a computer with
  `timectl zone install --from <file>` as root. A firmware built from a commit that isn't on
  GitHub gets nothing to download and says so. It
  inflates it into `/sys/tmp` (the card keeps the plain bundle, at most 64 KB), checks that
  every line is a zone with a rule the board can use, then moves it into place, so a failed download, or a power cut at any point, leaves the old bundle. It then says whether
  the saved zone's rule changed. It works from any shell, SSH included, although `/sys` is
  otherwise changed only by root: the source is a fixed URL in the firmware, so the
  caller can't choose what is written, and only `timectl zone <name>` (root) changes the
  setting. It
  isn't available while a card job has the card. On dev-1 (an encrypted exFAT card, before ext4) it
  took about 0.8 s in all. The check reads the staged copy once, a few lines per main-loop pass
  (#1033), to its end with no read error, noting the saved zone's line as it goes; the move is
  of that very file, so nothing reads it back, and no pass of an install reads for more than
  about 20 ms. While another command has the bundle open (a `timectl zone list` running in another
  shell), the move is refused with `in use by another command` and the card's bundle stays as
  it was: run the install again when that has finished. A `timectl zone` lookup
  or Tab still reads the bundle in one go, about 100 ms.
- **`timectl zone install --from <file>`** (root) installs a bundle that is already on
  the card, in `/sys` or `/var/conf`, the places only root writes (so a file in the
  inbox, which every user can write, is refused): plain, or gzipped like the download (a
  release's `sos-<tag>-tz.bundle.gz`), told apart by its first bytes. A file anywhere else is
  refused, with `the file must be in /sys or /var/conf, where only root writes: copy it there
  first`; the name is checked as resolved (`/var/conf/../x`, a relative name and a trailing slash
  are what they come to). It isn't checked against the firmware's SHA-256 (root
  chose it); otherwise it is checked as a download is, put in `/sys/tz/zones.bundle`, and the file
  given is removed. For an ordinary user it says `timectl zone install --from: needs root: log in as root (ssh
  root@<host>) or use the serial console`.
- **`tools/tz-install.sh root@<host>`** checks `tz/zones.bundle` is current, copies it over SFTP as
  root to `/var/conf/zones.bundle` (written beside, then renamed into place), runs `timectl zone
  install --from /var/conf/zones.bundle` in one `ssh -T` session (`tools/board/rootrun.py`), and
  exits non-zero unless the board says `timectl zone install: tzdata <release>, <n> zones`. A
  login that isn't root's is told root is needed, before anything is sent. It works on an image
  without ARCHIVE too:
  `tz/zones.bundle` isn't gzipped.
- **`tz = <name>`** in the provisioning file sets it when provisioning: `tools/provision.sh`
  looks the name up in the repository's `tz/zones.bundle`, so a new board shows local time
  before any card is in.
- **Lua scripts** get local time from `os.date` and `os.time`, and UTC with a `!` before the format and
  from `sos.time`; `sos.zone()` is the zone (see [Dates and the clock](lua.md#dates-and-the-clock)).

The bundle holds each zone's current rule, not its history: local time is right from the
release's date onwards, which is what a clock needs. It is built from IANA's signed tzdata
release (see "Time zone bundle" in [development.md](development.md#time-zone-bundle)). A rule
is the footer `zic` writes into each compiled zone; `src/time/tzrule.c` reads it, with
RFC 9636's extensions, and is checked against the C library for every zone in the bundle.
