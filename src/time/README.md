# time: RTC, system clock and network time

```
boot:   RTC (PCF8523) ──► system clock + AON timer
sync:   NTS-KE over TLS ──► cookies + keys ──► 4 NTS-protected NTP queries ──► best sample
        ──► system clock + AON timer + RTC
```

Everything kept is UTC: the clock, the RTC, file times and logs. A time zone only changes what
is shown, where each time names its zone (below). Times before the firmware's configure time (`SOS_BUILD_EPOCH`), or after 2099
(the RTC's limit), are rejected as implausible.

`utc_libc.c` replaces the C library's `localtime_r()` and `mktime()` (`-Wl,--wrap`) with UTC
versions: wolfSSH's SFTP server calls them, and the library's own pulled in its TZ parsing and
`sscanf()`, about 10 KB (#123).

## `rtc.c` and `timeconv.c`

- **`rtc.c`** drives the Adalogger's PCF8523 over I2C0 (SDA GP4, SCL GP5, address 0x68).
  - At init it turns on battery switch-over, which is off by default, and reports a low
    backup battery.
  - It writes the time on a second boundary, so the RTC keeps the sub-second phase.
  - The chip's OS flag means "the time was lost", so the RTC is read as invalid until the next
    sync.
  - `rtc_read_offset()` and `rtc_write_offset()` handle the offset register (0Eh), which trims
    the RTC's rate: -64..63 steps of 4.34 ppm, a positive value slowing it. The chip's
    correction mode stays at its default, every two hours.
- **`timeconv.c`** (pure C, host tested) converts between Unix time and the calendar, and
  between the calendar and the RTC's BCD registers. It also parses a rate in ppm and turns it
  into offset-register steps, for `timectl cal` and the provisioning tool.

## `timesync.c`: the clock

- **At boot,** `timesync_boot()` reads the RTC and, if its time is valid, sets the clock from
  it. Otherwise the clock stays unset until a sync. After a warm restart it then still goes on from
  the time before it, which the always-on (AON) timer kept: good enough to date a file, but nothing has
  confirmed it, so `timesync_clock_set()` stays false. Ask that, never the clock's value.
- **There is one clock,** `gettimeofday()`, in microseconds; `time()` is the C library's and gives
  its seconds. wolfSSL checks certificate dates with it and the card's files are dated with it.
- **One function sets it:** `set_clock_us()`. It also sets the RP2350's AON timer, which keeps
  counting across a warm restart, when `gettimeofday()` starts again from 1970. Only
  `timesync_boot()` reads that timer. (Until #1782 `time()` read it, so there were two clocks.)
- **When it syncs:**
  - automatically while the RTC had no valid time, retrying after 30 s, then doubling up to
    30 minutes;
  - once more right after a sync that set the clock with certificate dates unchecked (`WHY_DATES`,
    not retried): only a strict sync moves the floor;
  - on `timectl sync`: for everyone but root, and for scripts (`sos.clock_sync()`), at most one in
    `TIMESYNC_GAP_S` (5 minutes) on the whole board (`timesync_request_nts_limited()`; `nts ke` without root shares it);
  - every N hours with `timectl auto` (off by default): N hours after the last accepted sync, or
    after boot if there was none. A boot with a valid RTC time doesn't sync, unless that time
    disagrees with the floor (below).
- **Applying a sync** sets the clock and then the RTC. A step over 5 minutes is logged as a
  warning.
- **RTC calibration:** the setting `rtc_offset` holds the offset register's value (`timectl cal`
  takes ppm and stores the nearest step). `timesync_apply_cal()` writes it into the RTC after
  the settings load at boot, and when it changes, if the chip doesn't already hold it. The
  setting, not the chip, is the reference: the register is lost with the coin cell.
- **SNTP:** NTS is the only automatic source, with no fallback to plain NTP. `timectl sync sntp`
  (root) does one unauthenticated SNTP sync (lwIP's SNTP app), and `timectl` then shows the time as
  unauthenticated.

## NTS: authenticated NTP (RFC 8915)

- **`nts_ke.c`** (pure C, host tested) encodes the NTS-KE request and parses the server's
  records. The request asks for AEAD 15 (AES-SIV-CMAC-256), and the response gives the cookies
  and the NTP server and port.
- **`nts_ntp.c`** (pure C, host tested) builds an NTS-protected NTP request and checks the
  reply.
  - Its extension fields are a Unique Identifier, a cookie, cookie placeholders, and an
    Authenticator whose AES-SIV tag covers everything before it.
  - A reply is accepted only if it carries the same identifier and a tag that checks out. The
    new cookies come inside its ciphertext.
  - The AEAD is passed in, so tests use a stand-in.
- **`nts.c`** runs it on the device, as two state machines polled from the main loop:
  - **Key exchange:** `tls/` connects to port 4460 with ALPN `ntske/1`. The C2S and S2C keys come
    from the TLS exporter (label `EXPORTER-network-time-security`). The keys and 8 cookies
    (2.3 KB of heap, in SRAM) are allocated when an exchange starts and kept for later queries;
    `forget_keys()` wipes and frees them. After a sync they stay only if another is to come: a
    periodic one or a retry.
  - **Query:** a sync sends 4 queries over UDP, each using one cookie, and keeps the sample with
    the shortest round trip. Wi-Fi power saving adds up to ~200 ms of delay to some replies, and
    the shortest one avoids it.
  - **Cookies:** each reply brings a new cookie, so queries need no TLS once a key exchange is
    done. When the cookies run out, the server sends an NTSN Kiss-o'-Death, or the configured
    server changes, the next sync does a new key exchange.
  - `nts ke [host]` and `nts query` run the two steps by hand; they don't set the clock.
    Naming another host and `nts query` are root only.
  - An NTS NAK is not authenticated, so it only counts if no valid reply follows before the
    query times out; then the keys are dropped and the sync does one new key exchange.

## Time zones: display only (`tzrule.c`, `tzbundle.c`, `tzzone.c`, `tzshow.c`)

The zone is a name and a POSIX TZ rule (`CET-1CEST,M3.5.0,M10.5.0/3`), saved in the
configuration (`tz_name`, `tz_rule`) so local time shows with the card out. Nothing stored
changes with it. User-facing behaviour is in docs/time.md and `man time`.

- **`tzrule.c`** (pure C, host tested, fuzzed) parses a rule with `tzrule_parse()`: POSIX's
  grammar (`<+1030>`-style names included) with the RFC 9636 extension zic writes: change
  times from -167 to 167 hours. A dst part without its two change dates is refused. A rule
  that doesn't parse leaves `*r` as UTC, so callers fall back to UTC. `tzrule_at()` gives the
  offset, whether it is daylight saving time, and the abbreviation at a UTC time. Offsets are
  kept as seconds east of UTC, POSIX's sign turned round. A rule says what a zone does now and
  from now on, not its history, so past dates in a zone that has changed its rules show with
  today's rule.
- **`tzbundle.c`** (pure C, host tested, fuzzed) reads `/sys/tz/zones.bundle`: a header line
  `# tzdata <version>: ...`, then one `<name> <rule>` per line. `tools/tz-bundle.sh` builds it
  from IANA's signed release (checked against `tz/maintainers.asc`, whose fingerprint the
  script pins; zic built from the release's tzcode), taking the footer zic writes into each
  zone. Lines come through a reader the caller gives (`f_gets()` on the board, `fgets()` in
  tests and `tools/host/mkconfig.c`), in pieces if need be (`tzbundle_next_line()`; `f_gets()`
  fills 4 bytes less than its buffer). A card can be written on a PC, so a line too long or not
  `<name> <rule>` is skipped, and a rule is used only once `tzrule_parse()` takes it.
  `tzbundle_find()` matches a name case aside, with a space taken as `_`, and when there is no
  match offers the closest names (`tzbundle_distance()`, `madrid` is 0 from `Europe/Madrid`).
- **`datefmt.c`** (pure C, host tested) is a date by a format, as `strftime()` makes it: `date +<format>` and
  Lua's `os.date`.
- **`tzshow.c`** (pure C, host tested) is every time shown to a person (#672): chat and wall
  stamps, `ls -l`, `tar tf`, certificate dates, `sd test`, `uptime history`. `tzshow_format()`
  turns a UTC time into local text with the zone's abbreviation, in four forms (date and time,
  with seconds, time, date) and padded to a 6-character column on request. The saved rule comes
  from a getter `main.c` registers (`tzshow_source()`), parsed again only when its text changes,
  so `timectl zone`, `config reset` and provisioning show at once; with no getter (the host tests)
  or no zone it is UTC, named `UTC`. Core 0 only. Lua keeps the zone its script started with.
- **`tzzone.c`** is `timectl zone` (`tzzone_command()`) and the `local:` line of `timectl`
  (`tzzone_print_local()`):
  - `timectl zone <name>` (root) looks the name up in the card's bundle and saves its
    spelling and rule; `timectl zone utc` (root) clears both. Both are logged under
    `LOG_AUTH`. `timectl zone` alone shows the zone and says whether the card's bundle has a
    different rule for it; the saved rule stays in use until `timectl zone <name>` is run again.
  - `timectl zone list [<prefix>]` lists the card's zones, and `timectl zone install` downloads the
    bundle from the repository's main branch on GitHub (`TZZONE_URL`), both as jobs. The download
    goes to a temporary file, must read back as a bundle with no unusable lines, and then
    replaces the old one, which is moved aside until the new one is in place. The check, the
    move and the report run as job phases (`place_t`, #1033): the staged copy is read a few
    lines per pass, once, and the committed file's size is compared with it. It writes
    `/sys/tz` directly from any shell, since the source is fixed (docs/design/fs-layout.md
    §3.1).
  - `timectl zone install --from <file>` (root: it names the source, and only from `/sys`
    or `/var/conf`, where only root writes: users.md §8.1) copies a bundle on
    the card into the same temporary file (a job: the copy in steps, a gzipped one inflated in
    one), checks it as a download is, puts it in place and
    removes the file given. `tools/tz-install.sh root@<host>` uploads one to `/var/conf/zones.bundle` over
    SFTP as root and runs the install in one SSH session (`tools/board/rootrun.py`).
  - Tab after `timectl zone` (`tzzone_tab()`) offers `list` and `install`, and, in a root shell, `utc`
    and the bundle's zone names (read whole each time, about 100 ms; nothing without a mounted
    card).
  - A saved rule that no longer parses makes `local:` say so instead of showing a wrong time.
- **Other users:** Lua's `os.date` and `os.time` (`lua/lua_os.c`) and `sos.zone` (`lua/lua_core1.c`)
  use the zone the script started with, through `tzrule_at()`. The provisioning file's `tz =`
  is looked up in the bundle by `tools/host/mkconfig.c` with `tzbundle_find()`.

## Before the clock is set

The first key exchange can't check certificate dates. `tls/` then loads roots and accepts
chains whatever their dates (signatures and the host name are still checked), and logs
`certificate dates not checked (clock not set)`.

## Trusting the clock (`timetrust.c`, #488)

Design: docs/design/time-trust.md. `timetrust.c` (pure C, host tested) holds the decisions;
`timesync.c` acts on them.

- **Verified:** `timesync_clock_verified()` is true once an NTS sync was accepted this boot
  (`SRC_NTS`). The RTC, SNTP and `timectl set` (`SRC_CONSOLE`) give an unverified clock.
- **Relaxed retry:** `nts_sync_result()` reports `NTS_SYNC_DATES_REFUSED` when the key exchange
  was refused on certificate dates alone (`tls_stats_t.dates_refused`), or for want of a root while one
  was left out for its dates. On a
  set, unverified clock `nts_done()` then calls `nts_sync_start(host, true)` once: a new key
  exchange with `tls_opts_t.relax_dates`, honoured only for `TLS_SYSTEM` (`tls_dates_waived()`).
- **Floor:** a history record (`HISTORY_KIND_NTS`) of the newest time a strict sync verified,
  written when it moves a day or more, and carried back on erase. An NTS
  result more than a day before it is refused, as is one outside the dates of the server's
  certificates (`tls_stats_t.chain_from`). Only a strict sync moves it; `timectl floor reset` writes
  a record of the build time, which stands for none.
- **Boot check:** at the first `timesync_network_up()`, an RTC time before the floor or more
  than the window after it sets `rtc_check`: `WHY_RTC_CHECK` syncs, retried until one works.
- **`timectl set`:** `timesync_set_by_hand()` writes the clock and the RTC and an RTC history
  record marked `HISTORY_RTC_BY_HAND`, never confirmed, which ends the drift baseline.

## Commands

`time_cmd.c` holds the `timectl` and `nts` commands (`timectl_command()`, `nts_command()`, and their
Tab words, including the NTS servers Tab offers, which `ping` uses too). `timectl zone` is
`tzzone_command()`. `shell/shell.c` lists them in its command table (docs/design/build-features.md
§4.1).
