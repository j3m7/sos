# The SD library and FatFs as copies in the tree: design note

Status (2026-12-11): phase 1 is built (#1187). Phase 2 has no work and is closed (#1190): its
C23 lines went with phase 3 (§6). Phase 3 is built (#1192). The user made the decisions in §8 on
2026-12-11. Phase 4 is done (2026-12-17, #1352): `lib/fatfs` is deleted, and only the driver's
copy is left. Everything said about the library below is from
`lib/sdcard` at v3.6.2 (`6c644cf`) and the `plus2w-release` build of 2026-12-11.

Goal: replace the `lib/sdcard` submodule (carlk3/no-OS-FatFS-SD-SDIO-SPI-RPi-Pico) with two
copies kept in this repository: the SPI driver in `lib/sdcard` and FatFs in `lib/fatfs`. Each
holds only the files SOS builds, with SOS's changes made in place and listed beside them. The
SD library and FatFs then follow the rule decided for lwext4 (ext4.md §12, decision 3): a copy in
the tree with SOS's patches, not a submodule patched at configure time.

Why:

- **Six patches are applied at configure time** (§1), each against an upstream file pinned by
  its SHA-256, into a copy in the build directory. A copy in the tree carries the same changes
  as ordinary source: they're readable, greppable, reviewable in a diff, and seen by tools that
  read the tree.
- **Upstream moves slowly and SOS's needs are its own.** The last release, v3.6.2, is from
  2024-12-06. The C23 fix (PR #85, `3702c66`) was merged to main on 2025-01-19 and is in no
  release; main's last push was 2025-04-14. The write retry (PR #118) is open and unmerged, and
  carlk3#125 is open. SOS builds less than half of the
  library (SPI only, no SDIO, no crash handler: #121).
- **The source of a release is the repository.** GitHub's archives leave submodules out
  (#781); `tools/release/source.sh` exists partly to put them back.
- **The build's hash covers the code.** `src/core/version.h` says an `SDCARD_ROOT` override
  isn't covered by the hash; a copy in the tree is.

Non-goals:

- **Changing what the driver or FatFs does.** Phase 1 (§6) moves code and changes no
  behaviour; fixes come after, one at a time.
- **Updating FatFs.** ext4.md §6 deletes FatFs in its phase 4. `lib/fatfs` is a holding place
  until then, not a dependency to keep current.
- **The other submodules** (wolfSSL, wolfSSH, Lua, zlib). Nothing here decides for them.
- **SDIO.** The slot is on SPI. The SDIO driver isn't copied (§2).

## 1. What exists today

- **The submodule:** `lib/sdcard`, pinned at v3.6.2 (`6c644cf`), shallow. `SDCARD_ROOT` in
  `local.cmake` can name another checkout; this machine's builds use
  `~/slop/no-OS-FatFS-SD-SDIO-SPI-RPi-Pico` at the same tag.
- **What's built** (`CMakeLists.txt:95-160`): 14 of the library's C files from a list kept by
  hand, plus FatFs's `ff.c`, `ffsystem.c` and `ffunicode.c`. The headers come from
  `src/ff15/source`, `src/sd_driver` and `src/include` on a `SYSTEM` include path.
  `src/files/sd_stubs.c` supplies the names the SPI side still calls from the SDIO driver and
  the crash handler, which aren't built (after phase 3, only the crash handler's).
- **Patched copies** (`cmake/patch_copy.cmake`): each patch is applied when CMake runs, after
  the upstream file's SHA-256 is checked, to a copy in the build directory that's compiled in
  place of the original.

  | Patch (`src/files/patches/`) | File | What | Drop when |
  |---|---|---|---|
  | `fatfs-mount-checks.patch` | `ff.c` | FatFs R0.16 patch 2's two mount checks | FatFs ≥ R0.16 p2 |
  | `fatfs-dir-size.patch` | `ff.c` | exFAT directory size after a multi-cluster stretch (#1083) | not fixed upstream (R0.16 p2 still has it) |
  | `fatfs-dir-table.patch` | `ff.c` | Directory-table hooks (#1008), under `SOS_HAVE_DIRTABLE` | ext4 phase 4 |
  | `fatfs-fsops.patch` | `ff.c` | Removal trace hooks, under `SOS_HAVE_FSOPS` | ext4 phase 4 |
  | `fatfs-dir-seek.patch` | `ff.c` | `ffx_dir_seek()` for Lua listings (#1036), always built | ext4 phase 4 |
  | `sd-write-retry.patch` | `sd_card_spi.c` | Multi-block write retry resumes where the card stopped | a release with PR #118 |

  `ff.c` is copied twice: with all five, and with only the mount checks and the directory size
  ("plain", for the host tests' `fatfs_host_plain`: FatFs as it was before the directory
  tables).
- **Configuration:** `config/fatfs/ffconf.h` comes first on the include path and
  `#include_next`s the library's `src/include/ffconf.h`, changing one setting
  (`FF_USE_CHMOD 1`, for `f_utime()`).
- **Link-time wraps of the glue and FatFs** (`CMakeLists.txt:755-768`): `disk_ioctl` (#494),
  `f_close`, the log readers' seven `f_*` (`f_open`, `f_unlink`, `f_rename`, `f_truncate`,
  `f_read`, `f_lseek`, `f_gets`), and `get_fattime`, which the library defines
  (`src/src/my_rtc.c:113`) and `src/fs/fat/fattime.c` wraps (#681). These don't depend on where
  the source lives and stay as they are.
- **Workarounds in SOS's own code:** `get_num_sectors_cached` in `sdcard.c` (carlk3#125, #251).
- **Other places that name the library:** `tests/CMakeLists.txt` (26 lines name
  `SDCARD_ROOT` and 26 `FATFS_DIR`), `tools/release/{deps,licenses,package,source}.sh` and
  their tests, `tools/worktree.sh` (`deps-sync` copies `SDCARD_ROOT`), `.gitmodules`,
  `THIRD_PARTY.md:238`, `config/fatfs/ffconf.h`, `src/files/README.md`, `sdcard.c`'s comments,
  `docs/development.md`, and five design notes.
- **The C standard:** SOS builds as C11 (`CMakeLists.txt:58`). v3.6.2 doesn't compile as C23 (9
  errors in the SDIO prototypes); `3702c66` fixes them. On 2026-11-29 the user decided to stay on
  v3.6.2 as C11 and look again for a release with that fix on or after 2026-12-13.
  *Since phase 1:* the 9 errors are in SDIO `.c` files that aren't copied, so the copy compiles
  as C23 as it is: every source in it, built with `-std=c23` (arm-none-eabi-gcc 16.2.0), gives
  no errors. `SdioCard.h` kept three prototypes that would fail in a `.c` file that defined
  them with arguments; nothing in the copy did, and phase 3 deleted the header.

## 2. What's copied

Only what the firmware or the host tests compile or include, as listed by the build's
dependency log (`ninja -t deps`). Paths keep upstream's layout below each copy's root, so a copy
can be compared with an upstream checkout by `diff -r` on the same subtree.

**`lib/sdcard`** (Apache-2.0 for the most part, §7; 30 files and 5,475 lines), from the
library's `src/`:

| Directory | Files |
|---|---|
| `sd_driver/` | `sd_card.c`, `sd_card.h`, `sd_card_constants.h`, `sd_regs.h`, `sd_timeouts.c`, `dma_interrupts.c`, `dma_interrupts.h` (the last two deleted in phase 3) |
| `sd_driver/SPI/` | `sd_card_spi.c`, `sd_card_spi.h`, `sd_spi.c`, `sd_spi.h`, `my_spi.c`, `my_spi.h` |
| `sd_driver/SDIO/` | `SdioCard.h` (MIT, from SdFat), `rp2040_sdio.h`: headers only, see below; deleted in phase 3 |
| `src/` | `crc.c`, `f_util.c`, `glue.c`, `my_debug.c`, `my_rtc.c`, `util.c` |
| `include/` | `crc.h`, `crash.h`, `delays.h`, `f_util.h`, `hw_config.h`, `my_debug.h`, `my_rtc.h`, `sd_timeouts.h`, `util.h` |
| (root) | the library's `LICENSE` |

**`lib/fatfs`** (FatFs's own licence, BSD-1-Clause style; 23,393 lines, two thirds of them
`ffunicode.c`), from the library's `src/ff15/`: `source/ff.c`, `ff.h`, `diskio.h`,
`ffsystem.c`, `ffunicode.c`, and `LICENSE.txt`; and FatFs's configuration file, the library's
`src/include/ffconf.h`, as `source/ffconf.h` (§3). Its upstream is the FatFs the SD library carries
(R0.15 w/patch1), not elm-chan.org: that's what SOS's patches were made against.

Left out:

- **The SDIO driver**, PIO program, `crash.c`, `FatFsSd.cpp`, the C++ wrappers, and the
  `SdFat`, `ZuluSCSI-firmware`, `mbed-os`, `examples` and `documents` trees. None is built
  today.
- **`ff_stdio.c` and `file_stream.c` (and their headers).** They're compiled today but nothing
  links them: the image has none of their symbols. Leaving them out changes no byte of it.

**The two SDIO headers** are included by `sd_card.h` and `sd_card.c` even in an SPI-only
build, and `sd_stubs.c` is checked against them. Phase 1 copies them so that nothing else
changes. Phase 3 (§6) can cut the SDIO paths out of `sd_card.c` and `sd_card.h`, after which
the headers and most of `sd_stubs.c` go. *Done in phase 3,* with `dma_interrupts.c` and `.h`:
its handler served only SDIO cards and only the SDIO driver installed it.

## 3. Layout and records

```
lib/sdcard/
  UPSTREAM          url, tag, commit; read by tools/release/deps.sh
  SOS-CHANGES.md    every change SOS made, by file: what, why, issue, when to drop
  LICENSE
  sd_driver/ src/ include/
lib/fatfs/
  UPSTREAM          "the FatFs in carlk3/no-OS-FatFS-SD-SDIO-SPI-RPi-Pico v3.6.2, src/ff15"
  SOS-CHANGES.md
  LICENSE.txt
  source/           ff.c ff.h diskio.h ffsystem.c ffunicode.c, and ffconf.h (upstream's
                    src/include/ffconf.h)
```

- **Changes are made in place** and marked in the code with `Changed by SOS` and the
  `SOS-CHANGES.md` entry, as the patched copies are marked today. The six `.patch` files, their
  headers' text moved into `SOS-CHANGES.md`, are deleted along with `cmake/fatfs_patch.cmake`,
  `cmake/sdcard_patch.cmake`. `cmake/patch_copy.cmake` stays for wolfSSL's and wolfSSH's
  patches.
- **One `ff.c`.** The plain copy goes: the directory-table and removal-trace hooks are all
  inside `#if SOS_HAVE_DIRTABLE` and `#if SOS_HAVE_FSOPS`, which compile to nothing when off, so
  `fatfs_host_plain` builds the same file with both off. The difference is `ffx_dir_seek()`,
  which the plain build now has and doesn't call. Reading the patches says the rest compiles
  away (the hooks are under those `#if`s or in `SOS_DT()`/`SOS_FO()` macros that expand to
  nothing, and `LEAVE_FF` becomes `return (res)`). Passing tests don't prove it, so phase 1
  checks it once: the object code of the one `ff.c` with both hooks off equals today's plain
  copy's, `ffx_dir_seek()` apart. `test_dirtable_diff` compares the tables against that plain
  build, so it has to stay FatFs as it was before them.
  *Done in phase 1:* the host tests define `SOS_HAVE_DIRTABLE=1` for every target, so
  `fatfs_host_plain` undefines both options (`-U`, after the `-D` on the command line). The
  object code then equals today's plain copy's in every function at `-O0` and `-O2` (built as
  the target is, without the sanitizers, whose data carries line numbers), apart from
  `ffx_dir_seek()` and the hooks the `#if`s leave as empty statements. There are five
  `if (cond) ;`, whose conditions read only locals: `dir_remove()` (hook 5), `f_unlink()` (hook
  6, trace R3), `f_mkdir()` (hook 6) and `f_rename()` (trace R3). With these flags GCC lays out
  `dir_remove()` (at `-O0`) and `f_unlink()` differently; adding the same empty statements to the
  old copy makes the code identical. Other flags can move other functions (a review build saw
  `f_mkfs()` differ); the behaviour is the same.
- **The configuration:** FatFs's own `ffconf.h` goes into `lib/fatfs/source/`, beside the
  `ff.h` that includes it, with `FF_USE_CHMOD 1` (for `f_utime()`) made in place as a listed
  change. `config/fatfs/` and its `#include_next` wrapper go. The file is FatFs's text under
  FatFs's notice, so it stays inside `lib/fatfs`: ext4's phase 4 deletes it with the rest, and
  `THIRD_PARTY.md`'s FatFs entry covers it.
- **Line endings:** FatFs's files end their lines in CR LF and SOS's patches rely on it. A
  `.gitattributes` entry (`lib/fatfs/** -text`) keeps the bytes exactly as upstream's, so the
  comparison with upstream stays clean.
- **Warnings:** the copies are compiled as now: in the `sos` target, with SOS's optimization and
  hardening flags, headers on a `SYSTEM` path, not SOS's warning set.
- **`SDCARD_ROOT` goes**, from `CMakeLists.txt`, `tests/CMakeLists.txt`, `tools/worktree.sh`
  and the release scripts (`local.cmake.example` doesn't mention it). A build reads the copy in
  the tree, and an experiment with another version is a branch.

## 4. Updating from upstream

By hand, when there's a reason (a fix SOS wants), not to keep up:

1. Clone upstream at the new commit somewhere scratch.
2. Diff upstream's old commit (`UPSTREAM`) against the copy: that's SOS's changes.
3. Copy the new upstream files over the copy, apply that diff, resolve, and update
   `UPSTREAM` and `SOS-CHANGES.md`. Drop entries upstream now has.
4. Rebuild the dependency list (§2) for files added or removed.

A small script does steps 1, 2 and the copy (§8, decision 4).

## 5. What else changes

| Where | Change |
|---|---|
| `.gitmodules`, the gitlink | `lib/sdcard` removed as a submodule, then added as files at the same path; a populated checkout must clear the submodule first (§6, phase 1) |
| `CMakeLists.txt:95-160` | Sources from `lib/sdcard` and `lib/fatfs`; no `SDCARD_ROOT`; no patched copies |
| `tests/CMakeLists.txt` | `FATFS_DIR` is `lib/fatfs/source`; the include paths; `fatfs_host_plain` builds the one `ff.c` with the hooks off; `test_sd_write_retry` builds the file in place; the warning at line 1830 goes |
| `tools/release/source.sh` | Four submodules, not five; the copy comes with `git archive` |
| `tools/release/deps.sh`, `licenses.sh`, `package.sh` | Read `UPSTREAM`; licence paths `lib/sdcard/LICENSE`, `lib/fatfs/LICENSE.txt` |
| `tools/test/release-*-test.sh` | Follow the scripts |
| `tools/worktree.sh` | `SDCARD_ROOT` out of `deps-sync` and the variable list |
| `THIRD_PARTY.md` | Both under "Copied into this repository", in pico-sshd's form: upstream, commit, licence, a table of SOS's changes per file (or a pointer to `SOS-CHANGES.md`) |
| `config/fatfs/` | Goes: `ffconf.h` is in `lib/fatfs/source/` (§3); the include paths lose it |
| `src/files/README.md`, `sdcard.c`, `sd_stubs.c` comments | Paths |
| `docs/development.md`, building docs, design notes that name `lib/sdcard` | Paths; `SDCARD_ROOT` out of the local settings |
| ext4.md | Done in #1184 (`c2f26abb`): its non-goals point here, §5.1 shares the layout and the update script, and §6's FatFs row names `lib/fatfs` |
| CI workflows | Nothing: `submodules: true` still fetches the other four |

`tools/tidy-changed.sh` already runs the full tidy pass when anything under `lib/` changes. The
lints that walk the tree (`lint-keys.sh`, `lint-shell.sh`) see the new files and have nothing to
say about C sources. Those that check code read only `src/`.

## 6. Phases

1. **The copy, no behaviour change.** One PR: §2's files at v3.6.2, the six patches applied in
   place, `SOS-CHANGES.md`, `UPSTREAM`, §3 and §5.
   *Check:* the `release` and `plus2w-release` images' code is the same before and after:
   compare `.text` and `.rodata` with the version stamp masked, or the disassembly. The host
   suite, fuzz build and release script tests pass. If the code is identical there's nothing
   to run on a board. If it differs, find out why before anything else. Also once: the
   plain `ff.c` object-code check (§3).
   *Taking the change in a checkout where `lib/sdcard` is populated as a submodule:* git
   refuses to check out, pull or merge the commit ("untracked working tree files would be
   overwritten"), because the submodule's files are in the way. Run first:

   ```
   git submodule deinit -f lib/sdcard && rm -rf lib/sdcard
   ```

   Bisecting or checking out across the change needs the same, in each direction: going back
   to an older commit leaves the submodule empty, so run `git submodule update --init
   lib/sdcard` there. Fresh clones (CI) and checkouts that never populated it switch cleanly.
   The PR's description and `docs/development.md` say so.
   *Order with ext4:* both this and ext4's phase 2 rewrite the FatFs paths in
   `tests/CMakeLists.txt`, so this phase lands before ext4's phase 2 starts moving callers.
   *Result (#1187):* in both images every function, every constant and `.rodata` are the same
   as before, with both builds stamped alike (`-dirty`). What differs is where the linker put
   its long-branch veneers, in flash and in RAM: the same stubs to the same targets, in another
   order, because the link's inputs changed (moved sources; `ff_stdio.c` and `file_stream.c` no
   longer compiled). The calls into them, and the signature over the image, differ with them.
   No board run. The host suite passes (294 tests).
2. **Upstream fixes SOS wants, each its own PR and `SOS-CHANGES.md` entry.** None today, so
   the phase is closed (#1190); a fix SOS wants later gets its own issue. Each change to the
   driver's code gets a run on dev-3 (`sd test`, a format, a sync of mail).
   It was to start with `3702c66` (C23 prototypes). Upstream's commit touches
   `SDIO/SdioCard.h` (3 lines) and `SDIO/rp2040_sdio.c` (1 line); the second isn't in the copy,
   and after phase 1 the copy compiles as C23 without either (§1). The three lines are left
   out: phase 3 deletes `SdioCard.h` with them (§8, decision 3).
3. **Trimming** (§8, decision 5). Cut the SDIO paths from `sd_card.c` and `sd_card.h`, then
   delete the two SDIO headers and the stubs that only the SDIO paths needed. It was expected
   to save no image bytes (the linker drops what isn't called), only the stubs' reason to
   exist. Deleting
   `SdioCard.h` also takes the prototypes `3702c66` fixes (phase 2).
   *Result (#1192):* also cut, because nothing but SDIO used them: `dma_interrupts.c` and `.h`,
   the seven SDIO timeouts in `sd_timeouts`, and `sd_allocation_unit()` (it returned `false`
   for an SPI card; nothing called it). `sd_card.h` now declares `sd_card_t` ahead for
   `SPI/sd_card_spi.h`, which had it from `rp2040_sdio.h`. `sd_stubs.c` keeps only the crash
   handler's `capture_assert()`. In both images (`release`, `plus2w-release`) three symbols
   change and no other: `sd_sdio_ctor()` is gone (12 bytes, and its 44-byte panic message
   from `.rodata`), `sd_init_driver()` loses its SDIO case (216 to 208 bytes) and
   `sd_timeouts` its SDIO fields (56 to 28 bytes). Everything else is the same function by
   function, moved. `sd_card_spi.c` isn't touched. So the image does shrink after all, by 160
   bytes of flash and 32 of RAM: the build had kept the stub and the timeouts.
4. **ext4 phase 4** deletes `lib/fatfs` with the rest of FatFs (ext4.md §6). The driver copy
   stays: lwext4's block glue lands on the same `sdcard.c` functions (ext4.md §5.3).
   *Result (#1352, ext4.md §17, step 6):* `lib/fatfs` is deleted, and with it the library's
   glue to FatFs (`glue.c`, `f_util.c`, `my_rtc.c` and their headers). The few names the driver
   took from `diskio.h` (`DSTATUS`, `STA_NOINIT`, `STA_NODISK`) are in a header of its own,
   `include/sd_status.h`, and its drive prefixes are numeric only, as FatFs's configuration had
   them (`lib/sdcard/SOS-CHANGES.md`). `my_rtc.c`'s `time()`, which read the always-on timer,
   moved to `src/time/timesync.c` unchanged in what it returns. (#1782 removed it: `time()` is the C
   library's again.)

## 7. Risks

- **Fixes upstream are no longer one bump away.** Each one is copied by hand. Upstream's pace
  (one release in two years) makes this cheap, and carlk3#125 and PR #118 are worth watching
  anyway.
- **A missed file.** A header found on the old include path and not copied fails the build
  loudly, not at run time. The dependency log is the list, and phase 1's check is the proof.
- **Populated checkouts can't take the change without a step.** A checkout with `lib/sdcard`
  populated as a submodule refuses to check out, pull or merge past the commit that puts files
  there, and bisecting across it needs the same step (§6, phase 1). Tried in scratch
  repositories. On this machine the main checkout has it populated, and the worktrees under
  `~/sos-wt` have it empty.
- **Licences.** The library is Apache-2.0 (its `LICENSE`), FatFs its own permissive licence,
  `SdioCard.h` MIT (from SdFat; deleted in phase 3). `sd_card_spi.c` says it borrows heavily
  from Mbed's `SDBlockDevice` (Apache-2.0). Several copied files carry no licence text at all:
  `rp2040_sdio.h`, `sd_regs.h`, `sd_timeouts.c` and `.h`, `dma_interrupts.c` and `.h`,
  `util.c`, `delays.h`; they fall under the library's `LICENSE`. `rp2040_sdio.h` names no
  origin; its comment about `sd_card_sdio.cpp` suggests ZuluSCSI (GPL-3.0), an inference, which
  would be compatible with SOS's GPL-3.0. Phase 3 deleted it, and `dma_interrupts.c` and `.h`.
  Apache-2.0 §4(b) asks that modified files say they were changed: the `Changed by SOS`
  marks do that.

## 8. Decisions (the user's, 2026-12-11)

Made as a set, on the recommendations put to the user that day:

1. **Two copies:** `lib/sdcard` for the driver and `lib/fatfs` for FatFs (§2, §3). They have
   different licences, different upstreams in practice and different futures: FatFs goes with
   ext4 phase 4, and the driver stays.
2. **Changes in place, listed in `SOS-CHANGES.md`** (§3), as decided for lwext4. The `.patch`
   files' headers become its entries, and the files go.
3. **The C23 fix (`3702c66`) goes into the copy in phase 2** (§6), without waiting for an
   upstream release. This replaces the 2026-11-29 decision to stay on v3.6.2 and look for a
   release with the fix. Whether SOS itself moves to C23 is a separate decision.
   *Changed later on 2026-12-11:* the copy already compiles as C23 (§1), so the three lines are
   not applied; they went with `SdioCard.h` in phase 3 (#1192), and phase 2 is closed (#1190).
4. **A small script for the comparison with upstream** (§4), shared with `lib/lwext4` and
   written with whichever copy comes first.
5. **Phase 3 is done**, after phase 1 (phase 2 has no work) and without urgency.
