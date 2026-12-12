# The SD library and FatFs as copies in the tree: design note

Status (2026-12-11): proposed; nothing is built and there is no issue yet. The user made the
decisions in §8 on 2026-12-11. Everything said about the library below is from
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
  2024-12. The C23 fix (PR #85, `3702c66`) and the write retry (PR #118) are on upstream's
  branches but in no release, and carlk3#125 is open. SOS builds less than half of the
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
  the crash handler, which aren't built.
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
- **Link-time wraps of the glue and FatFs** (`CMakeLists.txt:755-765`): `disk_ioctl` (#494),
  `f_close`, and the log readers' eight `f_*`. These don't depend on where the source lives
  and stay as they are.
- **Workarounds in SOS's own code:** `get_num_sectors_cached` in `sdcard.c` (carlk3#125, #251).
- **Other places that name the library:** `tests/CMakeLists.txt` (`SDCARD_ROOT`, `FATFS_DIR`, ~25
  uses), `tools/release/{deps,licenses,package,source}.sh` and their tests, `tools/worktree.sh`
  (`deps-sync` copies `SDCARD_ROOT`), `.gitmodules`, `THIRD_PARTY.md:238`, `config/fatfs/ffconf.h`,
  `src/files/README.md`, `sdcard.c`'s comments, `docs/development.md`, and five design notes.
- **The C standard:** SOS builds as C11 (`CMakeLists.txt:58`). v3.6.2 doesn't compile as C23 (9
  errors in the SDIO prototypes); `3702c66` fixes them. On 2026-11-29 the user decided to stay on
  v3.6.2 as C11 and look again for a release with that fix on or after 2026-12-13.

## 2. What's copied

Only what the firmware or the host tests compile or include, as listed by the build's
dependency log (`ninja -t deps`). Paths keep upstream's layout below each copy's root, so a copy
can be compared with an upstream checkout by `diff -r` on the same subtree.

**`lib/sdcard`** (Apache-2.0, about 6,200 lines), from the library's `src/`:

| Directory | Files |
|---|---|
| `sd_driver/` | `sd_card.c`, `sd_card.h`, `sd_card_constants.h`, `sd_regs.h`, `sd_timeouts.c`, `dma_interrupts.c`, `dma_interrupts.h` |
| `sd_driver/SPI/` | `sd_card_spi.c`, `sd_card_spi.h`, `sd_spi.c`, `sd_spi.h`, `my_spi.c`, `my_spi.h` |
| `sd_driver/SDIO/` | `SdioCard.h` (MIT, from SdFat), `rp2040_sdio.h`: headers only, see below |
| `src/` | `crc.c`, `f_util.c`, `glue.c`, `my_debug.c`, `my_rtc.c`, `util.c` |
| `include/` | `crc.h`, `crash.h`, `delays.h`, `f_util.h`, `hw_config.h`, `my_debug.h`, `my_rtc.h`, `sd_timeouts.h`, `util.h` |
| (root) | the library's `LICENSE` |

**`lib/fatfs`** (FatFs's own licence, BSD-1-Clause style; about 23,400 lines, two thirds of
them `ffunicode.c`), from the library's `src/ff15/`: `source/ff.c`, `ff.h`, `diskio.h`,
`ffsystem.c`, `ffunicode.c`, and `LICENSE.txt`. Its upstream is the FatFs the SD library carries
(R0.15 w/patch1), not elm-chan.org: that's what SOS's patches were made against.

Left out:

- **The SDIO driver**, PIO program, `crash.c`, `FatFsSd.cpp`, the C++ wrappers, and the
  `SdFat`, `ZuluSCSI-firmware`, `mbed-os`, `examples` and `documents` trees. None is built
  today.
- **`ff_stdio.c` and `file_stream.c` (and their headers).** They're compiled today but nothing
  links them: the image has none of their symbols. Leaving them out changes no byte of it.
- **The library's `ffconf.h`.** `config/fatfs/ffconf.h` becomes SOS's whole configuration
  rather than a wrapper around the library's (§3).

**The two SDIO headers** are included by `sd_card.h` and `sd_card.c` even in an SPI-only
build, and `sd_stubs.c` is checked against them. Phase 1 copies them so that nothing else
changes. Phase 3 (§6) can cut the SDIO paths out of `sd_card.c` and `sd_card.h`, after which
the headers and most of `sd_stubs.c` go.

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
  source/
```

- **Changes are made in place** and marked in the code with `Changed by SOS` and the
  `SOS-CHANGES.md` entry, as the patched copies are marked today. The six `.patch` files, their
  headers' text moved into `SOS-CHANGES.md`, are deleted along with `cmake/fatfs_patch.cmake`,
  `cmake/sdcard_patch.cmake`. `cmake/patch_copy.cmake` stays for wolfSSL's and wolfSSH's
  patches.
- **One `ff.c`.** The plain copy goes: the directory-table and removal-trace hooks are all
  inside `#if SOS_HAVE_DIRTABLE` and `#if SOS_HAVE_FSOPS`, which compile to nothing when off, so
  `fatfs_host_plain` builds the same file with both off. The difference is `ffx_dir_seek()`,
  which the plain build now has and doesn't call. Phase 1 confirms the plain tests still pass.
- **The configuration:** `config/fatfs/ffconf.h` becomes a full copy of the library's, with
  `FF_USE_CHMOD 1`, and loses the `#include_next`. SOS sets FatFs's configuration in one place
  and the copy carries no config file.
- **Line endings:** FatFs's files end their lines in CR LF and SOS's patches rely on it. A
  `.gitattributes` entry (`lib/fatfs/** -text`) keeps the bytes exactly as upstream's, so the
  comparison with upstream stays clean.
- **Warnings:** the copies are compiled as now: in the `sos` target, with SOS's optimization and
  hardening flags, headers on a `SYSTEM` path, not SOS's warning set.
- **`SDCARD_ROOT` goes**, from `CMakeLists.txt`, `tests/CMakeLists.txt`, `local.cmake.example`,
  `tools/worktree.sh` and the release scripts. A build reads the copy in the tree, and an
  experiment with another version is a branch.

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
| `.gitmodules`, the gitlink | `lib/sdcard` removed as a submodule, then added as files at the same path |
| `CMakeLists.txt:95-160` | Sources from `lib/sdcard` and `lib/fatfs`; no `SDCARD_ROOT`; no patched copies |
| `tests/CMakeLists.txt` | `FATFS_DIR` is `lib/fatfs/source`; the include paths; `fatfs_host_plain` builds the one `ff.c` with the hooks off; `test_sd_write_retry` builds the file in place; the warning at line 1808 goes |
| `tools/release/source.sh` | Four submodules, not five; the copy comes with `git archive` |
| `tools/release/deps.sh`, `licenses.sh`, `package.sh` | Read `UPSTREAM`; licence paths `lib/sdcard/LICENSE`, `lib/fatfs/LICENSE.txt` |
| `tools/test/release-*-test.sh` | Follow the scripts |
| `tools/worktree.sh` | `SDCARD_ROOT` out of `deps-sync` and the variable list |
| `THIRD_PARTY.md` | Both under "Copied into this repository", in pico-sshd's form: upstream, commit, licence, a table of SOS's changes per file (or a pointer to `SOS-CHANGES.md`) |
| `src/files/README.md`, `sdcard.c`, `sd_stubs.c`, `config/fatfs/ffconf.h` comments | Paths |
| `docs/development.md`, building docs, design notes that name `lib/sdcard` | Paths; `SDCARD_ROOT` out of the local settings |
| ext4.md | Non-goals: the SD library's vendoring points here; §6's FatFs row becomes "`lib/fatfs`" |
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
   to run on a board. If it differs, find out why before anything else.
2. **Upstream fixes SOS wants, each its own PR and `SOS-CHANGES.md` entry.** First `3702c66`
   (C23 prototypes), so the library no longer pins SOS to C11. That supersedes the 2026-12-13
   check for a release (§8, decision 3). Each driver change gets a run on dev-3 (`sd test`, a
   format, a sync of mail).
3. **Trimming** (§8, decision 5). Cut the SDIO paths from `sd_card.c` and `sd_card.h`, then
   delete the two SDIO headers and the stubs that only the SDIO paths needed. It saves no image
   bytes (the linker already drops them) but removes the stubs' reason to exist.
4. **ext4 phase 4** deletes `lib/fatfs` with the rest of FatFs (ext4.md §6). The driver copy
   stays: lwext4's block glue lands on the same `sdcard.c` functions (ext4.md §5.3).

## 7. Risks

- **Fixes upstream are no longer one bump away.** Each one is copied by hand. Upstream's pace
  (one release in two years) makes this cheap, and carlk3#125 and PR #118 are worth watching
  anyway.
- **A missed file.** A header found on the old include path and not copied fails the build
  loudly, not at run time. The dependency log is the list, and phase 1's check is the proof.
- **Licences.** The driver is Apache-2.0, FatFs its own permissive licence, `SdioCard.h` MIT.
  `rp2040_sdio.h` has no header. Its comments point to ZuluSCSI (GPL-3.0), which is compatible
  with SOS's GPL-3.0, and it's gone after phase 3. Apache-2.0 §4(b) asks that modified files say they were
  changed: the `Changed by SOS` marks do that.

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
4. **A small script for the comparison with upstream** (§4), shared with `lib/lwext4` and
   written with whichever copy comes first.
5. **Phase 3 is done**, after phase 2 and without urgency.
