# Trusting the clock: design note (#488)

> **Since [users.md](users.md) step 5:** "console only" in this note means *root's*: the
> serial console, or an SSH login as root. Only the six things of users.md §8.2 (`setup`,
> `config reset`, `passwd`, `rootsecret forget` and `burn`, `poweroff --halt`) are the serial
> console's alone. Where this note gives a reason that needed the console ("SSH can't
> ..."), read it for an ordinary user's SSH session.

Status (2026-12-01): final; built in PR #638, and #488 is closed. The user decided §7 on 2026-12-01: all four as
recommended, the 7-day window for §3.4, and a console `time set` as the last resort (§3.6).

## 1. The problem

The board treats "the clock has a value" as "the clock is right". That value can come from three
places (`src/time/timesync.c`):

| Source | When | Authenticated |
|---|---|---|
| RTC | read at boot (`:391`), accepted if `plausible()`: from the build date to 2099 | no |
| NTS | the first sync with no time, `time sync`, or a periodic sync | yes |
| SNTP | `time sync sntp` on the console | no |
| console | `time set` (§3.6, new) | no |

Once there is any value, `timesync_clock_set()` is true. TLS then checks certificate dates
for every connection, including NTS-KE itself (`tls.c:561`, `tls_dates_waived()`). It also
checks each root's own dates while loading them (`trust.c:41`). Only an unset clock lets
NTS-KE through with dates unchecked.

So an RTC that holds a wrong but plausible time locks out the one source that could fix it:

- 2031 (drift on the backup cell, a bad SNTP answer that went into the RTC, a person's mistake):
  the NTS-KE server's certificate has "expired" by the board's clock. Past 2035 the built-in
  ISRG root is past its own date as well (#487 made the other roots still load).
- 2024 (an RTC restored from an old value): the server's current certificate is "not valid yet".

Today, nothing repairs it:

- **No sync at boot.** A board whose RTC has a time starts no NTS sync at boot (`timesync_network_up`,
  `:485-495`). This is deliberate: restarts shouldn't each ask the server.
- **Periodic sync is off by default.** `ntp_sync_hours` is 0 in a new configuration. With it on,
  each periodic sync fails on dates and backs off up to 30 minutes, for ever.
- **`time sync` fails the same way.** It uses the same NTS-KE path, so dates fail again.
- **The only way out is `time sync sntp`.** It is console-only and unauthenticated. There is no
  `time set`.

Meanwhile every user TLS connection (mail, `fetch`, `http`, `tls roots add`) fails on dates
too, and `time` shows `from rtc` with no hint that the RTC could be the cause.

## 2. What the fix must keep

- **Strict dates for TLS_USER connections, always.** A wrong clock must never make a user
  connection accept an expired certificate.
- **NTS-KE is relaxed no more than it has to be.** A relaxed handshake can only be fooled by
  someone holding the key of an expired but once-valid certificate for the NTS server's name
  (or for a CA in the trust list). Today that exposure exists only on a board with no time at all.
- **A healthy board behaves as today.** Its RTC is right and periodic sync is optional. It gets
  no extra handshakes and no extra NTS traffic at boot.

## 3. Proposal

### 3.1 The clock has a trust level

`timesync_clock_verified()`: true once an NTS sync has been accepted in this boot. The RTC
and SNTP give a set clock, but an unverified one. `time` says so:

```
time:   2031-03-02 10:11:12 UTC (from rtc, not verified since boot)
```

and, after a sync, `(from nts, authenticated)` as today.

### 3.2 NTS-KE: strict first, relaxed once on a date failure

NTS-KE runs with strict dates whenever the clock is set, as today. When it fails **only on
dates** (`ASN_BEFORE_DATE_E` / `ASN_AFTER_DATE_E`, recorded in `verify_cb`) and the clock is
not verified, the sync tries once more at once:

- with dates waived (the `TLS_SYSTEM` waiver of an unset clock, extended to "set but not
  verified");
- with the roots loaded with `WOLFSSL_LOAD_FLAG_DATE_ERR_OKAY` for that connection.

A clock past the root's own end fails otherwise: the root isn't loaded, and the server is refused for
want of one (`ASN_NO_SIGNER_E`). For this connection that counts as a date failure too when a root was
left out for its dates. The retry still needs a chain to an approved root, and the floor (§3.3) holds. So the first sync after a
boot accepts an approved root that really has expired; a sync with the clock verified doesn't.

Either way the log names it:

```
nts: certificate dates refused with the clock unverified (from rtc, 2031-03-02); retrying with dates unchecked
nts: large correction (-157784630 s); the RTC was off
```

Why "strict first" rather than "relaxed whenever unverified" (the issue's option 1):

- On a healthy board, every sync until the first one of the boot would otherwise skip
  the date check. Strict first means dates are checked on every handshake except the one
  that already failed on them.
- The cost is one extra handshake (~1 s of TLS), and only in the failure case.
- An on-path attacker can force the date failure on purpose, so this is no stronger against
  them. The floor in §3.3 is what bounds them.

### 3.3 A floor: never back before the last verified time

A sync is accepted only if the time it gives is no earlier than the **floor**: the
newest time an NTS sync verified, minus one day of slack. The floor is kept in the history
sector (`core/history.h`) as a new record kind, written by NTS syncs only.

- **It must be NTS-only.** The RTC records already in the sector are written by SNTP too, and
  a bad SNTP answer is one of the ways the RTC goes wrong.
- **Wear is not a concern.** One record each time the floor moves forward by a day or more.
- **It survives a sector erase.** The erase carries the newest record back, as it already does
  for the RTC baseline.

What the floor buys:

| Case | Without the floor | With it |
|---|---|---|
| RTC at 2031, real time 2026, honest server | relaxed sync, clock fixed | the same: 2026 ≥ floor |
| RTC at 2024, honest server | relaxed sync, clock fixed | the same |
| An attacker with a certificate that expired in 2023 | sets the clock to 2023. From then on it is "verified", and user TLS accepts other certificates that expired in 2023 | refused: 2023 < floor. The clock stays unverified, user TLS keeps failing on dates, and the log says why |
| An attacker with a certificate that expired yesterday | sets the clock back a day | the same (within the slack): the exposure is bounded to time since the last verified sync |

A board that has never had a strict NTS sync has the build date as its floor (`SOS_BUILD_EPOCH`,
what `plausible()` already uses). That's the same exposure as a board with no time today.

The floor holds for every NTS sync, strict or not. A time is also accepted only if the
certificates that vouch for the server are valid at that time (`timetrust_in_dates()`): its own and,
where dates were checked, the others it sent that were valid then (`timetrust_narrow()`; one that
wasn't is one TLS passed over, such as an old cross-signed root). Keys kept from an earlier exchange
end with its certificates, and a time counts only under the exchange it was asked for with. If the floor itself is wrong, `timectl floor
reset` (root's, after a question, logged) puts it back to the build date.

Only a strict sync moves the floor forward. A relaxed sync that passes the floor sets the clock and counts as verified
for the rest of the boot, but doesn't move the floor: otherwise someone with an expired
certificate could push the floor into the future and so refuse later relaxed syncs. A sync that sets a
clock with no time is not strict either (dates can't be checked), so one more follows it at once,
strict (`WHY_DATES`); else a board with no RTC and no periodic sync would never move its floor. It
checks dates against the clock the first one set, as any later sync would.

### 3.4 A sync at boot when the RTC disagrees with the floor

At boot, if the RTC's time is **before the floor**, or **more than `ntp_sync_hours` (or 7 days
if periodic sync is off) after it**, start one NTS sync with reason `WHY_RTC_CHECK`. It retries
like the unset-clock case until it succeeds once.

- A healthy board that restarts often stays inside the window and asks nothing, as today.
- A board with a wrong RTC asks at boot and fixes itself within the first minute or so.
- A board that was off for months asks once at boot. That's reasonable: its RTC has run on the
  cell all that time.
- Until the check has run (it needs the network), the RTC's time doesn't count as checked
  (`timesync_clock_checked()`, what cron and the LED wait for), unless the network can't come
  up at all (no Wi-Fi chip, no network set): then nothing will check it, and a set RTC counts.

### 3.5 What doesn't change

- **TLS_USER** connections keep strict dates once the clock is set. While it's unset they are
  still refused (`tls_admit_clock`, #487).
- **SNTP** stays console-only and unauthenticated. It gives an unverified clock, and the next
  NTS sync may then correct it through §3.2.
- **A sync's correction size isn't limited.** The large-correction warning stays as it is.

### 3.6 `time set`: the console's last resort

The user's requirement: a way to set the date by hand on the console, whatever else fails.

```
time set 2026-12-01 14:30:00      (UTC; seconds optional)
time set 1764599400               (Unix seconds)
```

- **Console only**, like `time sync sntp`. It needs a value `plausible()` accepts: from the
  build date to 2099.
- **It writes the clock and the RTC.** It is no drift measurement: the RTC's drift baseline ends
  there, and the next sync starts a new one.
- **It gives an unverified clock**, like SNTP (`time` shows `from console, not verified since
  boot`). TLS_USER connections then check dates against it strictly. The next NTS sync may
  correct it, through §3.2 if the certificate dates disagree with it.
- **The floor never refuses it**, since it's the owner at the console. It does warn when the
  value is before the floor: `earlier than the last time NTS verified (2026-11-30 UTC); a sync
  will move the clock forward again`.
- **A manual set never moves the floor.**
- It is logged at notice (`time: set by hand to ... (was ...)`), like a sync's step.

## 4. Changes

| Where | What |
|---|---|
| `timesync.c` | `verified` flag (NTS accepted this boot); `timesync_clock_verified()`; the floor (read at boot, written after a strict NTS sync that advances it ≥ 1 day); `WHY_RTC_CHECK` boot sync (§3.4); the relaxed retry after a date-only failure (§3.2), and the floor check on every NTS result (§3.3); `time` output |
| `nts.c` / `nts_ke.c` | pass "dates relaxed" into `tls_open` for the retry; report "failed on dates" distinctly from other failures |
| `tls.c`, `tls_admit.c`, `trust.c` | `tls_dates_waived()` and the root load flags take a per-connection "relax dates" option instead of reading `timesync_clock_set()`; only `TLS_SYSTEM` may set it |
| `core/history.c/.h` | a record kind for the NTS floor (wall time; carried back on erase) |
| `time_cmd.c`, `timesync.c` | `time set <YYYY-MM-DD HH:MM[:SS] | unix s>` (console only): parse, `plausible()`, write clock and RTC, `SRC_CONSOLE` (unverified), end the drift baseline, warn below the floor, log; `time rtc-set <unix>` (`SOS_TEST_COMMANDS`: the RTC only, for the board run) |
| `docs/time.md`, `man time` | the trust levels, the boot check, the relaxed retry and its log lines |
| tests | `test_timesync`-style host tests of the decision logic: the boot-sync window, the retry only on date failures with an unverified clock, the floor's accept/refuse table above, and `time set`'s parsing (both forms, out-of-range and malformed values) and its floor warning. `tls_admit` host test: relaxation only for `TLS_SYSTEM` with the option set. A host TLS test of the relaxed handshake isn't practical today (no host TLS server); the board run covers it |

No configuration change. A new history record kind is not readable by older firmware's history
scan; per the no-backward-compatibility rule for now, that's accepted, and noted in the PR.

## 5. Board run (acceptance)

This needs a test hook: `time rtc-set <unix>` (`SOS_TEST_COMMANDS` builds, console only), which
writes the RTC and nothing else.

1. `time rtc-set` to 2031-03-01. Reboot. `time` shows `from rtc, not verified`. Within a
   minute the log shows the date refusal, the relaxed retry and a large correction, and
   `time` shows `from nts, authenticated`.
2. The same with 2024-06-01.
3. Before the fix, the same image without the change shows step 1 never syncing. That settles the
   symptom the audit didn't observe.
4. `time set` to a value a day before the floor: the warning, `from console, not verified`.
   Then `time sync`: a strict sync (the date check passes with a clock a day off) moves it
   back to the right time, `from nts, authenticated`.
5. smoke.py. The RTC ends right: the last sync writes it.

Each step changes the RTC only through the test hook or `time set` on the console. The plan goes
to the Reviewer before the run.

## 6. Alternatives considered

- **Relax NTS-KE whenever the clock is unverified** (the issue's option 1). Simpler, but it
  checks no dates on a healthy board until its first sync of the boot. See §3.2.
- **No floor.** Then a relaxed sync is as exposed as the first sync of a board with no time,
  but on every board whose RTC is wrong or whose NTS-KE an attacker can make fail. The floor
  costs one history record kind.
- **Floor from the RTC records already in the history.** Wrong: SNTP writes them too.
- **Trust the RTC less at boot** (treat it as unset). That would block every user TLS
  connection until a sync, on every boot, for a fault that is rare.
- **`time set` instead of the rest.** It does nothing for an unattended board, so it is the last
  resort (§3.6), not the fix.

## 7. Decisions (the user, 2026-12-01)

1. Strict first, relaxed once on a date-only failure (§3.2): yes. The relaxed retry happens at
   most once per sync attempt and is logged every time.
2. The floor with one day of slack (§3.3): yes.
3. The boot check only outside the window, `ntp_sync_hours` or 7 days when periodic sync is off
   (§3.4): yes; not a sync at every boot.
4. The test hook `time rtc-set` in `SOS_TEST_COMMANDS` builds only: yes.
5. Added by the user: a console `time set` as the last resort (§3.6). It was "possibly useful
   later" in §6.
