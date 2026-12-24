# exFAT only: design note

> **History (ext4 phase 4, 2026-12-17):** SOS no longer mounts exFAT. Since ext4 phase 4
> ([ext4.md](ext4.md) §17) the card is ext4 through lwext4: FatFs's backend went in step 5
> (PR #1402), `lib/fatfs` in step 6 (#1407), and the exFAT-only rules of the file layer
> (case fold, trailing dots and spaces, `\` as a separator) in step 7 (#1409). This note is
> kept as written, as the record of the decision.

> **Since [users.md](users.md) step 5:** "console only" in this note means *root's*: the
> serial console, or an SSH login as root. Only the six things of users.md §8.2 (`setup`,
> `config reset`, `passwd`, `rootsecret forget` and `burn`, `poweroff --halt`) are the serial
> console's alone. Where this note gives a reason that needed the console ("SSH can't
> ..."), read it for an ordinary user's SSH session.

Status (2026-12-05): built. Phase 1 (§3) is #973; phase 2 (§4) is #981 and the fsck PR that
closes #969. Issue #969. The user made the decisions in §7 on 2026-12-04. Two departures from §4's
`path.c` row: `..` is still read both ways (FatFs leaves `..` in place on exFAT, so reading it as
going up only makes a protected name reachable by fewer spellings, never more), and names fold
ASCII case only, since `ff_wtoupper()` folds no non-ASCII letter into an ASCII one.

Proposal: **SOS mounts only exFAT cards.** It refuses a FAT32 card, and FAT12/16 with it, at mount
with a message that points at `sd format`. `sd format` loses its `fat32` choice. Once nothing can
mount FAT32, the code that exists only for it is deleted.

## 1. Why

- **8.3 aliases.** On FAT32 every long name has a short alias (`INDEX~1.HTM`), and FatFs opens a
  file by either name (`dir_find()` in `lib/fatfs/source/ff.c`). That has to be
  handled everywhere a path is checked or compared:
  - `path_is_protected()` folds names the way the alias table does, so that an alias can't reach
    `/sys` or `/var/conf` (`src/files/path.c:68`);
  - `samepath` identifies an entry by its 8.3 name (`src/files/samepath.c:37`);
  - `rm`, the log readers and Lua's `sos.copy` compare paths through it;
  - the globbing design ([globbing.md](globbing.md) §1) needs a matcher of its own because
    `f_findnext()` matches aliases too.

  exFAT has no short names, so this whole class of problem doesn't exist there.
- **`..`** goes up on FAT32 and stays where it is on exFAT. `path_is_protected()` and
  `path_is_root_only()` check both readings (`path.c:134`, `:185`). Only the exFAT reading
  would remain.
- **Two formats in every file-system test.** About 160 `FM_FAT32`/`FM_EXFAT` uses in `tests/`
  run each case on both images. `sd check` has a FAT32 walk and an exFAT walk side by side in
  `fsck.c`.
- **exFAT is already the default.** `sd format` with no type makes exFAT
  (`src/files/sdcard.c:1313`). It also encrypts by default, which a PC can't read, so an SOS card
  is normally formatted on the board anyway. `sd check` already refuses FAT12/16 ("SOS never
  makes one", `src/files/fsck.c:626`), and `sd check fix` repairs exFAT.

## 2. What it costs

- **A new card of 32 GB or less** (SDHC) usually ships as FAT32. The board refuses it until it
  has been through `sd format` (serial console only; erases the card) or been reformatted as
  exFAT on a computer (any current OS can). Cards over 32 GB (SDXC) ship as exFAT.
- **FatFs gets no smaller.** No FatFs setting removes FAT12/16/32: `FF_FS_EXFAT` only adds
  exFAT. The refusal is SOS's own check after `f_mount()`. What shrinks is SOS's code and tests
  (§4).
- **Existing FAT32 cards** have to be emptied and reformatted, `/var/conf` included (§5).

## 3. The rule

### 3.1 Mount

In `mount()` (`src/files/sdcard.c`), after `f_mount()` succeeds and before `mounted` is set, the
sweep runs, or anything is written:

- If `card.state.fatfs.fs_type != FS_EXFAT`: call `f_unmount()` (so no later path call can use
  the volume behind SOS's back, the same concern as the existing comment about `CARD_NONE`) and
  return false.
- With a shell, say why, in the wording of §7, 3.
  Without one, log it at warning, once per card insertion rather than once per mount attempt, as
  the other mount failures avoid repeating themselves.
- Treat it as `CARD_REFUSED`, the existing state for a card that is "locked or unsupported"
  (`sdcard.c:580`), with the reason in `kind_why`. `sd info` and `say_card()` (#663) then name the
  card and its format.
  SFTP, Lua, cron and the logger see no card, as they do now when nothing is mounted.

The check reads only what `f_mount()` already read. Nothing is written to a refused card.

### 3.2 What still works on a refused card

- `sd info`: names the card, its size and `FAT32 (not used: exFAT only)`.
- `sd format [plain]`: unchanged apart from losing the type word. Its preview already falls back
  to naming a card it can't mount (`sdcard.c:1350`).
- `sd check`: refuses with the same sentence (§7, 2 and 3). The checker keeps enough of its
  boot-sector detection (`check_fs()`) to tell FAT32 from "no file system", so the message is
  right.

### 3.3 `sd format`

`sd format [exfat|fat32] [plain]` becomes `sd format [plain]`. The changes are:

- `format_type` and the `FM_FAT32` branch in `sdcard.c`;
- the `exfat`/`fat32` words in the Tab table and the help line (`src/shell/shell.c:480`,
  `:2374`);
- the usage strings (`sdcard.c:1321`, `:2168`, `sdcard.h:17`);
- `docs/files.md`.

`sd format exfat` is refused like any other unknown word. There's no compatibility to keep.

## 4. What goes, and what stays

Phase 1 (§6) is only §3. Phase 2 deletes what §3 makes dead. Each item below was found by a
search for FAT32, 8.3, `altname` and `FS_FAT`. Each has to be confirmed when it's removed.

| Where | Goes | Stays |
|---|---|---|
| `src/files/path.c`, `path.h` | The 8.3 fold table and its rule; the FAT32 reading of `..`; the comment requiring each protected name to be a valid 8.3 name | Case folding by `ff_wtoupper()` (exFAT's up-case table); trailing dots and spaces ignored (FatFs strips them on exFAT too); the exFAT reading of `..`; refusing `:` and control characters |
| `src/files/samepath.c`, `.h` | Identity by `altname` | Identity by the long name, folded, which is already the exFAT branch |
| `src/files/fsck.c` | The FAT32 boot-sector checks (`st_bpb()` from the FAT32 checks on, `st_backup()`, `st_fsinfo()`, `st_fat01()`, `st_fatcmp()`) and the FAT32 directory walk (long-name/8.3 entry handling, dot entries: roughly `pick_lfn()` to `wk_filechain()`). About 900–1,100 lines; exFAT shares some helpers (chain walking, path building, the name filter), which stay. | `check_fs()`'s FAT32 recognition for the refusal; GPT/MBR finding; the exFAT walk |
| `src/files/fsck_repair.c`, `fsck.h` | FSInfo writes, the second FAT copy, `FSCK_KIND_FAT32` | exFAT repairs |
| `src/fs/fat/freecount.c`, `.h`, `files.h:94`, `src/script/script_health.c:388` | Counting free space by reading a whole FAT32 FAT, the watchdog feeding during that, and the "can take a moment on FAT32" wording | The exFAT bitmap count |
| `src/files/du.c` | Counting a directory's 32-byte slots (FAT32 directories record no size) | exFAT's recorded size |
| `src/files/tar.c` | `FAT32_MAX` and "too large for FAT32" | |
| `src/files/sdcard.c`, `sdcard.h` | `sdcard_exfat()` (both callers above go); FAT12/16/32 in `fs_type()` except for naming a refused card | |
| Comments | 8.3 aliases in `rm.c:57`, `logreaders.c:18`, `script_host.c:258`/`:295`, `lua_core1.c:462`, `cardpaths.h:14`, `sftp_fs.c:127`, `mail/folder.c:144`, `mail/folder.h:62`, `walk.h:21` | |
| `tests/` | The FAT32 run of each case in `test_stage`, `test_rm_fatfs`, `test_path_fatfs`, `test_samepath_fatfs`, `test_logfile_fat`, `test_freecount`, `test_tar_fatfs`, `test_du_fatfs`, `test_mail_folder_fatfs`, the sftp and Lua card tests; FAT32 damage cases in `fsck_damage.c/.h`, `test_fsck*.c`; FAT32 seeds in `tests/fuzz/seeds.py` and `fat_model.h` | Every exFAT case; one new test that a FAT32 image is refused at mount and that `sd format` still works on it |
| `docs/` | FAT32 in `docs/design/sd-check.md`, `fs-layout.md` (8.3 folding, the FAT32 board-run rows), `src/files/README.md`, `docs/files.md`, and the alias row of `globbing.md` (which becomes a note that it no longer applies) | |

The total deleted is probably one to two thousand lines, most of them tests and `fsck.c`.

## 5. Moving existing cards

Before the firmware with §3 is flashed, any FAT32 card in use has to be copied off, because the
new firmware won't mount it. A reformat erases everything, including:

- `/var/conf`: trusted roots, mail accounts and the owner's other settings. Copy them from the
  console (they can't be written from SSH) or on a computer.
- `/var/mail`, `/var/lua`, `/var/inbox`: user data.
- `/sys/man` and `/sys/tz`: put back by their installs ([fs-layout.md](fs-layout.md) §5);
  `/sys/log` starts empty.

Steps:

1. Run `sd info` on each board to learn the card's format. dev-1's card is already exFAT
   (checked 2026-12-04, §7, 4), so it needs no move.
2. For a FAT32 card: copy it off.
3. Flash.
4. Run `sd format`, which creates the skeleton.
5. Copy the user's files back, then run the installs.

A plain FAT32 card can instead be reformatted as exFAT on a computer and copied back there.

## 6. Phases

1. **Refuse and stop making FAT32** (§3): the mount check, `sd format` without a type, the
   messages, the new test, docs. About 150 lines. A board run on dev-1 covers a FAT32 card
   refused, named by `sd info`, formatted, then mounted.
2. **Delete** (§4): `fsck.c` and the tests make up most of it. One PR, or two if `fsck` is
   reviewed separately. Every remaining exFAT test has to pass unchanged, which shows the
   shared helpers survived.

Phase 1 should land before the globbing work. Phase 2 can come before or after globbing; the
globbing matcher reads long names only either way.

## 7. Decisions (the user's, 2026-12-04)

1. **exFAT only: yes.** SOS refuses FAT12/16/32 at mount and stops making FAT32 (§3). Phase 2
   deletes the FAT32-only code (§4).
2. **`sd check` on a FAT32 card: refuse.** It names the format, with the same sentence as the
   mount. `check_fs()` keeps only enough FAT32 detection to say so. The FAT32 walk, checks and
   repair are deleted in phase 2; no check-only mode is kept.
3. **The refusal names both ways out**, at mount, in `sd info` and in `sd check`:
   `sd: the card is FAT32; SOS uses exFAT cards only: 'sd format' on the console erases and
   formats it, or format it as exFAT on a computer`. `sd format` encrypts by default and a
   computer can't read the result, so a computer reformat is the way to keep a card readable
   there, unencrypted.
4. **dev-1: check first.** Before phase 1 is flashed, `sd info` on dev-1 shows the card's format.
   If it is exFAT, nothing changes. If it is FAT32, the work stops and the user decides how the
   card is moved (§5) before anything is copied off or erased.
   Checked on 2026-12-04 over SSH (firmware 268c982e): the card is **exFAT**, encrypted
   (XTS-AES-128), 7.7 GB. Nothing to move. Phase 1's board run needs a spare FAT32 card to
   see the refusal.
