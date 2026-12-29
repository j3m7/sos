# Build targets: boards, carriers, and options for Lua and mail only

> **Since 2026-12-27 (#1185)** a build with a card has no built-in roots: only the approved file on
> the card is trusted, and a board without one trusts no server. Where this note speaks of built-in
> roots it describes the time before; [tls.md](../tls.md) is current.

Status (2026-12-06): merged at the user's word (#1058). Phase 2 (releases without images, #1060) and
phase 3 (the network always built, #1065) are built and merged, and so is phase 4 (the six small
options folded in, #1085); so are phase 5a (the carrier axis, #1090) and phase 5b (FILES following
the carrier, #1096), and its follow-up #1097 is closed. Supersedes the option model of
[build-features.md](build-features.md): its decisions 1 and 9, §3, §6, §8 and phase 7; phase 6
(FILES) returns in another form, following the carrier. That note stays as the record of how the
`#if SOS_HAVE_` seams were built, and its decisions 2-8 and 10 still hold.

Question (the user's, 2026-12-06): the 14 feature options cost too much to build and test (31
`just features` combinations, six CI shards), and builds are better thought of as **a board and
a carrier board**. What does SOS look like built that way?

Short answer: **two hardware axes, chosen together as a target, and an option only for Lua and for
mail.** FILES follows the carrier. Everything else is always built, the network included, since both
boards have the Wi-Fi chip. Releases ship source only until the Pico SDK carries the relicensed
Wi-Fi driver; then the user decides whether to publish images (§6).

## 1. Decisions (the user, 2026-12-06)

1. **A build targets a board and a carrier.** Boards: the Raspberry Pi Pico 2 W and the Pimoroni
   Pico Plus 2 W. Carriers: the Adafruit PiCowbell Adalogger, and none. The plain Pico 2 is no
   longer a target (reverses build-features.md decision 9): there is no board to test it on, and
   no image of it has ever booted.
2. **Only `LUA` and `MAIL` stay options.** NET, TLS, HTTP, NTS, SSH, CHAT and PAGER are always
   built; EDITOR, MAN, FSCK and ARCHIVE are always built where the card exists (decision 5, §3.1)
   (sizes in §4). More large parts may get an option later, under
   the rule in §4.
3. **Chat's static buffers become heap taken while chat is in use** (#1059, v0.2.0), since CHAT is
   always built and holds 7.7 KB of static RAM. The user put it in the v0.2.0 milestone.
4. **Releases publish no images until the Pico SDK carries cyw43-driver v2.0.0** (§6). They keep
   the tag, the source, the notes and the license texts. This replaces the 2026-12-02 rule
   (publish only `offline` and `pico2`), which needs the network to be optional.
5. **FILES follows the carrier.** A bare board (carrier `none`) has no SD card reader, so its
   build leaves out the card code and everything that needs it (§3.1). FILES is not an option
   anyone sets: it is on with the Adalogger and off with no carrier.

## 2. Why

**The cost of options.** On main 66ba32d2: 277 lines naming a `SOS_HAVE_` value in 29 C files
under `src/`, 181 of them naming a network option; `tools/features.sh` builds 31 combinations
plus a configure check, which CI splits over six jobs of about 2 minutes. Host tests compile
with every option on, so code under `#if` is checked only by those builds; board passes run the
full image, and `pico2` has only ever been built. Stripped builds have broken on their own:
#292 (`help` and `mem`), #881 (`rm`'s Lua check), #790 (chat's 7.85 KB in offline images), and
the cached-AUTO trap in phase 3.

**What the network options were for**, and where each reason stands:

| Reason (build-features.md §1) | Now |
|---|---|
| Boards without the Wi-Fi chip | none in the target list (decision 1) |
| Releases without the driver (THIRD_PARTY.md, 2026-12-02) | the driver is MIT since v2.0.0; the firmware blob's terms are still open (§6) |
| RAM: 56 KB of lwIP buffers, SSH's heap per session | cost accepted: the Pico 2 W has no PSRAM, and the Plus's was unusable until board-plus2w.md phase 4 ([psram.md](psram.md), done 2026-12-19) |
| Attack surface: no radio code at all | `wifi off` leaves the code in but unreachable; weaker, accepted |
| SOS as a base for other projects (phase 7, the app hook) | never started; dropped |

## 3. Targets

A target is a board and a carrier. Each is a cache variable that `cmake/board.cmake` checks
against a table of the pairs SOS supports (board-plus2w.md §3.1 adds the board half), and
refuses any other at configure time:

| Board (`PICO_BOARD`) | Carrier (`SOS_CARRIER`) | Presets | Board passes on |
|---|---|---|---|
| `pico2_w` | `adalogger` (default) | `debug`, `release`, `minsize` | dev-1, dev-2 |
| `pico2_w` | `none` | `pico2w-none`, `pico2w-none-release` | dev-2 (no card) |
| `pimoroni_pico_plus2_w_rp2350` | `adalogger` | `plus2w`, `plus2w-release` | none: dev-3, with its card and RTC, was retired 2026-12-29 |
| `pimoroni_pico_plus2_w_rp2350` | `none` | `plus2w-none`, `plus2w-none-release` | none: dev-3 was retired 2026-12-29 |

- **The board decides** the pin table, flash size, the sensors (VSYS on GPIO29 or GPIO43) and the
  LED (board-plus2w.md §3). The plain Pico 2's row and code (`core/board.c`'s
  `PICO_DEFAULT_LED_PIN` branch, `core/sensors_board.c`'s GPIO 24/29 branch) leave in phase 3.
- **The carrier decides** whether there is an SD slot and an RTC, and so whether FILES is built
  (decision 5, §3.1) and which pins SOS reserves. `SOS_CARRIER_ADALOGGER` and `SOS_HAVE_FILES` are
  defined 0 or 1 on every source, tested with `#if` (build-features.md decision 4); they replace
  board-plus2w.md §5.4's `SOS_BOARD_SD_SLOT`. With `none`, GP4/5 and GP16-19 are free for `pin`
  (board-plus2w.md §10.1 answer 8). **The RTC follows the carrier too** (corrected in phase 5a):
  `rtc_init()` drives GP4/5 as I2C with pull-ups whether or not a chip answers, so with `none`
  it isn't called, and the RTC reads as absent everywhere (`timectl`, `rtc-drift`, Lua), as on
  a board with its Adalogger missing; the time comes from NTS. An earlier version of this note
  said the RTC needed nothing because `rtc_init()` finds none in about 100 µs; that would have
  taken GP4/5 from `pin`.
- A carrier is not a feature: there is no `SOS_FEATURE_ADALOGGER`, as there is no
  `SOS_FEATURE_PLUS2`, and no `SOS_FEATURE_FILES` a builder sets. This settles board-plus2w.md
  §5.4's open choice: FILES compiled out by the carrier, not the "small switch" that kept the
  card code in the image.
- The stored formats don't change with the target (build-features.md decision 5): a board can
  move between carriers without losing its configuration.
- **A new carrier is a new row.** The carrier in `~/slop/sos-board` (RV-8803 RTC, SD power and
  card detect, INA228, W5500) would be a third value, with its drivers under its own `#if`.
  Out of scope here.

### 3.1 What a bare board leaves out

FILES is the card, FatFs, the SD driver and the file commands: most of `src/files` (45 `.c` files
on main 66ba32d2), which 38 sources in `core`, `cron`, `edit`, `lua`, `mail`, `main.c`, `man`,
`net`, `shell`, `ssh`, `time` and `tls` include from. Not all of `src/files` is card code: parts
that are always built use these helpers, so phase 5 splits the directory into card code and
shared helpers, and the helpers stay in every build:

- `sha256hw.c`: the SHA-256 accelerator, used by `net/fetch.c`;
- `path.c` was on this list (path handling, used by 11 sources outside `files/`), but every one
  of its callers turned out to be card code or MAIL, so it is card-only since #1097 (§7.1);
- `partname.h`, `samepath.h`: used by `lua_core1.c`, `script_host.c`, `sftp_fs.c`;
- `cardkey.c`: the card key's derivation (below).

With FILES off (carrier `none`), as build-features.md §4.7 listed:

| Goes | Stays |
|---|---|
| `sd`, `ls`, `cat`, `cp`, `mv`, `rm`, `mkdir`, `du`, `head`, `tail`, `wc`, `grep` on files, `sh <file>`, `sha*sum <file>` | the shell, pipes, `\| more` (PAGER) |
| shell globbing (`files/glob_fs.h` in `shell_core.c`; #987 widens it to `rm`, `mkdir`, `cp`, `mv`, `gzip`): not built, and a word with `*` stays literal | |
| `/var/log` files | the RAM log: `log`, `dmesg`, `log history` |
| EDITOR, MAN (and `man install`), ARCHIVE, FSCK: they read or write files | CHAT, PAGER |
| `>` and `tee` to a file, `fetch` to a file, SFTP | `fetch` and `http` to the screen, SSH logins |
| TLS roots approved on the card (`certstore`) | the two built-in roots |
| `time zone <name>`, `time zone list` and `time zone install` (the database is on the card) | a zone already saved, and local time (`tzrule.c` is core) |
| cron (its table is on the card) | |
| MAIL (accounts and mailboxes live on the card), HTTPD (so do the pages) | |
| Lua scripts from files, `sos.sd`, the file functions | `lua -e`, the other `sos.*` tables |
| the `card`, `sd-bus` and `sd-check` health checks, and the card line of the state dump (`statecheck_board.c`'s `card_check_dump()`) | every core check |
| | the card key's derivation (`cardkey_init()`): cheap, and keeps the boot order the same |

So the parts §4 calls always built are always built **on a target that has the card**; on a bare
board the ones needing files follow FILES. `MAIL` stays an option, and is off on a bare board
whatever it is set to: asking for `-DSOS_FEATURE_MAIL=ON` with carrier `none` is a configure error
(build-features.md decision 2), and its default there is off.

How well each of these copes with FILES off has not been checked: that inventory is the first
step of phase 5.

`PICO_BOARD` stays the board's name, so the SDK's own board header is used as it is today. The
default target stays the Pico 2 W with an Adalogger until the Plus becomes the default
(board-plus2w.md §10.1, answer 4).

## 4. Options

A part of SOS gets an option, `SOS_FEATURE_<NAME>`, only when **all four** hold:

1. **It is large:** about 100 KB of flash or more, or real RAM, or a core of its own.
2. **It is self-contained:** one directory, reached from the rest only through the command table,
   the main loop, the health table and `heaptag.c`.
3. **Nothing else needs it.** Code joining two options is built when both are (build-features.md
   decision 3), but no always-built part needs an option to be on. An option may itself need
   the carrier (MAIL and HTTPD need FILES): asking for it on a target without that is a configure error,
   and its default there is off, never an AUTO cached in a build directory. MAIL is off by default on the
   Pico 2 W too, since 2026-12-27.
4. **A real target would leave it out.**

**Two exceptions to rule 1:** `HTTPD`, the web server ([httpd.md](httpd.md) decision 8), is far
smaller than 100 KB. It is an option because it listens to strangers: a board that serves no pages
shouldn't have to carry it. `WIREGUARD` (31 KB) is a second one, on by default
([wireguard.md](wireguard.md) §8), and `IRC`, the IRC client (24 KB, [irc.md](irc.md)), a third: a board that is
no terminal for people has no use for it. `NATIVE`, programs compiled from C ([native.md](native.md) §12), is
a fourth, on by default on the one board that can run them, the Plus 2 W with a card.

Hardware never gets an option (§3). Measured on main 66ba32d2, Release, each option off against
the full image (1,748 KB flash, 124 KB static RAM; the heap is 378 KB):

| Part | Flash | Static RAM | Heap while in use | Verdict |
|---|---|---|---|---|
| `LUA` | 215 KB | 4.2 KB | up to 128 KB, plus 32 KB of core 1 stack | **option** |
| `MAIL` | 137 KB | 2.9 KB | `mail sync` wants about 146 KB free | **option** |
| ARCHIVE (gzip, tar, zlib) | 71 KB | 0.3 KB | `tar x` of a .tgz: ~21 KB job, 40 KB zlib, up to 32 KB of paths | always built with the card: `man install` and `time zone install` unpack gzipped tars (rule 3) |
| PAGER | ~18 KB | ~0 | 16 KB window, up to 32 KB of piped output | always built |
| EDITOR, MAN | 14 KB, 13 KB | 0, 0.3 KB | editor: file up to 128 KB, +32 KB growth, 32 KB clipboard | always built with the card (§3.1) |
| FSCK | 31 KB | 0.1 KB | during `sd check` only | always built with the card: how a damaged card is repaired |
| CHAT | 7 KB | 7.7 KB | none | always built; its ring moves to the heap (#1059) |
| NET, TLS, HTTP, NTS, SSH | (the network) | | | always built (§2) |
| `DIRTABLE` | on by default (2026-12-06) | | | stays until the full soak before v0.2.0, then goes: a staging switch, not a product choice. Gone with the directory tables ([ext4.md](ext4.md) §17, step 4) |

Together the six small parts cost 155 KB of flash and 8.3 KB of static RAM (8,520 bytes); flash is not short
on either board (about 2.3 MB free on the Pico 2 W's 4 MB). Future candidates: the UI toolkit (#963-966) if it ends up large; the mail index (#960-962) goes inside
`MAIL`.

The options become plain `option()`s, ON by default (DIRTABLE too, until it goes). With no option
needing another, `sos_feature()`'s AUTO value and `NEEDS` list have nothing left to do;
`features.cmake` keeps the `SOS_HAVE_<NAME>` definitions, the summary line and
`SOS_FEATURE_LIST`. **The features line** (`version`, `health`, `sos.features()`,
build-features.md §7) then names only `LUA`, `MAIL` and `DIRTABLE`: the removed names leave it,
and `sos.features().NET` and the like become nil (no stored-format or script compatibility is
kept for now).

## 5. Testing

The matrix grows with targets and options one at a time, not with their combinations:

| Builds | Count |
|---|---|
| each target, Debug and Release | 8 |
| each option off on its own, on the default target | 5 (LUA, MAIL, HTTPD, WIREGUARD, IRC) |
| LUA off with carrier `none`: Lua's file functions are the code joining LUA and FILES | 1 |
| the test commands (`full-test`) and the burn image | 2 |
| `minsize` | 1 |
| DIRTABLE off, alone and with the test commands, until it goes (gone: ext4.md §17, step 4) | 2 |

17 builds instead of 31 (33 with #1056). The configure-refusal check (an unknown target, an
unsupported board and carrier pair) stays. CI's feature shards drop from six to three or four
(measured when it lands). Board passes run on the target the PR touches: a carrier change on
both carriers, a board change on both boards.

## 6. Releases and the Wi-Fi driver

The 2026-12-02 rule published only images without the CYW43 driver, because its licenses
(`LICENSE`: personal, non-commercial; `LICENSE.RP`: only with Raspberry Pi chips) add
restrictions GPLv3 doesn't allow. Upstream since then:

- **cyw43-driver v2.0.0 is MIT.** Commit 1828b5ad, "Change license to the MIT license", was
  authored 2026-09-02 and committed and released on 2026-09-09; the repository now has only an
  MIT `LICENSE`.
- **The Pico SDK doesn't carry it yet.** SDK 2.3.1 (2026-09-04), which SOS uses, pins the driver
  at `055d642`, before the change. pico-sdk PR #3211, "Update to latest cyw43-driver" (it also
  changes the SDK's cyw43 partition code), merged into `develop` on 2026-10-15 and is in the
  **2.3.2** milestone, which has no due date. Patch releases have come two to three months
  apart, and 2.3.1 was three months ago.
- **The firmware blob is Infineon's**, not George Robotics', and the driver's repository states no
  license of its own for it. embassy-rs ships the same blobs with a file its README calls the
  "Infineon Permissive Binary License" 1.0: redistribution in binary form **without
  modification**, the notice and disclaimer kept, no reverse engineering. That file names no
  copyright holder, and no copy issued by Infineon itself has been found.
- **Others publish such images.** Meshtastic (GPL-3.0) publishes a Pico 2 W image,
  `firmware-pico2w-2.8.3.65961e2.uf2` inside `firmware-rp2350-2.8.3.65961e2.zip` (v2.8.3,
  2026-11-30), with the driver and blob linked in; its driver version wasn't checked. MicroPython
  and CircuitPython (MIT) publish Pico 2 W images too. This shows what others do, not that it is
  compatible.

So until the SDK carries v2.0.0, releases publish no images (decision 4); people build their
target from the tag (`docs/building.md`). Then the question is a firmware blob under that binary
license, run by the Wi-Fi chip, inside a GPL image. This is not a legal opinion: GPLv3 has no
firmware exception, and here the blob is in the same UF2, not a separate file. The user decides
at that step (phase 6).

Pinning a `develop` commit after #3211 to publish sooner was considered and not chosen: every
board pass made on SDK 2.3.1 (boot, flash, the Wi-Fi work of #750) would have to be repeated on
an unreleased SDK.

## 7. Phases

Each phase leaves the default image's behaviour the same unless it says otherwise, and goes to
Reviewer on its own.

1. **This note.** build-features.md's status line points here; no code.
2. **Releases without images.** No image (`.uf2`, `.bin`, `.elf`, whatever its name) goes
   anywhere: not into the release, and **not into any workflow artifact** either. Today
   `release.yml` uploads `dist/` as `image-<preset>` artifacts kept 7 days, and dry runs keep
   their packaging as artifacts; on this public repository that would publish Wi-Fi images. So:
   the build job builds every target as a check and uploads only its logs; `deps.sh` and
   `licenses.sh`, which run only in the `offline` job today, move to a job of their own;
   `package.sh` publishes the source archive, notes and licenses; `notes.sh` says how to build
   each target; `no-wifi-check.py` and its test become a check that no image is in the release
   files or in any uploaded artifact; `docs/releasing.md` steps 1, 8, 9 and "Seal a release for
   your board" build from the tag instead of downloading; `THIRD_PARTY.md` and `docs/building.md`
   "Release images and Wi-Fi" record §6. Lands before the next release is cut and before
   phase 3, since `release.yml` builds `offline` and `pico2` today. It overlaps #1056 in
   `tools/release/package.sh` and `docs/building.md`: whichever merges second merges main first.
3. **The network always built.** Remove the `NET`, `TLS`, `HTTP`, `NTS` and `SSH` options and
   their code paths; the presets `offline`, `pico2`, `minimal`, `headless`, `pico2-minimal`; the
   plain Pico 2's row and code (§3); their `features.sh` combinations; the `justfile`'s `features`
   comment and `features-fast` list (lines 32 and 41 name `offline` and `pico2`); and the docs
   that name them (the feature-review offline steps, `docs/building.md`, the subsystem READMEs).
   - **Method.** The `#if`s go with `unifdef -DSOS_HAVE_NET=1 -DSOS_HAVE_TLS=1 ...` (Arch package
     `unifdef`), not by hand; the script is in the PR so it can be run again after a conflict.
     `unifdef` doesn't see the uses in C expressions nor the CMake blocks, which are edited by
     hand: `heaptag.c:54-57`, `lua_core1.c:1483-1484` (`sos.features()`), `man.c:1416`,
     `timesync.c:596` and `:612`, `tzzone.c:884` and `:903`; `CMakeLists.txt:292, 589, 620, 720,
     766, 772, 775, 962`; `features.cmake:82`. Phase 3 defines only the network's values:
     where a line mixes one with `SOS_HAVE_ARCHIVE` (`man.c:1416`, `tzzone.c:884` and `:903`,
     `heaptag.c`), the ARCHIVE term stays until phase 4; don't finish those lines by hand.
   - **Check.** Every combination that remains (§5), not only the default: build each before and
     after with a fixed version string (`tools/release/build.sh --describe`), then `cmp` the
     Release images, or diff `objdump -d` per object (or `gcc -E -P` per translation unit) where
     they differ. The one expected difference is the features line (§4), which loses the
     network's names; the PR shows it. Host tests and lint clean.
   - **Order.** After #1056 merges. They overlap in `cmake/board.cmake`, `sensors_board.c`,
     `CMakePresets.json`, `features.sh`, `shell.c`, `script_health.c` and the docs.
4. **The small options folded in**: `CHAT`, `PAGER`, `EDITOR`, `MAN`, `ARCHIVE`, `FSCK`, by the same
   method and check; `features.cmake` simplified to plain options (§4). `features.sh` keeps its
   configure-refusal check through this phase (an option needing another still exists until it
   ends).
5. **The carrier axis**: `SOS_CARRIER`, the target table in `cmake/board.cmake`, the `-none`
   presets, FILES following the carrier with everything in §3.1, and the freed pins (§3). It
   starts with an inventory of each part in §3.1 with FILES off, and is the largest phase: the
   cascade build-features.md §4.7 left for last. This is board-plus2w.md §5.4's step
   2b; it goes to whichever session owns the Plus port then. Board passes: dev-2 (the user's
   cardless Pico 2 W) with `pico2w-none`, dev-3 with `plus2w-none` (its card in, unused).
   In two PRs: **5a** the axis itself (`SOS_CARRIER`, the table, the presets, the defines, the
   RTC and the GP4/5 reservation following the carrier), byte-identical for every Adalogger
   target; **5b** FILES following the carrier, part by part.
6. **The SDK with driver v2.0.0** (2.3.2, when it is released): move the pin; re-run the board
   passes on dev-1 and dev-3 (boot, flash stores, Wi-Fi and the #750 checks, SSH); add the
   driver's MIT text and the blob's license to the licenses archive; and, if the user decides to
   (§6), publish every target's image, with the no-image check removed.

#1059 (chat's ring on the heap) is independent of these phases.

### 7.1 Card-only code left in shared sources (#1097)

A no-card image leaves out the card's sources (`SOS_SOURCES_FILES`). Since #1097, the functions
that only the card's code calls but that sit in a shared source follow one rule: **a card-only
feature leaves the shared source** (`path.c` became card-only; cron's Lua background jobs and
`script_host_cwd()` moved into `script_host.c`'s card block; the scripts' sub-shell and the file marks
in `shell_core.c` are one `#if SOS_HAVE_FILES` block), and **a small piece of a module's API
stays**, since the linker drops it from a no-card image anyway (`--gc-sections`). These stay, on
purpose:

| Source | Kept with no caller in a no-card image | Why it stays |
|---|---|---|
| `core/countcheck.c` | `countcheck_judge_sd`, `countcheck_sd_kind` (+ `amount`, `mhz`) | pure judges, host-tested with the module's other judges |
| `core/statecheck.c` | `statecheck_judge_card` | the same, for the state check |
| `core/log.c` | `log_file_next`, `log_file_lost` | the RAM log's reader side for the log file: needs `log.c`'s own state |
| `core/heaptag.c` | `heap_admits` | general: archive, man, mail and the time zones call it |
| `shell/shell_core.c` | `shell_job_ready` | general: mail calls it too |
| `shell/pipe.c` | `pipe_file`, `pipe_is_stage` | the pipeline's API; the stages they serve are shared |
| `shell/fileform.c`, `shell/progline.c` | `fileform_grep_text`, `progline_per_s` | small shared helpers |
| `shell/pin_cmd.c`, `time/tzshow.c` | `pin_changed_mask`, `tzshow_parses` | one-line readers of the module's own state |
| `net/http_msg.c` | `http_url_name` | a pure HTTP helper next to its siblings |
| `tls/tls.c`, `tls/trust.c` | `tls_open`, `tls_load_root` | one-line wrappers of `tls_open_ex()`, `tls_load_root_ex()` (callers: MAIL; the card's root store) |
| `script/script_host.c` | the statics `done_gen`, `done_state` (bss, so the comparison below doesn't list them) | how the last background job ended: written by every job's end, read only by cron's `script_host_bg_state()`; with no card GCC drops them and their stores |
| `time/rtc.c`, `core/pins.c` | `rtc_init`, `rtc_load_found` (+ the pull-up check), `pins_claim`, `pins_release` | the carrier's (its RTC, SD detect), not the card's |

To check that nothing else is left, build the Debug `debug` and `pico2w-none` presets and compare
which of SOS's own functions each map discards (here `build` and `build-pico2w-none`); the output
should be the table above:

```sh
d(){ sed -n '/^Discarded input/,/^Memory Configuration/p' "$1" | tr -s ' \n' ' ' | grep -oE '\.text\.[A-Za-z0-9_]+ 0x[0-9a-f]+ 0x[0-9a-f]+ CMakeFiles/sos\.dir/src/[^ ]+\.c\.o' | awk '{print $4, $1}' | sort -u; }; comm -13 <(d build/sos.elf.map) <(d build-pico2w-none/sos.elf.map)
```

## 8. Open

1. **Publishing images once the SDK carries v2.0.0** (§6, phase 6): decided when it is released.
2. **Default carrier on the Plus**: `plus2w` is the Plus with an Adalogger here, matching #1056's
   presets, whose runtime treats the bare Plus as an Adalogger with an empty socket
   (board-plus2w.md §5.1). Whether the Plus's plain preset should mean card-less instead is
   board-plus2w.md question 3, still open.

## 9. What this changes in other notes

board-plus2w.md (merged) is superseded in these places; it is changed when phase 3 or 5 touches
them, not by this note:

- §3.1: the `pico2` row of the board table, and its references to build-features.md decision 9.
- §5.4: the choice between the small switch and FILES as an option (settled: FILES follows the
  carrier, decision 5), and `SOS_BOARD_SD_SLOT` (now `SOS_CARRIER_ADALOGGER` and
  `SOS_HAVE_FILES`).
- §8.2: `plus2w-minimal`, and "A Plus image with Wi-Fi is never published" (open until phase 6).
