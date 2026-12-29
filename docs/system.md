# Logging, watchdog, temperature and memory

## Logging

Boot, Wi-Fi, configuration and SSH server messages go to the system log:

- The serial console prints them as they happen. A message arriving while you type clears your
  input line, prints, and redraws the prompt and what you typed (a hidden password isn't
  redrawn).
- `dmesg` shows the last 4 KB of messages in any shell, SSH sessions included; `dmesg -f
  <facility>` only one facility's.
- Each message has a facility, which says which log it belongs to (#104): `kern` (boot, resets,
  faults, glitch detector, root secret), `auth` (console and SSH logins, passwords, and every
  configuration change), `daemon` (Wi-Fi, SSH server, time, HTTPS, SD card, chat) or `user`
  (Lua scripts and `logger`).
- **Log files on the SD card:** every message the history keeps is also written to the card, to
  one file per facility: `/sys/log/kern.log`, `auth.log`, `daemon.log`, `user.log`, and `syslog`
  for messages without a facility (the last resort). Lines read `2026-11-26T14:03:12.345Z notice
  console: logged in` (UTC; `+12.345`, seconds since boot, while the clock isn't set), and each
  boot starts a file with a `--- boot: SOS <commit>, last reset: <why> ---` line. Warnings and
  errors are written at once, the rest within 5 s. The card is mounted for this at boot; without
  one, messages wait in the 4 KB history, a mount is tried quietly every minute (not after `sd
  unmount`, until `sd mount`), and once one is in they're written, with a line saying how many
  were dropped meanwhile. Encrypted or plain, whichever card is in. A failed write stops the files
  until the card is mounted again (with the card still mounted: `sd unmount`, then `sd mount`).
  One that fails only for a while is tried again every 5 s by itself: memory short, a log file
  open in a reader (an SFTP get of `auth.log`, `more`), every entry of the open-file table in use,
  or the card full (until space is freed). `log` shows the state; `log file <level>` sets what's
  written (default `info`).
- **Rotation:** every 7 days at 00:00 UTC by default, each file becomes `<name>.1` (replacing
  the previous one) and a new one starts, so the card holds the current period and the one
  before. `log rotate` rotates now; `log rotate every <N>d` and `log rotate at <HH:MM>` change
  when (saved in the configuration; root). The time of the last rotation is kept on
  the card (`/sys/log/.rotated`), so a reboot keeps the count and a rotation missed while the
  board was off happens at the first chance; without the clock set nothing rotates by date.
  Any file that reaches 1 MB also becomes `<name>.1`, clock or not, so a flood can't fill the
  card (`log` shows it).
- **Protected:** `/sys/log`, like all of `/sys`, can be read from anywhere (SSH, SFTP, Lua)
  but changed with file commands only by root, so a session that gets in as an ordinary user
  can't erase its traces. The logger writes it whichever shell a message comes from.
- `logger [-p <level>] <message>` adds a line to the log from any shell (facility `user`, at
  `notice` unless `-p` says otherwise), tagged with the shell it came from. At most 10 a second
  from all shells together, so sessions flooding it can't push a login out of the history
  before it's written.
- Messages about SSH connections that aren't logged in, and each ordinary user's own changes (`cron`,
  `mail`, `ssh-keygen`), have a limit too, so they don't push the logins and root's changes out of
  `auth.log`: 100 at once, then one every four minutes. The log says where it begins to leave some
  out, and how many they were (`sshd: 212 messages about connections without a login were left out
  before this`). Logins that succeed, their ends and root's changes are always written.
- `log console <level>` sets what the console prints (default `notice`); `log history <level>`
  what's kept for `dmesg` (default `info`). Levels: err, warning, notice, info, debug. Console
  only to change; `log` shows the levels in any shell.
- Only printable ASCII is logged: other bytes in quoted text (a user name, a file name) become
  spaces or `?`.

## Watchdog

SOS enables the RP2350 hardware watchdog right after the boot banner. Everything runs from the
main loop, which feeds it on every pass; if the loop stops coming round for `SOS_WATCHDOG_MS`
(default 8000 ms), the chip resets. A hang during boot therefore resets and retries too.
Nothing blocks the loop for long: Wi-Fi connects in the background and console questions
(`setup`, passwords) wait for input without stopping it.

- A mount waits at most 7 s for a card that has stopped answering (`sd: the card kept the board
  waiting 7 s: not waited for any longer`), so that such a card doesn't reset the board, at boot
  above all. While it stays in, the log writer's retry holds the loop for up to 2 s once a
  minute, and for up to 7 s every 10 minutes: take the card out. A card that works again, or
  another one put in, is mounted at the next retry; an unusually slow one can take 10 minutes.
  `sd mount` tries at once, with all 7 s. The log has a line for a read that failed, not that the
  retry did.
- A sector that can't be read on a mounted card holds the loop for up to 6 s (three tries of 2 s),
  or a fraction of a second when the card says so itself. All the waits of one pass that fail end
  7 s after the watchdog was fed: whatever still wanted the card in that pass gets a read or write
  error, and the next pass has its whole time again. A card that is only slow isn't given up. The
  log names a place that can't be read once per mount, eight places at most (`sd: reading 8 sectors
  at 8224 failed (32768): the card can't read them`); `sd info` counts every failure. Copy what
  you need and replace the card.
- Of writes that fail one after another the log names the first four, with the reason (`sd: writing 8
  sectors at 234636848 failed (128): the card didn't answer`), and then says how many more there
  were and where. `sd info` keeps the first of them (`failed: ...`: the sector, the reason, the
  time, the card job, the SPI clock, how much had been written), for an unmounted card too, until the board
  restarts: read it before that. An `sd format` that the card ended while the file system
  was being made names that sector, the reason and the clock too.
- A card can hang so that it answers nothing until its power is cut (seen once, in a test). A
  reset of the board, a flash or `sd mount` doesn't help, since the card keeps its power. The board
  runs on without it, over the console and SSH, and says `mount failed: card not ready (19)`.
  Unplug the board for some seconds, or take the card out and put it in again.
- After a watchdog reset the boot log shows `last reset: watchdog timeout` and `uptime`
  appends `(last reset: watchdog timeout)`. Power-on and the `reboot` command don't count.
- A hard fault (bad memory access, undefined instruction, stack overflow, on either core) or
  an SDK panic doesn't wait for the watchdog: it stores what happened and resets at once. The
  boot log and `uptime` then show it, e.g. `last reset: hard fault on core 0 at 0x1000a3c4,
  called from 0x10004211 (bad memory access, CFSR 0x00008200)`. Look the addresses up in
  `build/sos.dis`. `ran data as code` and `access to protected memory` are core 0's memory protection
  ([design/core0-mpu.md](design/core0-mpu.md)): the first address is then the data that was to run,
  or the instruction that read or wrote. The root command `crash fault|stack|panic|hang` stops the firmware in
  each way, for testing this.
- SOS and the third-party code that takes outside input are built with stack canaries (#295,
  `-fstack-protector-strong`; the SDK runtime is not). When a buffer on the stack is
  overrun, the check fails before the function returns and the board resets at once; the next
  boot and `uptime` say `last reset: stack smashing detected on core 0, at 0x... (sp 0x...)`,
  the address being in the function that overran. Treat one you didn't cause as a real bug.
  Test builds (`SOS_TEST_COMMANDS`) have `crash canary`, and `sos.crash_canary()` in Lua for
  core 1, to make one.
- `ssh` shows the longest single SSH work step (`longest ... ms`), a guide to how much margin
  the timeout has.
- Set the timeout when configuring, e.g. `cmake --preset debug -DSOS_WATCHDOG_MS=12000`; the
  RP2350 maximum is 16777 ms and `0` disables the watchdog. It pauses while a debugger halts
  the core.

## The LED

The board's LED (`src/core/ledpat.c`, #709) is on steadily from early boot until the main loop
starts. From then on it repeats a pattern every 2 s, the first that applies:

| Priority | Pattern | Means | From |
|---|---|---|---|
| 1 | 3 short blinks | no SD card, or it isn't mounted | `sdcard_mounted()` |
| 2 | 2 short blinks | no Wi-Fi, or no address | `wifi_up()` |
| 3 | 1 long blink (1 s on, 1 s off) | the clock isn't set, or the boot check asked NTS to check the RTC and no sync has been accepted yet | `timesync_clock_checked()` |
| 4 | on, with a short dark gap | a Lua script is running | `script_job` |
| — | 1 brief blink (50 ms) | all well: the heartbeat | |

- **When a pulled card shows.** The card pattern follows `sdcard_mounted()`. With card detect
  set (`sd detect <gpio>`), a card taken out is dropped within 50 ms (the switch's debounce)
  and shows in the next period. Without it, SOS notices only when the card is next used and
  fails to answer: a command, a script, or the log writer, which writes a logged line within
  5 s (`LOGFILE_FLUSH_MS`). A quiet board with no card detect may go on showing the heartbeat
  until something touches the card. `sd unmount` shows at once.
- **No Wi-Fi configured.** A board with no network set up (`wifi` says not configured) shows
  2 short blinks for as long as that lasts: on a fresh board, a reminder that it has no
  network yet.
- A new pattern starts only at the start of a period: a change shows within 2 s, and a
  pattern is never cut short.
- The pattern is driven from core 0's main loop, after the pass's work, as the heartbeat always
  was. If the loop stops, the LED stops changing, and the watchdog then resets the board.
- A healthy board's RTC time counts as checked once the boot check finds it inside its window
  ([`docs/time.md`](time.md)). NTS verification by the periodic sync isn't waited for.
- Only what anyone near the board could find out shows: nothing about logins, the console's
  lock or keys.
- The LED is the Wi-Fi chip's, on both boards: each change is a bus transaction to it, so a
  pattern changes the LED at most 6 times in 2 s (the heartbeat 2). A board whose Wi-Fi chip
  didn't start has no LED.
- Each change of pattern is logged (`kern`, info): `led: card`, `led: net`, `led: clock`,
  `led: lua`, `led: heartbeat`, so `dmesg` says what the LED showed and when.
- **The shutdown button** (Pico Plus 2 W, `src/core/pwrbtn.h`) takes the LED over: steady on while it
  shuts down, then `poweroff --halt`'s fast, even blinks once it is safe to cut the power; or dark
  for 2 s and back to the patterns if it was refused (`man poweroff`).
- `man health` has the table too.

## Health checks

SOS checks itself at boot and every minute while it runs. At boot, before anything can make a
key: the last reset, the clocks, the flash chip, the random number generator's raw output (NIST
SP 800-90B's startup tests) and the crypto (known answers for SHA-2, HMAC, AES-GCM, AES-XTS
and the Ed25519 public key). Thirty seconds after boot, then daily: the slower known answers
SSH and TLS rely on (Ed25519 signing and verifying, X25519, RSA certificate signatures). Every
minute: the glitch detector's
guard, both cores' stacks, free heap, the chip's temperature and the supply. `health` shows the
latest result of each (PASS, WARN, FAIL or SKIP, with the reason), in any shell; `health run`
and `health full` run them now, as root. A change of status is logged (`kern`): a
healthy board logs only `health: boot checks ... in N ms`. A failed check refuses what depends
on it (making keys, encrypting new data), never what only reads what is stored, until a run of
it passes: `health run` (root) checks again, and a refused configuration change fails
its command (it holds only until a reboot). A check that couldn't run for want of memory is
SKIP, which refuses nothing, and is tried again in 5 minutes. Lua scripts read
the results with `sos.health()`. See `man health` and the design,
[`docs/design/health.md`](design/health.md).

## CPU load

`load` shows how busy the two cores are and how long the main loop's passes take
([man page](../man/load.txt)); `uptime` repeats the cores' line. Core 0 runs everything but Lua
as a loop of passes that each end in a sleep of at most 100 ms (`LOOP_SLEEP_MAX_US`), which ends
early when something wakes the loop or a poll's time comes, and is skipped after a pass that has
more work ready (`rm -r`, `tar` or `mail list` with a next item). Its load is the share of wall
time outside that sleep, kept as exponentially weighted averages over 1, 5 and 15 minutes (updated
once a second, integer arithmetic). Core 1 runs one task at a time, a Lua script for one (or two programs that take turns), and is
sampled every 10 ms while a task runs: busy unless it waits for core 0, output, a prompt line,
`sos.sleep` or a timer. Interrupt time (the Wi-Fi driver, lwIP, USB) counts as idle when it lands
in the sleep and as busy when it lands in a pass. The `pass` line keeps the average and the
longest pass of the last whole minute and of the one in progress: the longest pass is what makes
SSH lag and, past the watchdog's 8 s, resets the board. Which part of the loop made it is shown by
`load polls` in test builds
([development.md](development.md#test-commands-the-main-loops-time-per-section)).

The `load` health check warns when core 0's 1-minute figure is over 80 %
(`HEALTH_LOAD_WARN_PCT`), or when SSH connections that haven't logged in, or the web server's
connections, woke more than 200 passes a second over the last minute (`HEALTH_PEER_PASSES_WARN`;
wake-on-event.md decision 5). Otherwise its text also gives the pass rate and the longest pass,
without a warning on either: Lua and transfers raise the rate for good reason, and normal work
makes long passes (0.8 s while `tar` unpacked 16,384 files, [psram.md](design/psram.md)). The code
is src/core/load.c, pure C with host tests.

## Chip temperature calibration

`temp` reads the RP2350's own temperature sensor. Uncalibrated it is a few degrees off: the
sensor differs from chip to chip, and the conversion assumes the 3.3 V supply is exactly 3.3 V.
That's fine for watching a change on one board. For an absolute figure, or to compare boards,
calibrate it against a thermometer. `temp cal` (root) stores the difference, at most
15 degrees either way, and adds it to every reading: `temp`, the log and the glitch
detector's reports.

1. **Let the board cool.** Leave it unpowered for at least half an hour beside the reference
   thermometer, out of drafts and sun, so that the chip and the thermometer are at the same
   temperature.
2. **Power it up and log in.** Wait until the log shows `wifi: connected` (readings shift a
   little when Wi-Fi starts, and the stored difference should match the readings after that),
   but no longer than a minute: the chip warms itself.
3. **Read the thermometer and set it:** `temp cal 23.5`, with your reading. You should see
   `the sensor reads 21.7 C and the reference 23.5 C: +1.8 C is now added to every reading`.
   If it says the reference is more than 15 degrees from the sensor, stop: check the
   thermometer, and that the board had cooled.
4. **Check:** `temp` now ends with `Calibrated (`temp cal`): +1.8 C added to the sensor's
   reading.`

`temp cal` alone shows the calibration; `temp cal off` removes it. A new `temp cal` replaces
the old one (it measures against the sensor's own reading, not the calibrated one), and
`config reset` removes it (`temp_cal` in the provisioning file carries a known value back).
It corrects the offset only, so it's best near the temperature it was set at.

What it stores equates the sensor's reading with the room thermometer at that moment, and by
then the chip is already a little warmer than the room from running. So that warmth is folded
into the calibration: a calibrated board reports something closer to the room temperature as
worked out from the chip than the chip's own temperature, and under load the chip itself is
warmer than it says. Don't compare a calibrated reading with the chip's rated maximum.

The calibration is stored in two bytes of the configuration that were spare, so firmware
without `temp cal` still reads the configuration (and ignores it).

## Memory layout

| Region | Use |
|---|---|
| Main RAM (512 KB) | data and heap, to its end |
| SCRATCH_X + SCRATCH_Y (2 x 4 KB) | the core 0 stack (8 KB, `SOS_CORE0_STACK_SIZE`), since #787; nothing else may be placed there (the linker script asserts it). Core 1 has no stack of its own: while Lua runs it uses a 32 KB stack from the heap |
| Flash, last 3 sectors (4 KB each) | the settings, first copies, from the end: network, system, identity (`settings.c`, [settings-store.md](design/settings-store.md) §4), sealed under keys derived from the root secret |
| Flash, the sector below those | the board's root secret (open boards; the settings, the console password verifier and the SD card keys depend on it), see [`src/core/README.md`](../src/core/README.md) |
| Flash, the sector below that | wrong console passwords (`failflash.c`) |
| Flash, the sector below that | reset history and the RTC drift baseline (`history_board.c`, `uptime history`) |
| Flash, 3 sectors below it | the settings, second copies, in the same order |

The offsets are in `src/core/flashlayout.h`, which checks at build time that each store is
below the one before it. Every store checks at boot that the image ends below its sector, and
uses nothing if not. A new store goes below the lowest, so older firmware, which doesn't know
it, never reads or writes it. The stores are read with `flashlayout_ptr()`, through the uncached
window that isn't translated (`0x1c000000`), so that an image can find them from an update slot
([design/ota.md](design/ota.md) §7); never through `XIP_BASE`.

The build checks it too (#412): after every link, `cmake/image-fits.cmake` compares the final
`sos.bin` (sealed, as `flash` writes it) with the lowest store, the highest
`FLASHLAYOUT_SECTOR_FROM_END(n)` in `flashlayout.h`, so a new store moves the limit. It prints
the headroom (`image: 2335 KB of 4056 KB before the flash stores at 0x3f6000 (1720 KB free)`
for the debug build on 2026-12-27). On the Pico Plus 2 W an image goes in one of two 4 MB update
slots, at `0x010000` and `0x410000` (`src/core/slots_16mb.h`, [design/ota.md](design/ota.md) §3), and a
slot is the limit. The three sectors above them, from `0x810000`, are `update`'s
(`src/core/updrun.h`). The Pico 2 W has slots only in the `pico2w-ota` build, of 2,016 KB each
(`src/core/slots_4mb.h`). An image that
reaches the stores fails the build and its outputs are deleted, so nothing too large is left to
flash. `-DSOS_IMAGE_LIMIT=<bytes>` sets a smaller limit, to try the check.

On the Pico Plus 2 W the hot code of Lua and of reading files comes first in flash, in two groups in a
fixed order, so that its speed changes less from build to build: `config/ld/plus2w/`, checked after
every link ([design/code-placement.md](design/code-placement.md)).

All code that runs from RAM is in one piece at the start of `.data`, on both boards, and the build
fails if any lies elsewhere in RAM (`config/ld/section_default_data.incl`, `cmake/ram-code.cmake`;
[design/core0-mpu.md](design/core0-mpu.md) §4).

The core 0 stack is placed in the two scratch banks by the linker script overrides in
`config/ld/` (#787), so the heap runs to the end of main RAM, straight under the stack. MSPLIM
(`PICO_USE_STACK_GUARDS`) faults an overflow before it reaches the heap. The SDK's own core 1
stack is discarded: a `multicore_launch_core1()`, which would use it, fails the link.
Interrupt handlers, including lwIP/CYW43 network processing, share it. The `mem` shell command
reports the stack high-water mark; after SSH logins it peaks at about 3.3 KB in the debug build
and 3.8 KB in the minsize build (2026-12-02), and 3.7 KB in the release build (2026-12-23).
Nested scripts go deeper: a line's output passes up through each script level. Over SSH,
`sh s1.sh | grep . > f &` with four scripts nested, each line piped through `grep .`, peaks at
3.3 KB in the debug build since #819 (4.8 KB before, 2026-12-03). The deepest chain the limits
allow is longer: four nested
scripts, four filters on every line (`PIPE_STAGES_MAX` counts per line), and a command that
prints from a deep frame (`timectl` showing the zone). Its output reaches the SSH write at about
5.6 KB in the release build, from the `-fstack-usage` frames summed along that path
(2026-12-04). Measured on a board running the release build, that shape with `wifi` at the
bottom (four nested scripts, four filters on every line, over SSH to a client reading slowly,
with rekeys) peaks at 4960 B (2026-12-04). The filter limit stays per line, so a chain can
hold up to 20 filters (4 at each of its 5 levels). Interrupts may need 1.3-2.0 KB more on
top of any of these (lwIP/CYW43 processing, a driver's log line, a nested timer or USB
interrupt). A write that finds the SSH output buffer full waits for room, handling the client's
messages meanwhile, only when the stack left under it holds that work and the interrupts' share
(`SSH_STACK_*` in `src/ssh/pico-sshd/server.c`). Otherwise its output is dropped, as for a
client that isn't reading. An `ssh` to another machine goes about 4.4 KB deep, from the summed frames
of a release build (2026-12-24, not measured on a board): in the exchange of keys, where the ML-KEM
answer is opened. wolfSSH's largest client frames are on the heap for that
(`src/ssh/patches/wolfssh-client.patch`). The `mem` command also shows how deep the last Lua script
went into core 1's stack.

## What runs together in the heap

The heap is 375,508 bytes (367 KB) in the debug build for v0.2.0 (375,868 release, 376,740
minsize; 2026-12-23), as `mem` shows (its last figure; it moves a little with each build's static
data), shared by everything on both cores. These are the figures measured on dev-1 for #687 and
#707, the fresh boot and SSH lines again on 2026-12-23 (KB = 1024 bytes):

| What | Heap it takes |
|---|---|
| A fresh boot | 28 KB in use with no SSH session (20 KB of it the ext4 cache, with a card in), about 54 KB with one shell |
| Each SSH session | a shell about 27 KB idle (82 KB for three); an SFTP session about 35 KB idle, 73 KB while it transfers; on a Pico Plus 2 W 23 KB while it transfers, with 48 KB in PSRAM, and idle less than 35 KB, not measured; all six of a Pico Plus 2 W, two of them transfers, leave 160 KB of SRAM free, and with work in every one at least 92 KB, in pieces as small as 14 KB (dev-2 and dev-3, 2026-12-19, the Plus 2 W on dev-3 2026-12-24; the shell from 31 KB measured on 2026-12-24, less the 4 KB saved since). A shell keeps small receive windows (2 TCP segments, a 4 KB SSH window); an SFTP session grows them to 8 segments and 16 KB for its transfers |
| An `ssh` to another machine | admitted only if 100 KB is free above the 64 KB reserve and 18 KB in one block; one at a time on the board ([ssh-client.md](design/ssh-client.md) §6) |
| A big `tar x` of a gzipped archive | its job 24 KB, zlib 40 KB, and up to 32 KB of remembered paths (4,096 at 8 bytes, taken only while 64 KB stays free); on a Pico Plus 2 W the job, zlib's 32 KB window and the paths, up to 16,384 in 128 KB, are in PSRAM while it has room (#1171); see [`man tar`](../man/tar.txt), MEMORY |
| A TLS connection (`http`, `fetch`, Lua `sos.http`, mail, time sync) | admitted only if 64 KB is free (plus 64 KB for each handshake still under way; 32 KB for plain http), and if its receive buffer and wolfSSL's 18 KB record buffer fit together in the largest free block: 29.4 KB for most connections, 40.8 KB for an https `fetch` ([tls.md](tls.md)) |
| `mail sync` | its own check: the sync's work state (13 KB), the larger of the folder list and the folders' block, which follow one another (#1374), 64 KB for its TLS connection and 32 KB kept free. That is 142 KB for an account that keeps up to about 600 messages per folder (the default is 500) and 203 KB for one that keeps 2,000, and on a Pico 2 W up to about 30 KB more for what the file system may still take while the sync writes (#1372), so about 170 and 230 KB there. The largest of its blocks must also fit in one free piece (#1369): 30 KB, 94 KB at a cap of 2,000. On a Pico Plus 2 W its blocks go to PSRAM while it has room, and the check asks SRAM for the connection and the 32 KB, 96 KB at any cap, and the file system's small blocks ([psram.md](design/psram.md) §5, #1161, #1166) |
| The other mail commands | each its own check of its large blocks, before it takes the mail lock or connects (#1373). To log in, `mail check` and `mail add` 75 KB, `mail folders` 102 KB, `mail move` 103 KB (its change on the card, after the login, isn't counted: with the connection still open it wants the 64 KB free again and the folder's state beside them, about 60 KB more, or the move ends with "out of memory"). To show a message, `mail read` 92 KB, typed or in the reader (86 KB with `-r`): the pager's blocks come after the text is written and its block given back, and are smaller. To draft an answer, `mail reply` 125 KB. To build a message, `mail send` 93 KB, and to send it, once answered yes, 103 KB and what the file system may still take. `mail drafts` 72 KB; `mail compose`, `sent` and `owner` 66 KB. Each figure holds the 64 KB kept free or a connection's room. On a Pico Plus 2 W, while PSRAM has room for their blocks: `mail folders` and `mail move` 72 KB, `mail reply` 65 KB, `mail send`'s build 76 KB, `mail drafts` 66 KB, `mail read` 6 KB, the pager's state |
| `mail list`, and any mail command that names a message by its number | the folder's state, taken only while 64 KB stays free: 20 KB at 500 messages, 67 KB at 2,000; on a Pico Plus 2 W in PSRAM while it has room. `mail list` holds it until the last line is shown, without the mail lock, so it doesn't wait for a sync (up to 15 minutes); a sync that then lacks its block after LIST ends there and says so |
| An unanswered `mail send` question | 8 KB, until it is answered, given up or its session ends |
| The file system (ext4) | on a Pico 2 W about 33 KB with a card mounted (its cache), up to 64 KB while files are written; on a Pico Plus 2 W mostly in PSRAM |
| A shell script (`sh <file>`) | 1 KB while it runs (4 KB at the nesting limit of 4), and a file handle (`fs_file_t`, 80 bytes) for the moment it reads each line |
| Scheduled tasks (`cron`) | 0.5 KB static for the 16 entries, and their command lines (each at its own length); while a task runs, its runner (a shell and its line, about 4.5 KB; taken only while 64 KB stays free, and on a Pico Plus 2 W in PSRAM while it has room, [psram.md](design/psram.md) §5) and what the command itself takes, as typed |
| A Lua script | 32 KB of core 1 stack while it runs and for 30 s after (on a Pico Plus 2 W 36 KB, only while it runs), 6 KB of buffers, and its state. On a Pico 2 W the state grows in the heap up to 128 KB (`lua -m` gives another limit for one run, 16 KB to 8 MB, #1137): a script starts only if core 1's stack (when parked, in one block), the buffers and 30 KB for its state fit above the 64 KB reserve, 64 KB more for each TLS connection still opening (#914) ("not enough free memory to start a script"), and it grows only while the reserve stays free ("not enough memory" beyond, #710; 64 KB more for each TLS connection still opening, #763). On a Pico Plus 2 W the state is an arena taken whole at the start, 2 MB in PSRAM; the heap then holds only the stack and 18 KB, about 50 KB. With `lua -s` the arena is in the heap, 64 KB in one piece with the 18 KB ([lua.md](lua.md)) |

On a Pico Plus 2 W ([psram.md](design/psram.md)) some of this is outside the heap: the directory
tables live in the PSRAM pool entirely (#1127); a `tar x` of a gzipped archive keeps about 7 KB of
zlib's state in the heap, with its own job (24 KB), the 32 KB window and the remembered paths
(up to 128 KB, #1171) in PSRAM; a Lua script holds 41 KB in the heap and its state in PSRAM.
`mem` shows a heap and a PSRAM column there. Measured on dev-3 (#1159, psram.md §8.1): three idle
SSH sessions hold 168 KB; a `tar x` of 2,000 files beside them added 88 KB of SRAM before
phase 2 and 28 KB after (its job was still in the heap then), with 60 KB in PSRAM, so the heap held 196 KB instead of 256 KB and the
largest free block fell to 107 KB instead of 88 KB. A TLS request and a Lua `sos.http` script
were admitted during it on both images, and `mail sync` on the second.

During an extraction of 8,400 files with 3 SSH sessions open (#687, #707), the heap held 230 to
259 KB and the largest free block was 37 to 160 KB. A Lua `sos.http` request and `http head`
were refused up front ("not enough free memory for a TLS connection"), and so was `mail sync`
("146 KB needed, 142 KB free"). Nothing failed halfway, and tar finished undisturbed. With only
tar's session and the one running it, `mail sync` worked during the extraction. In another run
(#687 part 2: tar, a monitor, each probe in a third session) `http head`, `timectl sync` and an SFTP
upload worked while Lua `sos.http` and `mail sync` were refused: what fits depends on what the
other sessions hold at that moment. A second `tar`, `gunzip` or `fetch` is refused as busy
whatever the memory: one runs at a time.

So run a big extraction alone, or log out of the SSH sessions you don't need first. `mem` shows
what is left: its first line has the heap's top (how far up it reaches now, holes included), and
the second the largest free block, which is what one big request can get.
