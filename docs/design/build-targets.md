# Build targets: boards, carriers and a few software options

Status (2026-12-06): draft for review. Nothing is built. Supersedes the option model of
[build-features.md](build-features.md) (its decisions 1-3 and 9, §3, §6, §8 and phases 6-7);
that note stays as the record of how the `#if SOS_HAVE_` seams were built, and its decisions 4-8
and 10 still hold.

Question (the user's, 2026-12-06): the 14 feature options cost too much to build and test (32
`just features` combinations, six CI shards), and builds are better thought of as **a board and
a carrier board**. What does SOS look like built that way?

Short answer: **two axes for hardware, chosen together as a target, and on/off options only for
large software parts.** The network stops being optional, because both boards have the Wi-Fi chip.
Releases ship source only until the Pico SDK carries the relicensed Wi-Fi driver.

## 1. Decisions (the user, 2026-12-06)

1. **A build targets a board and a carrier.** Boards: the Raspberry Pi Pico 2 W and the Pimoroni
   Pico Plus 2 W. Carriers: the Adafruit PiCowbell Adalogger, and none. The plain Pico 2 is no
   longer a target (reverses build-features.md decision 9): there is no board to test it on,
   and no image of it has ever booted.
2. **The network is always built.** NET, TLS, HTTP, NTS and SSH stop being options; both
   boards have the CYW43439.
3. **Software options only for large, self-contained parts**, such as Lua and mail. More will
   come (the user expects to pick them per product), so the mechanism stays, under the rule in
   §4.
4. **Releases publish no images until Pico SDK 2.3.2** (§6). They keep the tag, the source, the
   notes and the license texts. This replaces the 2026-12-02 rule (publish only `offline` and
   `pico2`), which needs the network to be optional.

## 2. Why

**The cost of options.** On main 66ba32d2: 277 lines naming a `SOS_HAVE_` value in 33 files, of which
197 name one of the network's five options; `tools/features.sh` builds 32 combinations, which CI splits
over six jobs of about 2 minutes. Host tests compile with every option on, so code under
`#if` is checked only by those builds; board passes run the full image, and `pico2` has only
ever been built. Stripped builds have broken on their own: #292 (`help` and `mem`), #881 (`rm`'s
Lua check), #790 (chat's 7.85 KB in offline images), and the cached-AUTO trap in phase 3.

**What the network options were for**, and why each is gone:

| Reason (build-features.md §1) | Now |
|---|---|
| Boards without the Wi-Fi chip | none in the target list (decision 1) |
| Releases without the driver (THIRD_PARTY.md, 2026-12-02) | the driver is MIT since v2.0.0 (§6) |
| RAM: 56 KB of lwIP buffers, SSH's heap per session | the Plus has 8 MB of PSRAM (a design of its own, board-plus2w.md §7) |
| Attack surface: no radio code at all | `wifi off` leaves the code in but unreachable; weaker, accepted |
| SOS as a base for other projects (phases 6-7) | never started; dropped |

## 3. Targets

A target is a board and a carrier. Each is a cache variable that `cmake/board.cmake` checks
against a table of the pairs SOS supports (board-plus2w.md §3.1 adds the board half), and
refuses any other at configure time:

| Board (`PICO_BOARD`) | Carrier (`SOS_CARRIER`) | Presets | Board passes on |
|---|---|---|---|
| `pico2_w` | `adalogger` (default) | `debug`, `release`, `minsize` | dev-1, dev-2 |
| `pico2_w` | `none` | `pico2w-none`, `pico2w-none-release` | dev-1 or dev-2, card out |
| `pimoroni_pico_plus2_w_rp2350` | `adalogger` | `plus2w`, `plus2w-release` | dev-3 once it has an Adalogger |
| `pimoroni_pico_plus2_w_rp2350` | `none` | `plus2w-none`, `plus2w-none-release` | dev-3 |

- **The board decides** the pin table, flash size, the sensors (VSYS on GPIO29 or GPIO43) and the
  LED (board-plus2w.md §3). The plain Pico 2 row and its code (`core/board.c`'s
  `PICO_DEFAULT_LED_PIN` branch, `core/sensors_board.c`'s GPIO 24/29 branch) leave with NET's
  options (§7, phase 3).
- **The carrier decides** whether there is an SD slot and an RTC, and so which pins SOS reserves.
  `SOS_CARRIER_ADALOGGER` is defined 0 or 1 on every source, tested with `#if` (build-features.md
  decision 4). With `none`, the card code stays in the image and says "this board has no SD card
  slot" without touching SPI0, the mount retry stops, `card`, `sd-bus` and `sd-check` SKIP, and
  GP4/5 and GP16-19 are free for `pin`: board-plus2w.md §5.4's "small switch" and its answer 8.
  The RTC needs nothing: `rtc_init()` already finds none in about 100 µs.
- A carrier is not a feature: there is no `SOS_FEATURE_ADALOGGER`, as there is no
  `SOS_FEATURE_PLUS2`. FILES never becomes an option (build-features.md §4.7 and phase 6 dropped).
- The stored formats don't change with the target (build-features.md decision 5): a board can
  move between carriers without losing its configuration.
- **A new carrier is a new row.** The carrier in `~/slop/sos-board` (RV-8803 RTC, SD power and
  card detect, INA228, W5500) would be a third value, with its drivers under its own
  `#if`. Out of scope here.

`PICO_BOARD` stays the board's name, so the SDK's own board header is used as it is today. The
default target stays the Pico 2 W with an Adalogger until the Plus becomes the default
(board-plus2w.md §10.1, answer 4).

## 4. Software options

A part of SOS gets an option, `SOS_FEATURE_<NAME>`, only when **all four** hold:

1. **It is large:** tens of KB of flash, or real RAM, or a core of its own.
2. **It is self-contained:** one directory, reached from the rest only through the command table,
   the main loop, the health table and `heaptag.c`.
3. **Nothing else needs it.** Code joining two options is built when both are (build-features.md
   decision 3), but no option needs another to be on.
4. **A real target would leave it out.**

Hardware never gets an option (§3). Under the rule:

| Option | Measured | Verdict |
|---|---|---|
| `LUA` | 125 KB flash (Debug, build-features.md §1), core 1 and its 32 KB stack | **stays** |
| `MAIL` | 137 KB flash, 2.9 KB static RAM (Release, main 66ba32d2) | **stays** |
| `DIRTABLE` | off by default | stays until the #1008 soak's verdict, then goes: a staging switch, not a product choice |
| `NET`, `TLS`, `HTTP`, `NTS`, `SSH` | | **removed**: always built (decision 2) |
| `CHAT`, `PAGER`, `EDITOR`, `MAN` | 4-20 KB each (Debug); EDITOR and MAN need PAGER (rule 3) | proposed: always built |
| `ARCHIVE` | 48 KB with zlib (Debug); `man install` and `time zone install` now unpack gzipped tars (rule 3) | proposed: always built |
| `FSCK` | 36 KB (Debug); it is how a damaged card is repaired | proposed: always built |

The last three rows are a proposal for the user to confirm. Future candidates: the IRC client
(#949), the mail index (#960-962) inside `MAIL`, the UI toolkit (#963-966) if it ends up large.

Every remaining option is a plain `option()`, ON by default (DIRTABLE OFF until it goes).
With no option needing another, `sos_feature()`'s AUTO value and `NEEDS` list have nothing left
to do; `features.cmake` keeps only the `SOS_HAVE_<NAME>` definitions, the summary line and
`SOS_FEATURE_LIST` (the `version`, `health` and `sos.features()` line, build-features.md §7).

## 5. Testing

The matrix grows with targets and options one by one, not with their combinations:

| Builds | Count |
|---|---|
| each target, Debug and Release | 8 |
| each option off on its own, on the default target | 2 (LUA, MAIL) |
| the test commands (`full-test`) and the burn image | 2 |
| `minsize` | 1 |
| DIRTABLE, Debug, test commands and Release, until it goes | 3 |

16 builds instead of 32. CI's feature shards drop from six to three or four (measured when it
lands). Board passes run on the target the PR touches: a carrier change on both carriers, a
board change on both boards.

## 6. Releases and the Wi-Fi driver

The 2026-12-02 rule published only images without the CYW43 driver, because its licenses
(`LICENSE`: personal, non-commercial; `LICENSE.RP`: only with Raspberry Pi chips) add
restrictions GPLv3 doesn't allow. That has changed upstream:

- **cyw43-driver v2.0.0 (2026-09-09) is MIT.** Commit 1828b5ad, "Change license to the MIT
  license"; the repository now has only an MIT `LICENSE`.
- **The Pico SDK doesn't carry it yet.** SDK 2.3.1 (2026-09-04), which SOS uses, pins the driver
  at `055d642`, before the change. pico-sdk PR #3211, "Update to latest cyw43-driver" (it also
  changes the SDK's cyw43 partition code), merged into `develop` on 2026-10-15 and is in the
  **2.3.2** milestone, which has no due date. Patch releases have come two to three months
  apart, and 2.3.1 was three months ago.
- **The firmware blob is Infineon's**, not George Robotics', and the driver's repository states
  no license of its own for it. embassy-rs ships the same blobs under the Infineon Permissive
  Binary License 1.0: binary redistribution, notice kept, no reverse engineering.
- **Others publish such images.** Meshtastic (GPL-3.0) publishes `firmware-pico2w-*.uf2` with the
  driver and blob (v2.8.3, 2026-11-30); MicroPython and CircuitPython (MIT) publish Pico 2 W
  images too.

So until SDK 2.3.2, releases publish no images (decision 4); people build their target from
the tag (`docs/building.md`). From 2.3.2: a firmware blob under a permissive binary license, run
by the Wi-Fi chip, inside a GPL image, as Meshtastic does. This is not a legal opinion: GPLv3
has no firmware exception, and here the blob is in the same UF2, not a separate file. The
user decides at that step (§7, phase 6).

Pinning a `develop` commit after #3211 to publish sooner was considered and not chosen: every
board pass made on SDK 2.3.1 (boot, flash, the Wi-Fi work of #750) would have to be repeated on
an unreleased SDK.

## 7. Phases

Each phase leaves the default image's behaviour the same unless it says otherwise, and goes to
Reviewer on its own.

1. **This note.** build-features.md's status line points here; no code.
2. **Releases without images.** `release.yml` keeps the gate and builds every target as a check,
   but uploads no image; `package.sh` publishes the source archive, notes and licenses;
   `notes.sh` says how to build each target; `no-wifi-check.py` and its test become a check that
   no image is published (`.uf2`, `.bin`, `.elf`, any name); `docs/releasing.md` steps 1, 8, 9 and
   "Seal a release for your board" build from the tag instead of downloading; `THIRD_PARTY.md`
   and `docs/building.md` "Release images and Wi-Fi" record §6. Lands before the next release
   is cut and before phase 3, since `release.yml` builds `offline` and `pico2` today.
3. **The network always built.** Remove the `NET`, `TLS`, `HTTP`, `NTS` and `SSH` options and their
   `#if`s; the presets `offline`, `pico2`, `minimal`, `headless`, `pico2-minimal`; the plain Pico 2
   rows and code (§3); their `features.sh` combinations; and the docs that name them (the
   feature-review offline steps, `docs/building.md`, the subsystem READMEs). The `#if`s go with
   `unifdef -DSOS_HAVE_NET=1 -DSOS_HAVE_TLS=1 ...` (Arch package `unifdef`), not by hand, then
   comments are tidied; the script is in the PR so it can be run again after a conflict. Check
   as phase 1 of build-features.md was checked: the default image's text and bss sizes and its
   strings are the same before and after, apart from the commit hash; host tests and lint clean.
   Comes after the Plus port's phase 1 (#1056) merges: both touch `board.c`, `sensors_board.c`,
   `CMakePresets.json` and `features.sh`.
4. **The small options folded in**, if the user confirms §4's proposal: `CHAT`, `PAGER`, `EDITOR`,
   `MAN`, `ARCHIVE`, `FSCK`, by the same method and check; `features.cmake` simplified to plain
   options (§4). The image must still be byte-for-byte the same size.
5. **The carrier axis**: `SOS_CARRIER`, the target table in `cmake/board.cmake`, the `-none`
   presets, the no-slot behaviour and the freed pins (§3). This is board-plus2w.md §5.4's step
   2b; it goes to whichever session owns the Plus port then. Board passes: dev-1 or dev-2 card
   out with `pico2w-none`, dev-3 with `plus2w-none`.
6. **SDK 2.3.2**, when it is released: move the pin, re-run the board passes on dev-1 and dev-3
   (boot, flash stores, Wi-Fi and the #750 checks, SSH), add the driver's MIT text and the
   Infineon license to the licenses archive, and, if the user confirms §6, publish every target's
   image (the release-only no-image check removed).

## 8. Open

1. **§4's proposal**: fold `CHAT`, `PAGER`, `EDITOR`, `MAN`, `ARCHIVE` and `FSCK` in (phase 4)?
2. **Publishing images after SDK 2.3.2** (§6, phase 6): decided when it is released.
3. **Default carrier on the Plus**: `plus2w` is the Plus with an Adalogger here, matching
   #1056's presets, whose runtime treats the bare Plus as an Adalogger with an empty socket
   (board-plus2w.md §5.1). Whether the Plus's plain preset should mean card-less instead is
   board-plus2w.md question 3, still open.
