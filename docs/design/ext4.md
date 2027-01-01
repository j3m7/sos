# ext4 on the card: design note for lwext4 and the file layer

> **Since [users.md](users.md) step 5:** "console only" in this note means *root's*: the
> serial console, or an SSH login as root. Only the six things of users.md §8.2 (`setup`,
> `config reset`, `passwd`, `rootsecret forget` and `burn`, `poweroff --halt`) are the serial
> console's alone. Where this note gives a reason that needed the console ("SSH can't
> ..."), read it for an ordinary user's SSH session.

Status (2026-12-23): all five phases are done. Phase 1 is #1188, its results §9.2; phase 2 was
#1195 (the layer), #1196 (the callers), #1197 (mail) and #1198 (FatFs's own code and the lint);
phases 3 and 4 are below; phase 5 is [permissions.md](permissions.md). The user
made the decisions in §12 on 2026-12-11 and 2026-12-12,
the last twelve (13 to 24) on the plan for phase 2; no question is open. lwext4 was read at
commit `b2d8fe0` (2026-11-21); every statement about it below is from that reading unless
marked measured or estimated. Decisions 35 to 46 (2026-12-15) are on grouping writes into one
transaction (#1324); §16 is their design, with what the implementation measured.
Phase 3's code is merged and its validation on the boards is §9.5 (2026-12-16). The soak
waited for phase 4 and the PSRAM work (decision 47, #1329); it ran on 2026-12-19 and passed
(§9.7). Phase 4 has a plan, §17 (2026-12-16), with its three questions answered (decisions
50 to 52) and its issues #1347 to #1356; §18 is step 2's table of what becomes of each test.

Status of phase 4 (2026-12-18): its ten steps are done, and ext4 is the card's only file system:
FatFs's checker went in step 3 (PR #1399), the directory tables in step 4 (#1389), the FatFs backend
and its build option in step 5 (#1402), `lib/fatfs` in step 6 (#1407), the layer's FAT rules, the
"being written" rule and FatFs's lock in step 7 (#1409, #1413, #1414), and `stage.c`'s record in
step 8 (#1417). Step 9 swept the documents, manual and board tools (#1422) and the sources (#1423).
Step 10 measured the boards (§9.6, 2026-12-18): both run ext4, dev-1 included; the switch added
about 22 KB to the image (54 KB in all with other work merged); the stack check passes on both, the
mail step 232 bytes under 6 KB at its closest. The Pico 2 W's upload fault (#1334) was
not phase 4's; #1467 fixed it (closed 2026-12-22).

Goal: replace FatFs and exFAT on the SD card with ext4 through lwext4, so that the card stores an
owner and a mode for every file, survives a reset in the middle of a change (a journal), and
finds a name in a large directory without scanning it. Owners and modes are what the Unix-like
user model needs from the card; #357 lists the rest of what FatFs on exFAT can't do. The way
there is a file layer of SOS's own between every caller and the file system, built first over
FatFs, with lwext4 put under it afterwards.

Non-goals:

- **Enforcing permissions.** lwext4 stores a mode, a uid and a gid and checks nothing. The file
  layer here carries the caller's identity on every call and keeps today's rule
  (`files_write_allowed()`); checking modes is the user model's work, with its own note
  (permissions.md, built: the test is in the backends' `walk()`, §4.1's path rule gone).
- **The configuration in flash**, which stays the sealed A/B record.
- **Vendoring the SD library and FatFs.** Its own note, [sd-vendor.md](sd-vendor.md), which
  says what is copied and where. This note only says what the block glue needs from the
  driver (§5.3) and that phase 4 deletes FatFs (§6).
- **Compatibility with cards as they are.** A card is reformatted (§11).
- **Symbolic links, hard links and device files.** lwext4 can store them; the layer makes none
  and follows none (decision §12, 10; §4.7).

## 1. What existed (2026-12-11, before phase 2)

- **Callers use FatFs directly.** About 650 `f_*` calls in 11 modules: mail about 210,
  `src/files` about 250, then `man`, `time`, `ssh` (SFTP), `edit`, `core` (the log), `lua`,
  `cron`, `tls` and `net` with 7 to 34 each. Outside `src/files` there are 525 uses of `FR_*`
  codes, 107 of `FIL` and 50 of `FILINFO`. Counted by search on 2026-12-11; approximate.
- **There is no general file layer.** `files.h`, `stage.h`, `walk.h`, `samepath.h` and the rest
  help around FatFs and carry its types. Only the shell is behind an interface (`script_fs`,
  `glob_fs`).
- **Code that exists because of FatFs or exFAT:**

  | What | Size | Why it exists |
  |---|---|---|
  | `fsck*.c` (`sd check`, `sd check fix`) | about 3,400 lines, 27.8 KB of image | exFAT has no journal |
  | `dirtable*.c` and its hooks in `ff.c` | about 1,500 lines, 10 KB | FatFs scans a directory for every lookup (#357 §1) |
  | `logreaders.c`, `fclose_wrap.c` and eight link-time wraps of `f_*` | | `FF_FS_LOCK`'s 16 slots |
  | `stage.c`'s records and its sweep table | | `f_rename` can't replace a file and isn't safe against a reset (#357 §3) |
  | Case folding in `path.c`, `samepath.c`, `glob_fs.c`, `mail/folder.c`, tar's clash check | | exFAT compares names without case |
  | `freecount.c` | | exFAT keeps no free count |
  | `fattime.c`, `timeconv_to_fat()` | | FAT dates |
  | Five patches to `ff.c` (`src/files/patches`) | | the above |

- **Tests.** 37 host targets link real FatFs over a RAM disk (`tests/fsck_disk.c`); about 10
  more use an in-memory fake with FatFs's types (`tests/stubs/ff.h`). Three fuzz targets run on
  real FatFs.
- **Below the file system**, and staying: the SPI driver, `sdcard.c`'s block hooks, the
  encryption layer (`sdcrypt.c`: XTS under the file system, so it carries over unchanged), fault
  injection (`sdfault.c`) and the bus counters (`sdstat.c`).
- **Sizes** (measured 2026-12-10, `plus2w-release`): FatFs 34.7 KB of image; SOS's code that only
  FatFs needs 39.3 KB. RAM: `FATFS` 616 bytes, a `FIL` 608, the read-ahead buffer 4 KB, the
  directory tables up to 32 KB.

## 2. lwext4 as read

- **What it gives:** ext2/3/4 with extents, indexed directories (`dir_index`), a journal with
  recovery at mount, mode/uid/gid/times in every inode, extended attributes, its own `mkfs`.
- **Licence:** BSD-3-Clause except `ext4_extent.c` and `ext4_xattr.c`, which are GPL-2.0-or-later.
  Both fit SOS's GPL-3.0-or-later. (#357's table says "unclear"; this settles it.)
- **Size** (measured 2026-12-10, arm-none-eabi-gcc, SOS's flags, object totals): 74.8 KB at
  `-O2` with everything, 68.6 KB without extended attributes, 59.6 KB at `-Os`. Static data
  5.0 KB with two mount points. An open file is about 32 bytes and has no buffer; a directory
  handle about 300 bytes.
- **Upstream:** 82 commits in 2026 after six quiet years, 73 by one contributor. Its tests cut
  power at every block write and judge the result with `e2fsck`. It has no fuzzer.

What it lacks or does differently, and who supplies it:

| lwext4 | Consequence | Supplied by |
|---|---|---|
| No open-file table, no locking: a handle is an inode number and a position; `ext4_fremove()` frees the inode of an open file (`ext4.c:1538-1568`) | A stale handle reads or writes whatever the inode becomes next. With users, that is one user's handle on another's file. | The layer's open-file table (§4.3) |
| `ext4_frename()` returns `EEXIST` when the destination exists (`ext4.c:1214-1218`) | No atomic replace | A patch: replace in one transaction (§5.2); until it passes the cut tests, `stage.c` as it is (it passed: `stage.c` replaces by that rename since phase 4's step 8, #1417) |
| `O_EXCL` is never read; `O_CREAT` makes missing parent directories; `ext4_dir_mk()` succeeds on an existing directory | Callers that rely on "create only if new" would be wrong | The layer checks first (one core, so no race) |
| No time source: a new inode's times are 0 (`ext4_fs.c:967-969`); nothing updates them | Files without dates | A patch for a time hook at creation; the layer sets the rest (§4.4) |
| `ext4_ftruncate()` only shrinks; no seek past the end | | The layer writes zeros where a caller needs growth (SFTP `setstat`) |
| A failed assert prints and loops forever (`ext4_debug.h:166-173`), and some asserts are the only check of a `malloc()` result (`ext4_journal.c:1340-1341`): with asserts off the null pointer is used | A short heap becomes a hang or worse | Patches: asserts to SOS's fatal path, the journal's allocation asserts to errors; otherwise, in a call that writes, read-only until the next mount (§5.2, decisions §12, 32 to 34) |
| Block numbers from extents, group descriptors and journal tags are used unchecked; the direct read and write path has no range check (`ext4_blockdev.c:292-318`) | A damaged or crafted card can send any block number down | The block glue checks every range (§5.3); fuzzing finds the rest (§10) |
| Metadata checksums are verified but a mismatch only logs; `ext4_mkfs()` never makes a checksummed volume (`ext4_mkfs.c:783-791`) | Checksums protect nothing | SOS mounts only what its own format makes (§5.5) |
| `ext4_mkfs()` initializes every group and zeroes every inode table (`ext4_mkfs.c:535-551`) | At the defaults a 64 GB card gets about 1 GiB of inode tables: about 9 minutes at 2 MB/s (estimated) | Fewer inodes (§5.6) |
| The cache's size is a threshold, not a limit: when every buffer is referenced it allocates another (`ext4_bcache.c:244-251`); the journal holds a reference on every block a transaction dirtied (`ext4_journal.c:1670`) | Peak memory follows the largest transaction | Measured in phase 1 (§9, E3); the layer bounds what one call may change |
| No fsck | `sd check` has nothing to run | Decision §12, 2: none on the board at first (§7) |
| Names compare by bytes; paths need the mount point's prefix; a name is at most 254 bytes | Case matters, unlike today | The layer adds the prefix; the folding code goes (§6), and until then folds through `fs_name_fold()`, the backend's (decision §12, 28) |

## 3. Constraints

- **Memory.** The heap is 378 KB of SRAM on both boards; the Plus 2 W adds 8 MB of PSRAM. The
  Pico 2 W has no PSRAM, so it sets the budget: every lwext4 buffer is SRAM there. Steady use
  is estimated at up to 39 KB with 4 KB blocks (8 cache blocks and the static data) against
  about 5 KB for FatFs today, the directory tables apart (their budget is 32 KB,
  `MEMLIMIT_DIRTABLE_DEFAULT`). A host run gives the peaks (§9.1): about 52 KB in everyday
  use, and 80 to 95 KB for two kinds of removal unless they are done in steps.
- **A card stays with its board** (decision §12, 7): cards are encrypted and the key is in the
  board's flash, so no card is expected to move between boards. The format and the memory
  settings may therefore differ per board.
- **Time.** The watchdog is 8 s (`SOS_WATCHDOG_MS`) and one file-system call can't be split
  across main-loop passes, as with FatFs. Calls whose work grows with something a user controls:
  - `ext4_mkfs()`: with the card's size and the inode count;
  - `ext4_recover()`: with the used part of the journal, read in three passes;
  - removing or truncating a large file: in transactions of 16 MB (`CONFIG_MAX_TRUNCATE_SIZE`),
    all in one call;
  - the block allocator on a nearly full card: it can visit every group;
  - `ext4_dir_rm()` on a tree: refused (§5.2); SOS walks trees itself (`walk.c`).
- **DMA and PSRAM** (psram.md §3.2). A write's DMA must never read PSRAM. Reads into PSRAM
  passed on a plain card and are not decided. Decision §12, 4: lwext4's buffers in PSRAM go
  through SRAM in both directions. A write's constant in flash (a block of zeros) is copied to SRAM
  a sector at a time, whichever way it comes (`write_blocks_fed()`).
- **One core today, two later.** Every file call is made by the main loop on core 0; Lua's on
  core 1 are passed to it, one request per pass (`src/lua/README.md`). The user plans more
  runtimes on core 1 as flash and RAM allow (a WebAssembly module, other languages such as
  JavaScript), so the layer is written so that core 1 can call it directly later (§4.6).
  lwext4's own lock hooks stay unset either way: the lock belongs above it.
- **The card is not trusted.** Whoever holds a plain card can write any image to it. An
  encrypted card can't be given chosen metadata without the key, but XTS has no authentication:
  changed ciphertext decrypts to garbage that lwext4 will parse. In both cases lwext4's parsing
  is a boundary in front of a board that holds secrets. FatFs is in that position today.
- **A plain card's owners and modes protect nothing from someone holding the card**, as on any
  Unix disk. Encryption is what protects a card at rest.

## 4. The file layer

A new module, `src/fs`, that every caller uses instead of `ff.h`. It is the only code that
includes the file system's headers once the migration is done.

### 4.1 Shape

```c
typedef struct {
    uint16_t uid, gid;                    // who asks
    uint8_t flags;                        // FS_CRED_ROOT, FS_CRED_SYSTEM
    uint8_t owner;                        // whose handles these are (§4.6, rule 4)
} fs_cred_t;
extern const fs_cred_t FS_ROOT;           // root's: the file commands on the console
extern const fs_cred_t FS_USER;           // "nobody": no shell
// Whose credential is whose, a record per user: users.md §7 (files_cred(), files_cred_of()).
extern const fs_cred_t FS_SYSTEM;         // the firmware writing from fixed sources

fs_err_t fs_open(fs_file_t *f, const fs_cred_t *who, const char *path, unsigned flags);
fs_err_t fs_read(fs_file_t *f, void *buf, size_t n, size_t *got);
fs_err_t fs_write(fs_file_t *f, const void *buf, size_t n, size_t *put);
fs_err_t fs_seek(fs_file_t *f, uint64_t pos);
uint64_t fs_tell(const fs_file_t *f);
uint64_t fs_size(const fs_file_t *f);
fs_err_t fs_file_id(const fs_file_t *f, fs_id_t *id);
fs_err_t fs_truncate(fs_file_t *f);               // at the position
fs_err_t fs_sync(fs_file_t *f);
fs_err_t fs_close(fs_file_t *f);
fs_err_t fs_close_at(fs_file_t *f, fs_time_t mtime);  // closed with this modification time
// Closed with this time (NULL: as fs_close()) and this mode, the mode as fs_set_mode() gives one.
fs_err_t fs_close_as(fs_file_t *f, const fs_cred_t *who, const fs_time_t *mtime, unsigned mode);

fs_err_t fs_stat(const fs_cred_t *who, const char *path, fs_stat_t *st);
fs_err_t fs_opendir(fs_dir_t *d, const fs_cred_t *who, const char *path);
fs_err_t fs_readdir(fs_dir_t *d, fs_stat_t *st);  // st->name[0] == 0 at the end
uint64_t fs_dir_size(const fs_dir_t *d);          // the directory's own space
fs_err_t fs_dir_id(const fs_dir_t *d, fs_id_t *id); // its identity, as fs_file_id()
uint64_t fs_dir_tell(const fs_dir_t *d);          // a place to come back to
fs_err_t fs_dir_seek(fs_dir_t *d, uint64_t pos);  // 0: the start
fs_err_t fs_closedir(fs_dir_t *d);

fs_err_t fs_mkdir(const fs_cred_t *who, const char *path);
fs_err_t fs_remove(const fs_cred_t *who, const char *path);          // a file or an empty directory
fs_err_t fs_rename(const fs_cred_t *who, const char *from, const char *to, unsigned flags);
fs_err_t fs_set_times(const fs_cred_t *who, const char *path, fs_time_t mtime);
fs_err_t fs_set_mode(const fs_cred_t *who, const char *path, unsigned mode);
fs_err_t fs_set_owner(const fs_cred_t *who, const char *path, uint16_t uid, uint16_t gid);
fs_err_t fs_space(uint64_t *total, uint64_t *free_bytes);
fs_card_t fs_card_id(void);                       // the card mounted now (§4.3)
void fs_close_owner(uint8_t owner);               // everything an owner has open (§4.6)
uint32_t fs_name_fold(uint32_t c);                // one character's case fold, the backend's
```

Open flags: `FS_O_READ`, `FS_O_WRITE`; `FS_O_CREATE` (create if missing), with `FS_O_EXCL`
(only if new: every `.part`) or `FS_O_TRUNC` (emptied if there); `FS_O_APPEND` (placed at the
end when opened, not at each write, as FatFs's `FA_OPEN_APPEND` and lwext4's "a"). There is no
flag for a reader that gives way to the log (§4.3). `fs_gets()`, a line reader over `fs_read()`
with `f_gets()`'s exact rules, serves `time/tzzone.c`; it is a helper, not a layer call.

- **Handles are the caller's**, as `FIL` and `DIR` are now, and carry no pointer into the
  layer. The layer's part is about 16 bytes; the rest is the backend's, in storage of a fixed
  size that `fs.h` declares without including the backend's header (a static assert checks
  that the backend's state fits). With lwext4 a file handle's store is 40 bytes and a
  directory's 24, with no sector buffer, so nothing in it is a DMA target. Over FatFs the `FIL`
  (608 bytes, its sector buffer included) and the `DIR` (88) were inside the handles until
  phase 4 (decision §12, 14); step 7 shrank the stores to the ext4 backend's state (§17).
- **`fs_stat_t`:** the kind (file, directory, link, other: §4.7), size (a directory's: the
  space it takes), mode, uid, gid, the modification time in UTC (`fs_time_t`: seconds and
  nanoseconds; 0 is a date, 1970-01-01), an identity (`fs_id_t`), and the name for `fs_readdir()`; 296 bytes.
  The identity is the inode number and generation over ext4. Over FatFs it is the first data
  cluster (0 for an empty file), which is what `script/script_held.c` and `files/script_fs.c` compare
  today (decision §12, 23); a caller that looks for a changed file compares the size and time
  as well, since over ext4 a rewrite in place keeps the inode. Over FatFs only `fs_file_id()`
  and `fs_dir_id()` give it (a `FILINFO` has no cluster): `fs_dir_id()` is an open directory's
  first cluster (0 for the root), which Lua's listing compares between pages to see the
  directory is the same one (added 2026-12-12, with `script_held.c`'s move); over ext4 its inode
  number and generation.
- **The getters** (`fs_tell()`, `fs_size()`, `fs_file_id()`, `fs_dir_size()`, `fs_dir_id()`)
  copy one value out: `f_size()` has 30 uses, and a 296-byte `fs_stat_t` for a size would be
  stack for a name a file handle doesn't know. On a stale handle they return 0; the next read,
  write or close says `FS_STALE`.
- **`fs_close_at()`** gives a file the time it closes with: tar's dates without a second lookup
  of the name (#681), and the argument rule 3 asks for (§4.6) in place of `fattime_pin()`.
- **`fs_close_as()`** gives it a mode as well, for a file that was written private and gets its
  mode at the end (an extracted file's `.part`, permissions.md §5). The mode goes to the open
  file, so no name is looked up; the rules are `fs_set_mode()`'s (a handle opened to write, the
  file's owner or root, on a card that isn't adopted root alone, at most 07777, no set-uid,
  set-gid or sticky), with the owner read from
  the open file. A mode that is refused is refused before anything changes: the handle closes
  as `fs_close_at()` closes it, the file keeps its mode, and the call returns the refusal. The
  handle is closed whatever the result.
- **`fs_dir_tell()` and `fs_dir_seek()`** let Lua's listing come back to its place in the next
  page (#1036) without reading the directory again from its start.
- **`who` on every call that names a path**, a `const fs_cred_t *`; NULL is a programming
  error (an assert), never "nobody" or "the system". In this note's phases the layer uses it
  only for today's rule: `files_write_allowed()`'s test moves inside `fs_open()` (to write),
  `fs_remove()`, `fs_rename()` (both names), `fs_mkdir()`, `fs_set_times()`, `fs_set_mode()`
  and `fs_set_owner()` (decision §12, 18), so no caller can forget it. A path that isn't
  protected, or a cred that says root or system, passes. A shell's cred comes from
  `files_cred(sh)`: its user's, with root's flag where docs/design/users.md §7 gives it. While phase 2 runs,
  callers keep their own checks before the call, so the order of their messages doesn't
  change. The user model then replaces the rule with modes behind the same signatures.
- **No current directory** in the layer; the shell keeps its own, as now.
- **`fs_name_fold()`** is one character's case fold as the mounted backend compares names
  (decision §12, 28), a backend op (`name_fold`): over FatFs `ff_wtoupper()` for a code point
  in the BMP and a code point above U+FFFF unchanged, which is what `mail/folder.c` and
  `glob_fs.c` did with FatFs's own call; a backend without the op (ext4) gives the character
  unchanged. It reads no card and doesn't go through the entry pair (§4.6): it only reads the
  backend pointer `fs_init()` set at start. Phase 4 deletes it with the folding (§6).

### 4.2 Errors

An enum of SOS's own, one cause per code, with `fs_strerror()`: `FS_NOENT`, `FS_EXIST`,
`FS_NOTDIR`, `FS_ISDIR`, `FS_NOTEMPTY`, `FS_ACCES`, `FS_BUSY` (open elsewhere), `FS_NOSPC`,
`FS_NFILE` (the table is full), `FS_NAMETOOLONG`, `FS_INVAL`, `FS_IO`, `FS_NOMEM`, `FS_NOCARD`,
`FS_STALE` (the card changed under the handle), `FS_CORRUPT`, `FS_ROFS` (over ext4, after an
error while writing: decisions §12, 32 and 34), and two more (decision §12, 16):
`FS_NOPATH` (a directory on the way is missing: "no such directory", which three messages say
and three callers act on) and `FS_REVOKED` (a reader whose file was taken, §4.3: "the file
was changed or removed meanwhile: open it again"). This ends #357 §5: `FR_DENIED` meaning three things.
`fs_strerror()` keeps the words `files_error()` has today. The FatFs backend maps `FRESULT` as
well as it can and asks again where one code hides two causes:

| FRESULT | fs_err_t |
|---|---|
| `FR_NO_FILE`, `FR_NO_PATH` | `FS_NOENT`, `FS_NOPATH` |
| `FR_DENIED` | asked again, as `files_error_at()` does: `FS_ACCES` (read-only), `FS_NOTEMPTY`, `FS_ISDIR`, `FS_NOSPC` |
| `FR_INVALID_NAME` | `FS_NAMETOOLONG` when a name is over 255 UTF-16 units (255 bytes since step 9, as ext4's names), else `FS_INVAL` |
| `FR_EXIST`, `FR_LOCKED`, `FR_TOO_MANY_OPEN_FILES` | `FS_EXIST`, `FS_BUSY`, `FS_NFILE` |
| `FR_INVALID_OBJECT` | `FS_STALE` |
| `FR_DISK_ERR`, `FR_INT_ERR`, `FR_NOT_READY`, `FR_NOT_ENOUGH_CORE` | `FS_IO`, `FS_CORRUPT`, `FS_NOCARD`, `FS_NOMEM` |
| `FR_INVALID_PARAMETER` | `FS_INVAL` |
| `FILES_FULL` (a short write), `FILES_ROTATED` | `FS_NOSPC` from `fs_write()` with `*put` short, `FS_REVOKED` |

Three messages change, each named in the pull request that moves its caller: an exFAT
directory that can't take another entry reports `FS_NOSPC` ("the card is full"; in practice it
is the card), a name too long says so instead of "invalid name", and a path with `:` or a
control character was "invalid name" (`FS_INVAL`), where FatFs read the `:` as a drive prefix and
cut the path at the control character (decision §12, 25; since #1426 both are a name's bytes). And one is new, over ext4 only:
`FS_ROFS`, "the card is read-only after an error: sd unmount, then sd mount" (decision §12,
32). `FS_NOPATH` over ext4 costs one look at the parent, after a failure only.

### 4.3 The open-file table

One table in the layer, 16 entries to start (what `FF_FS_LOCK` gives today; phase 1 measures what
is used). Each entry: the file's identity, how many handles read it, whether one writes it. The
identity here is the layer's own and no caller sees it: over ext4 the inode number and
generation, over FatFs where the file's entry is (its directory's first cluster and the entry's
offset), as FatFs's lock keys its slots. The owner of each handle is kept with the handle, not
in the entry, since readers of one file may have different owners (§4.6, rule 4).

While phase 2 runs, FatFs's own lock stays the referee: callers that haven't moved yet open
files without the layer, so the table sees only part of what FatFs sees and refuses nothing
FatFs would allow. Over lwext4 the table is all there is.

- **Opening** for writing a file that is open, or opening a file that is open for writing:
  `FS_BUSY`. That is `FR_LOCKED`'s meaning today, and callers already handle it. The rules
  below say which readers give way instead.
- **Removing or renaming over an open file:** `FS_BUSY`. lwext4 would free the inode under the
  handle (§2).
- **Renaming a file that is open** (2026-12-27): its readers read on, whoever they are, since a handle knows its
  inode and not its name. Open to write it is `FS_BUSY`, and in `/sys/log` the readers lose it, by the
  next rule. Before, this was `FS_BUSY` too, as FatFs's lock had it, but
  for root, the system and the owner, who took the file from other users' readers. Whoever keeps a path beside
  an open handle must compare the two (`fs_file_id()`, `fs_stat()`) before it changes anything by the path:
  `gunzip` before it deletes its input, SFTP's `FSETSTAT`.
- **Readers give way to the log** (decision §12, 17). Today `logreaders.c` records every
  read-only open, and the writer's path decides, never the reader's: before an open for writing,
  a remove, a rename or a truncate of a path in `/sys/log`, whoever makes it, the file's readers
  stand aside (an append: they read on) or are revoked (anything that frees or rewrites what they
  read: their next read says `FS_REVOKED`). The layer keeps that rule as it is, keyed on the
  path, with no flag on `fs_open()`: a flag every reader had to set would bring #493 back the
  first time one forgot it. Over FatFs the link-time wraps go on doing the work for every
  reader, moved or not, until phase 4 deletes them with FatFs (§6); over lwext4 the rule is the
  table's alone.
- **Readers give way to root, the system and the file's owner** (decision §12, 53). A change by one
  of them goes ahead while other ordinary users read the file: an open to write, a remove, a rename
  over it, and root's `chown`. The readers' next read or seek says `FS_REVOKED`, and they
  can open the name again.
  - **Who doesn't give way:** a writer; root's and the system's readers; the owner's own, to the
    owner. One of them is enough for `FS_BUSY`, and then the others read on too.
  - **Who gets no more than before:** somebody who may change the file but doesn't own it (through its
    group, its mode, or a directory anybody may write in).
  - **A refused change interrupts nobody.** The test of the caller's rights comes first, and a remove, a
    rename or a `chown` takes the file from its readers only once it is made, or when it failed
    partway and the file is shorter now. An open to write takes it
    just before the backend's open, which may empty the file; if the card fails there, or is full, the
    readers have lost it all the same.
  - **What readers see:** a command and a script get the message, an SFTP transfer fails, `more` says
    that a read failed. The handle counts as open until it is closed, for `sd unmount` too.
- **A reader may offer to give way** (`FS_O_YIELD`, for the web server: httpd.md §6). It never makes
  anyone else's call `FS_BUSY`. A writer's open, a remove or a rename over it that goes ahead revokes it, as
  a log's rotation does, and it can open the name again. This is a courtesy, asked for by the
  reader, and the log's rule doesn't rest on it.
- **The card changing** (taken out, formatted, `sd unmount`): every handle goes stale and its
  next call returns `FS_STALE`. The layer keeps the mount count (`sdcard_generation()` today,
  which every mount moves on, the same card's too), records it in each handle at open, and
  gives it out as `fs_card_id()`. Paths that a job carries from one main-loop pass to the next
  have no handle to go stale, so `holds.h` stays as it is: `files_card()` reads `fs_card_id()`,
  `files_card_changed()` and the holds don't change (decision §12, 19).

### 4.4 Times

Dates on the card are UTC, in seconds and nanoseconds (`fs_time_t`, since #1782; before, seconds).
The board's clock is good to a microsecond (`fs_now()`, the one files are stamped with), and an archive
or SFTP gives whole seconds. Over ext4 the nanoseconds are in the inode's extra fields, which every
card SOS formats has; an inode without them keeps seconds. The epoch bits beside them are
written as 0 and not read, so dates end in 2038 as before. The layer stamps a file's modification time when a written
handle closes, and a directory's when an entry in it changes, from the same clock FatFs's
`get_fattime()` reads. `fs_close_at()` serves tar's files and `fs_set_times()` its directories
and SFTP (`fattime_pin()` and `f_utime` today). Access times are not kept: each would be a
write. While the card is read-only after an error (decision §12, 32), closing a written handle
stamps nothing: the close frees the handle and its slot and returns `FS_ROFS`.
Over ext4 the stamp at a close joins the open group and is not a commit of its own unless the
mode says closes commit (§16; decision §12, 36). A close that gives the file a mode
(`fs_close_as()`) writes it in that same stamp: one reference to the inode sets the time and
the permission bits and is written once (`ext4_inode_stamp()`, lwext4's
`ext4_inode_mtime_set()` with the mode), so the card gets no write more than for
`fs_close_at()`, and a power cut leaves the inode with both or with neither. On a read-only
card, and when the stamp fails, the mode stays as it was, as the time does.

- **Directories over FatFs are not stamped** (decision §12, 21). exFAT keeps a directory's date
  from when it was made, and stamping would add a lookup and a write to every create, remove and
  rename, and move the dates `ls` shows. Over lwext4 the parent's inode is in the cache and
  changes in the same transaction, so the stamp costs nothing there. Two consequences for
  phase 3: `tar x` sets a directory's date as it makes it (`tar.c`), so over ext4 the files
  written into it afterwards would replace that date, and tar must set directories' dates after
  its last entry, as GNU tar does; and the differential test ignores directory times while both
  backends exist.
- **Over FatFs, dates keep FAT's limits:** two-second steps, and nothing before 1980
  (`fs_set_times()` refuses such a date with `FS_INVAL`; tar ignores that, as it ignores
  `f_utime()`'s result today, and the file keeps the time it was extracted).

### 4.5 Backends

The layer calls one of two backends through a table of functions:

- **FatFs** (phase 2): a thin mapping. Mode, uid and gid read as fixed values (0644 or 0755,
  uid 0); `fs_set_mode()` and `fs_set_owner()` succeed and do nothing, after the same write
  check as any change (§4.1). Converting a `FILINFO` to an `fs_stat_t` holds one on the
  backend's stack for the call, about 290 bytes more per `fs_stat()` or `fs_readdir()` in
  progress (decision §12, 24; §10).
- **lwext4** (phase 3).

Which one is a build option while both exist. A third, in memory, replaces `tests/stubs/ff.h`
for the host tests that use the fake today. Today each of those tests (eight, and two fuzzers)
writes its own stand-in for the `f_*` calls, with knobs of its own; the in-memory backend acts
as exFAT does through FatFs (names match without case, trailing dots and spaces are dropped)
and has the knobs as test hooks: a call that fails the nth time, counts per call, a size for
the card, files put in and read back, the card changing. Each test moves to it with its
module (#1196), keeping its checks (done in #1198: `tests/stubs/ff.h` is gone). Tests that run on real FatFs today go on doing so, through
the FatFs backend.

### 4.6 The second core

Decided (§12, 5): core 1 calling the layer itself is a later addition, after phase 4, and the
layer is designed for it from phase 2 so that adding it changes no caller and no interface.
More than Lua is planned for core 1 (§3).

- **What core 1 has today:** Lua's mailbox, 4 KB per main-loop pass, with requests that are
  Lua's own (`script_bridge.h`). Each new runtime would need the same again, and core 0 does all
  of core 1's file work, decryption included.
- **One lock, at the layer's entry.** A recursive mutex that every `fs_*` call takes, and
  mount, unmount and `sd format` with them. It covers the open-file table, lwext4, the block
  glue and `sdcard.c`'s state under it (an encrypted card's one buffer, the counters, the
  retries). lwext4's calls all change one block cache, reads included, so there is no shortcut
  for readers: the two cores take turns. Every `fs_*` call goes in and out through one pair of
  functions from phase 2 on; they do nothing until core 1 calls the layer, and then they hold
  the mutex.

**Rules for the layer and what sits on it, from phase 2.** Each is free to follow now and
costs a rewrite if left for later:

1. **State only behind `fs_*` calls.** Nothing outside the layer reads the open-file table,
   the mount state or lwext4's structures. A lint keeps `ext4*.h` inside `src/fs` as it keeps
   `ff.h` (§8).
2. **No call returns a pointer into the layer's memory.** Results are copied into what the
   caller passed.
3. **What a call needs comes in its arguments.** No value set aside before a call for the
   layer to pick up. `fattime_pin()` is that today (a date pinned in a global for the next
   FatFs call); `fs_close_at()` and `fs_set_times()` take the time instead. Over FatFs the
   backend still pins the date around its own `f_close()`, inside the one call. No current
   directory, no last error.
4. **A handle belongs to one job.** `fs_file_t` and `fs_dir_t` are the caller's memory and
   are used by the core that opened them. The layer's own entry for each records the owner,
   and one call closes everything an owner has open: a runtime that is stopped or reset
   doesn't close its own files. The table's 16 entries can then also be limited per owner.
   The owner comes in the cred (`who->owner`, decision §12, 13): core 0's for everything in
   phase 2; later one per runtime on core 1, set by the runtime's own code and never by a
   script, as the uid is. Stopping a runtime is then: stop it, `fs_close_owner()`, free its
   memory, in that order, so its handles are still there to close.
5. **Every call is bounded** (§3), since the other core may be waiting for it. A call that
   could run long (removing a large file, a directory with many entries) is cut into steps
   the caller repeats, as `LR_LIST`'s pages are today. A large file's removal is the
   exception: the layer finishes it in the background, in steps of its own (decision §12, 29).
6. **The layer calls out to a short, fixed list:** the heap, the clock, the block device, the
   watchdog. Each has to be safe from either core. It never writes the log from inside a
   call (the log is a file: that is the layer calling itself); it returns the error, and
   counts what core 0 should report.
7. **Helpers over the layer keep their state in the caller.** `walk.h` does already: one
   struct in the job's allocation. `stage.c` does since phase 2 (#1196): its paths are in the
   caller's `stage_t`, with the cred the stage was opened with, and the layout check's result
   and the path that failed come back in a buffer the caller passes (`where`). One static is
   left by design: the name counter. A name must differ from every other stage's, so the
   counter is shared; a counter per `stage_t` would start again at each stage and try the
   names of every open stage first. It is only a hint: `.new` is created only if new
   (`FS_O_EXCL`). Two stages that read the same value can't share a name: the second's open
   says `FS_EXIST`, and it tries the next.
   Any other helper that moves onto the layer keeps its state in a struct the caller owns, or
   goes inside the layer under its lock.
8. **A callback runs with no `fs_*` call in progress.** Where a helper calls its caller back
   (`stage.h`'s `stage_say_fn`), its own call into the layer has returned first, so the
   callback may use the layer.
9. **Who asks is in the call** (`who`, §4.1), never "the current user" read from a global:
   the two cores serve different users at the same moment.

**Checked for this note:** the heap and the PSRAM pool each take a recursive mutex
(`core/heap.c`, `core/psheap.c`). The SD driver has its own mutexes and waits by polling DMA,
not through an interrupt (`my_spi.c`).

**Not checked, for the issue that builds it:**

- *The heap tags' counters* (`core/heaptag.c`): whether they are updated under the heap's
  lock.
- *The clock* read from core 1 while core 0 sets it.
- *Stopping core 1.* The parked reset (`lua-stop.md`, B) takes `heap_lock` first, so core 1
  is never inside the allocator when it is reset. It would take this lock too, the same way.
- *Flash writes* pause core 1. A card transfer core 1 has in progress freezes for that
  long: the SD driver's timeouts have to be checked against it.
- *Core 0 waiting for the lock* doesn't run the main loop or feed the watchdog. Rule 5 bounds
  the wait; the bound has to be measured against `SOS_WATCHDOG_MS`.
- *Core 1's stack:* lwext4's depth (H3) on top of the runtime's own. Lua's worst measured
  case already uses about 24 KB of the 32 KB.
- *The SD driver* has not been run from core 1.

**What stays a request to core 0:** the network, the log, the shells, the clock's setting. So
a mailbox remains, and with several runtimes it should be one they share. That is another
note's subject.

**What it buys, to be measured when it is built:** core 1 reads at the card's speed, and
core 0 waits only when it wants the card at the same moment.

### 4.7 Links and special files

Decided (§12, 10): no links. ext4 stores them, so they can be added later without a change to
the card's format.

- **The layer has no call that makes** a symbolic link, a hard link or a device file.
- **What it does with one it finds** (on a plain card that has been to a computer):

  | Found | Listed as | `fs_stat()` | `fs_open()` | `fs_remove()`, `fs_rename()` |
  |---|---|---|---|---|
  | A symbolic link | a link | the link itself | refused | act on the link itself |
  | A device file, a pipe, a socket | other | the file itself | refused | act on the file itself |
  | A regular file with several names | a file | the file | as any file | one name; the others stay |

- **A link is never followed**, in the middle of a path or at its end. lwext4's own path walk
  already returns "not found" at a component that isn't a directory and at a last component
  of another type than asked for (`ext4.c:1070-1081`), so this is no new code; following would
  be (a resolution loop, a depth limit, a permission check at every step).
- **Why:** links are the usual way around permissions once several users share a card. A user
  points a link at another user's file and waits for a job with more rights to write through
  it; a hard link keeps a name on a file its maker doesn't own. With none, one path names one
  file, which keeps `samepath`, the open-file table (§4.3) and the busy checks simple.
- **A file with several names** is one entry in the open-file table: the table goes by the
  file's identity, not its path.
- **What it costs:** no `ln`. `tar x` goes on skipping an archive's links, as it does today
  (`tar_kind_skipped()`, whose message "FAT has no links" gets new words). `src/ssh` has no
  code for SFTP's symlink and readlink requests, and gets none. No SOS command depends on
  links now.

## 5. lwext4 under the layer

### 5.1 The copy

`lib/lwext4`: lwext4's sources copied into the tree with SOS's patches applied in place
(decision §12, 3). The copy's layout, its records of the upstream commit and of SOS's
changes, and the way it is updated are those of [sd-vendor.md](sd-vendor.md) §3 and §4, not
repeated here; its upstream-comparison script is shared with `lib/lwext4` (sd-vendor.md §8,
decision 4). `THIRD_PARTY.md` gains lwext4's entry with both licences. Built with SOS's
optimization and hardening flags, not its warning set.

### 5.2 Patches expected

Phase 1's list, with why and when to drop each, is `lib/lwext4/SOS-CHANGES.md`; §9.2 sums it
up. Of the ones expected before it:

1. **Asserts** go to SOS's fatal path (log, then reset), not a loop.
2. **The journal's asserts that an allocation failure can reach** return an error instead:
   the recovery's revoke list (`ext4_journal.c:985-986`), the flush's block buffer and its
   read of the journal block (`:1340-1341`, `:1357`), the journal's block allocation after a
   flush that failed (`:1496`), and an aborted transaction's rollback (`:1590`, `:1594`). On
   the board an assert resets it before anything else can act. With them, a journal that met
   such an error commits and flushes nothing more, its stop keeps the needs-recovery flag, and
   recovery reports a block it couldn't replay instead of skipping it. The flush's block
   buffer is allocated once when the journal starts (decision §12, 33). A failed write of a
   checkpointed block to its home keeps the journal's copy and the error, where lwext4 counted
   it as written and let the log forget it (decision §12, 34). The flush at the journal's stop
   is unreachable with write-back off (decision §12, 12): every checkpointed block is written
   as its transaction commits, so its patched error paths are a safeguard, not tested.
   Other allocation failures during a call that writes make the card read-only until the next
   mount (decision §12, 32).
3. **Replace on rename:** removing the destination, linking the new name and unlinking the old
   in one transaction. Done as `ext4_frename_replace()`, with one change: the old file moves to
   a displaced name instead of being removed, since removing a long file takes several
   transactions; the caller removes it after.
4. **A time hook** called where an inode is created.
5. **`ext4_mkfs()`'s directory hash seed** from the caller (it is four constants today,
   `ext4_mkfs.c:300-303`): `sd format` supplies random words.
6. **Whatever fuzzing finds** (§10).
7. **Removing and truncating in flushed steps** (§9.1). lwext4 cuts a truncation into
   transactions of `CONFIG_MAX_TRUNCATE_SIZE` (16 MB) but keeps their records in memory until
   the journal fills, and one transaction on a fragmented file holds every extent block it
   touches. A smaller step, and a checkpoint after each, in lwext4 or in the layer's own loop
   (§4.6, rule 5).

8. **A transaction held open across calls** (§16; decision §12, 35). lwext4 starts and stops a
   transaction inside each of its calls. With a hold set by the backend, a stop leaves the
   transaction open as a group, and the next joined call adds to it; a start made without the
   hold commits the group first. Calls to commit a group, to drop one, and to count the blocks
   it holds go with it.
9. **The journal superblock is not written when it would not change** (§16; decision §12,
   44). The write at a commit repeats what the last checkpoint left on the card whenever no
   earlier transaction waits to be written home, which with write-back off is always.
10. **A create takes its owner and mode** (permissions.md §3): `ext4_fs_alloc_inode()` writes
   the caller's uid, gid and permission bits in the transaction that makes the inode, through
   `ext4_fopen_owned()` and `ext4_dir_mk_owned()`.

11. **`ext4_dir_rm()` removes only an empty directory.** Upstream's removes a whole tree (28 KB of
   small allocations for 550 entries in the host run, and at 1 KB blocks 57 KB of it stayed
   allocated until unmount). `fs_remove()` checks that a directory is empty first, with
   `ext4_dir_is_empty()`, which reads it as `ext4_dir_rm()` does.

Each patch is offered upstream where it is general.

### 5.3 The block glue

lwext4's `bread` and `bwrite` land on what `disk_read()` and `disk_write()` reach today:
`read_volume()` and `write_volume()` in `sdcard.c` (`sdcard.c:351-361`, `:403-421`), above the
encryption layer, the fault hook and the counters.

- **Blocks:** physical block 512 bytes; lwext4 turns file-system blocks into sector ranges.
- **Range check:** every call's sectors must lie inside the volume, else `EIO` and a log line.
- **Buffers.** lwext4 hands down its cache blocks, and for whole blocks of file data the
  caller's own pointer (`ext4.c:1828`, `:2009`). So the glue sees any address. **Rule: a buffer
  that lies in PSRAM goes through an SRAM buffer, in both directions, decided by its address.**
  A write copies (or encrypts) into the SRAM buffer and sends that; a read fills the SRAM buffer,
  decrypts there, and copies out. An SRAM buffer is used directly, as today.
- **The SRAM buffer:** on an encrypted card the encryption layer's own (`cs->buf`), which writes
  already go through: 8 sectors on the Plus 2 W (4 KB of the layer's 7.5), 4 on the Pico 2 W (2 KB of
  its 5.5). On a plain card a 4 KB buffer, allocated at mount
  on boards with PSRAM.
  *Its size, measured 2026-12-30* on a Pico 2 W (encrypted 64 GB card, one image with the size
  switched at run time, medians of 4 rounds that differ by about 1 %):

  | | 8 sectors | 4 | 2 |
  |---|---|---|---|
  | write 4 MB | 5.96 s | 6.19 s | 6.57 s |
  | unpack 200 small files | 5.73 s | 5.77 s | 5.84 s |
  | remove them | 11.03 s | 11.27 s | 11.59 s |

  Small appends and reads don't change. *Since 2026-12-31* the Pico 2 W has 4: 2 KB of SRAM less
  while an encrypted card is mounted, for long writes that take 4.7 % longer (the change itself,
  before and after, medians of 5: `sd test` writes 4 MB in 5.99 s, 5.87 to 6.02, and 6.27 s, 6.10
  to 6.30, so runs of one image differ by 2 to 3 %; it reads them in 4.91 and 4.92 s; 200 small
  files 5.56 and 5.63 s to unpack, 10.72 and 10.91 to remove). The Plus 2 W keeps 8, since PSRAM's
  reads go through this buffer too, and each chunk of a read is a command of its own. Never under
  2: the driver ends the open write command at a chunk of one sector. So no write leaves one over
  for its end (5 sectors go as 3 and 2).
- **Where a file's blocks can be** is asked at every use (`ext4_fs_can_be_blocks()`, and a group's
  descriptor in `ext4_fs_get_block_group_ref()`; lib/lwext4/SOS-CHANGES.md). *Measured the same way*,
  on against off: unpacking 200 small files 5.87 s against 5.68, removing them 11.04 against 10.94,
  40 `mkdir` 8.10 against 8.03, 40 `mv` 5.04 against 4.96. A group's descriptor checked once and
  remembered would probably win back most of the 3.4 % of unpacking (not tried). Left as it is: a check
  at every use has no memory of its own that could be wrong.
- **What the SD library must do:** nothing new. A failed multi-block write is #1118, whatever
  the file system.

### 5.4 Memory

- **The allocator:** `CONFIG_USE_USER_MALLOC`, with the hooks on SOS's heap under a tag of their
  own, so `mem` shows the file system.
- **Where:** an allocation of a block's size or more is `HEAP_BULK` (PSRAM on the Plus 2 W,
  SRAM on the Pico 2 W); smaller ones are `HEAP_FAST`. Block-sized allocations are the cache's
  data and the journal's and directory code's temporaries: none holds a key.
- **The cache's records** (`struct ext4_buf`, 88 bytes for each block in the cache) have one
  block in SRAM, taken at mount with a slot for each block of the threshold, or as many as the
  budget has room for blocks if that is fewer (`ext4_mem_records()`): 5,640 bytes on the Plus 2
  W, 712 on the Pico 2 W. One at a time they ended up all over SRAM under load and stayed, and
  the largest free piece fell to 110,000 bytes after a short load with six SSH sessions
  (2026-12-24). With every slot in use a record is an allocation of its own, as before: a
  transaction on the Pico 2 W can hold more than 8 (21 at most in `test_fs_ext4`). The budget
  counts a record the same wherever it is. `sd info` shows the slots in use and how many records
  went elsewhere.
- **Plaintext of an encrypted card in PSRAM** is already accepted (psram.md §10.1).
- **Per board.** The cache threshold, the hook's budget and the removal step live in RAM
  only, so each board has its own defaults, as `core/memlimit.h` holds limits today. lwext4
  takes the threshold as a number at mount (`ext4.c:426`). On a Plus 2 W the cache's blocks
  are in PSRAM and can be many; on a Pico 2 W a threshold of 4 lowers steady use by two or
  three blocks and leaves the peaks as they are, and 2 did no better than 4 (§9.1).
  A Plus 2 W whose PSRAM wasn't found takes the Pico 2 W's threshold and budget
  (`memlimit_for()`), as its blocks are in SRAM then.
  The blocks a group may hold are per board too: 16 on the Plus 2 W, 8 on the Pico 2 W
  (§16; decision §12, 39).
  They can't leave the cache before the group's commit, so they come on top of the threshold while
  a group is open: counted in it, they left the lookups of the Pico 2 W one block of its 8, and
  renaming 40 directories read more with a shared commit than without. The budget bounds both
  together. The room on top is taken only while the heap has it above its reserve
  (`HEAP_RESERVE`, what a login or a TLS handshake needs), and the background step gives it back
  when the group is committed or the heap gets short (`cache_size_for_group()`).
- **The cache threshold** (`CONFIG_BLOCK_DEV_CACHE_SIZE`): 8 to start. The hook refuses beyond a
  budget, so a runaway transaction fails with `FS_NOMEM` and doesn't take the heap; that
  depends on patch 2, on the budget refusing at the start of each transaction (decision
  §12, 33), and on the card going read-only after a failure inside one (decision §12, 32).

### 5.5 Mount and unmount

- **Order:** `card_open()` as now; register the device; `ext4_mount()`; `ext4_recover()`;
  `ext4_journal_start()`; the staging sweep. Unmount: `ext4_journal_stop()`, `ext4_umount()`.
- **Unmount while read-only after an error** (decision §12, 32) writes nothing: no journal
  stop, no cache flush, no superblock. `ext4_umount()` can't do that (it flushes every dirty
  cache block and writes the superblock, and if that write fails it returns before freeing the
  cache), so the backend tears the mount down itself, dropping the cache unflushed. The
  needs-recovery flag stays set, and the next mount replays the log.
- **Recovery** runs inside the mount and can't be split. Like `f_mkfs()` today (`sdcard.c:128`),
  it feeds the watchdog from the block hook, and the main loop waits. The journal's size bounds
  how long (§5.6); phase 1 measures it (E2). After a replay, which can write any block, the shape
  is checked again (below) before the journal is used; a mount without one pays nothing for it.
  In a mount only what goes on feeds the watchdog: the card started, or a read or write got
  through. A card that keeps the board waiting 7 s without that, or whose failed waits add up to
  7 s (`CARD_WAIT_MS`), its start and its header reads included, isn't waited for any longer, and
  the log, or the command's shell, says so: the mount fails, or its last step does (the owners',
  §6 of permissions.md). The quiet retry of every minute goes on and starts the card afresh; it
  logs the reads that fail, not that the mount did. It gives a card that kept the last try waiting
  2 s (`CARD_RETRY_WAIT_MS`), enough for one that works, and all 7 s every 10 minutes.
- **Only a volume of the shape `sd format` makes is mounted** (decision §12, 6; below).
- **A card pulled out, or a reset:** the journal replays at the next mount. A card that stops
  answering is dropped outside any file-system call, as `settle_lost()` does now.

**The shape check.** Before lwext4 mounts anything, SOS reads the superblock itself and
refuses a volume that isn't of the shape `sd format` makes. It checks what the volume says it
is, not who made it.

| Checked | Accepted |
|---|---|
| Incompatible features | exactly `filetype` and `extent`; the needs-recovery flag may be set |
| Read-only-compatible features | nothing beyond `sparse_super` and `large_file` |
| Compatible features | nothing beyond `has_journal` and `dir_index` |
| Block size | the size this board's `sd format` makes (§5.6) |
| Inode size | 256 |
| Journal | inside the volume (inode 8), no longer than `sd format` makes; read from the journal's own superblock before recovery starts |
| Block count | fits the partition |

- **A refused volume is not mounted, read-only included.** The message names what differs and
  the way out (`sd format`), as exFAT-only does for FAT32 (exfat-only.md §3.1).
- **Why, measured 2026-12-11.** A 60.9 GB image made on a Linux machine with the default
  `mkfs.ext4` (e2fsprogs 1.47.4) has a 256 MB journal (65,536 blocks), 3.9 million inodes, and
  beyond the list above: `64bit`, `flex_bg`, `metadata_csum`, `metadata_csum_seed`,
  `orphan_file`, `huge_file`, `dir_nlink`, `extra_isize`, `ext_attr`, `resize_inode`.
  - *lwext4 refuses that volume itself:* `metadata_csum_seed` is outside its supported set, so
    the mount returns `ENOTSUP` (`ext4_types.h:281-284`, `ext4_fs.c:233-241`). One from an
    older `mkfs.ext4` without it would mount.
  - *Recovery is bounded by the journal* (above). 4 MB is the bound this note is built on.
  - *The tests cover one shape.* Phase 1's cuts and fuzzing run on what lwext4's format makes.
    The 64-bit, flexible-group and checksum paths would each need the same proof, and lwext4
    only logs a checksum that doesn't match (§2).
  - *Linux leaves state lwext4 doesn't read:* the orphan list that finishes deletes after a
    crash (`last_orphan` is only written, at format), and with extended attributes compiled
    out (§5.7) a file's access list is ignored without a word.
  - *Less code a bad card can reach.* A crafted card can claim any superblock, so the check
    is no defence by itself; but the code behind a refused feature flag can't be reached.
- **What it is not.**
  - *Not a check of origin.* `mkfs.ext4` on Linux with matching options makes a volume that
    passes: `-b 4096 -I 256 -J size=4` and the ten features above turned off gave exactly the
    six accepted ones on a test image. That is fine, and not a supported path.
  - *Not protection for owners and modes.* Someone holding a plain card can edit one that
    `sd format` made just as well (§3).
- **What it costs:** a card formatted on a computer with defaults doesn't mount; `sd format`
  on the board comes first. After that Linux reads and writes the card as it is.
- **To measure in phase 1, by hand on a Linux machine:** which flags the kernel adds to such a
  card by using it. `ext_attr` (when a copy brings attributes) and `dir_nlink` are the ones
  expected; neither is checked here. A flag Linux adds on its own and SOS can ignore safely
  joins the accepted list, so that a card doesn't come back from a computer refused.

### 5.6 `sd format`

`sd format [plain]` keeps its words and makes ext4. Parameters, as decided after phase 1's
figures (decision §12, 12):

| Parameter | lwext4's default | SOS | Why |
|---|---|---|---|
| Block size | 4096 | 4096 on both boards (decisions §12, 8 and 12); 1024 was measured beside it and not taken | 4 KB keeps a 64 GB card at about 480 groups; 1 KB quarters each cache block but makes about 7,600 groups |
| Inodes | one per 16 KB of card | one per 256 KB, at least 16,384 | Format time and inode-table space: 64 GB gives 244,000 inodes and 60 MB of tables (about 30 s, estimated) against 1 GiB |
| Journal | 1/64 of the card, up to 32,768 blocks (128 MB) | 1,024 blocks (4 MB), the least lwext4 makes | Recovery reads the used log in one call |
| Features | ext4: extents, `dir_index`, `filetype`, `sparse_super`, `large_file` | the same, with the journal | What `ext4_mkfs()` can make |
| UUID and hash seed | caller's UUID; fixed seed | both random | Patch 5 |

- **The inode ratio is the one parameter of the file system `sd format` takes** (`sd format [plain] [erase] [inodes <KB>]`,
  added 2026-12-20): one inode per 4 KB to 16 MB of the partition, 256 KB when not given. At
  4 KB a group holds 32,768 inodes, the most one block of inode bitmap holds. The shape check
  (§5.5) checks the inode count's layout, not its size, so a card of any ratio mounts. On a
  128 GB card: about 488,000 inodes and 119 MB of tables at the default, 1.95 million and
  476 MB at 64 KB.
- **Per board** (decision §12, 7): a card stays with its board, so the Pico 2 W may format
  differently from the Plus 2 W. Phase 1 measured 1 KB blocks with a 1 MB journal beside
  4 KB as the Pico 2 W's fallback; 4 KB fitted its SRAM budget, so both boards format the
  same and differ only in the cache (decision §12, 12).
- **The partition table** stays what `f_mkfs()` makes now: one partition over the card, aligned
  to 4 MB. `ext4_mkfs()` writes none, so `sd format` writes it and lwext4 formats inside it.
- **Encrypted cards:** unchanged above the file system: the header, the key shown once, then the
  format through the layer.
- **The watchdog** is fed from the block hook for the length of the call, as now, and on through
  the mount and the skeleton after it: over ext4 a mkdir is about 18 block writes, 0.4 to 0.9 s
  a mkdir on dev-3's card just after a format, and the skeleton's 16 took longer than 8 s there.
  The mount's staging sweep is a long call too, like the rest of the mount.
- **The journal isn't zeroed:** `ext4_mkfs()` writes its superblock only, so its blocks keep the
  last volume's transactions. Each format numbers its transactions from a new random start
  (the UUID's first four bytes) so that a replay after a reset can't run on into the last
  volume's (`lib/lwext4/SOS-CHANGES.md`); numbered from 1 each time, it did on dev-3.
- **The skeleton** (`/sys`, `/var` and their directories) is made as now, owned by uid 0.

### 5.7 Configuration

`CONFIG_JOURNALING_ENABLE` 1, `CONFIG_EXTENTS_ENABLE` 1, `CONFIG_XATTR_ENABLE` 0 (nothing uses
extended attributes; 6 KB), `CONFIG_EXT4_MOUNTPOINTS_COUNT` and `CONFIG_EXT4_BLOCKDEVS_COUNT` 1,
`CONFIG_DEBUG_PRINTF` 0, asserts on and patched (§5.2).

### 5.8 `sd trim` (experimental)

`sd trim [dry]` erases the volume's free blocks on the card with the SD erase commands, as Linux's
`fstrim` does; a card filled and emptied (dev-3's 2015 SDU1, filled to 7.5 GB) may write faster
after it. It is a core 1 card job (card-jobs.md §9), not part of the mounted file system:

- **Only an unmounted card**, held for the job (`SDCARD_HOLD_VOLUME`: the volume's sectors,
  decrypted on an encrypted card). A mounted or held card is refused by the frame.
- **The log must be empty.** The job reads the superblock and the journal's superblock and
  refuses if the volume needs recovery, the journal holds transactions or the error flag is
  set, saying to mount the card once and unmount it. A clean `fs_unmount()` stops the journal
  with a full checkpoint (§5.5), so on a card let go cleanly the on-card bitmaps are the truth;
  no checkpoint or flush happens in the job, and nothing is written but erased.
- **The free map** is read from the group descriptors and block bitmaps by `src/files/trim.c`,
  which parses them itself (pure C, tested with the host file layer's images). Each group's
  structures must lie inside it, clear of the superblock and descriptor copies, and be shown
  used in the bitmap; the bitmap's free count must equal the descriptor's. A group with
  BLOCK_UNINIT is skipped (a format clears the flag, so only a damaged SOS volume has
  one). The journal's blocks are allocated in the bitmap, so they are never erased; the header,
  its backup and the partition table lie outside the partition and are never in a range.
- **Runs** of free blocks are made into sector ranges, aligned inward to the card's allocation
  unit (from the SD Status; 4 MB when unknown) in card sectors (volume sector plus the
  encryption header's 8192), and erased in chunks of 4 MB or one unit. Erases are plain
  (CMD38 argument 0): DISCARD, argument 1, is "not supported through SPI interface" (SD
  Physical Layer v6.00, 4.3.5.2), and the SPI driver refuses it, and FULE, before sending
  anything. The driver's erase takes a kind so that an SD-mode (4-bit) driver can take DISCARD
  later: the job should then prefer it when the bus supports it and the card advertises it (SD
  Status bit 313). What the card advertises is shown by `sd trim` and `sd info`. Between chunks the job
  checks for a stop (Ctrl-C, `kill`) and feeds core 1's heartbeat; after 3 failed chunks in a
  row it gives up. A chunk the card doesn't finish in its own time (the SD Status's figures
  twice over, else 30 s) aborts the job at once, and the driver waits up to 10 minutes more,
  heartbeat fed: a card that finishes then is fine; one that doesn't is marked lost with nothing
  sent to it, CMD0 least of all (it would reset a pending erase), and `card_initialize()` refuses
  it until card detect sees it taken out or the board starts again. The message says to power the
  board off and on: a reset leaves the card its power, and without card detect nothing tells
  that the card was out.
- **What an erased block reads as** is the card's choice (0x00 or 0xFF, or anything). Nothing
  reads a free block as data: lwext4 zeroes the blocks it takes without reading (directories,
  extent blocks, the journal) and the file layer zero-fills a seek past the end of a file.
  `tests/test_trim.c` erases with 0xFF, with zeros and with random bytes and checks e2fsck,
  every file's content and new writes after each.
- **Encrypted cards:** an erased block reads, through the key, as garbage rather than zeros, and
  which blocks were erased shows the card's free map to someone holding the card; the job warns
  and asks for `yes`.
- **Not tested on a real card.** The erase commands are tested against a model of the card
  (`tests/test_sd_erase.c`); the SD Status's bit positions, the timeout figures and whether a
  cheap card honours the erase are what the first run on dev-3 shows.

## 6. What goes, and what stays

Phase 4 deletes; each row was removed from this table as its step landed (§17), and the table
is now empty: the FatFs fake left `tests/` in steps 2 to 5, and the documents (exfat-only.md,
sd-check.md and dir-table.md as history; files.md, fs-layout.md, `src/files/README.md`, the man
pages) were rewritten in step 9. What stays is `readahead.c`, all of it, under ext4 as under
FatFs (decision §12, 49): lwext4 sends a file read 512 bytes at a time to the card a sector at a
time, and read-ahead halves that (§9.5).

Image size comes out about even: lwext4 adds 60 to 75 KB, and FatFs, the checker and the
directory tables free about 72 KB (an estimate; step 10 of §17 measures it).

## 7. Checking a card

Decision §12, 2: **no checker on the board at first.**

*Later (2026-12-14):* after the migration, an on-board checker runs on core 1 as a card job,
read-only: a light check on both boards, a full one on the Plus 2 W
([card-jobs.md](card-jobs.md) §8, decisions 1 and 2 there). Repair stays on a computer:
`e2fsck`, through cryptsetup for an encrypted card (`man sd`, REPAIRS AND RECOVERY).

- **What protects the card:** the journal covers metadata. A reset or a pulled card replays at
  the next mount. File contents written before the reset are whatever reached the card, as now.
- **What `sd check` becomes:** it reports the mount's state (clean, recovered, refused, or
  read-only after an error, with why: decision §12, 32) and
  the superblock's error flag. (Since 2026-12-22 it does so on a mounted card only; on an
  unmounted one it is the on-board check, card-jobs.md §8, and the health row repeats that
  check's last result.) `sd check fix` stays in the usage and says it isn't implemented
  yet (the user's call, 2026-12-15): the on-board check only reports.
- **A plain card** can be checked and repaired with `e2fsck` on a computer.
- **An encrypted card** is repaired the same way, opened with cryptsetup and its recovery key
  (`man sd`, REPAIRS AND RECOVERY). Without the key, if lwext4 refuses the card or meets damage
  the journal doesn't cover, the way out is `sd format`.
- **Damage found while mounted** (a directory entry or extent that fails lwext4's checks, or a
  file's entry whose inode isn't a file's in use when it is opened):
  `FS_CORRUPT` to the caller and one log line naming the path. Found by a call that only
  reads, the mount stays as it was; found inside a call that writes, the transaction is
  abandoned partway and the card goes read-only until the next mount (decision §12, 34).

## 8. Phases

Each phase gets its issues when the one before it is done. Phases 1 and 2 don't depend on each
other. sd-vendor.md's phase 1 (the copies) lands before phase 2 here starts moving callers:
both rewrite the FatFs paths in `tests/CMakeLists.txt` (sd-vendor.md §6).

1. **Prove lwext4** (§9; #1188). The copy (§5.1) arrives here, built only by the host tests
   and a test image, with the patches the measurements need. Host: built over the RAM disk,
   the cut tests, the fuzzer. Board: the measurements, on dev-3 with a test command. Nothing
   in SOS's callers changes. *Done when:*
   §9's results are in this note with a go or no-go, the patch list, and the format parameters.
2. **The file layer over FatFs** (§4). The layer (with §4.6's entry points and owners), the
   FatFs backend, the in-memory backend for tests (#1195, in three pull requests: the
   open-file table and its tests; the layer and the in-memory backend; the FatFs backend).
   Then callers move, one module a pull request (#1196), helpers first (decision §12, 22):
   `files.h`'s helpers, `samepath` and `walk`, then `stage` (its state into the caller's
   struct, the name counter apart: §4.6, rule 7). Those helpers carry FatFs's types into
   eleven modules, so no module could leave FatFs before them; where a helper's result flows
   into code not moved yet, a temporary `fs_to_fresult()` gives back the `FRESULT` FatFs would
   have, and #1198 deletes it. Then
   `tls`, `net`, `cron`, `man`, `time`, `edit`, `lua`, the log, SFTP (in two: wolfSSH's FatFs
   port, then `sftp_fs.c`), the file commands, and mail last in several parts (#1197).
   Behaviour doesn't change, so every existing test must pass at each step. *Done when:*
   nothing outside `src/fs` includes `ff.h`, and a lint keeps it so (#1198).
   - **SFTP** (decision §12, 20). wolfSSH's SFTP server is built with its FatFs port
     (`WOLFSSH_FATFS`). `src/ssh/sftp_wolf.c` already sends most of its file calls to
     `sftp_fs.c`, but the directory listing (`f_readdir`), the attributes (`f_stat`) and the
     types (`FIL`, `DIR`, `FILINFO`, the `FA_*` flags) are still FatFs's, in wolfSSH's own code,
     and phase 4 deletes the header that port needs. SOS switches to
     `WOLFSSH_USER_FILESYSTEM`, with every macro mapped onto the layer, in a pull request of
     its own before `sftp_fs.c` moves.
3. **lwext4 as a backend** (§5). The rest of the patches, the glue, `sd format`, mount. The
   host tests run on both backends, and a differential test runs the same random operations on
   each and compares what the layer returns (directory times apart while the backends differ:
   §4.4). Board runs on dev-3. Also from phase 2's decisions: `tar x` sets directories' dates
   after its last entry (§4.4); Lua's held files compare the modification time as well as the
   identity (§4.1); core 0's stack: static depth during the phase, and §9.4's worst-case
   check over lwext4 at its end (§15).
   *Done when:* a build with the ext4 backend passes the suite on the boards, with the
   end-of-phase stack check (§9.5). The soak on dev-3 that this item first asked for as well
   is run after phase 4 and the PSRAM work instead (decision §12, 47); it passed on
   2026-12-19 (§9.7).
   The plan and its issues (#1266 to #1273): §15.
4. **Switch and delete** (§6, §11). ext4 becomes the only backend; the boards' cards are
   reformatted; the FatFs-only code and its tests go. *Done when:* §6's table is empty. The
   plan: §17. *Status (2026-12-18):* done. ext4 is the only backend, §6's table is empty, and
   both boards run ext4 cards and pass the suite and the stack check (§9.6).
5. **Permissions**: the user model's note ([permissions.md](permissions.md)). The
   layer starts checking `who` against modes.

## 9. Phase 1 measurements

Each with a stop condition, as psram.md §8: on it, the work stops and the figures so far come to
the user.

Host, over the RAM disk with SOS's format parameters:

- **H1. Cuts.** A workload (create, write, rename, replace, remove, `mkdir`, a 2,000-file
  directory) cut after every block write; after each cut, mount with recovery, then `e2fsck -fn`
  on the image. *Stop:* `e2fsck` reports damage after a recovery that said it succeeded, and the
  cause isn't a small patch.
- **H2. Fuzzing.** Images mutated from valid ones: mount, recover, walk, read, write, remove.
  Under ASan and UBSan, with §5.5's shape check in front as on the board, and the check
  fuzzed with them. *Stop:* memory errors keep coming after a week of fixes, or one needs a
  redesign of lwext4's parsing.
- **H3. Stack and build.** The deepest stack by `-fstack-usage` over the call graph; the image
  with and without extended attributes.

Board (dev-3, a test build, the card formatted for it):

- **E1. Format.** Time and bytes written at the proposed parameters and at 1 KB blocks. *Stop:*
  over 2 minutes at the proposed inode count.
- **E2. Mount and recovery.** A clean mount; a mount after a reset with the journal as full as a
  workload makes it. *Stop:* a recovery over 8 s (the watchdog is fed, but the main loop
  waits).
- **E3. Memory.** The tag's peak and the cache's high-water mark (`max_ref_blocks`) for: 2,000
  files made and removed in one directory; a 32 MB file written; psram.md §8.1's `tar x`; a large
  file removed. With the buffers in SRAM (the Pico 2 W's case) and in PSRAM. *Stop:* a peak
  over 64 KB of SRAM with 4 KB blocks (the budget, decision §12, 8), unless 1 KB blocks on
  the Pico 2 W bring it under.
  §9.1 is this run on the host, done early: E3 repeats it on the board, with removal in steps.
- **E4. The longest call.** Per operation, the longest single call: removing a 1 GB file,
  allocating on a card filled to 99 %, the first write after a mount. *Stop:* any call over 2 s
  that the layer can't cut into steps.
- **E5. Directories.** #357's table again: create, rename, `stat`, remove, list at 500, 2,000
  and 5,000 entries. *Result:* whether the directory tables go.
- **E6. Speed.** Sequential read and write against FatFs's 2.3 MB/s; small-file writes with the
  journal; the cache in SRAM against PSRAM through the bounce (estimated at 12 to 24 % slower
  per metadata block missed); with and without `readahead.c`.
- **E7. Resets on the board.** 50 resets during a write load, each followed by a mount; then the
  plain card to a computer for `e2fsck`. *Stop:* any damage.

### 9.1 A host run of E3, 2026-12-11

Done to put figures on the Pico 2 W's budget before phase 1. lwext4 at `b2d8fe0`, built for
a 64-bit Linux machine, over a sparse 60.9 GB image file, with a counting
allocator in the `CONFIG_USE_USER_MALLOC` hooks and §5.6's parameters (one inode per 256 KB,
a 4 MB journal). Extended attributes off, cache threshold 8.

- **What is exact:** the number of block-sized allocations (cache blocks and block-sized
  temporaries), which doesn't depend on the CPU.
- **What is converted:** the small allocations. The journal's records are 48, 48, 56 and 24
  bytes on a Cortex-M33 against 80, 80, 88 and 40 here (`sizeof`, compiled both ways), and
  each costs about 8 bytes more in the heap. The board figures below use 0.6 of the host's
  bytes plus 8 per allocation.
- **Every image passed `e2fsck -fn`** after its run, the two stopped without unmounting
  included (after recovery).
- **Not on a board, and not run:** a nearly full card, directories over 2,000 entries, files
  open at the same time, speed.

Measured on the host (blocks held at the highest point, and small allocations in host bytes):

| Step | 4 KB blocks | 1 KB blocks |
|---|---|---|
| Format | 9 blocks, 2 KB | 10 blocks, 1 KB |
| Mount, recovery, journal start (clean or after an unclean stop) | 5 to 6 blocks, 1 to 2 KB | 8 blocks, 1 KB |
| 2,000 small files made in one directory | 11 blocks, 3 KB | 12 blocks, 3 KB |
| Listing it, opening files in it by name | 8 blocks, 1 KB | 8 blocks, 1 KB |
| Writing 32 MB (64 KB, 4 KB and 1,000-byte writes), reading it back | 8 blocks, 2 KB | 8 blocks, 2 KB |
| A tree of 50 directories and 500 files | 10 blocks, 3 KB | 11 blocks, 3 KB |
| Removing the 2,000 files, one call each | 8 blocks, 2 KB | 8 blocks, 2 KB |
| 300 rounds of making and removing 100 files, a directory and a 4 MB file | 9 blocks, 3 KB, flat from the first round | 11 blocks, 3 KB, flat |
| Removing a file written 4 KB at a time in turn with another (one block an extent at 4 KB), 8 MB | 15 blocks, 4 KB | 36 blocks, 11 KB |
| The same, 32 MB | 21 blocks, 6 KB | 62 blocks, 18 KB |
| The same, 32 MB, truncate step 1 MB | 9 blocks, 12 KB | 12 blocks, 9 KB |
| Removing one 256 MB file | 8 blocks, 7 KB | 10 blocks, 8 KB |
| Removing one 4 GB file | 9 blocks, 59 KB in 715 allocations | 13 blocks, 88 KB |
| Removing one 30 GB file | 9 blocks, 59 KB in 715 allocations | 13 blocks, 172 KB in 2,097 allocations |
| Removing one 30 GB file, journal of 1,024 blocks | (the row above) | 14 blocks, 46 KB in 553 allocations |
| Removing one 30 GB file, journal of 2,048 and of 4,096 blocks | 116 KB in 1,407; 228 KB in 2,783 | |
| Removing one 30 GB file 16 MB at a time with a flush between | 9 blocks, 2.5 KB | not run |

What it says:

- **Everyday work is flat:** at most 11 or 12 blocks and 3 KB, whatever the file's size, and
  nothing builds up over time.
- **Removing a fragmented file** holds the extent blocks of one truncate step. Smaller blocks
  hold more of them, not fewer, and a file written one 1 KB block at a time would be worse
  than the 1 KB column here (its extents were four blocks each).
- **Removing a very large file in one call** keeps journal records in proportion to the
  journal's length in blocks, about 0.7 allocations a block, reached at about 2.4 GB of file
  with a 1,024-block journal. Flushing between steps removes it.
- **The cache threshold moves steady use only, and by less than its number says.** Blocks at
  rest between steps: 5 to 8 with a threshold of 8, 3 to 6 with 4, and the same 3 to 6 with 2
  (the journal keeps blocks referenced until they are written back). Every peak above is
  unchanged.

As estimates for a Pico 2 W, the 5 KB of static data (measured on the Cortex-M33 build)
included:

| | 4 KB blocks | 1 KB blocks |
|---|---|---|
| Steady, threshold 8 (5 to 8 blocks at rest) | 27 to 39 KB | 11 to 14 KB |
| Steady, threshold 4 (3 to 6 blocks at rest) | 18 to 31 KB | 9 to 12 KB |
| Everyday peak | about 52 KB | about 20 KB |
| Removing a fragmented 32 MB file, as lwext4 is | about 95 KB | about 80 KB |
| Removing a file over 2.4 GB in one call, 4 MB journal | about 80 KB | about 135 KB |
| The same with removal in flushed steps of 1 MB (expected; the two halves measured apart) | the everyday peak | the everyday peak |

The probe is `probe.c` in `ext4-probe/` beside this note's branch, not in the tree; phase 1's
H tests replace it.

### 9.2 Phase 1 results, 2026-12-11

lwext4 at `b2d8fe0` with the changes in `lib/lwext4/SOS-CHANGES.md`, built into a test image
(`-DSOS_EXT4_TEST=ON`, the `ext4` console command, docs/development.md). Boards: dev-1, a Pico 2
W with a 7.7 GB card encrypted under the file layer's XTS layer; dev-3, a Plus 2 W with a plain
60.9 GB card. The block glue (`src/fs/ext4_board.c`) goes through `disk_read`/`disk_write`, so
dev-1's figures include the encryption. "Cache N" is lwext4's cache threshold
(`CONFIG_BLOCK_DEV_CACHE_SIZE`); write-back off unless said.

**Go.** No stop condition was met. Every crash, assert and hang fuzzing found was a small patch.
No cut damaged a volume, and no reset on the board lost a finished file. Memory, the longest
call and recovery are all inside their limits. Speed is the one weak figure, and it depends on
the layer: see E6.

**H1. Cuts.** The workload (create, write, rename, replace, remove, `mkdir`, a 2,000-file
directory) cut after every block write, then mounted with recovery and checked with
`e2fsck -fn`: 71,746 cuts at 4 KB blocks and 72,348 at 1 KB, **0 damaged**. A sample of 1 in
8 was rerun after the last patches, with the same write counts: 0 damaged.

**H2. Fuzzing.** Nine runs under ASan and UBSan, with the shape check in front. Ten findings,
all fixed, each kept as an input in `tests/fuzz/corpus/ext4/` (`crash-*`, `slow-*`):

- asserts and reads at block 0, from a damaged bitmap or extent, and groups past the last;
- a hole where a block must be;
- truncation stepping through a damaged size's holes, a transaction per step (minutes, once
  over 35 minutes);
- a truncation whose mapped end doesn't move;
- a 32-bit block count that wrapped;
- linear directory lookups over thousands of blocks;
- holes in a directory;
- a commit failure that callers ignored, so a directory removal looped for ever.

Run 9 (30 minutes, after the last patches) found nothing.

**H3. Stack and size** (`tools/ext4-stack.sh`, the release flags, extended attributes off):

- The deepest stack below a call SOS makes: **2,080 B** (`ext4_dir_rm`). That is about 1,900 B
  for the other calls, plus the block glue's read or write, which is called through a pointer.
  Recursion in the journal's callbacks is cut at the repeat.
- The largest frame is SOS's own shape check (712 B).
- Code 59.7 KB, read-only data 3.0 KB, data and bss 2.5 KB. Extended attributes add 5.8 KB of
  code.

**E1. Format.** 4 KB blocks: 10 to 18 s for 7.7 GB on dev-1, 55 s for 60.9 GB on dev-3, 9 MB
written, 40 KB peak. 1 KB blocks: 168 s with cache 8 (over the 2-minute stop), 58 to 89 s with
cache 32.

**E2. Mount and recovery.** A clean mount takes about 3 ms. Recovery takes 12 ms on a clean
journal and 173 ms after a reset during writes. Over E7's 50 resets the longest was 161 ms, the
mean 59 ms.

**E3. Memory** (the tag's peak, block buffers included). 4 KB blocks, cache 8:

- 43 KB making 500 files in one directory;
- 34 KB writing a 32 MB file (with 32 KB calls);
- 43 KB filling a card to 99 %;
- 59 KB removing a 1 GB file in one call, 37 KB of it block buffers.

1 KB blocks with cache 32: 37 KB for the directory work. Write-back on breaks the budget (77 KB
at cache 8, 193 KB at cache 32), so it stays off. On the Plus 2 W the block buffers go to PSRAM
through the bounce (§5.4); SRAM keeps the small allocations: 1 to 2 KB in everyday work, 22
KB removing a 1 GB file in one call.

**E4. The longest call.**

- Removing a 1 GB file: **41 s in one `ext4_fremove()`** (about 40 ms per MB). The layer cuts
  it into 1 MB truncation steps of about 40 ms each, so this is not a stop. `fs_remove()` must
  truncate in steps before it unlinks.
- Writing on a card filled to 99 %: longest call 385 ms. A small file there: 119 ms.
- The first write after a mount: within the figures above.
- The longest write call anywhere was 392 ms, a 4 KB call that committed a transaction.

**E5. Directories** (per entry; the whole directory for the listing):

| | create | `stat` | rename | remove | list |
|---|---|---|---|---|---|
| 500, 4 KB, cache 8 | 153 ms | | | | |
| 500, 4 KB, cache 32 | 76 ms | | 53 ms | 75 ms | |
| 500, 1 KB, cache 32 | 69 ms | | 42 ms | 63 ms | |
| 2,000, 4 KB, cache 8 | 120 ms | 11 ms | 91 ms | 114 ms | 0.23 s |
| 2,000, 1 KB, cache 32 | 113 ms | 4.75 ms | 43 ms | 65 ms | 0.35 s |
| 5,000, 4 KB, cache 8 | 115 ms | 11 ms | 92 ms | 116 ms | 0.64 s |
| 5,000, 1 KB, cache 32 | 81 ms | 5.2 ms | 44 ms | 65 ms | 0.86 s |
| 2,000, FatFs (#357) | 570 ms | 545 ms | 2.2 s | 2.2 s | 1.9 s |

On dev-3 at 500 entries (4 KB, cache 8): create 67 ms, rename 50, remove 67, `stat` 6.3 ms.
A 64-block PSRAM cache gave 50, 32, 45 and 0.55 ms. **The directory tables can go**: ext4's
indexed directories beat them at every size measured.

**E6. Speed.** The size of each write call matters most: lwext4 writes each call's blocks and
their metadata separately. dev-1, 4 KB blocks, cache 8, a 32 MB file (KB/s):

| KB per call | 4 | 16 | 32 | 64 | 128 |
|---|---|---|---|---|---|
| write | 57 | 196 | 326 | 499 | 673 |
| read | 685 | 851 | 876 | 966 | 1,019 |

- **The card path alone** (the glue, no file system): dev-1 reads 969 KB/s and writes 879 KB/s.
  dev-3 reads 1,938 KB/s and writes 2,030 KB/s.
- **dev-3 against FatFs on the same card** (`sd test`, 32 MB): FatFs writes 1,939 KB/s and
  reads 1,690. ext4 with 256 KB calls writes 1,472 (76 %) and reads 1,833 (108 %). With 32 KB
  calls ext4 writes 566.
- **Small files with the journal:** a 4 KB file takes 194 ms at 4 KB blocks with cache 8, and
  105 ms at 1 KB with cache 32 (dev-1); 108 ms on dev-3.
- **SRAM against PSRAM on dev-3:** the bounce costs 4 to 15 % (writes 545 against 570 KB/s;
  per-file metadata 58 against 67 ms). That is under the 12 to 24 % estimated.
- **Not measured:** `readahead.c`, which works under FatFs; phase 3 decides whether it stays
  (measured in §9.5).

**E7. Resets on the board.** 50 resets on dev-1 at random card writes during a write load (the
`sd fault` hook). Each one was followed by a mount, recovery and a check of every finished file.
All 50 recovered; 3,099 finished files were read back whole, **0 damaged**, and 28 temporaries
were swept. The card is encrypted, so the check by `e2fsck` on a computer is the Linux check
below, on a plain card.

**Not done in phase 1:**

- **The Linux check by hand.** A card formatted by `sd format` mounts and passes `e2fsck` on
  Linux, and a Linux-made card is refused or accepted as §5.5 says. This one is yours.
- **§5.2's patches 2, 4 and 5:** the journal's allocation asserts to errors (decisions §12,
  32 to 34), the time hook, and the hash seed. They go into phase 3.

**What phase 3 takes from this:**

- **Writes go through whole**, not in 4 KB pieces: at least 64 KB per lwext4 call where the
  caller's buffer allows. The `tar x` and SFTP paths have it already.
- **Removal in steps** (E4).
- **A directory past 64 blocks without an index is `EIO`** (the linear-walk patch), so the
  layer reports it as `FS_CORRUPT`. (Since 2026-12-30 SOS doesn't let one grow that far: a
  directory gets its index with its second block, and one with 64 full plain blocks is `FS_NOSPC`.)
- **After a failed commit, the mount is not trusted** (the commit patch): the card goes
  read-only until the next mount, as after an allocation failure inside a transaction
  (decision §12, 32; phase 1 said unmount, then remount).
- **The cache size is a setting per board** (decision §12, 12).

### 9.3 Phase 2 baseline: core 0's stack, 2026-12-12

Decision §12, 24: core 0's stack peak (`mem`'s `stack:` line) under §10's workload, on main
once the FatFs backend was in (#1202) and before any caller moved onto the layer. Each #1196
and #1197 pull request measures the same way, and phase 3 repeats it over lwext4. The images
are Release builds with `-DSOS_TEST_COMMANDS=ON` (for `mem stack reset`), and the cards hold the
77 man pages and the time zone bundle.

**§10's workload**, one `mem stack reset` before each step, nothing else running:

| Step | dev-1 | dev-3 |
|---|---|---|
| SSH login (and `ver`) | 3,720 | 3,456 |
| `ls` of a directory of 300 files | 2,852 | 2,784 |
| SFTP `ls -l` of the same directory | 3,520 | 3,720 |
| `tar xzf` of the man pages (77 files) | 3,236 | 3,168 |

These steps stay under decision 24's 4 KB. The mail step doesn't. The cards trust the test
server since 2026-12-12 (`tls roots add imap.gmail.com:993`). The step is the whole
`tools/board/mail-test.py --sync` run: the account added, `mail check`'s IMAP and SMTP logins, a
sync, then list, read, reply, send and the account removed. Its peak, with one `mem stack reset`
before it, is 4,776 bytes on dev-1 and dev-3 on main after #1203. It is also 4,776 on dev-3, in
two runs, on the image before any caller used the layer (19b02205). Without the sync (no
`--sync`: add, check, remove) dev-3 gives 4,800 and 5,464. So the peak isn't the sync's, and
it isn't the TLS logins': measured per command, `mail check` reaches 3,860. It falls in
mail-test's SSH steps, most likely `mail accounts` over SSH (decision §12, 27). Decision §12, 27
held this step to that baseline instead of 4 KB (retired 2026-12-14, §9.4).

**`tools/board/stack-measure.py`** (#918's scenarios, with SFTP uploads and pings running
throughout), the highest of three runs:

| Scenario | dev-1 | dev-3 |
|---|---|---|
| idle, traffic only | 3,736 | 4,232 |
| `sd mount` after `sd unmount` | 3,448 | 3,260 |
| Lua `sos.http.get` | 3,928 | 3,928 |
| `tar czf` and `tar cf` of the man pages | 5,152 | 5,096 |
| `timectl zone install` | 4,736 | 4,704 |
| scripts nested 4 deep | 3,612 | 3,676 |
| `cron run` | 3,624 | 3,632 |

Under network load the same scenario varies by up to about 900 bytes from run to run, because the
interrupt work lands at different depths: `tar` on dev-1 gave 4,364, 5,128 and 5,240 on main at
aacd2faf (the layer built in, nothing calling it), and `cron run` on dev-1 gave 2,828 to 3,624 here.
So a pull request compares the highest of three runs, not one. (Superseded by §9.4: the
highest of three is a sample of the interrupts, not of the code.) `tar` is over #918's 5 KB line here
too (5,152 on dev-1), as it was on aacd2faf: it was already there, and the layer isn't on its path
yet. Decision 24's 4 KB applies to §10's workload above, not to these scenarios (dev-3's idle
baseline alone reaches 4,232). The mail scenarios need an account kept on the board (`--mail`), and
`tls roots add` a host (`--cert-host`); neither ran here.

**Static depth** (`tools/stack-depth.py`, Release, #1202): `fs_stat()` about 1,360 bytes below
the call against `f_stat()`'s 996; `fs_readdir()` about 1,185 against `f_readdir()`'s 852;
`fs_open()` 1,260 to 1,468 against `f_open()`'s 1,116. The FILINFO the backend converts from
is most of the difference for the first two.

### 9.4 How a stack figure is taken, 2026-12-14

A validation after phase 2 (tar 20 times per board under four conditions, the mail step 14
times on dev-1, the peaks attributed with the stack-trace build) found that a peak is two
things added:

- **the command's floor:** its own deepest path, which comes back to the byte from run to run
  with no traffic (`tar czf`: 4,452 on dev-1, 4,384 on dev-3);
- **an interrupt that lands on that path by chance:** the cyw43 receive interrupt running lwIP
  up to a TCP ACK sent back out through the PIO SPI (about 1,040 bytes in Release), or the alarm
  pool (about 500). With full traffic over SSH, `tar` reaches 5,208 in the median and 5,368 at
  most on dev-1, and reaches 5,120 or more in 14 of 20 runs; with no traffic it stays at 4,452 in most
  runs.

So one reading, or the highest of three, measures where the interrupts landed, not the code.
From 2026-12-14 (the user's decisions):

1. **The worst case is checked once a phase, at its end:** the floor (the minimum of 5 runs
   over SSH with no other traffic) plus the deepest interrupt chain in 10 traced full-traffic
   runs (the trace's `any` chain less its `thread` part, in Release frames). **It is held to
   6 KB (6,144 bytes).** That replaces #918's 5 KB, which was compared with single readings and
   sits below main's worst case. Main's worst cases, floor + 1,040: `tar czf` about 5,492
   (4,452 + 1,040); the mail step about 5,928 (4,888 + 1,040; its highest of 14 readings was
   5,640). The mail step is the closest, about 216 bytes under the limit. The limit keeps at
   least 2 KB of the 8 KB stack free. It also replaces decision 24's per-step 4 KB for §10's
   workload, and the mail sync's own 4 KB (decision 27).
   It is also checked when interrupt code (Wi-Fi, lwIP, the alarm pool) changes.
2. **During a phase, static depth:** `tools/stack-depth.py` on the backend's entry points (for
   phase 3, lwext4's deepest: a journal commit, an extent-tree split) catches the large cases
   without the boards.
3. **Pull requests aren't measured on the boards** unless one puts a large buffer on core 0's
   stack or adds a deep path. Then compare floors: main's image and the PR's on one board,
   alternating, 5 runs each, the minima compared; a rise is attributed with the stack-trace
   build ([development.md](../development.md#test-build-who-reached-the-stack-peak)).
4. **Before measuring:** `/sys/man` holds the 77 pages (`man install`; empty after an
   `sd format`, when `tar` archives nothing); the image's commit is on GitHub (`man install`,
   `timectl zone install`); the card trusts both of Gmail's roots, GTS Root R1 and R4, since the
   server serves either chain (`tls roots add imap.gmail.com:993 http://i.pki.goog/r1.crt`, and
   `r4.crt`, each while the server serves that chain).

The mail step can't be run without traffic: its TLS sessions are the traffic. Its minimum is
taken the same way; on dev-1 at e00554b2 it was 4,888 in 7 of 8 runs (4,900 in the eighth), and
its highest of 14 runs was 5,640. The deepest thread-only path traced is `mail read` → load →
`fs_stat()`, 4,496 in the traced build; the peaks are `mail accounts` → `mail_store_each()` →
the sealed or plain open, with an interrupt on top.

### 9.5 Phase 3 on the boards, 2026-12-16

The validation issue's work (#1273), on main at 236d09d4, which has write grouping (§16):
Release images built with `-DSOS_FS_EXT4=ON -DSOS_TEST_COMMANDS=ON`, grouping at its defaults.
dev-1 (Pico 2 W: an 8-block cache in SRAM, a 64 KB budget) ran on an encrypted card. dev-3 (Plus
2 W: 64 blocks in PSRAM) ran the suite and the floors twice, on an encrypted card and on a plain
one; its traces and listings are the encrypted card's, and its read counts the plain one's. Each
card was formatted for the run and then given the 79 man pages, the time zone bundle and the
mail servers' roots. The cards differ (dev-1's is 60.9 GB, dev-3's 7.7 GB), so a time compared
between the boards includes the card, and a time from one run can be off by 20 % (`tar cf`
below: 5.5 and 6.7 s). The soak wasn't run (decision §12, 47). Main has since taken the TLS 1.2
fallback (#1327): dev-3's floors were taken again on it, as the base for the read-ahead change
(below), and are the same but for the pattern step's, which varies from run to run; dev-1's
weren't.

**The suite.** Every case passed on all three:

| | dev-1, encrypted | dev-3, encrypted | dev-3, plain |
|---|---|---|---|
| `tools/board/smoke.py` | 112 of 112 | 112 of 112 | 112 of 112 |
| `mail-test.py --folders --sync --changes --send --append --reply` | 111 of 111 | 111 of 111 | 111 of 111 |
| The rest of #1273's list | 10 of 10 | 10 of 10 | 10 of 10 |
| `health run card` | PASS, `ext4 encrypted` | PASS, `ext4 encrypted` | PASS, `ext4 plain` |

The rest of the list: an 8 MB file sent and fetched back by SFTP and compared; `tar xzf` of the
man pages' archive, `tar xf` of 300 files and `tar xzf` of 40 files in nested directories, each
tree fetched back by SFTP and compared with its source; a Lua held file (`sos.lines`) read
across an append, a shorter rewrite, and a removal with the name made again; the log's readers
giving way to the writer and across a rotation; the card still writable at the end. These ran
from a script outside the repo.

The suite needed three changes to the tools and none to the firmware. `smoke.py` and
`stack-measure.py` take `volume: ext4` as well as exFAT. The pattern case used `*.TXT` for files
named `.txt`, which matches on exFAT only, so it uses `*.txt` now, and a new case checks each
backend's answer to `*.TXT` (`invalid name` over ext4, which matches a name's case exactly). And
a formatted card holds no manual, no time zones and no `roots.pem`: the cases that need them
fail until they are put back.

**Stack: the floors** (§9.4): the minimum of 5 runs over SSH with nothing else on the network,
in bytes, with FatFs's figure for the same step where §9.3 or §9.4 has one (§9.3's are single
readings).

| Step | dev-1 | dev-3, encrypted | dev-3, plain | FatFs: dev-1, dev-3 |
|---|---|---|---|---|
| SSH login (and `version`) | 3,480 | 3,480 | 3,480 | 3,720, 3,456 |
| `ls` of a directory of 300 files | 3,412 | 2,996 | 2,996 | 2,852, 2,784 |
| SFTP `ls -l` of it | 3,480 | 3,480 | 3,480 | 3,520, 3,720 |
| `tar xzf` of the man pages, removed again | 3,784 | 3,236 | 3,236 | 3,236, 3,168 |
| `tar czf` and `tar cf` of `/sys/man` | 4,696 | 4,180 | 4,180 | 4,452, 4,384 |
| `tar xf` of the 300 files, removed again | 3,680 | 3,180 | 3,180 | |
| `cp` of a 2 MB file, then `sha256sum` | 4,212 | 3,996 | 3,996 | |
| SFTP put, get and remove of 1 MB | 3,480 | 3,480 | 3,480 | |
| `wc` of a pattern's 30 files among the 300 | 3,256 | 3,128 | 3,136 | |
| `sd unmount`, `sd mount`, `sd info` | 4,380 | 4,380 | 4,296 | |
| The mail step | 4,968 | 4,880 | 4,880 | 4,888, 4,776 |

On dev-3 a step comes back to the byte (`tar`: 4,180 in all ten runs), and the figures are
within about 240 bytes of FatFs's (`tar` 200 lower, `ls` 200 higher, SFTP `ls -l` 240 lower):
ext4 adds little to core 0's deepest paths there. dev-1's readings are 400 to 550 bytes higher
on the steps that use the card most, and they move from run to run (`tar`: 4,696 to 5,032),
which they didn't over FatFs. The traced image shows the likely reason: an interrupt lands in
every run on dev-1. `tar`'s own deepest path there is 4,164 bytes in Release frames, level with
dev-3's 4,136, and the traced run with no other traffic still had the receive interrupt's chain
(808 bytes) on top of a card read at its peak. dev-1's steps are long (`tar` 21 s against 6 s on
dev-3, `tar xf` of 300 files with their removal 143 s against 12 s) and nearly all of that time
is card reads with their decryption, so the interrupts that arrive anyway nearly always find
one. dev-1's column is therefore not a floor in §9.4's sense: on the card-heavy steps it holds
an interrupt of up to 550 bytes. The mail step agrees: dev-1's five readings (4,968 to 5,044)
match the traced chains in Release frames (4,964 and 5,036), which are `mail read`'s path with
an interrupt of 292 or 364 bytes on it.

**Stack: the worst case.** §9.4's rule: the floor plus the deepest interrupt chain in 10 traced
runs of `tar` under full traffic, the chain counted in Release frames. The chain is the one §9.4
found, the cyw43 receive interrupt (`low_priority_irq_handler`) through lwIP's TCP input to an
ACK sent out through the PIO SPI: 872 to 1,088 bytes on dev-1, where all 10 runs had it at their
peak, and 936 to 976 on dev-3, where 4 of 10 did. dev-1's 1,088 is that chain at 944 bytes with
an alarm-pool interrupt of 144 nested on it; the receive chain alone reached 1,008.

| | dev-1 | dev-3 (the encrypted card's floors) | FatFs on dev-1 (§9.4) |
|---|---|---|---|
| Deepest interrupt chain | 1,088 | 976 | about 1,040 |
| The mail step | 4,968 + 1,088 = 6,056 | 4,880 + 976 = 5,856 | 5,928 |
| `tar czf` and `tar cf` | 4,696 + 1,088 = 5,784 | 4,180 + 976 = 5,156 | 5,492 |
| `sd mount` and `sd info` | 4,380 + 1,088 = 5,468 | 4,380 + 976 = 5,356 | |
| Highest reading, Release image | 5,044 | 5,560 | 5,640 |

Every case is under 6 KB (6,144 bytes). The mail step on dev-1 is the closest: 88 bytes under,
where FatFs left 216. Its floor reads 80 bytes higher than over FatFs, and the deepest chain
seen is 48 bytes longer because of the nested alarm, not a longer receive path. The sum errs
both ways. It counts an interrupt twice where dev-1's floor already holds one (above): with
dev-3's floor for the same step, 4,880, which is the path with no file system call in it (`mail
accounts` through `mailseal_open()` and `seal_open()` into AES-GCM), it is 4,880 + 1,088 =
5,968, 176 under. And the two interrupts' deepest forms weren't seen together: 1,008 + 144 =
1,152 would give 6,120, 24 under. So the mail step has 88 to about 180 bytes left on the Pico 2
W by what was seen, about what it had before ext4, and what phase 4 or the user model adds to
that path has to fit in it. dev-3's highest reading was one mail step on the plain card (the
other four read 4,880); the traced image's highest on dev-1 was 5,332, a `tar` under full
traffic.

**Listings in hash order** (§15, 2026-12-15: a listing follows the directory index's hash order,
so that every name there when it began is given once, whatever is made meanwhile). The time for
a whole listing of a directory of n files with 45-character names, the median of three:

| | n = 100 | n = 300 | n = 1,500 |
|---|---|---|---|
| dev-3: `ls` | 0.14 s (1.4 ms an entry) | 0.48 s (1.6 ms) | 5.9 s (3.9 ms) |
| dev-3: Lua's `sos.dir` | 0.15 s | 0.40 s | 5.2 s |
| dev-3: SFTP `ls`, with its session's 0.3 to 0.5 s | 0.54 s | 1.2 s | 9.7 to 13.5 s |
| dev-3: one file by a pattern, less the same by name | 0.1 s | 0.33 s | refused (2 s) |
| dev-1: `ls` | 0.36 s (3.6 ms) | 1.67 s (5.6 ms) | not run |
| dev-1: Lua's `sos.dir` | 0.36 s | 1.53 s | not run |
| dev-1: SFTP `ls` | 4.6 to 5.0 s | 16.5 to 17.2 s | not run |
| dev-1 over exFAT (main): `ls` | 0.06 s (0.6 ms) | 0.16 s (0.5 ms) | 0.76 s (0.5 ms) |
| dev-1 over exFAT: Lua's `sos.dir` | 0.07 s | 0.14 s | 0.53 s |
| dev-1 over exFAT: SFTP `ls` | 0.9 to 1.8 s | 2.2 to 2.9 s | 17 s |
| dev-1 over exFAT: one file by a pattern | 0.03 s | 0.09 s | refused (1,024 entries) |
| Making the files (`tar xf`): dev-3, dev-1, dev-1 over exFAT | 1.5, 22, 6.1 s | 5.4, 91, 12 s | 54 s, not run, 54 s |

Over exFAT, with its directory tables and read-ahead, an entry costs 0.5 to 0.6 ms on dev-1 at
every size. Over ext4 it costs 1.3 to 1.6 ms on dev-3 (1.1 for a pattern's read) while the
directory's blocks and its files' inodes fit the cache. Card reads are little of that (a cold
`ls` of 300 reads 31 blocks, below, and takes about what a repeat does), so it is most likely
the step itself, which looks its key up in the index again and goes through a leaf's names; it
wasn't profiled. Past the cache the files' inodes, reached in hash order, cost a card read each
on dev-1 from the start (318 block reads for 300 entries, below); dev-3's 3.9 ms an entry at
1,500 files fits the same cause, with no read count taken at that size. The shell's patterns
have two limits. A line may read 1,024 directory entries (`GLOB_SCAN_MAX`), so a directory of
1,500 is refused on either file system (`too many names to read`, over exFAT after 0.3 s). And a
line's reading may take 2 s (`glob_fs.c`), a limit set for exFAT, where 1,024 entries read in
0.2 to 0.4 s: over ext4 it comes first (dev-3 at 1,500: `too slow reading /p3l/d1500 for the
patterns (2 s at most)`), and it will refuse directories under 1,024 entries that exFAT expands.
Where that starts wasn't measured: at dev-1's 5.6 ms an entry, near 350. An SFTP listing on
dev-1 took 46 to 57 ms an entry (8 to 13 ms over exFAT), while each entry was also looked up by
its path. It takes the attributes from the directory read since: 300 entries in 2.0 to 2.5 s,
where the same board and directory took 10.3 to 10.7 s before. None of this is a failure of the
listing (no name was missed or repeated in any run); the cost is #1335.

*Since #1335* (2026-12-23) a leaf's next keys are remembered (§15), and the patterns read no
inodes. The same directories on main (13ca4a46) and on the change merged with it, the same files
for both images, the median of four by the board's `time`. The boards aren't as they were above:
dev-1's card is plain, and dev-3 runs at 218 MHz with its card at 36 MHz.

| Main, then with the change | n = 100 | n = 300 | n = 1,000 | n = 1,500 |
|---|---|---|---|---|
| dev-3: `ls` | 0.10, 0.04 s | 0.36, 0.14 s | 1.86, 1.16 s | 4.58, 3.48 s |
| dev-3: `ls -l` | 0.13, 0.06 s | 0.43, 0.19 s | 2.14, 1.35 s | 5.00, 3.83 s |
| dev-3: a script's `wc` of 10 files by a pattern | 0.15, 0.08 s | 0.30, 0.11 s | 1.61, 0.16 s | refused (2 s), refused (1,024 entries) |
| dev-1: `ls` | 0.33, 0.23 s | 1.13, 0.84 s | 3.92, 3.04 s | not run |
| dev-1: `ls -l` | 0.39, 0.28 s | 1.30, 0.99 s | 4.47, 3.56 s | not run |
| dev-1: the pattern, less an `echo` | 0.96, 0.71 s | 1.68, 0.82 s | refused (2 s), 0.93 s | not run |

`ls` saves about 0.7 ms an entry on dev-3 and 0.9 to 1.0 ms on dev-1, at every size: that was the
search for the next key. What is left is mostly the inodes, a card read each once they are past
the cache. A pattern in a directory of 1,000 files took over 2 s on dev-1 and was refused; it now
takes about 1 s, so the 2 s limit stays as it is, and the 1,024 entries are the limit that is met
first. Lua's `sos.dir` and SFTP weren't timed again.

**What ext4 reads from the card, and `readahead.c`.** A test image counted the glue's read calls
(`sdcard_volume_read()`), with the card unmounted and mounted before each command so that the
cache starts empty. A block is 8 sectors.

| Command | dev-3, plain (64 blocks) | dev-1 (8 blocks) |
|---|---|---|
| `ls` of 300 files | 0.52 s: 31 blocks | 1.79 s: 318 blocks |
| `wc` of a pattern's 30 files among them | 0.14 s: 31 blocks, 60 single sectors | 2.99 s: 958 blocks, 61 single sectors |
| `sha256sum` of a 2 MB file | 1.30 s: 516 blocks | 2.44 s: 524 blocks |
| `cat` of it into `wc` | 4.77 s: 4,096 single sectors, 4 blocks | 7.00 s: 4,096 single sectors, 12 blocks |
| `tar czf` of `/sys/man` (79 files) | 1.76 s: 40 blocks, 169 single sectors, 53 longer reads | 9.27 s: 1,769 blocks, 169 single sectors, 53 longer reads |
| `tar cf` of the 300 files | 5.54 s: 34 blocks, 901 single sectors | 50.5 s: 10,839 blocks, 902 single sectors |

Two things follow.

*lwext4 does read single sectors.* The glue's comment had it reading whole blocks only. Metadata
does come a block at a time, through the cache. But file data that isn't a whole block is read
in whole sectors, past the cache (`ext4_fread()` calls `ext4_block_readbytes()` for the part of
a block): `cat`'s 512-byte reads make one card read of one sector each, all in sequence, which
is the case `readahead.c` serves. With read-ahead switched on under ext4 in a second test image,
that `cat` took 2.44 s instead of 4.77 on dev-3 and 3.81 s instead of 7.00 on dev-1; the other
five commands took what they had, within a single run's spread (`tar cf` on dev-3 5.5 and 6.7 s,
with two of its reads in sequence, so not read-ahead's doing). A caller that reads a block at a
time doesn't need it: `sha256sum` reads the same 2 MB in 1.30 s with its hashing. So read-ahead
under ext4 buys back what the 512-byte readers lose, for 4 KB of the files' heap while a card is
mounted, and reading a block at a time in those callers would buy the same. The user chose
read-ahead on under ext4 (decision §12, 49; #1333); what it measured is below.

*dev-1's cache doesn't hold a path walk.* With 64 blocks dev-3 reads each metadata block once.
With 8, dev-1 reads about one block for every entry it lists, 22 for every man page it archives
and 36 for every small file: the blocks on the way to a file (each directory's index and leaf,
the inodes) are pushed out between one call and the next and read again, at about 4 ms a block
on the encrypted card. That accounts for the commands counted (`tar cf` of the 300 files: 50 s
against 5.5 s), and is the likely cause of the others not counted (`tar xf` of the listing
table's 300 files 91 s against 5.4 s; SFTP `ls -l` of the floors' 300 files 15 s against 2 s),
which the exFAT rows above are compared with. Decision §12, 12 chose 8 blocks to keep the Pico 2
W within its 64 KB, and §9.2 had the cost in kind (a `stat` 6.3 ms with 8 blocks against 0.55
with 64); these are its size on whole commands. The choice stands; whether to revisit it is
#1331.

**The way to a file is remembered instead** (2026-12-24, #1331): the cache stays at 8 blocks, and the
backend keeps the last 8 directories a path went through (320 bytes): the directory and name looked
up, the inode found, and the owner and mode of the directory it was found in. A file that is there
is opened by the inode the walk found, where lwext4 walked the path a second time. Card reads per
file on the host, with 8 blocks and the 64 KB budget, 300 files in `/var/tmp/d` (100 for the copy):

| | before | with it |
|---|---|---|
| `stat` | 9.0 | 0.1 |
| open, read, close | 20.0 | 2.1 |
| list, `stat` and read each, as `tar` does | 30.0 | 2.9 |
| copy to another directory | 48.9 | 27.9 |
| create | 29.4 | 23.4 |
| remove | 31.4 | 24.4 |

Writes are the same. 16 directories instead of 8 changed nothing here.

*Since #1737* it is 16 directories with names up to 64 bytes, where names over 25 bytes weren't
remembered: 1,280 bytes. That is for walks of trees some 10 levels deep and long names. Card reads
on the host, 8 blocks, a tree of 10 levels with 40-byte names and 20 files in each: `du` 65 where it
was 254, `chmod -R` 2,817 (8,509), `rm -r` 1,157 (3,628). The same tree on a Pico 2 W with an
encrypted card: `tar xf` 50 s (107), `du` 0.4 s (1.4), `chmod -R` 5.4 s (35.9), `rm -r` 27.9 s
(43.6); a tree of 2 levels with short names takes as long as before. A tree deeper than the set is walked as
slowly as before, with the square of its depth. A walk that works from open directories instead of
whole paths would end that, and was turned down: moved out of the tree by someone else while `rm -r`
is in it, a directory would be deleted at its new place, where now its old path isn't found.

*The library's own walks* (#1695). The backend has walked a path when it calls lwext4, which walked
it again from the root, for a rename twice. For a file, the create, the removal and the rename now
begin at the directory the backend's walk found (`struct ext4_walk_from`), and a mode or an owner is
set by the inode it found. Reads per file, the same way:

| | before #1331 | with the directories remembered | and lwext4's walks shortened |
|---|---|---|---|
| unpack one (`tar xf`: look, create, write, close, mode, rename) | 112 | 77 | 23 |
| create | 29 | 23 | 16 |
| copy to another directory | 49 | 28 | 22 |
| remove | 31 | 24 | 17 |

- *The start comes from the same call's walk,* after which nothing moved or removed a directory on
  the way. lwext4 takes only a directory in use, for the last name of the path alone, and otherwise
  answers `EIO` with nothing changed. So on a damaged card, creating, removing or renaming a file in
  a directory whose link count is 0 now makes the card read-only (decision 34), where it went through
  before.
- *A directory is renamed by the full walk,* which is what finds that it would go into itself.
- The rights are asked by the backend's walk, as before: lwext4 asks none.
- In the host tests every start is compared with a walk of the whole path (`FS_EXT4_CHECK_NAMES`).

What is known about the remembered directories:

- *Rights are not remembered as an answer.* What is kept is the directory's owner and mode, and each
  use asks them for the user who asks, in the order a walk does. That a name is missing isn't kept.
- *Forgetting is the rule.* A call that starts a transaction or joins a group forgets them all before
  it changes anything. Some kinds of call say that they don't, since they change no directory's name,
  place, owner or mode: creating a file, writing one, stamping a time, removing a file in one step (a
  large one is moved to the removal directory first, which forgets), and, since #1695, setting a
  file's mode or owner and renaming a file to a name that is free.
- *An unmount forgets,* and on a read-only card nothing remembered is used: a directory made in a
  group that was lost is still in the cache then, until a read empties it.
- In the host tests every remembered answer is compared with the card's, the owner and mode too
  (`FS_EXT4_CHECK_NAMES`).

**Read-ahead on under ext4** (decision §12, 49; #1333), measured the same day on dev-3's
encrypted card, main at 1c6b6811 against the change, three runs of each command with the card
unmounted and mounted before each. Only reads of one sector of a mounted card go through the
read-ahead. A read of more goes straight to the card as before, and so does every read made
before the mount gives the read-ahead its buffer (the mount's own, `sd format`'s, a card job's).

| Command | Main | Read-ahead on |
|---|---|---|
| `cat` of the 2 MB file into `wc` | 7.47 s | 3.77 s |
| `sha256sum` of it | 2.45 s | 2.42 s |
| `ls` of 300 files | 0.66 s | 0.64 s |
| `wc` of a pattern's 30 files among them | 0.22 s | 0.22 s |
| `tar czf` of `/sys/man` (one run) | 1.87 s | 1.94 s |
| `tar cf` of the 300 files (one run) | 7.3 s | 6.6 s |

The table is the change's first form (47b9a989), which also sent the mount's single-sector reads
through the read-ahead. The form merged, with the review's fixes and main's users record under
it, read the same in two rounds: `cat` 3.69 and 3.71 s, `sha256sum` 2.37 and 2.38 s, `ls` 0.62
and 0.64 s, `tar czf` 2.57 and 1.92 s (one run a round), `tar cf` 6.6 and 7.2 s.

The suite passes with it on dev-3 (smoke 112 of 112, mail-test 111 of 111, the rest 10 of 10; on
the form merged, smoke again: 112 of 112). The stack floors, 5 runs each on main's image and the
first form's, are the same on every step (the mail step 4,880 on both) but two. The pattern step
read 2,844 once against 3,224, and varies from run to run on both. `sd unmount`, `sd mount`,
`sd info` read 4,468 against 4,380: its deepest path is the shape check's read of one sector
during the mount, which the first form sent through the read-ahead's three functions
(`read_ahead()`, `readahead_read()` and `ra_fetch()`: 88 bytes in all on that path). With the
reads before the mount going straight to the card it reads 4,380 again (5 runs on the form
merged, that step alone; the other steps weren't run again). A single-sector read of a mounted
card still passes through the three, and no step's deepest path on dev-3 is such a read.

A block read's frames are the same before and after in both boards' builds (`-fstack-usage`:
`read_blocks_layer()` 24 bytes, `read_volume()` 16), and so is the FatFs build's
`read_blocks_layer()` (48 bytes, the read-ahead part of it as before). On dev-1 the card steps'
deepest paths end in a block read (the mail step's: `mail read` through `fs_stat()` to a
directory's index block) or, on its mount step, in that shape-check read, and the others' are in
the SSH key exchange, so dev-1's figures above should stand; they weren't measured again, with
dev-1 away.

**Found on the way.** Beyond the suite:

- **On dev-1, uploads fail while a large removal runs, and the card can go read-only** (#1334).
  With `rm -r` of a 600-file directory in one SSH session, 22 of 37 SFTP uploads of 320 KB from
  another ended in the client's `Failure`, five leaving a short file, with nothing in the log;
  in one of three runs the removal then ended with `not enough memory for the file system` and
  the card read-only until the next mount. A test image's counters give the mechanism: the 64 KB
  budget (decision §12, 8) less the 24 KB a transaction must find free at its start (decision
  §12, 33) leaves 40,960 bytes, and at rest lwext4 already holds 29 to 42 KB. In the counted run
  11 transactions were refused at their start (`FS_NOMEM`, the card writable, as designed) with
  up to 46,104 bytes held (41,904 at the last), and one allocation was refused inside a
  transaction (decision §12, 32's read-only; `sd info` then says `a write to the card failed`,
  though none did). With 300 files and the same two sessions nothing was refused. Not run: a
  600-file removal alone, and any of it on dev-3, so how far this reaches isn't known.
- **dev-1's memory peak** was 64,656 of the budget's 65,536 bytes in that run, and 64,536 in two
  boots before it, one of them with a single session's commands only.
- **`tar x` dates an entry 1970** when its header's date can't be parsed (#1330): the parser
  uses 0, which is a real date over ext4. Changed since: such an entry gets the time of
  extraction and `tar x` says so once (archives.md §6.5).
- **The health check's `sd-check` row** is still skipped with `not checked: not in the ext4
  build yet`. Changed since: it gives the last `sd check`'s result (decision §12, 48).
- **The log's readers across a rotation** did two things, in different runs: on dev-3's
  encrypted card the reader got `read error: the text can't be read past here`; on dev-1 and on
  dev-3's plain card the pager went on showing the lines it had already read. The case passes
  either way (it checks that the log goes on being written and rotates), so it says nothing
  about which is right.

### 9.6 Phase 4 on the boards, 2026-12-18

Step 10 of §17 (#1356), on main at 8215d822: FatFs is gone, and this main also has the file
system's SRAM growth work (#1421) and the stack canaries (#1416, #1420). dev-1 was moved to ext4
before this, on another machine (its exFAT card was formatted there, so step 10's copy-off had
nothing left to do), and given this machine's key for `jmartinez` on the console. That move came
before the upload fault's fix, which decision §12, 50 had waited for: the user's call on
2026-12-18 (50 has the note). Both cards are encrypted ext4 and were not formatted again. dev-3's
suite and upload runs used e5c9624b, which has the same firmware as 8215d822 (they differ in
tests, tools and documents only).

**Sizes.** The default Release images, main before step 1 (963eabc2, FatFs) against 8215d822:

| | Pico 2 W | Plus 2 W |
|---|---|---|
| `sos.bin` | 1,918,868 → 1,973,460 (+54,592) | 1,926,140 → 1,980,860 (+54,720) |
| Static RAM (`.data`, `.bss`, the vector table and uninitialized data) | 134,844 → 135,972 (+1,128) | 138,392 → 139,516 (+1,124) |
| Room left before the flash stores | 2,140 KB of 4,068 KB | 14,421 KB of 16,356 KB |

From the linker map (the Pico 2 W; the Plus 2 W's differs by bytes): the file system's own
objects grew by about 22 KB. FatFs (`ff.c` and `ffunicode.c`, 26.0 KB), the exFAT checker
(`fsck*.c`, 21.9 KB), the directory tables (9.4 KB) and the FatFs glue (5.4 KB) went: 62.7 KB.
lwext4 (65.4 KB) and the ext4 side of `src/fs` (`fs_ext4.c` 14.4 KB, the format and shape
checks, the card glue and the memory hooks: 19.4 KB) came: 84.8 KB. §6's estimate, "about even",
was 22 KB short: lwext4 is inside its 60 to 75 KB, but §6 didn't count the ext4 side of `src/fs`
(19 KB), and what went was 63 KB, not 72. The other 32 KB of the
growth is other work merged since step 1 (the mail reader, the mailbox and list editor, the
shell), not phase 4's.

**Memory at idle.** Just after boot on the Release image, read with `mem` on the console (not
kept in a log): dev-1 44,840 bytes of heap in use, `ext4` 29,356 of it; dev-3 18,664 in use,
`ext4` 3,108 in SRAM and 131,328 in PSRAM. FatFs's only heap tag, `dirtable` (the directory
tables, freed after 10 idle minutes), is gone with them. No idle figure was written down for
the FatFs image, and neither card can run it now, so there is no "before" to set against these.

**The suite.** On the Release image of 8215d822:

| | dev-1 | dev-3 |
|---|---|---|
| `tools/board/smoke.py` | 114 of 114 | 114 of 114 |
| `mail-test.py --folders --sync --changes --send --append --reply` | 110 of 111 (the clock sync: below) | 111 of 111 |
| §9.5's other cases | 10 of 10 (8, and two run again, below) | 10 of 10 |

On dev-1 two things failed that are not the firmware's. `mail-test.py`'s clock-sync case failed once
with a TLS read error from time.cloudflare.com, and `timectl sync` by hand on the console worked at
once afterwards (authenticated, the clock stepped 154 ms; read on the console, not logged). And the
two cases of §9.5's script that use the console after its long SFTP and `tar` cases found it locked:
on dev-1 those cases take over 10 minutes, the console's idle lock (`SOS_CONSOLE_IDLE_LOCK_MIN`), so
the script typed its command at the password prompt. Run on their own, both passed.

**The upload fault (#1334)** is still there on dev-1: 16 of 24 uploads failed during a 600-file
removal, lwext4's peak 64,544 of 65,536 bytes, the card writable after. On dev-3 the removal took
about 20 s, so only 4 uploads ran, all of them fine. The figures are on the issue, which is not
phase 4's.

**The stack check** (§9.4), on Release images built with `-DSOS_TEST_COMMANDS=ON`: floors from
5 runs over SSH with no traffic, then 10 traced `tar` runs under full traffic (the deepest
interrupt chain), each step once traced without traffic, and the mail step 3 times traced.
Floors, in bytes, with phase 3's (§9.5, encrypted cards) in brackets:

| Step | dev-1 | dev-3 |
|---|---|---|
| SSH login (and `version`) | 3,480 (3,480) | 3,480 (3,480) |
| `ls` of a directory of 300 files | 3,308 (3,412) | 3,204 (2,996) |
| SFTP `ls -l` of it | 3,480 (3,480) | 3,480 (3,480) |
| `tar xzf` of the man pages, removed again | 3,920 (3,784) | 3,444 (3,236) |
| `tar czf` and `tar cf` of `/sys/man` | 4,800 (4,696) | 4,372 (4,180) |
| `tar xf` of the 300 files, removed again | 3,896 (3,680) | 3,372 (3,180) |
| `cp` of a 2 MB file, then `sha256sum` | 4,440 (4,212) | 3,996 (3,996) |
| SFTP put, get and remove of 1 MB | 3,480 (3,480) | 3,480 (3,480) |
| `wc` of a pattern's 30 files among the 300 | 3,116 (3,256) | 3,304 (3,128) |
| `sd unmount`, `sd mount`, `sd info` | 4,196 (4,380) | 4,196 (4,380) |
| The mail step | 4,904 (4,968) | 4,904 (4,880) |

On dev-3 the steps that read the card are 176 to 208 bytes deeper than in phase 3 (`cp` the
same, `sd mount` 184 lower). Its `tar` chain is the same chain as phase 3's, 200 bytes deeper in
Release frames: the shell adds 144 (a 160-byte `shell_dispatch` frame, a shell change, with
`shell_execute` now tail-calling into it), and frames on the lookup path in `fs_ext4.c` and
lwext4 add 56, mostly 8 bytes each (likely the canaries; the traces don't say why). dev-1's
changes go both ways (−184 to +228): its floors hold an interrupt now and then even without
traffic (§9.5).

| | dev-1 | dev-3 |
|---|---|---|
| Deepest interrupt chain (10 traced runs) | 1,008 (1,088) | 976 (976) |
| The mail step | 4,904 + 1,008 = 5,912 | 4,904 + 976 = 5,880 |
| `tar czf` and `tar cf` | 4,800 + 1,008 = 5,808 | 4,372 + 976 = 5,348 |
| `sd mount` and `sd info` | 4,196 + 1,008 = 5,204 | 4,196 + 976 = 5,172 |
| Highest reading, Release image | 5,224 | 4,904 |

All are under 6 KB (6,144 bytes). The mail step is still the closest: 232 bytes under on dev-1, 264
on dev-3. dev-1's deepest chain is the cyw43 receive interrupt over an AES-XTS sector decryption of
the encrypted card; dev-3's is the same interrupt over lwext4's block lookup in a directory's index.
dev-3's card had one of Gmail's two roots, not both (§9.4's item 4); every mail run passed on the
chain the server sent.

**Read-ahead on dev-1**, its merged form (§9.5 timed the first form on dev-1 with a test image,
and left the merged form and dev-1's stack with it unmeasured): main's image against the same image
with the read-ahead's buffer never taken (a measurement-only change, so every read goes a sector
at a time), timed by §9.5's script, each command three times after an unmount and mount
(`tar`'s second and third runs only find the archive there, so it counts once):

| dev-1, encrypted | read-ahead off | on |
|---|---|---|
| `cat` of a 2 MB file to `wc` | 7.36, 7.47, 7.46 s | 3.68, 3.68, 3.70 s |
| `sha256sum` of it | 2.40, 2.51, 2.40 s | 2.55, 2.42, 2.51 s |
| `ls` of 300 files | 1.74, 2.29, 1.75 s | 1.75, 2.63, 1.75 s |
| `wc` of a pattern's 30 files among them | 2.98, 2.90, 2.89 s | 2.99, 2.91 s (the third not read by the script) |
| `tar czf` of `/sys/man` (one run) | 10.1 s | 9.9 s |
| `tar cf` of the 300 files (one run) | 50.4 s | 50.7 s |

Read-ahead halves a file read sent a sector at a time (`cat`), as on dev-3; the other commands
take the same time either way. dev-1's stack figures above are taken with it (main's image has
it); they come from a later main, so they don't isolate read-ahead's part.

### 9.7 The soak, 2026-12-19

The soak (§15, decision §12, 47; #1329) ran once, overnight, after phase 4 and the PSRAM work.
The board was dev-3, the Plus 2 W, with its 7.7 GB ext4 card. The image was the test build of
PR #1432 at f99ea1b3: main at 26e6b8e5 plus that PR's tar and editor limits, with
`SOS_TEST_COMMANDS` on for `sd fault` and `load polls`. It predates #1432's final commits (the
Plus 2 W's tar default, comments and tests) and main's Lua `sos.la`; neither touches the file
system. The script is `ext4_soak.py`, kept outside the repository. It was stopped and resumed
once in round 1, to fix a check that misread `tar`'s output.

**Each round:**
1. `rm -r` of the oldest of the extracted trees.
2. `tar xzf` of a fixed ~3 MB archive of 200 nested files into a new tree.
3. Three of twenty upload files replaced over SFTP.
4. A `mail sync` of a test account.
5. A `logger` line, read back with `grep`.
6. `mem` and `uptime`.

**The faults:** every 30 minutes, a round started with `sd fault reboot N`, where N is a random
count up to twice the round's card writes (7,898, measured in round 3). After each reset, `sd check`
ran, then `sha256sum -c` of every finished file. A file counts as finished once it is synced or
older than the group's age (decision §12, 36).

**Result: PASS.**

| | |
|---|---|
| Run | 8.02 h, 348 rounds |
| Faults | 15 fired (8 h holds 15 of the 16 planned), all recovered, no other reset |
| Mount after a fault | 13 clean, 2 after replaying the journal (rounds 24 and 155) |
| Files checked | 7,122, none bad: 203 at the start, 6,299 after the faults, 620 at the end |
| Mail syncs, log read-backs | 332 and 332, none failed |
| The script's events | none |

The faults came after these numbers of card writes: 213, 6,341, 11,281, 13,027, 6,318, 6,613,
9,711, 9,962, 1,573, 15,484, 11,473, 6,649, 6,955, 9,417 and 15,522.

**Memory:** from 325 `mem` readings taken after the first fault.
- ext4's peak was 275,692 bytes. In use, it held at most 6,264 bytes in SRAM and 258,552 in
  the PSRAM pool.
- The other peaks were files 41,248, mail 64,412, and heap in use 21,948.
- The smallest largest free block was 233,444.
- The stack peaked at 4,372 of 8,192 bytes.
- No large buffer fell back to SRAM.

**Responsiveness:** from the 15 `load polls` readings taken after the first fault (before
faults 2 to 15, and at the end), the longest main-loop pass was 1.60 s (most of it sshd), with
a median of 1.12 s.

The figures in the script's own summary, an ext4 peak of 283,432 and a longest pass of 3,134 ms,
include the tar and editor sizing runs of the same night (psram.md §8.1), which ran before the
soak. They are not the soak's.

## 10. Testing

- **The layer** (phase 2): the existing behaviour tests, moved from `f_*` to `fs_*`. Their
  results don't change.
- **Two backends** (phase 3): each layer test runs on FatFs and on lwext4 while both exist, as
  the tests ran on FAT32 and exFAT before exFAT-only. The differential test covers what the
  cases don't.
- **`e2fsck` as the judge:** every host test that writes an ext4 image ends by checking it. CI's
  containers need `e2fsprogs`.
- **Cuts through the file layer** (§16; `tests/test_fs_ext4_cuts.c`): a workload run through
  `fs_*` on an ext4 RAM disk, cut after every block-device write; each cut is mounted, every
  file checked against what was synced before the cut, and the image given to `e2fsck`. One
  workload appends to several files in turn with syncs among them; another writes files as
  `.part`, renames them and deletes them, and holds a file under its final name to being
  whole; a third writes files again in place (an emptying open, as an upload over a file
  makes), each time with a group open. `ctest` runs the first two in the default mode and at
  8 blocks, the second also with closes that commit, with grouping off and at the ranges' two
  ends, and the third in the default mode, with closes that commit and at the smallest
  limits: about 11,000 cuts, none bad. That each can fail was checked by hand: with the
  freed-blocks rule taken out the second fails 378 of its 716 cuts, and with lwext4's
  truncation taking the open group for its caller's (§16) the third fails 225 of 594.
- **Fuzzing stays** after phase 1: the image fuzzer joins the regular set; findings go where the
  others do.
- **The open-file table and the PSRAM bounce** each get unit tests of their own: the first is
  what stands between one user's handle and another's file.
- **Core 0's stack** (decision §12, 24). Its 8 KB are fixed (the scratch banks), with a measured
  peak of about 3.2 KB during an SSH login (3.5 to 3.7 KB in §9.3). When the FatFs backend
  arrives, the deepest paths through `fs_stat()` and `fs_readdir()` are measured before and after
  with `tools/stack-depth.py`, and on both boards `mem`'s stack peak under a fixed workload: an
  SSH login, `ls` of a large directory, an SFTP listing, `tar x`, a mail sync. In phase 2 the
  peak had to stay under 4 KB (the mail step: decision §12, 27); if it didn't, the backend keeps one static
  `FILINFO` (288 bytes) instead of one on the stack. The workload and the figures are in §9.3, so
  that phase 3 runs the same workload over lwext4, whose own depth is about 1,900 to 2,080 bytes
  below a call (H3). Since 2026-12-14 the workload is checked once a phase, at its end,
  against §9.4's 6 KB worst case, which replaces the 4 KB; not per pull request.
- **Each caller's pull request** in phase 2 runs the commands it touches on dev-1 (encrypted
  card) and dev-3 (plain card), with a look at `mem`.

## 11. Moving cards

No stored format is carried over. Before the phase 4 image is flashed on a board, anything
wanted from its card is copied off (over SFTP, or on a computer for a plain card); after it,
`sd format`, then the installs (`man install`, the time zones, the trusted roots) and the
copies back. The mail store syncs again from its server.

## 12. Decisions (the user's, 2026-12-11)

Made as a set, on the recommendations put to the user that day:

1. **ext4 only, in the end.** FatFs and exFAT support are deleted; both exist only while the
   migration runs. Accepted with it: a plain card is no longer readable on Windows or macOS
   without extra software (Linux reads it).
2. **No checker on the board at first** (§7): journal recovery at mount, `e2fsck` on a computer
   for plain cards, and no repair path for encrypted cards until one is built.
3. **lwext4 as a copy in the tree with SOS's patches** (§5.1), not a submodule patched at
   configure time.
4. **lwext4's buffers in PSRAM go through SRAM in both directions** (§5.3). DMA reads straight
   into PSRAM are looked at again only if E6 shows metadata reads matter, and after a run on an
   encrypted card. psram.md §3.2's general question stays open.

Later the same day:

5. **File calls made on core 1 are a later addition, and the layer is designed for them from
   the start** (§4.6), so that adding them changes no caller and no interface.
6. **Only a volume of the shape `sd format` makes is mounted** (§5.5): a check of the
   superblock's features and sizes, not of who made the volume. Anything else is refused.
7. **A card stays with its board.** Cards are encrypted with a key in the board's flash, and
   none is expected to move between boards. So the format `sd format` makes and the memory
   settings may differ per board (§5.4, §5.6), and the shape check accepts this board's shape.
   *Since [permissions.md](permissions.md) §6 (step 5):* for a plain card that is no longer
   all: `sd adopt` (root's) takes a plain card whose `/sys/owners` names another
   configuration, from after `config reset` or from another board, for this one, giving the
   former users' homes to root and shutting the rest of their doors; a card without that file
   is still copied off and formatted. An encrypted card still doesn't open under another
   configuration's key, so it never reaches `sd adopt`.
8. **The SRAM budget on the Pico 2 W: 64 KB at peak, with 4 KB blocks on both boards.** From
   §9.1's estimates: up to about 39 KB steady and about 52 KB at everyday peaks, against
   about 5 KB and up to 32 KB of directory tables for FatFs today. It depends on removal in
   flushed steps (patch 7). If the board's own figures (E3) come out over it, the Pico 2 W
   alone moves to 1 KB blocks with a 1 MB journal; the Plus 2 W stays at 4 KB.
9. **PSRAM phase 4 waits for ext4** (#1165 to #1168; psram.md §7). Its splits take each job's
   `FIL` and DMA buffer out of the blocks that move to PSRAM. Under this design a file handle
   has no buffer and the glue sends any PSRAM buffer through SRAM (§5.3), so those jobs move
   whole once the layer and lwext4 are in, and the splits are not built. Until then those
   jobs stay in SRAM. The address rule is not put under FatFs either.
10. **No links** (§4.7). The layer makes no symbolic link, hard link or device file, and never
    follows a symbolic link it finds on a card: it lists it, and lets it be removed or
    renamed.
11. **Extended attributes stay compiled out** (§5.7). The user model's owner, group and mode
    are in the inode and need none. It saves about 6 KB of code and one parser of card data.
    Access lists on a card that has been to a computer are ignored (§5.5). Turning them on
    later needs no reformat.

After phase 1 (2026-12-12):

12. **The format parameters** (§5.6), on §9.2's figures. Both boards format with 4 KB blocks,
    an inode per 256 KB (at least 16,384) and a 1,024-block journal. The Pico 2 W keeps an
    8-block cache in SRAM: its peak of 34 to 43 KB is within decision 8's 64 KB, so it does
    not move to 1 KB blocks. The Plus 2 W keeps a 64-block cache in PSRAM (`stat` 0.55 ms
    against 6.3). Write-back stays off on both.

On the plan for phase 2 (2026-12-12), one at a time, each on the recommendation put to the
user:

13. **A handle's owner comes in the cred** (§4.1, §4.6 rule 4): `fs_cred_t` has an `owner` byte;
    no new argument. Phase 2 has one owner, core 0.
14. **Over FatFs the `FIL` and `DIR` stay inside the handles** until phase 4 deletes the FatFs
    backend (§4.1, §6), in storage of a fixed size so that `fs.h` never includes `ff.h`.
    Callers' memory stays where it is; a pool of `FIL`s in the layer (9.7 KB), one heap block
    per open, or `FF_FS_TINY` would each change memory or speed in phase 2.
15. **Calls beyond the first list** (§4.1): `fs_tell()`, `fs_size()`, `fs_file_id()`,
    `fs_dir_size()`, `fs_close_at()`, `fs_dir_tell()` and `fs_dir_seek()`, `fs_close_owner()`,
    `fs_card_id()`, the `FS_O_EXCL` flag, and the `fs_gets()` helper. Getters that copy one
    value out, not one `fs_fstat()`.
16. **Two more error codes** (§4.2): `FS_NOPATH` and `FS_REVOKED`. An exFAT directory that can't
    take another entry reports `FS_NOSPC`; `FS_NAMETOOLONG` is told apart from `FS_INVAL` from
    phase 2 on. The two messages that change are named in their pull requests.
17. **No flag for readers of the log** (§4.3): the layer keeps today's rule, keyed on the
    writer's path in `/sys/log`. The link-time wraps stay until phase 4.
18. **The write check also in `fs_set_times()`, `fs_set_mode()` and `fs_set_owner()`** (§4.1),
    as `files_write_allowed()` covers attribute changes today.
19. **The layer keeps the mount count** (§4.3): `FS_STALE` for handles, `fs_card_id()` for the
    rest; `holds.h` keeps its interface, and paths carried across passes keep `files_card()`.
20. **SFTP leaves wolfSSH's FatFs port** for `WOLFSSH_USER_FILESYSTEM`, in its own pull request
    before `sftp_fs.c` moves (§8).
21. **No directory dates over FatFs** (§4.4); the ext4 backend stamps them.
22. **Shared helpers move first** (§8), with a temporary `fs_to_fresult()` for code not moved
    yet.
23. **Over FatFs a file's identity is its first data cluster** (§4.1), as Lua and the script
    reader compare it today; over ext4, the inode and generation, with the time compared too.
24. **The FatFs backend's conversion stack is measured, not avoided** (§4.5, §10): under 4 KB
    of peak, or a static `FILINFO`. (Since 2026-12-14 the 4 KB is replaced by §9.4's 6 KB
    worst case, checked once a phase.)

Decided during phase 2 (2026-12-12):

25. **A path with `:` or a control character is "invalid name"** (§4.2), a third named message
    change beside decision 16's two. FatFs read a `:` as a drive prefix (FR_INVALID_DRIVE, its
    own text about drives SOS doesn't have) and cut a path at a control character; the layer
    refuses both names (`FS_INVAL`) in every module. *Narrowed 2026-12-22* (the user's choice of
    2026-12-18, #1426): names follow Linux's rules, any byte but `/` and NUL, at most 255 of them,
    not `.` or `..`. The layer refuses only a path that isn't absolute. A name a remote server or
    a sender suggests (a download's URL, a mail attachment, an IMAP folder) still can't hold a
    control character (`path_remote_name_check()`).
26. **`fs_dir_id()`** (§4.1), beside `fs_file_id()`: an open directory's identity, over FatFs
    its first cluster, over ext4 the inode and generation. Lua's held listings use it, and
    resume with `fs_dir_tell()`/`fs_dir_seek()` at the place after the entry last read.

Decided during phase 2 (2026-12-13):

27. **(Retired 2026-12-14, §9.4.) The mail step is held to its baseline, 4,776 bytes on both boards: no rise** (§9.3, §10,
    §13). The other steps of §10's workload keep decision 24's 4 KB. A single reading above the
    baseline is rerun: single runs have landed 64 to 196 bytes high on pull requests that don't
    touch mail, and the reruns came back at 4,776. The step passes when the reruns are at the
    baseline, and fails if the rise repeats. The peak isn't the TLS logins'. Measured on dev-1
    (main 41a805e5) with a `mem stack reset` before each command of the run and a reading after
    it, `mail check t1` (both logins) gives 3,860, `mail sync t1` 3,860 to 3,892, `mail read t1`
    4,180, and `mail accounts` on the console 4,504. The 4,776 falls in the stretch holding
    mail-test's SSH steps (`mail accounts` twice, `mail check`, and refused writes, all in an
    SSH session), most likely `mail accounts` over SSH; the log pipeline first credited with it
    measures about 2,560 run alone. #1229 (mail's store onto the layer) raises the step by 56
    bytes, to 4,832, in whole runs and per command: `mail_store_each()`'s directory handle, the
    layer's 144-byte `fs_dir_t` (a 128-byte backend store sized for FatFs's `DIR`, plus 16 for
    the layer) against FatFs's 88-byte `DIR`. `mail accounts` is its one caller. The +56 is
    accepted as the layer's known cost, and the handle stays on the stack: mail has rework
    planned. Once #1229 is merged, the baseline is 4,832. Because the whole run's peak comes
    from other commands, it would hide the sync's own depth, so from #1197 (mail onto the
    layer) on the sync is also measured on its own: a `mem stack reset` after the sync's login,
    then the sync, and that reading is held to decision 24's 4 KB. The exception stands until
    mail's planned rework revisits the mail step's depth.
    **Retired 2026-12-14** (the user's, after §9.4's validation): one reading of the mail step
    ranged 4,888 to 5,640 on dev-1 with the same image, so "no rise" on one reading measured
    interrupt timing. The mail step joins §9.4's once-a-phase worst-case check (6 KB) and has
    no baseline of its own; the rerun rule and the sync's own 4 KB go with it. `mem stack sync`
    and `mail-test.py --sync-stack` stay, as tools for reading the sync's own depth.
28. **The layer gives the backend's case fold for names: `fs_name_fold()`** (§4.1). One
    character's fold as the mounted backend compares names, through a backend op; over FatFs
    exactly what callers did, `c > 0xffff ? c : ff_wtoupper(c)`, so names compare as before on
    the board and on the host. `mail/folder.c` (`mail_folder_same()`) and `glob_fs.c` (the
    shell's patterns) call it instead of `ff_wtoupper()`: the fold was their last reason to
    include `ff.h`, and phase 2 is done when nothing outside `src/fs` does (§8, #1198). It is
    the seam until phase 4, which makes names case-sensitive on ext4 and deletes the folding
    code with this call (§6); a case-sensitive backend gives each character unchanged.

On phase 3's plan (2026-12-14), each on the recommendation put to the user:

29. **A long removal runs in the background** (§4.6 rule 5). Over ext4, `fs_remove()` of a
    large file moves it into a hidden removal directory and returns; the main loop's card
    poll truncates it in 1 MB steps, a checkpoint after each, until it is gone. Callers don't
    change, and the file a replace displaces (§5.2, 3) goes the same way. Free space comes
    back over the following passes, and the mount's staging sweep finishes what a reset
    interrupted.
30. **dev-1 in short slots for phase 3**: the Pico 2 W's stack check (§9.4), its 8-block
    SRAM cache, and ext4 over an encrypted card. Its card is reformatted as needed, and clean
    main with an exFAT card goes back on after. (Corrected the same day: the bounce of §5.3
    happens only for buffers in PSRAM, which the Pico 2 W lacks; an encrypted card on dev-3
    covers it, #1273.)
31. **tar's words for a skipped link:** "link skipped (SOS makes no links)", on both backends
    (§4.7).
32. **After an error inside a transaction, the card goes read-only until the next mount**
    (reworded the same day: first a drop and an automatic remount, then, after a look at prior
    art, read-only as Linux's jbd2 and ext4 do). Patch 2 is narrowed to the journal's asserts
    that an allocation failure can reach (§5.2), which would reset the board before anything
    else could act, plus recovery reporting a block it couldn't replay instead of skipping it.
    A by-hand sweep (`tests/test_ext4_nomem.c`) that failed each of H1's allocations in turn
    found about 500 of 19,832 cases that ended with a damaged volume after a normal unmount, or
    with an error other than `ENOMEM`; they have not been traced, and are not patched one by
    one. Instead, after an allocation failure during a call that writes (known from the
    backend's own allocation hook, not from lwext4's return code, which is sometimes another
    error), a failed commit, or a journal error:
    - **Writes fail** with `FS_ROFS`, "the card is read-only after an error: sd unmount, then
      sd mount" (the user's words), until the next mount. The call that met the error returns
      `FS_NOMEM` or its own error; the transaction in flight is lost. Since calls share a
      transaction (§16), that is the whole open group: a rename or another change that had
      returned `FS_OK` and wasn't committed yet is gone after the next mount, as after a power
      cut at that moment. A write refused because the card is damaged does the same. What was
      there at the last commit or `sync` stays.
    - **Reads go on**, as on Linux. Until a read needs room in the cache, it may see the failed
      transaction's changes, which are in the cache and won't be on the card after the next
      mount. Amended 2026-12-14 (the user): **the first time a read needs room in the cache
      while read-only, the failed transaction's blocks are dropped**, unwritten, so that reads
      keep working and from then on see the card. Since a failed call can leave a changed block
      clean as well as dirty (one that couldn't join its transaction, for one), the whole cache
      goes: the blocks not in use at once, the rest when let go. If that first read was inside the
      call that met the error, which can go on changing blocks after it, the next read that
      needs room after the call empties the cache again. Before, lwext4 made room only
      by writing a dirty block home, so reads failed with `FS_ROFS` once the cache held only
      dirty blocks (7 of 8 after a failed mkdir). Nothing is dropped without that pressure. The
      backend says it happened (`fs_ext4_drained()`) and counts the dirty blocks dropped
      (`fs_ext4_dropped()`), and the card's code writes a log line then (§4.6, rule 6: the
      layer counts, core 0 reports), with #1271.
    - **Nothing more is written:** no commit, no flush, and at unmount no journal stop (§5.5),
      so the needs-recovery flag stays set and the next mount replays the log; patch 2's stop
      would keep the flag in any case. H1's cuts suggest the
      journal recovers from that state; #1267's host test checks it on cases drawn from the
      sweep's failures.
    - **The way out** is `sd unmount` then `sd mount`, a card change or a reset. `sd info` and
      one log line say why the card is read-only.
33. **Two of Linux's measures, so that such errors are rare** (2026-12-14, after the same look
    at prior art). jbd2 lets a transaction fail for memory only at its start, and allocates
    what a commit or a flush needs so that it can't fail (`__GFP_NOFAIL`). Here:
    - **The flush's block buffer is allocated once, when the journal starts,** and kept until
      it stops (patch 2), instead of at every flush.
    - **The budget refuses at the start of a transaction, not in the middle of it:** at
      each transaction's start (a hook in lwext4's transaction start, patch 2, since one call
      can run several transactions, a long truncation for one) the budget must leave a
      reserve, the most one transaction has been measured to need, or the transaction is
      refused with `ENOMEM` before anything changes. Inside it, allocations may use the
      reserve. The first transaction of a call refused that way is `FS_NOMEM` with the card
      still writable; a later one leaves the call's work part done, which is a failure inside
      the call (decision 32). #1267 measures the reserve.
      What only saves a read is given back before anything is refused (`ext4_cache_trim()`):
      the allocator makes a request the budget would refuse again once after dropping the
      cache's clean blocks (`ext4_mem_reclaim`), and the start of a call asks for the reserve
      after the same and after the blocks committed groups left waiting for their checkpoint,
      which the trim writes to their places first (`room_for()`). The allocator writes nothing:
      it can be inside a commit or the journal's walk of a transaction's records, and a write
      there ends buffers the walk holds. For the same reason no write-trim and no shake runs
      while the journal walks (a flush of a transaction, the checkpoint's purge). What stays is lwext4's idle floor (4 KB on the host) and what a
      call changes. The reserve is 48 KB: a `mkdir` four directories deep dirties eight blocks and
      its commit takes three more, 44 KB measured (`--reserve`), and the permissions soak on dev-1
      on 2026-12-20, at the old 24 KB, went read-only when a group's commit found no room for
      its journal block. Below 44 KB the soak mix still goes read-only on the host (7 of 20
      seeds at 40 KB, none at 44).
      *Changed 2026-12-22:* the reserve goes by the kind of call. With 48 KB of the Pico 2 W's
      64 for every call, a group could never leave the next call enough, so each call was
      committed by itself: grouping (§16) was off there in all but name, and a 1 MB `cp` on
      dev-1 ran at 91 KB/s, the speed with grouping off. And 48 KB was less than some calls
      need, found on the host: a `mkdir` in a full directory five deep (53 KB), a create that
      splits the index of a directory of 5,400 long names (53 to 57), the delete of a file
      spread over five block groups (48.5). A call that joins now asks for 58 KB, but an `rmdir` for 48
      (it holds two blocks before it asks), a write of up to 8 KB for 44 (43 to 44
      measured, on a full card with its free blocks scattered) and a mode, owner or time for 24 (13 measured), so a
      file's writes share commits. A create or a delete on the Pico 2 W was still committed apart
      from the group before it, until 2026-12-30 (below). These figures are from cards of one group-descriptor block (up to
      16 GB): on a larger one a call that takes blocks far apart changes more of them.
      *Changed 2026-12-24 (#1537):* a write of any length asks for 44 KB, and again before each
      block it allocates. On a card whose free blocks are scattered every block of a file changes
      another group's bitmap and, over 16 GB, another block of descriptors, so the length of a
      write doesn't bound what it changes: in the Pico 2 W's 64 KB a 64 KB write could leave the
      card read-only, and so could a 4 KB one at the extent that gives the file's tree a
      second level. Measured to the end of the commit, a block takes up to 22 KB, and one for which the
      tree grows by one or two blocks 31 or 44; it asks for 24, and 12 more for each block of the
      tree. Without the room the write ends there and goes on in a transaction of its own; if that
      has no room either, it fails with "no memory", the card writable. Where the free blocks
      aren't scattered, writes of 16 to 64 KB share a commit now as short ones did. The price: a
      long write to a file whose tree is about to grow (seen at 1,019, 1,020 and 1,359 pieces)
      takes up to a commit a block, 16 times as many for 64 KB, as 4 KB writes do. It stays so
      while the new blocks join the file's last piece, since those add no entry to the tree.
      *Changed 2026-12-24 (#1536, #1544):* a write asks for 24 KB at its start, no longer 44, and
      its first block now asks as the further ones do: for 32 (30 measured, the inode's block and
      the first of the descriptors with it), also when the write began inside a block the file had
      already. Without that room the open group is committed and the write starts again, or goes
      on from what it has written. The 44 KB left a group 20 of the Pico 2 W's
      64, and one of four changed blocks holds 21: with four the group was committed before every
      write, with three it wasn't, so the same `cp` ran at 90 or at 310 KB/s on dev-1. What a
      write can take hasn't grown, and the soak mix at 64 KB stays writable (40 seeds).
      *Also 2026-12-22 (#1513):* freeing blocks is bounded by the block groups they lie in as well
      as by 1 MB. Each group adds its bitmap to the transaction (4.4 KB), and each 128 groups (16
      GB) a block of descriptors: a file with pieces in eight groups, or a directory of a few
      hundred names whose blocks were scattered, couldn't be removed in 64 KB, and the card went
      read-only until the next mount (nothing was lost). `ext4_fs_truncate_step()` ends a step
      before it passes four such blocks, those of the extent tree's own freed blocks counted. A
      file that takes more than one step is removed in the background (29). A step asks for 58
      KB: one block whose removal also empties two blocks of the tree, each in a group of its
      own, takes that much, and with less free the step waits. A file scattered block by block
      over a 40 GB card goes two or three blocks a step. A cut in place (`fs_truncate()`, a file
      with a second name emptied) makes its steps in the call, each a call to lwext4 of its own,
      so that a refusal between two leaves a shorter file and the card writable. An empty
      directory whose blocks take more than one step goes to the removal directory too, and is
      shortened there: from the first step on it has no index, and lwext4 refuses a name in one
      of over 64 blocks without it, so it can't stay where it was. On a full card, where the
      move has no room, its removal is `FS_NOSPC`.
      *Also 2026-12-22:* the heap is asked as well as the budget, and a block may use the heap's
      reserve (`heap_reserve()`, 64 KB and as much again for each TLS connection opening).
      - The order for a block: the PSRAM pool, SRAM above the reserve, the same after the
        cache's clean blocks are given back, then the reserve. Within a call that took from the
        reserve already the give-back comes last, so that a path or a listing isn't read again
        at each block.
      - The budget bounds what is taken: with the Pico 2 W's default of 64 KB, and the 4 KB
        held when idle, 60 KB at most within one call; a larger `ext4-budget` (`mem limit`, a
        test build's) allows more. On the Plus 2 W blocks come from the pool, and only a full
        one makes them SRAM's.
      - What came from the reserve goes back at the end of the layer's call, whatever it
        returned (`fs_leave()`, the backend's `call_done`): a group with a block from it is
        committed in the call, and the cache's blocks are dropped, those waiting for their
        checkpoint written first; on a card gone read-only, unwritten. A handshake's steps run
        between calls. The cost is a commit a call, and a cold cache at each, while the heap is
        that short.
      - A call starts only if the heap can give its reserve now, the heap's own included, in
        runs of a block's length: `FS_NOMEM` otherwise, nothing changed.
      - The commit of an open group asks for 12 KB first, since others may have used the heap
        since its last call. Refused, the group stays open and is tried again: a sync says
        `FS_NOMEM`, `fs_background()` waits another age (one log line when that begins), a call
        that doesn't join is refused (`ext4_trans_group_hook`). An unmount, and a sync before a
        reset (`fs_sync_for_reset()`), try it whatever the heap has.
      - A call's later transactions are not asked about the heap once one has changed something.
      *Changed 2026-12-24 (#1662, the user's decision): one rule for every call. Memory is refused
      only before a call has changed anything.* The reserves above were each a guess at the most a
      call takes, and a call past its guess left the card read-only: on the Pico 2 W a `mkdir`
      whose parent's block of names was full took more than the 64 KB there are.
      - What a call may take is taken from the heap at its start and held until its end
        (`ext4_mem_hold()`), so that nothing else, core 1 for one, can have it meanwhile. lwext4's
        requests are met from it, and a block it frees is held again. If the heap can't give it,
        the call is `FS_NOMEM`, nothing changed.
      - From the first change on the budget refuses nothing, the commit included. A call may then
        pass the 64 KB; at its end the cache's blocks are given back.
      - What the commit of an open group takes (12 KB) is held in the same way before it begins.
        A sync before a reset and an unmount go on without it.
      - An open group is also committed when it leaves less than 28 KB of the budget, what the
        next call needs to look its path up, in a very large directory too. On the Pico 2 W that
        is at 9 blocks at the latest; the default limit is 8.
      - The figures, for a call that puts a name into a directory (`name_hold()` looks first):

        | The name | create, rename | mkdir |
        |---|---|---|
        | fits in its block of names | the reserves above | 62 KB |
        | splits that block | 62 KB | 82 KB |
        | and the index or the extent tree grows | 76 KB | 100 KB |

        Both growing at once, or a further block of the tree: 12 KB more. Each level of the
        extent tree past the first: 8 KB more. The other calls hold their reserves, and the last step
        of a long file's removal 62 KB. While the heap has less, a removal in the background waits.
      - Measured on the host on a 60 GB card with every new block in another block group, with
        the 4 KB held before: 61,500 bytes, 88,100, 78,200 and 97,000, up to 24,000 names of 250
        bytes in one directory. **lwext4's new peak is 97 KB**, 33 over the budget, within a
        `mkdir` in a directory of thousands of long names; in smaller ones it is 88 KB.
      - The price: a `mkdir` that splits needs 82 KB of free heap, more than the heap's reserve
        alone (64 KB), and is refused with less. So is what makes a very large directory grow. The
        others still fit in the reserve. A `mkdir` that splits nothing asks for 62 KB, 4 more than
        before; so does a create in a directory without an index, which another system can make, when
        its first four blocks are full.
      - Such a directory of one block gets its index when that block is full. Measured the same way:
        a `mkdir` that does it takes 83,624 bytes, a create 61,464 and a move 57,032. The calls hold
        what they do for an index that grows.
      - The sort of a split asked for 5.5 KB in one piece on the host, which no held block could
        meet; it asks for one block now.
      *Changed 2026-12-30 (the user: both boards commit alike):* a create, a delete, a `mkdir` or a
      rename joins an open group that leaves 28 KB of the budget, not 58. The 58 KB stay what the
      heap holds for the call before it starts, so nothing fails for memory inside it; the budget
      only says whether the group is committed first. Such a call can pass the budget: the group
      keeps up to 36 KB, and the call takes up to what is held for it (58 KB, more where an index
      splits or a large directory grows). On the host with the Pico 2 W's memory, 200 files of 1 KB took 2
      commits each to unpack and 1 to remove, and take 0.07 and 0.32; the soak mix's peak went
      from 48.2 to 52.6 KB.
34. **A transaction abandoned partway makes the card read-only, whatever the cause**
    (2026-12-14, the user, one question at a time). Two more causes join decision 32's:
    - **Damage found inside a call that writes** (§7), as Linux does with errors=remount-ro.
    - **A failed write of a checkpointed block to its home.** lwext4 counted it as written,
      moved the log's start past its transaction and freed it, so the update was lost for good
      after the next reset. Now the journal keeps the error and the copy, the card goes
      read-only, and the next mount replays the block (patch 2, #1266).


On grouping writes (2026-12-15, #1324), one at a time, each put to the user with the measured
effect of its values (§16):

35. **Calls may share one transaction** ("a group"). lwext4 ran one journal transaction per
    call, 11 card writes and about 60 ms each on dev-3 whatever the call's size. The promise
    that goes with it: a write is on the card once it is synced, or within the group's limits
    (decisions 37 to 39). First accepted with "once its file is closed or synced"; the close
    went the same day (decision 36). Write-back stays off (decision 12).
36. **One mode setting with three values:** off (one transaction per call, as before);
    grouped, closes commit; grouped, closes don't commit. The default on both boards is
    grouped, closes don't commit (the user's choice, against the recommendation of closes
    commit): 200 files of 4 KB took 12 to 13 s over SFTP on dev-3 against 39 to 48 s with
    closes committing, and 30 s on exFAT. A close alone then promises nothing.
37. **A group's size: 256 KB on both boards,** settable from 16 KB to 4 MB. 4 KB appends:
    63 KB/s off, 757 KB/s at 256 KB, 880 KB/s at 1 MB on dev-3. Size costs no memory (file
    data goes straight to the card) and no latency.
38. **A group's age: 1 s on both boards,** settable from 100 ms to 30 s. It matters to writers
    that never sync; the long writers sync once a second already (`files_sync_if_due()`).
39. **The blocks a group may hold: 16 on the Plus 2 W, 8 on the Pico 2 W,** settable from 4 to
    64. Below 4 every call commits. No workload measured held more than 10. The Pico 2 W's
    value is from host runs with its cache and budget (peak 47 KB of the 64 KB, no
    allocation refused) and is confirmed on dev-1 before the change merges.
40. **A sync always commits, and there is a `sync` command.** `fs_sync()` on any handle
    commits the whole group; `sync` does it with no handle, from any session. Neither is a
    setting.
41. **Deletes, `mkdir`, `rmdir` and plain renames join a group,** on the condition that a cut
    test through the layer passes, which it does with one rule: **a group that holds freed
    blocks is committed before any call that may allocate.** Without it the test failed (379
    of 726 cuts): a later file was given the blocks a delete had freed before the group
    committed, and since file data goes straight to the card, a reset showed that data in the
    file not yet deleted, and once in a directory (`e2fsck` exit 12). A rename no longer
    commits first: a rename and the file it names commit together, so a reset leaves the old
    state or the whole new file.
42. **The settings live in the board's configuration** (the sealed record in flash): the
    mode, the size, the age and the block limit. Nothing is stored on the card: the
    superblock's mount-options field is Linux's namespace, and cards stay with their boards
    (decision 7).
43. **`poweroff` gets the board ready to lose power.** It flushes the logs, commits, waits up
    to 10 s for open files to end, unmounts the card and says it is safe; if files are still
    open after that it refuses and leaves the card mounted, with everything written so far
    committed. `sd mount` or `reboot` undoes it. Any session may run it, as `reboot`.
    `poweroff --halt` then halts the board until a reset or a power cycle, and is the serial
    console's only.
44. **The journal superblock is not written when it would not change** (§5.2, 9): one card
    write less per commit, and half the writes to the block every commit rewrites. The card's
    contents are the same at every instant with and without it.
45. **A failed background commit is reported as any failed transaction is** (decisions 32 and
    34: read-only until the next mount, the log line, `sd info`), plus one log line saying how
    many KB of written data were not saved. Which files they were is not tracked. `sync` gives
    the failure to whoever ran it, and `poweroff` does not say safe.
46. **No SFTP `fsync` request and no Lua `sos.sync()` in this change.** wolfSSH's SFTP server
    handles no extended requests; `sync` in a session and the 1 s limit cover both until
    something needs more.

On phase 3's validation (2026-12-16):

47. **The soak waits for the switch and the PSRAM work** (2026-12-16). Phase 3's validation
    on the boards (§9.5) ends without the 8-hour soak of §15: the user has tested ext4 in use,
    expects more changes to the write path and the memory layout first, and wants the soak run
    once, overnight, on the code as it will stay: after phase 4 has removed FatFs and after
    the PSRAM work ([psram.md](psram.md)). The soak's plan stands as §15 has it, with one
    change that grouping brings: a file counts as finished once it is synced or older than
    the group's age, not at its close (decision 36).
    *Later:* it ran on 2026-12-19, after both, and passed (§9.7).
48. **The health check's `sd-check` row keeps its words over ext4 until the on-board check
    exists** (2026-12-16): SKIP, `not checked: not in the ext4 build yet`, as `sd check fix`
    says it isn't implemented yet (§7). It doesn't repeat `sd check`'s report of the mount's
    state meanwhile. With the check built (2026-12-22, the user's choice) it
    gives the last `sd check`'s result since boot, or that there was none ([card-jobs.md](card-jobs.md)
    §8).
49. **Read-ahead is on under ext4** (2026-12-16, #1333), of §9.5's choices: on, the readers
    of small pieces changed to read a block at a time, a buffer per handle in the layer, or
    nothing. `readahead.c` stays after phase 4, with its 4 KB of the files' heap while a card is
    mounted, which the FatFs build already spends. Only reads of one sector of a mounted card go
    through it; a read of more goes straight to the card, as deep on core 0's stack as before.
    It covers every reader of small pieces in sequence without their being found one by one; a
    reader that wants more than it gives (`cat`, with its 512-byte buffer) can still be given a
    block-sized buffer later. *Since #1411* `cat` has one: it reads a block at a time, or 512
    bytes when there is no room for the block above the heap's reserve.

On phase 4's plan (§17, 2026-12-16):

50. **Phase 4 doesn't wait for dev-1.** Steps 1 to 9 land with dev-3's runs. dev-1's switch,
    with the Pico 2 W's half of the stack check, is step 10, done when the board is back and
    after its upload fault (#1334) is fixed: from then on that board has no FatFs image to go
    back to. The other way was to hold step 5, the first with no way back, until dev-1 had run
    the default ext4 image. dev-1 has already run the ext4 build through the suite and the
    stack check (§9.5), and until its switch it keeps its own FatFs image and exFAT card. The
    cost: the Pico 2 W's part of steps 5 to 9 is checked on the host and by CI's builds alone
    until then. *Later (2026-12-18):* the user gave permission to move dev-1 to ext4 and run the
    tests with #1334 still open, after calibrating dev-1 themselves to get ext4 working on it:
    §9.6. The fault remains on the board
    (16 of 24 uploads failed in §9.6's run) and is tracked by #1334 alone.
51. **The in-memory backend stays and takes ext4's rules.** `fs_mem.c` remains the fast card
    most host tests use, changed to behave as `fs_ext4.c` does and held to it by the
    differential test (§17, step 2). The other way was to delete it and run every test on an
    ext4 RAM disk through `tests/fs_mem_ext4.c`: one behaviour less to keep true, against a
    96 MB image copied back and an `e2fsck` at every reset (the layer's own ext4 test has
    taken 407 s on a slow CI runner) and lwext4 in every such test's build. The suites that have an ext4 run keep
    it, and step 2 adds more.
52. **Phase 1's `ext4` command goes in step 5**, with `SOS_EXT4_TEST`, `ext4_test_board.c`,
    its manual page and its hold on the card (`sdcard_ext4_test_*`; card jobs have their own,
    `sdcard_hold_*`). Its figures are in §9.2 and lwext4's host tests stay. The build already
    refuses it together with the ext4 backend, since it holds the card that backend mounts,
    and none of CI's configurations builds it: kept, it would have to be rewritten to share
    the card with the mount. Lost with it: `ext4 set` (a cache size, a budget or write-back
    tried without a rebuild) and `ext4 raw` (the card path timed with no file system); a later
    measurement that wants one adds it as a setting of the backend.
53. **Ordinary readers give way to root, the system and the file's owner** (§4.3; 2026-12-24). A user who
    keeps a file open to read doesn't stop its owner or root from changing it. The reader gets
    `FS_REVOKED` and can open the file again.

Earlier (2026-12-10): lwext4 is the card's file system for the user model; the configuration in
flash stays the sealed record, not littlefs.

## 13. Questions for the user

None open: phase 3's plan's questions are decisions §12, 29 to 34, the grouping's are 35
to 46, the validation's are 47 (when the soak runs; it ran, §9.7), 48 (the health check's row) and
49 (read-ahead), and phase 4's plan's are 50 (not waiting for dev-1), 51 (the in-memory
backend) and 52 (phase 1's `ext4` command).

## 14. Risks

- **lwext4's correctness.** Six quiet years, then one contributor's burst of fixes: the 2026
  work fixed real power-loss and corruption bugs, which says both that it is cared for and that
  such bugs were there. Phase 1's cut tests and fuzzer are the answer, and its stop conditions
  the way out. Until phase 4, FatFs still works.
- **A hostile or damaged card reaching memory.** H2 before any board trusts lwext4 with a card
  it didn't format; §5.5's shape check narrows the code such a card can reach, and stops
  nothing inside the shape it accepts.
- **Memory on the Pico 2 W.** If 4 KB blocks don't fit, 1 KB blocks cost groups and speed, and
  only that board has to take them (decision §12, 7). §9.1 puts 1 KB blocks at about 20 KB at
  peak, so "neither fits" (ext4 on the Plus 2 W only, two file systems for good) looks
  unlikely; E3 on the board confirms.
- **Memory that depends on patch 7.** Without removal in steps, one call can hold 80 to
  135 KB (§9.1). Until the patch is in and measured, the hook's budget is what stops it, with
  `FS_NOMEM` at a transaction's start (decision §12, 33), or inside one with the transaction
  lost and the card read-only until the next mount (decision §12, 32). Decision 29's
  background removal steps must stay under the budget, so a step is refused at its start
  rather than failing inside; a step refused again and again backs off and is logged once,
  not retried on every pass of the card poll.
- **The migration's size.** 650 call sites, mail a third of them. The layer over FatFs changes
  no behaviour, so it can go module by module with the suite as the check; it is also the part
  the user model needs whatever lies under it.
- **No repair for encrypted cards** (§7). A bug in lwext4 or a fault the journal doesn't cover
  costs the card's contents. Mail syncs again; `/var/conf` and what users keep on the card
  don't.
- **Main-loop stalls at mount** after an unclean stop (E2), bounded by the journal's size.
- **Carrying patches** against an upstream that is moving: each one offered upstream, the list
  kept short and in one file.

## 15. Phase 3 plan (2026-12-14)

§8's item 3 as issues, each one pull request or a few. Host work comes first. The board work
waits for the ext4 image (#1271, #1272).

| Order | Issue | What |
|---|---|---|
| 1 | #1266 | §5.2's patches 2, 4 and 5 (the journal's errors returned instead of asserts, and its lost checkpoint writes, decisions 32 to 34; the time hook; the hash seed), and the accessors the backend needs (below) |
| 2 | #1267 | The backend, `src/fs/fs_ext4.c`, with the layer's tests over an ext4 RAM disk |
| 3 | #1268 | The callers' tests on both backends; the differential test |
| 4 | #1269 | `tar x` dates directories after its last entry (§4.4); tar's words for a link |
| 5 | #1270 | Lua's held files compare the time, size and generation as well as the inode (§4.1) |
| 6 | #1271 | The firmware's ext4 build (`SOS_FS_EXT4`): the glue, memory, mount, `sd check` and `sd info` |
| 7 | #1272 | `sd format` makes ext4 (§5.6) |
| 8 | #1273 | The boards: the suite, the end-of-phase stack check, `readahead.c`, the soak (moved to #1329, decision 47) |

4 and 5 can be written after 2; their ext4 cases run once 3 has the callers' tests on both
backends.

**Choices inside the design, made here:**

- **The directory handle's backend store (`FS_DIR_STORE`) stays 128 bytes** (*since phase 4, step
  7 (#1414):* 24 bytes, the ext4 backend's cursor exactly, with FatFs's `DIR` gone). lwext4's
  `ext4_dir` is about 300 bytes (it holds a whole entry), and a bigger store would add to every
  listing's stack, `mail_store_each()`'s among them (the mail step, the closest to §9.4's 6 KB).
  The backend keeps its own cursor (the directory's inode, generation and offset) and reads one
  entry at a time into the caller's `fs_stat_t`. lwext4's public calls can't do that, nor give an
  inode's generation (for keys and `fs_file_id()`), so one more patch joins §5.2's list in
  #1266: accessors for the mount's file system, an inode's generation, and the next entry at
  a directory offset into the caller's buffer. Recorded in `SOS-CHANGES.md` like the rest.
- **Listings in hash order** (the user's choice, 2026-12-15; this replaces the offset cursor
  above). The callers' twins found that a listing open while files were made in its directory
  gave some names twice: a creation that splits an index leaf moves half its entries to a new
  block at the end, which a cursor by offset meets again (19 repeats in 1,200 creations on the
  host). Linux lists an indexed directory in hash order for this reason. So does the backend now:
  its cursor is the key of the last entry given (major hash, minor hash, inode), and each
  `fs_readdir()` asks lwext4 for the smallest key after it (`ext4_dir_entry_after()`, a patch:
  it walks the index from the cursor's leaf and stops once the next leaf starts past the best
  found; a directory without an index, one block on SOS's volumes, is scanned whole). A key
  doesn't change when its entry moves, so every entry there when the listing began is given
  once; one made during it may or may not be. `fs_dir_tell()` and `fs_dir_seek()` give and take
  the key, 64 bits, and Lua's listing place (`script_req.place`, `script_ans.place`) is 64 bits with it. Over ext4 a
  listing's order is the hash's, not creation order: `ls` keeps the directory's order in
  phase 3 (the user's choice, the same day), so its output looks shuffled over ext4. Each step
  hashed the names of a leaf (about 100 at 4 KB); its cost on the board was measured in #1273
  (§9.5). *Since #1335:* lwext4 remembers the next 64 keys of the leaf last read, so a leaf's
  names are hashed once for that many entries (`lib/lwext4/SOS-CHANGES.md`), and
  `fs_readdir_name()` gives an entry's name and kind without reading its inode: the shell's
  patterns, running by name and `man` use it.
   Two limits, both accepted: after a seek, entries whose 64-bit hashes tie are passed over but
   the first (Linux's cookie has the same limit; it takes a 63-bit collision); and a directory
   whose index lwext4 found damaged and cleared is scanned whole at every step (up to 64
   blocks), slow but only on a damaged volume, which `sd check` is for.
- **The table is the referee over ext4** (`own_lock` false, §4.3). The layer then looks a path
  up (`key_of()`) before each open, remove and rename (both names) while files are open. On
  `fs_mem` that takes `test_tar`'s lookups from 124 (its bound is 132) to 244. #1268 measures
  it over ext4; either the layer looks up less, or the bound follows the figure. The log
  readers' rule is already the layer's (`fs_table_yield()`); over ext4 nothing else keeps it.
- **Names.** (As of phase 2; since #1426 only a path that isn't absolute is refused.) The ext4
  backend is case-sensitive (`name_fold` NULL). The path refusals of
  decision 25 (`:`, control characters) and the rest FatFs makes (relative paths, `"*<>?|`) are
  in the FatFs and memory backends today; #1267 moves them into `fs.c`, so that every backend
  refuses alike. `\` stays a separator, as in both backends now, until phase 4 (§6); the ext4
  backend reads it the same way. Phase 4 also drops `"*<>?|` from the refusals, which only FAT
  needed (§6). `path_name_check()` still refuses a name from an archive, a mail or a download
  that ends in a space or a dot. The shell and SFTP pass names to the layer, so over ext4 such a
  name is kept as typed, where FatFs trimmed it: what phase 4 makes the rule (§6). The
  differential test draws names neither rule touches. Protected paths still match without case
  or trailing dots, which only protects more.
- **The background removal and the replace (decision 29), #1267's second pull request.** The
  removal directory is the backend's own, `/.removing` in the root (the user's choice,
  2026-12-14), not among the staging directories: the staging sweep empties those, and the layer
  doesn't know the card's layout. It is left out of the root's listing, and every path into it
  is `FS_ACCES`. A file goes there when its blocks reach past one truncation step (1 MB) and it
  has no other name; a shorter one, or one with another name, is removed in the call. The steps
  run from a layer call, `fs_background()`, one 1 MB cut a call, which the card poll makes
  (#1271); every mount looks in the directory again, which is how a reset's leftovers are
  finished (in place of the staging sweep). A step refused backs off, 2 calls doubling to 64, and
  `fs_ext4_removal_refused()` counts refusals in a row for #1271's log line. Space waiting there
  isn't free: a write may say `FS_NOSPC` until the steps run. On a full card the rename can't
  take a name there (`ext4_room_to_add()`), so the file is removed in the call, as before; a
  replace there is `FS_NOSPC`, since both of its names need room. A file whose flags forbid
  cutting it (append-only, immutable: another system's) is never queued, and lwext4 refuses its
  removal as before; one that gets such a flag after it was queued is passed over, so one entry
  can't hold up the rest. Any other step failure but memory, the card or room, and blocks
  still there past where a step cut, are damage: the card goes read-only (decision 34). Blocks past a
  file's size, which another system preallocated, are cut like the others.
  A non-directory named `/.removing` is damage likewise (SOS formats its cards). A replace is
  `FS_OK` once its rename commits, whatever removing a short displaced file then meets.
  `fs_rename()`'s `FS_RENAME_REPLACE` replaces a file through `ext4_frename_replace()`, and the
  file it displaces goes the same way; FatFs and `fs_mem` say `FS_INVAL`. No caller uses the
  replace yet (`stage.c` as it is until the replace passes the cut tests, §2). *Since phase 4
  (step 8, #1417):* `stage.c` replaces with it, and FatFs is gone.
- **Emptying a long file** (#1297, the user's choice, 2026-12-14): decision 29 bounds a removal
  but not an `FS_O_TRUNC` open, which lwext4 cuts in the call (about 40 ms a megabyte). An
  emptying open of a file of one name whose blocks reach past a step makes a new empty file in
  `/.removing` with the old one's mode, owner and modification time, and renames it over the
  old in one transaction (`ext4_frename_replace()`), which sends the old to the background.
  Each of its transactions is a call of its own, so a refusal leaves the file as it was. The
  file's identity changes; the layer's table follows the open's key; the directory's time
  moves, as for any rename. A file with a second name (the swap would leave the other name on
  the old contents), flags that keep it from being cut, or on a full card is cut in the call,
  as before. `fs_truncate()` keeps the identity, so a cut that would free more than a
  step is `FS_INVAL`; only SFTP's setstat size could ask for one.
- **`FS_NOTDIR`.** FatFs and `fs_mem` say `FS_NOPATH` for a file on the way; ext4 says
  `FS_NOTDIR`, whose words (`not a directory`) the layer already has (#1253, #1255). Callers
  that act on `FS_NOPATH` (cron, the certificate store, mail, the shell's patterns, `sums.c`)
  are checked in #1268 and treat the two alike where they mean "the place isn't there". The
  differential test counts them as one.
- **After an error inside a transaction, read-only until the next mount** (decision §12,
  32), also after damage found in a writing call (decision §12, 34): #1267. The budget
  refusing at each transaction's start (decision §12, 33): its hook in lwext4 in #1266, the
  budget in #1267. The flush buffer allocated at the journal's start, and a failed checkpoint
  write kept for recovery (decision §12, 34): #1266.
- **Memory under a tag of its own** (§5.4): lwext4's allocations get a new heap tag, not
  `HEAP_FILES`, so `mem` shows the file system apart from the commands' buffers.
- **"The suite"** in "done when": the host tests with the ext4 variants, and on the board the
  tests #1273 lists (smoke, mail, SFTP, `tar x`, Lua, the log's readers).
- **The soak:** 8 hours on dev-3 of a repeating load with an `sd fault` reset every 30
  minutes, every finished file read back after each recovery (#1273). Not run in phase 3:
  it followed phase 4 and the PSRAM work (decision §12, 47; #1329). It ran on 2026-12-19
  and passed: §9.7.
- **Stack** (§9.4): during the phase, static depth only: `tools/stack-depth.py` on lwext4's
  deepest entry points (a journal commit, an extent-tree split), in the pull request that adds
  the path. No pull request is measured on the boards unless it puts a large buffer on core
  0's stack or adds a deep path; then floors are compared, main's and the PR's alternating, 5
  runs each. At the end of the phase (#1273), one worst-case check over lwext4, the mail step
  included: the floor (the minimum of 5 no-traffic runs) plus the deepest interrupt chain from
  10 traced full-traffic runs, held to 6 KB (6,144 bytes).

**Put to the user and decided (2026-12-14):** decisions §12, 29 to 34.

**Not in phase 3:** the switch (phase 4: FatFs, the checker, the directory tables and the
folding go), an on-board checker (§7; later a core 1 job), PSRAM phase 4. The Linux check by
hand of §9.2 is the user's.

## 16. Write grouping (2026-12-15, #1324)

Phase 3's A/B on dev-3 (Plus 2 W, encrypted card) found writes over ext4 several times slower
than exFAT's. The cause, measured on the host and on dev-3 with the same counts: lwext4 runs
one journal transaction per call, and a transaction is 11 card writes whatever the call's
size: 5 to the log, 2 of the journal's superblock, 3 home (group descriptors, block bitmap,
inode table) and 1 of data. A 4 KB append writes 38 KB and starts 8 write commands, about
60 ms. The decisions are §12, 35 to 46. This section is the design they make, as implemented;
the figures under Measured say which are the prototype's and which the implementation's.

**The group.** The backend holds one transaction open across calls and commits it at a limit
(§5.2, 8). File data never waits: lwext4 sends whole blocks of file data to the card inside
the call. What a group holds back is the bookkeeping the calls changed (bitmaps, group
descriptors, the inode table, directory and extent blocks), which stays in the cache until
the commit.

**What joins:** `fs_write()`; an open that makes a file; a time stamp (a close's, with the
mode when the close gives one, `fs_close_as()`; and `fs_set_times()`); `fs_remove()` of an
empty directory, or of a file short enough to go in
the call (decision 29's long ones go to the background as before); `fs_mkdir()`; a plain
`fs_rename()`; `fs_set_mode()` and `fs_set_owner()` (#1457); since 2027-01 a replace (below).
Every other writing call is a
transaction of its own as before, and commits the open group first: a truncation,
an emptying open, each step of the background removal.

**What commits a group:**

- a limit: its size, its age or its blocks (below);
- `fs_sync()` on any handle, and the `sync` command: the whole group, not one file's part.
  A sync then has the card's driver finish its write (`fs_ext4_device_t.flush`): the SD
  driver leaves a multi-block write open after its last block, and until it is closed the
  card may not have programmed what it was sent. The commits made at a limit don't ask for
  this; the next read, or write elsewhere on the card, closes it. A failure there is a write that
  failed: the driver keeps it, every write and sync after it fails, and with the first commit or
  sync the card is read-only;
- a close of a handle opened for writing, in the mode where closes commit;
- a call that doesn't join;
- the freed-blocks rule (below);
- the budget: a joined call asks for the reserve at its own start, as any transaction does
  (decision 33), so a group that left less than the reserve is committed before the call;
- the heap: a call that took blocks from the heap's reserve commits the group at its end
  (decision 33). A heap too short for the commit itself leaves the group open, past its age if
  need be, until there is room; an unmount and a reset don't wait for it;
- unmount, `sd unmount`, `poweroff` and `reboot`. `reboot` flushed the logs and reset 100 ms
  later; it now commits between the two.

**The promise.** A write is on the card once it is synced, or within the limits. After a
reset the card is as some commit left it: consistent, and at most the limits older than the
calls that had returned. In the default mode a close promises nothing by itself; the log
files' lines, which a close used to put on the card, follow within the age.

| Limit | Default | Range | What it bounds |
|---|---|---|---|
| Size | 256 KB | 16 KB to 4 MB | File data written into the group |
| Age | 1 s | 100 ms to 30 s | Time since the group opened |
| Blocks | 16 (Plus 2 W), 8 (Pico 2 W) | 4 to 64 | Changed bookkeeping blocks held in memory |

The size and the blocks are checked after each joined call, so one call can pass them. The
age is checked by the card poll's `fs_background()`, so a command that holds the main loop
delays it; while a group is open the poll asks to be woken at the age.

| Mode | `sd group mode` | A close of a handle opened for writing |
|---|---|---|
| Off | `off` | Each call is its own transaction, as before |
| Grouped, closes commit | `close` | Commits the group |
| Grouped, closes don't commit (default) | `sync` | Stamps a written file in the group and returns |

**Freed blocks.** A delete or an `rmdir` frees blocks inside the group. lwext4's allocator
would give them out again at once, and the new owner's data goes straight to the card, while
on the card the old owner still has them until the commit. So a group that holds frees is
committed before any call that may allocate: a write, a create, a `mkdir`, a rename. Deletes
in a row share a group, which is where their gain is; a delete followed by a write costs one
commit.

**The emptying open** (an upload over a file, `sd test`, a mail download). lwext4's open
starts no transaction for it; its truncation does. A review of the implementation, with a
random workload cut at random writes, found two faults there that the implementation's own
tests had passed. lwext4's truncation took the open group for its caller's transaction and
cut the file inside it, so the freed blocks were given out again with no commit between: the
freed-blocks fault, by another door. And once the truncation committed the group first, two
commits were made inside the open's write-back bracket, where lwext4 lost track of the second
one's checkpoint: the log's start stayed behind for the rest of the mount, and the next
recovery after a reset replayed everything since, an old extent block over newer file data
included. The second is a fault upstream. Both are fixed in lwext4
(`lib/lwext4/SOS-CHANGES.md`), each with a host test that fails without its fix.

**Renames.** A staged file (`.part`, close, rename) is safe because its data is on the card
before the commit that names it, and the commit is whole or absent: after a reset the old
state, or the whole file under its final name. The cut test holds exactly that (§10).

**Replaces** (since 2027-01; before, three commits: the open group, the replace, the old file's
removal). A replace joins the open group, which mostly holds the new file, and the group is
committed before the call returns: a replace that returned is on the card, as before. (The
commit's write doesn't stay open in the driver: the checkpoint after it writes elsewhere, and the
driver ends the one before that and asks the card how it went. What can stay open
is the checkpoint's own end, which the log still holds. The cut test takes it away.) The
old file's removal then joins the next group, as a delete does, and waits for its commit.

- *The removal isn't in the replace's transaction.* Refused there, it would take the rename with it
  and leave the card read-only. As it is, the rename stands whatever the removal meets.
- *A replace that fails after its first change* leaves the card read-only, as before, and takes the
  open group with it, as every joining call does. By default that is at most 1 s or 256 KB of
  changes that had returned, modes and owners among them; longer while a command holds the main loop
  or the heap has no room for the commit; up to 30 s and 4 MB by the settings. Nothing older goes.
- *Memory:* the commit at the end can't be refused, so the heap must hold the call's most and
  a commit's on top before the replace joins an open group. Otherwise it is a transaction of its
  own, which commits the group first or is refused with the card writable. The part for the commit
  is a margin: no case was found that needs it.
- *Card writes* of a 600-byte save over a file, counted on the host: 18 in the rename (40 before). Saves
  without a pause are two commits each, since the next create commits the removal first: 34
  writes for a whole save (42 before).

**Errors.** A failure inside a joined call abandons the group, and decisions 32 and 34 apply:
the card is read-only until the next mount. Calls earlier in the group that had returned
`FS_OK` are lost with it, which the promise allows. A commit made by the card poll has no
caller: it is reported as decision 45 says. Handles with unsynced writes get `FS_ROFS` from
their next write, sync or close (§4.4).

**The settings** are fields of the board's configuration (decision 42, config-format.md tags
30 to 33): the mode, the size, the age, the block limit. An unset field means the board's
default. `sd group` shows them with the commits since the mount; on the serial console
`sd group mode off|close|sync|default`, `size <KB>`, `age <ms>`, `blocks <n>` and
`sd group default` change them. A change is saved, logged, and applies from the next call:
no remount. `sd info` and `config` each show a line.

**The commands.**

- `sync`: commits the group; says nothing when it worked, and the error when it didn't. Any
  session. It doesn't write the log files' lines still in memory; `poweroff` and `reboot` do.
- `poweroff`: flushes the logs, commits, waits up to 10 s for open files to end (it can be
  interrupted), unmounts the card as `sd unmount` does (no quiet remount) and says it is
  safe to cut power. Still-open files after 10 s: it says what holds them and stops, the card
  mounted and committed. While `sd check`, a format or a card job has the card it is refused
  at once, with nothing unmounted. Any session. `sd mount` or `reboot` brings the card back.
  On a card that is read-only after an error the commit can't be made, and waiting changes
  nothing: it says that what the card hadn't committed is lost, unmounts it all the same, and
  ends as failed.
- `poweroff --halt`: the same, then the board stops until a reset or a power cycle: the Wi-Fi
  link down, the LED blinking five times a second, the watchdog fed. It also waits for a
  script on core 1. The serial console only. USB stays up, so `tools/flash.sh` still resets
  the board.

**What a failed commit reports** (decision 45). The card goes read-only as after any failed
transaction, and the log says once per mount how much was not saved: the KB of file data
written into the lost group and the count of its other changes (files made, removed or
renamed). `sd info` shows the card read-only and why, as after any write error.

**The journal superblock** (§5.2, 9). It records where the log starts and the sequence
expected there. lwext4 writes it at a commit ("starts at this transaction, sequence T") and
again after the checkpoint ("starts past it, sequence T+1"). With write-back off the
checkpoint follows the commit at once, so the next commit's write says what the card already
has. Counted on the host: 234 of 470 journal-superblock writes were byte for byte what the
card held with grouping off, 25 of 52 with 64 KB groups, 17 of 36 with 256 KB groups. The
patch writes only when the start, the sequence or another field has changed.

**Measured.** Card writes per call, from the prototype's host probe over `fs_ext4` on a RAM
disk with the Plus 2 W's cache (64 blocks); every run ended with a clean `e2fsck`:

| Call | Off | Default mode |
|---|---|---|
| 4 KB append | 11.00 | 1.16 |
| 32 KB write | 11.00 | 2.28 |
| Create, write 4 KB, close | 31 | 1.35 |
| The same as `.part`, then renamed | 38.85 | 1.38 |
| Delete of a 4 KB file | 16 | 0.18 |
| `mkdir` | 20 | 7.3 |
| `rmdir` | 16 | 3.3 |

With the Pico 2 W's cache and budget (8 blocks, 64 KB) a small file is 1.60, a delete 0.60,
and `mkdir` and `rmdir` gain nothing; why they don't is not looked into.

On the boards, with this change's image (test commands on, the card encrypted), the modes
switched at run time with `sd group`; every file was read back and compared. dev-3 is the
Plus 2 W, dev-1 the Pico 2 W; pairs are two passes; the exFAT column is phase 3's A/B on
dev-3:

| Test | dev-3 off | dev-3 closes commit | dev-3 default | dev-3 exFAT | dev-1 off | dev-1 default (8 blocks) | dev-1 16 blocks |
|---|---|---|---|---|---|---|---|
| `sd test`, 4 KB appends | 65 KB/s | 758 KB/s | 768, 768 KB/s | | 91 KB/s | 773 KB/s | 776 KB/s |
| SFTP 16 MB put | 84.1 s | 55.8 s | 53.1, 51.2 s | 59.9 s | 84.0 s | 59.2 s | 60.2 s |
| SFTP 200 files of 4 KB put | 43.1 s | 27.9 s | 10.9, 10.7 s | 30.0 s | 54.0 s | 34.2 s | 33.4 s |
| SFTP 200 files rm | 23.6 s | 5.3 s | 5.5, 5.5 s | 12.0 s | 64.3 s | 31.2 s | 33.5 s |
| `tar xzf`, 77 files | 20.6 s | 9.2 s | 2.39, 2.38 s | 6.8 s | 22.0 s | 13.3 s | 13.2 s |
| `rm -r` of those | 6.75 s | 0.17 s | 0.31, 0.31 s | | 12.3 s | 6.25 s | 4.96 s |
| lwext4's memory, peak | | | | | 47.2 KB | 55.9 KB | 55.9 KB |

The Pico 2 W's block limit: 16 gains nothing over 8 on dev-1 (the commits of the run are 206
and 210, the peak the same 55.9 KB of the 64 KB budget), and 4, measured on the image before
the review's fixes, was near off for small files (200 puts 60 s, `tar xzf` 21.7 s). So 8
stands. Why dev-1's small files stay three to five times slower than dev-3's with grouping on
is not looked into.

A reset in the middle (`sd fault reboot`, a test command that resets the board before its Nth
card write), on both boards: at 7 points of a copy and its sync, and at 5 points of a file
being uploaded over itself with a group open. Every time the card mounted writable (clean, or
after replaying the journal) with no error flag, what had been synced read back whole, the
file being copied was absent or whole, and the file being rewritten held only its own bytes
(all of them, or none). `sync` with nothing held commits nothing; a small write waits for it
or for the age. `poweroff` was checked on both boards (the refusals, the 10 s wait for an SFTP
transfer, the unmount, `sd mount` after it), `--halt` on dev-3.

Since 2026-12-24 a write asks for less at its start (#1536, #1544; decision 33). On dev-1 (Pico 2
W, plain 60 GB card), a throwaway image that counted and could switch the figure at run time, each
block after the first asked for as before and the first for 24 KB (32 in the change itself):

| Asked at the start | `sd test`, 1 MB in 4 KB writes | `cp` of 1.36 MB | two `cp` at once | Commits |
|---|---|---|---|---|
| 44 KB | 119, 119 KB/s | 15.2, 14.9 s | 31.5, 32.5 s | 210, 289, 651 |
| 24 KB | 1,300 KB/s | 3.3 s | 6.5 s | 5, 10, 26 |

What these don't show: the 16 MB put varies from run to run (51 to 66 s on dev-3 in the
default mode across the night's runs); nothing was run for longer than a few minutes, which
is the soak's part. The prototype's per-setting tables are in #1324.

**Done when**, and where each stands:

- the cut workloads are host tests (§10): three are, with about 11,000 cuts;
- `readonly_close_of_written_handle` holds the new promise: it has a grouped twin;
- a reset on the board in the middle of a group leaves a card that mounts, checks clean and
  has what was synced: above, both boards;
- the Pico 2 W's block limit is confirmed on dev-1 with `mem`'s figures: above;
- the suite passes on both boards in the default mode and in off: 106 or 107 of its 111
  cases pass in each mode on each board, and the rest fail the same way on the image before
  this change (dev-3): they expect an exFAT volume, a card with the time-zone bundle, the
  manual and `roots.pem` on it, and names matched without regard to case. The suite was
  taught about ext4 cards afterwards (§9.5: 112 of 112).

**Not in this change:** an SFTP `fsync` request and a Lua `sos.sync()` (decision 46); a
replace joining a group (since 2027-01 it does, above); anything for files whose removal goes to the background; the
review's random workload as a test of the suite (it found both of the emptying open's
faults; the suite has a fixed workload for each instead).

## 17. Phase 4 plan (2026-12-16)

§8's item 4 as steps, each one pull request or a few, with an issue each (#1347 to #1356, in
the table below). Its three questions are answered: decisions §12, 50 to 52.

**The goal.** ext4 is the only file system an image has. No build option chooses one, FatFs and
everything that exists only for FatFs is gone from the firmware, the tests, CI, the tools and
the documents, and both boards run on ext4 cards. *Done when:* §6's table is empty, the suite
passes on the boards with the default Release image, and §9.4's stack check has been run on it.
dev-1's part of that is the end of step 10 and may come well after the rest (decision §12, 50):
the phase's code is complete when steps 1 to 9 have landed and dev-3 has passed, and the phase
is done when dev-1 has too. *Done 2026-12-18* (§9.6).

**Where it starts** (main at 9fa03902, with the read-ahead change, decision §12, 49):

- **The ext4 build** (`SOS_FS_EXT4`) is an option, off by default. It passes the suite on both
  boards (§9.5). FatFs's code is still linked into it for `sd check`'s exFAT checker, and
  nothing mounts a card with it.
- **dev-3** (Plus 2 W) runs the ext4 build on an encrypted ext4 card, and is on the users record
  ([users.md](users.md), schema 13). It needs no format for this phase.
- **dev-1** (Pico 2 W) is away from the workstation. It was left on main as of 236d09d4 with an
  encrypted exFAT card and the configuration record from before users.
- **The validation's findings** are not this phase's work (the user, 2026-12-16): the uploads
  that fail during a large removal on the Pico 2 W (#1334), its 8-block cache (#1331), the
  cost of a listing in hash order (#1335). `tar x`'s 1970 date (#1330) has been fixed since.
  One of them ties in: dev-1's switch, in step 10, waits for the upload fault's fix (decision
  §12, 50). *Later:* it didn't (the note at 50). The soak (#1329) comes after this phase and
  the PSRAM work (decision §12, 47).

**What there is to remove**, counted on that commit:

| What | Size |
|---|---|
| `SOS_FS_EXT4` in the sources and the build | 67 lines in 19 files: 23 in `src/files/sdcard.c`, 10 in `CMakeLists.txt`, 5 in `src/shell/shell.c` |
| FatFs-only firmware code: `src/fs/fs_fat*.c`, `src/fs/fat/`, `src/files/fsck*.c`, `src/files/dirtable.c` | about 6,700 lines |
| `lib/fatfs` | 9 files, 2.3 MB |
| `lib/sdcard`'s use of FatFs's headers | 7 files include `ff.h` or `diskio.h`; three of them (`glue.c`, `f_util.c`, `my_rtc.c`) are FatFs's glue and nothing else |
| Tests that include FatFs's headers | 30 files in `tests/`; the checker's and the directory tables' tests alone are about 8,500 lines |
| Fuzzers | `fuzz_fsck`, `fuzz_fsck_exfat`, `fuzz_dirtable`, with `fat_model.h`, `fsck_image.h`, `exfat_damage.h` |
| CI's feature builds (`tools/features.sh`) | 22 configurations, 2 of them ext4 and 2 for `SOS_FEATURE_DIRTABLE` off |
| Documents and manual pages that name exFAT, FAT32 or FatFs | 47 files; sd-check.md, dir-table.md and exfat-only.md are the largest |
| Board tools that know exFAT | `smoke.py`, `smoke.d/pipes.py`, `stack-measure.py`; `dirtable-soak.py` exists only for the tables |
| Release tools that name FatFs and not lwext4 | `tools/release/deps.sh`, `licenses.sh`, `package.sh`, `source.sh`, `tools/test/release-licenses-test.sh`; THIRD_PARTY.md says no release image links lwext4 |
| What only the checker and the tables use | `src/files/namehash.c`; the heap's pressure and reclaim calls (`heap_pressure()`, `heap_reclaim()` and their forms for a pool), called from `edit`, `lua` and `tls` |

**The steps.** Host work first, as in §15. A step's board work is on dev-3; what waits for
dev-1 is step 10.

| Order | Issue | What | On dev-3 |
|---|---|---|---|
| 1 | #1347 | **The default flips.** Every image with a card is ext4 (7 of the 22 configurations have no carrier, and so no file system). The option changes its name with its sense: `SOS_FS_FATFS`, off by default, builds FatFs, because a build directory that had cached `SOS_FS_EXT4` off as the default couldn't be told from one that chose it; the sources still see `SOS_FS_EXT4`. Every configuration of `tools/features.sh` with a card builds ext4, with one FatFs configuration kept until step 5. The presets build ext4, the release ones (`release`, `minsize`, `plus2w-release`) with them. The release tools take lwext4 into the licence bundle and the dependency table, and THIRD_PARTY.md stops saying that no release image links it. docs/building.md says so | The default Release image flashed; the suite (smoke, mail-test, the validation's extra cases) |
| 2 | #1348 | **The tests leave FatFs** (below): the in-memory backend takes ext4's rules, the differential test compares it with ext4, and every behaviour test that has only a FatFs run gets an ext4 one | None |
| 3 | #1349 | **The checker goes:** `fsck*.c`, the health check's wiring to it (`fsck_check*.c`), `sd check fix`'s repair, their tests and fuzzers. `sd check` and the health row stay as §7 and decision §12, 48 have them; what `sd check` says in the FatFs configuration CI keeps until step 5, which no board runs, is settled in this step's pull request. `namehash.c` goes with this step or step 4, whichever lands second | Smoke; `sd check`; `health run card` |
| 4 | #1350 | **The directory tables and the traces go:** `dirtable*.c`, `SOS_FEATURE_DIRTABLE`, the `dirtable` memory limit, `sd dirtable`, `fsops*.c` (the removal trace, with `SOS_FSOPS_LOG` and `sd fsops`), `tools/board/dirtable-soak.py`, their tests and fuzzer. The heap's pressure and reclaim calls go with them, with the calls to them in `edit`, `lua` and `tls`: only the tables answer them. #1170, the tables' budget in PSRAM, was closed unbuilt on 2026-12-15 | Smoke; `version`'s feature line; `mem limit` |
| 5 | #1351 | **The FatFs backend and the card layer's FatFs half go:** `src/fs/fs_fat*.c`, `src/fs/fat/` (with the link-time wraps of `f_close`, the log readers, `get_fattime` and `disk_ioctl`), the `#else` side of every `SOS_FS_EXT4` in `sdcard.c`, `shell.c` and `main.c`, `sd format`'s exFAT. The option (`SOS_FS_FATFS` since step 1) goes, and the last FatFs configuration with it; so does phase 1's `ext4` command (`SOS_EXT4_TEST`, decision §12, 52), with `ext4_board.c`, which only its image builds | The suite |
| 6 | #1352 | **`lib/fatfs` goes**, and `lib/sdcard` stops needing it: `glue.c`, `f_util.c` and `my_rtc.c` are deleted from the copy, and the few names the driver takes from `diskio.h` (`STA_NOINIT` and the like) move into a header of its own, logged in `lib/sdcard/SOS-CHANGES.md`. THIRD_PARTY.md, the release tools (`tools/release/`, which stop at a tree without `lib/fatfs`), `tools/lint-fs-headers.py` and the tidy lists follow | Smoke; `sd unmount`, `sd mount`, `sd info` |
| 7 | #1353 | **The layer's FAT rules go** (§6): the case fold (`fs_name_fold()` and the backends' `name_fold`), trailing dots and spaces, `\` as a separator, FAT's refused characters, FatFs's own lock (`own_lock`), and the folding in `path.c`, `samepath.c`, `glob_fs.c`, `mail/folder.c` and tar's clash check. The "being written" rule goes too (`fs_dated()`, and what `ls`, `tar c` and their manual pages say of a file with no date): over ext4 a file has its date from the start. `fs_file_t`'s store shrinks from the 640 bytes `FIL` needed to what lwext4's handle needs | The suite; core 0's static depth before and after |
| 8 | #1354 | **`stage.c` loses its record:** the `.dst` file, `.old` and the sweep's table, now that a rename replaces its target in one transaction (§5.2, patch 3). The cut tests of §10 are the judge: a replace cut anywhere leaves the old file or the new one | Smoke; a reboot with a replace's leftovers in the staging directory |
| 9 | #1355 | **Documents, manual and tools** (below) | Smoke with the tools as changed |
| 10 | #1356 | **The boards** (below): sizes, the end-of-phase stack check, dev-1's switch | Both |

In the firmware steps 3 and 4 don't depend on each other or on 2: nothing in the FatFs backend
calls the checker, and the tables' calls are under their own option. The tests tie them: the
checker is the judge in `test_stage` and in `test_dirtable_diff`, and three of mail's FatFs
targets list `fsck.c` in their sources; and every FatFs test runs through the tables, five of
them calling the tables directly. Step 2's table (§18) found the rest of it. So the order is 1,
then all of 2, then 4, 3 and 5: once the behaviour tests have left FatFs, the three deletions
take tests of FatFs's own subject and nothing else. After step 5 nothing in the firmware can
call FatFs. Steps 7 and 8 need 5.

**Step 1 comes before any deletion** so that every feature combination CI builds (no Lua, no
mail, no card, each board) has been compiled and linked over ext4 while going back is still
one option. Today only two of the 22 configurations are ext4.

**Step 2, the tests.** The rule: no test is deleted until what it checks is either FatFs's own
subject or is checked over ext4.

- **FatFs's own subject, deleted with its code** (steps 3 to 5): `test_fsck*`,
  `test_dirtable*`, `test_fsops`, `test_freecount`, `test_fatfs_sync`, `test_cardfs`'s exFAT
  rule, `test_logreaders_cmds`'s wraps, the layer's tests run over the FatFs backend
  (`test_fs_fat.c`), and the FatFs RAM disk and helpers they share (`fsck_disk.c`,
  `fs_fat_unwrapped.c`, `fs_layer_fat_hooks.h`, `fs_fat_board_stubs.c`, `dirtable_mismatch.c`,
  `fsck_damage.*`, `fsck_faults.*`, `stubs/f_util.h`).
- **Behaviour tests whose "real file system" run is FatFs:** `test_du_fatfs`,
  `test_glob_fatfs`, `test_logfile_fat`, `test_mail_folder_fatfs`, `test_path_fatfs`,
  `test_rm_fatfs`, `test_samepath_fatfs`, `test_sftp_empty_path`, `test_sftp_setstat_fatfs`,
  `test_stage`, `test_tail_fatfs`, `test_tar_fatfs`, the FatFs runs of `test_lua_dir`,
  `test_script_held` and `test_mail_sync`, `maildir_bench`. 24 tests already have an ext4 twin
  (#1268). The step's
  first pull request is the table of these, file by file: the twin that covers it, or the
  cases that move to an ext4 RAM disk, or the cases that are FAT's rules and go with their
  rule (§18 says in which step).
- **What stays and leans on FatFs for its rules**, in the same table: `test_mail_folder`,
  `fuzz_mail_folder` and `fuzz_mail_pick` take FatFs's case fold (`fs_fold_fat.h`);
  `fuzz_mail_sync` and `fuzz_mail_push` run on the FatFs RAM disk; `fuzz_path`, `fuzz_sftp_fs`
  and the fuzzers' card (`tests/fuzz/memcard.c`, which `test_sftp_readdir_wolfssh` uses too)
  have `fat_model.h` as their oracle. The table says what each one's card and oracle become:
  §6 deletes `fat_model.h`, and a fuzzer must not lose its judge with it.
- **The in-memory backend** (`fs_mem.c`) is what most of the 286 tests run on, and it is
  written to behave as an exFAT card does through FatFs: names matched without case, 96 bytes a
  directory entry, exFAT's limits and its kind (`"exFAT"`). It takes ext4's rules as
  `fs_ext4.c` shows them, and the tests that expected exFAT's change with it.
- **The differential test** (`test_fs_diff`) compares FatFs with ext4 today. It compares the
  in-memory backend with ext4 instead, which is what keeps the first honest once FatFs is gone.

**Step 9, documents and tools.**

- **History:** exfat-only.md, sd-check.md and dir-table.md get a line at their head saying what
  replaced them and when, and are otherwise left as written.
- **Rewritten for one file system:** files.md, fs-layout.md, development.md, building.md,
  health.md's card rows, the top-level `README.md`, `src/files/README.md`, `src/fs/README.md`,
  `man sd` and the pages that mention the card's format, with the bundle built again.
  dirtable-soak.md goes with its tool (step 4). Comments in the sources that stay and still
  speak of FatFs are corrected where a step touches the file, and swept here. sd-vendor.md's step 4 is marked done.
- **This note:** §6's table emptied row by row as each step lands, the status paragraph, §8.
- **Board tools:** `smoke.py` and `stack-measure.py` expect `volume: ext4`; the smoke steps that
  branch on the file system keep their ext4 side.
- **Issues closed as done or overtaken**, each on the user's word: the phase 2 and 3 issues
  still open with their work merged (#1195, #1196, #1267, #1268, #1271, #1272, #1320), read-ahead
  (#1333), the FatFs notes (#357). Mail on the file layer (#1197) is the user's to judge.

**Step 10, the boards.** *Done 2026-12-18 (§9.6).* dev-1 had already been moved to ext4 on
another machine, so its items 1 to 3 below were done there.

- **Sizes, before and after** (the default Release image of each board, main before step 1
  against main after step 9): the image, the heap free at idle, and each heap tag FatFs's code
  had. §6 expects the image about even; the ext4 build today still carries both.
- **The end-of-phase stack check** (§9.4) on the final image: the floors and the traced `tar`
  runs under full traffic, against 6 KB. Steps 5 and 7 change frames on every file call, so
  §9.5's figures don't carry over.
- **dev-3:** nothing to move. Its card was formatted by the ext4 build with the same parameters.
- **dev-1**, when it is back and its upload fault (#1334) is fixed (decision §12, 50), in this
  order:
  1. Anything wanted from its exFAT card is copied off with the image it has (§11). No later
     image can read that card.
  2. The final image is flashed. This is also its first image with the users record: its
     trusted keys are dropped, and one is added on the console (`user add`, `key add`).
  3. `sd format`, then the manual, the time zones and the roots; the mail store syncs again.
  4. The suite, the stack check's Pico 2 W half, and the read-ahead figures §9.5 left
     unmeasured there.

**Risks.**

- **No way back on a board.** Until now a board with trouble over ext4 could be flashed with
  the FatFs build. After step 5 it can't. A FatFs image builds from `1ca7e89e` (main when
  step 5 began, 2026-12-17), or any main commit up to step 5's merge, configured with
  `-DSOS_FS_FATFS=ON`; a card formatted since would have to be formatted again.
- **The Pico 2 W's part lands unmeasured.** Steps 5 to 9 are compiled for it and tested on the
  host only until dev-1 returns. The board itself is not switched before its known fault over
  ext4 is fixed (#1334: uploads failing, and a card going read-only, during a large removal;
  decision §12, 50), and until then it keeps its FatFs image and its exFAT card. *Later
  (2026-12-18):* it was switched with the fault still open (the note at 50), and measured in
  §9.6.
- **Coverage lost with a deleted test.** Step 2's table is the guard, and it is reviewed before
  any test goes.
- **No check or repair on the board.** A card is repaired on a computer with `e2fsck`, an
  encrypted one through cryptsetup with the key `sd format` showed (§7; `man sd`, REPAIRS AND
  RECOVERY); with that key lost there is no repair path. The on-board check comes after this
  phase ([card-jobs.md](card-jobs.md), its last stage).
- **FatFs's habits that callers lean on without saying so.** `fs_gets()` already reproduces
  `f_gets()`'s line rules in the layer's own code, and the differential test exists for the
  rest; anything else found is listed in the step that finds it.

## 18. Phase 4, step 2: what becomes of each test (2026-12-16)

Step 2's table (§17, #1348): every test, helper and fuzzer that includes FatFs's headers, runs
on the FatFs RAM disk or takes FAT's rules from somewhere, with what becomes of it. Read from
the sources and `tests/CMakeLists.txt` on main at 9dac74c6; nothing here is built yet. No test
goes before this table is reviewed, and a change to a row is made here first.

The three cards a host test can run on:

- **In memory:** `src/fs/fs_mem.c` (`FS_MEM_SRC`), written as exFAT through FatFs until this
  step changes it (decision §12, 51).
- **FatFs on a RAM disk:** `tests/fsck_disk.c`, `fatfs_host` (`FS_FAT_SRC`). It goes in step 5.
- **ext4 on a RAM disk:** a test's twin (`sos_ext4_twin()`: the same source built with
  `tests/fs_mem_ext4.c` in place of `fs_mem.c`, every image given to `e2fsck`), or a test
  written for ext4 (`test_fs_ext4*.c`, `test_ext4*.c`). 24 tests have a twin.

What a case can be:

- **Covered:** the same behaviour already has a run over ext4. The FatFs run is deleted.
- **Moves:** it has none. It is rewritten over the layer and the in-memory card's hooks, and
  twinned, or put on the ext4 RAM disk where it needs what the twin can't do (cuts, free
  blocks). The FatFs run is deleted in the same pull request.
- **FAT's rule:** it checks a rule §6 removes (names matched without case, trailing dots and
  spaces, `\`, FAT's dates, FatFs's lock). It goes with the rule.
- **FatFs's own:** it tests FatFs, the checker, the tables or a link-time wrap: code that no
  ext4 image runs. Where the test's FatFs run goes in this step, the case goes with the run,
  ahead of its code, which only the `fatfs-release` build still compiles and steps 3 to 5
  delete. A case on code an ext4 image runs is never in this column, whatever it is named for.

### 18.1 Behaviour tests whose real file system is FatFs

| Test (ctest name, cases) | Covered | Moves | FAT's rule or FatFs's own | Work |
|---|---|---|---|---|
| `test_du_fatfs` (`du_fatfs`, 6) | Nothing: no other test runs `du.c` | 4 to the in-memory card and a twin, the odd-names case among them whole: the layer refuses a colon and a control character over every backend (decision §12, 25). 2 judge the card itself and go on the ext4 RAM disk: "what du says is what the card lost" needs ext4's own free space, which the twin's ledger of file bytes doesn't give, and `du_counts_an_exfat_directorys_recorded_clusters` is rewritten for what an ext4 directory keeps of the blocks it grew to | The exFAT figure of that second case | Medium |
| `test_glob_fatfs` (`glob_fatfs`, 11) | The file-where-a-directory-is-wanted check (`test_glob_fs`, twinned, 2 cases) | 7 and the hidden-name and non-ASCII checks of an eighth, into `test_glob_fs.c`. ext4 has `.` and `..` entries, which exFAT doesn't: the dot-name case is the one that matters | The fold checks; 3 cases of FatFs's own (a name too long for FatFs, two on the tables) | Small |
| `test_logfile_fat` (`logfile_fat`, 15) | The layer's rule for the log's readers (`test_fs_layer_ext4`, 8 `log_*` cases) | 6, to a new test of `logfile_fat.c` over the layer, twinned (nothing else tests `logger_line()`); the pause and resume of 2 more, with a failed open in place of a full lock table | 7 on the wraps and `logreaders_*` | Medium |
| `test_mail_folder_fatfs` (`mail_folder_fatfs`, 1) | Folders that differ by case are three folders over ext4 (`test_mail_cmd_ext4`) | | The one case: `mail_folder_same()` against FatFs's fold. Goes in step 5, with `fs_fat_fold.c` | Small |
| `test_mail_folder` (`mail_folder`, 7) | 6 cases have no file system in them and stay | | `case_collisions`, in step 5; the test stops linking `fatfs_host` | Small |
| `test_path_fatfs` (`path_fatfs`, 2) | Protected paths through the layer (`test_fs_layer_ext4`, the write checks) | | Both: every spelling FatFs resolves to a protected directory. Step 5: they need the FatFs RAM disk. `test_path.c` has five cases with FAT's rules in them, for step 7: `backslash_separates`, the two `*_fatfs_aliases` (with their "`..` stays" checks), the `/SYS./x.sh` spelling in `console_only_is_said_positively`, and the trailing dot and space in `name_check` | Small |
| `test_rm_fatfs` (`rm_fatfs`, 40) | Nothing: `test_files` (twinned) removes single files only | 36: the tree walk, its refusals and stops, `mv` and `cp` into a directory, long names, the full card. Ten of them lose a FAT-only check on the way (case and `/VAR.` spellings; the read-only attribute as the way to make an entry stay; FatFs's lock table as the leak detector) | 2 of FAT's (the lock table full, `FR_DENIED`'s causes); 2 of FatFs's own | Large |
| `test_samepath_fatfs` (`samepath_fatfs`, 6) | `fs_rename()` into itself is refused (`test_fs_layer_ext4`) | 4, without their case respellings: inside, same, apart, too long, and the refusals of `mv`, `cp` and SFTP's rename. They must move before step 7 rewrites `samepath` by inode identity, or that has no judge | The respellings; 2 of FatFs's own | Medium |
| `test_sftp_empty_path` (`sftp_empty_path`, 2) | `rmdir` and `remove` of the root fail (`test_sftp_fs_ext4`) | Three checks into that case: the entries are intact, nothing was written, the empty card | `f_unlink("/")`'s own result | Small |
| `test_sftp_setstat_fatfs` (`sftp_setstat_fatfs`, 2) | Times and truncation (`test_sftp_fs_ext4`, 4 cases; `test_sftp_setstat_wolfssh_ext4`) | 3 checks: a write after a set time stamps again at close, a time set on a directory, an extension of 70,000 bytes | The judge in FAT's dates | Small |
| `test_stage` (`stage`, 19) | The happy path, in seven twins that link `stage.c` (mail's five, `man_install`, `tz_install`) | 15 to the in-memory card and a twin, the 3 on the `.dst` and `.old` record among them: an ext4 image reads the record at every mount until step 8, which deletes those 3 with it. The 3 cut cases to the ext4 RAM disk with recorded writes, as `test_fs_ext4_cuts.c` has them: the judge becomes a mount and `e2fsck`, where it was the exFAT checker. The 1 with no file system stays as it is | | Large |
| `test_tail_fatfs` (`tail_fatfs`, 7) | Nothing: no other test runs `tail.c` but the log readers' | All 7. "Locked, tried again" becomes the layer's `FS_BUSY` | | Small to medium |
| `test_tar_fatfs` (`tar_fatfs`, 5) | Dates of files and directories, and the 254-byte name's round trip (`test_tar_ext4`) | No room for the temporary's name; the temporary already there; `-f` with a cut `.old`; a file synced just before its close keeps its date | The judges in FAT's dates, `get_fattime`'s wrap | Small |
| `test_lua_dir`, FatFs run (`lua_dir_fatfs`, 7) | All 7 (`test_lua_dir_ext4`) | | One check of a FatFs object's state | Small |
| `test_script_held`, FatFs run (`script_held_fatfs`, 25) | The 14 shared cases (`test_script_held_ext4`) | 2 into the shared cases, which carry `script_held`'s own logic and have no other run: a damaged directory raised after one reopen, a place that is no place ending the listing. 3 are a listing held while its directory grows (`entries_made_between_pages`, `a_directory_that_grows_between_pages_goes_on`, `a_directory_grown_by_another_writer_reads_on`), and none runs elsewhere as written: they are rewritten as one shared case of what holds on every card, that each entry there from the start comes once and the directory keeps its identity. The layer's side of that has a run over ext4 already (`listing_while_creating_gives_each_once` in `test_fs_ext4.c`, `a_loop_that_writes_into_its_directory` in `test_lua_dir`'s twin); `script_held`'s side has none | 6 on clusters, slots, `ffx_dir_seek()` and the tables; of the 3 rewritten, what they assert of FAT: a freed slot before the place, a raw `DIR`'s clusters, the reopen exFAT's contiguous directory forces | Small to medium |
| `test_mail_sync`, FatFs run (`mail_sync_fatfs`, 58) | 57 (`test_mail_sync_ext4`) | `the_index_through_power_cuts` (now `_even`, `_odd`, `_in_a_backfill`, `_past_an_old_idx_new`): the twin can't cut, so `fs_mem_ext4.c` gets a cut hook, or the case goes on the ext4 RAM disk. The FatFs run also judged "a swapped card isn't written" by comparing sectors, where the twin counts calls | | Medium |
| `test_logreaders_cmds` (`logreaders_cmds`, 6) | The layer's rule only | All 6 are commands holding a log file across a rotation (`cat &`, a killed `cat`, SFTP, a Lua held file, `tail -f` twice): rehosted on the in-memory card, counting open files through its hook, and twinned | The harness: `logreaders_count()`, the 8 wraps | Medium |
| `maildir_bench` (no ctest) | | | FatFs's own: it measures the tables' reads. Step 4 | None |

### 18.2 The layer's tests and FatFs's own subject

| Test (ctest names) | What becomes of it |
|---|---|
| `test_fs_layer.c` over the in-memory card (`fs_layer`) | Stays. Its exFAT expectations (the kind's name, the refused FAT32 volume) change with the in-memory card's rules |
| the same with `FS_LAYER_TEST_OWN_LOCK` (`fs_layer_own_lock`) | Step 7, with `own_lock` |
| the same over FatFs (`fs_layer_fatfs`) | Step 5 |
| the same over ext4 (`fs_layer_ext4`) | Stays. The FAT side of its 24 `ext4_rules()` branches goes in step 7 (done in step 9, with `ext4_rules()` itself). The space and volume cases, built only over the in-memory card today, stay there |
| `test_fs_fat` (`fs_fat`, 21) | Step 5. 16 cases are FatFs's backend's own. Five are the layer's behaviour, and their fates are settled here and carried out in this step's small moves: |
| `test_fs_fat`: `append_without_create` | Moves into `test_fs_layer.c`: no shared case opens a missing file to append without `FS_O_CREATE` |
| `test_fs_fat`: `directories_named_by_themselves` | Moves into `test_fs_layer.c`, in ext4's reading (`/d/..` is the root). Its `\` spelling goes in step 7 with the separator |
| `test_fs_fat`: `no_card` | Moves into `test_fs_ext4.c`'s `volume_calls`, which unmounts and asks only `fs_volume()`: the six path and space calls with nothing mounted, and a read through a handle opened before |
| `test_fs_fat`: `unmounted_under_a_handle` | Covered: `stale_after_card_change` in `test_fs_layer.c`, which `fs_layer_ext4` runs. FatFs's answer before the next mount (`FR_INVALID_OBJECT`) is its own |
| `test_fs_fat`: `close_sync_fails` | Covered: `backend_errors` (a close that fails lets go of the file; run over ext4 through the hooks) and `readonly_close_of_written_handle` in `test_fs_ext4.c` (ext4's own failing close) |
| `test_fs_diff` (`fs_diff`) | Compares the in-memory card with ext4 from this step (below) |
| `test_fsck`, `test_fsck_exfat`, `test_fsck_faults`, `test_fsck_repair`, `test_fsck_plan` (8 ctest names) | Step 3 |
| `test_fullcheck` (`fullcheck`) | Stays; its `sd-check` part is rewritten in step 3 for the row decision §12, 48 keeps |
| `test_dirtable`, `test_dirtable_diff` (4 ctest names), `test_fsops` | Step 4. `test_dirtable_diff`'s one case on FatFs's own #1083 fix moved to `test_path_fatfs` (step 5); step 3 drops the checker from its judge |
| `test_memlimit` (the `dirtable` limit), `test_tls_admit` (a memory refusal raises `heap_pressure()`), `test_lua_mem`, `test_lua_mem_psram`, `test_heaptag`, `test_heaptag_psram` (the pressure and reclaim cases) | Stay; none has a file system in it. Their cases on the limit, the pressure and the reclaim go in step 4, with the calls that only the tables answer |
| `test_timeconv` (the `timeconv_to_fat()` cases) | Stays. Those cases go in step 5 with the function, whose last caller is `fs_fat.c` |
| `test_namehash` | With `namehash.c` (step 3) |
| `test_freecount`, `test_fatfs_sync` | Step 5: the bitmap count and FatFs's sync are FatFs's own (the superblock holds ext4's count) |
| `test_cardfs` (4) | Step 5, whole: all four are the exFAT rule. ext4's shape rule is tested in `test_ext4.c` and `test_fs_ext4.c` |

**The differential test** compares the FatFs backend with the ext4 backend in one process: 200
seeds of 400 steps, the traces compared line by line. Its FatFs-only code is the start, the
clock's conversion and two stubs. It becomes the in-memory card against ext4 in the pull
request that changes the in-memory card's rules, and in that same change its pool of names,
five lower-case letters today, gains what would show a rule kept by mistake: names that differ
by case, trailing dots and spaces, `\`. The differences it allows for today (two codes merged,
a size while open, even seconds) are FatFs's and are dropped.

**Shared tests with a FAT side.** Eight test files run on the in-memory card and again as a
twin, and branch on `SOS_EXT4_TWIN_TEST` in 26 places where the two cards differ. When the
in-memory card takes ext4's rules, its side of each branch is wrong the same day, so they
change in that pull request and not in step 5 or 7:

| File (places) | The in-memory card's side today |
|---|---|
| `test_files.c` (5) | `FAT_OR_EXT4()`; "being written" for a file with no date; listings in the order made; `ls_shows_a_zero_date_over_ext4` runs on the twin only |
| `test_tar.c` (7) | `FAT_OR_EXT4()` and `card_cased()` (a name differing by case is the same file); `stamps_dirs()` (a directory's date moves with its entries); "being written"; the path's most; a failed read's words; a count of calls that differs by FatFs's lock |
| `test_sftp_fs.c` (4) | Times in 2-second steps; the date that can't be held (1970, where ext4's is 2038); what a set time leaves |
| `test_sftp_readdir_wolfssh.c` (4) | Listings compared in order, not as a set; a directory's size 0; the words for no date |
| `test_script_fs.c` (2) | An identity with no generation, and none at all while the file is empty |
| `test_mail_cmd.c` (2) | Folders that differ by case clash; the order of a listing |
| `test_man_install.c` (1) | `LS.txt` is `ls.txt` |
| `test_script_held.c` (1) | Names matched without case |

Where the in-memory card now gives ext4's answer, the FAT side and the `#ifdef` go. A branch
stays only where the two cards differ for a reason that is no rule of ext4's. As that pull
request settled it, two reasons do. The in-memory card lists in the order of its slots (the
order its entries were made in, while none is removed), not ext4's hash order. So the twin
compares listings as sets, and the in-memory run keeps the checks of order it had, which say
that `ls`, the shell's completion and SFTP's replies give a directory's entries as they come
(`test_files.c`, `test_sftp_readdir_wolfssh.c`); and one case in `test_tar.c`, which fails the
fifth read of a directory and so depends on which entry comes fifth, keeps a branch. And an
ext4 root has `lost+found` where the in-memory card starts empty: `test_files.c` keeps one
macro for the counts and lines that differ by it. The longest path is the same on both now
(511 bytes), and so is a small directory's size (two 4096-byte blocks, which the differential
test compares; past a block of entries the in-memory card's figure is only near the card's),
so those branches went.
`test_tar.c`'s count of calls differed only because the in-memory side asked for FatFs's lock,
which the same pull request stopped, so that branch went too, and `card_cased()` with it:
`test_fs_layer.c` alone still calls `fs_name_fold()`, and is edited again in step 7 when it
goes. `test_script_held.c` keeps its `LUA_TEST_FATFS` branches until its FatFs run moves (the
small moves). With FatFs's lock asked for (`test_fs_layer_own_lock`, until step 7) the
in-memory card has no replace on rename, as FatFs has none.

### 18.3 Helpers and fuzzers

| What | Who uses it | What becomes of it |
|---|---|---|
| `fsck_disk.c` (the FatFs RAM disk; it doesn't need the checker), `fs_fat_unwrapped.c`, `fs_fat_board_stubs.c`, `fs_layer_fat_hooks.h`, `stubs/f_util.h`, the libraries `fatfs_host` and `fatfs_host_plain`, both entries of `tests/msan.supp` | Every FatFs target | Step 5. `fsck_disk.c` is named like the checker's files and must not go with them in step 3. `fs_fat_board_stubs.c` stubs three of the tables' calls, which step 4 takes out of it |
| `tools/lint-fs-headers.py` and `tools/test/lint-fs-headers-test.sh` (fixtures that include `ff.h`) | `just lint` | The rule on FatFs's headers and its fixtures go in step 6 with `lib/fatfs`; the rule on lwext4's stays |
| `fsck_damage.*`, `fsck_faults.*`, `fuzz/fsck_image.h`, `fuzz/exfat_damage.h`, `corpus/fsck*`, their part of `seeds.py` | The checker's tests and fuzzers | Step 3 |
| `dirtable_mismatch.c`, the libraries `dirtable_host`, `dirtable_fuzz` and `fatfs_fuzz` (FatFs built for `fuzz_dirtable`), `corpus/dirtable` | The tables' tests and fuzzer | Step 4 |
| `fs_fold_fat.h` | `test_mail_folder`, `test_mail_folder_fatfs`, `fuzz_mail_folder`, `fuzz_mail_pick` | Step 5: `fs_fat_fold.c` goes there, and the firmware's fold is already the identity over ext4 |
| `fuzz_fsck`, `fuzz_fsck_exfat` | | Step 3. `fuzz_ext4` covers a damaged ext4 image |
| `fuzz_dirtable` | | Step 4 |
| `fuzz_mail_folder` | | Stays. Its property "the same as itself with its case swapped" becomes "the same only when the bytes are", in step 5 |
| `fuzz_mail_pick` | | Stays; it links the fold only because `folder.c` does. A link change in step 5 |
| `fuzz_mail_sync`, `fuzz_mail_push` | | Stay, on the in-memory card. They are on FatFs because they are older than it, reach the card with 45 and 8 `f_*` calls, and use the RAM disk only to format, copy and mount. The twin's card is too slow to fuzz on (an `e2fsck` and a 96 MB copy at each reset); real ext4 is `mail_sync_ext4`'s |
| `fuzz/fat_model.h`: how FatFs reads a path (both separators, the end at a control character, FAT's refused characters, trailing dots and spaces, the fold, `.` and `..` staying in place) | `fuzz_path`, `fuzz_sftp_fs`, and the fuzzers' card `fuzz/memcard.c`, which the SSH fuzzers, eleven tests of the SSH server and wolfSSH and two twins build on | Replaced by a model of how ext4 reads a path, written from `fs_ext4.c`'s rules and apart from `path.c`: `/` separates, empty names and `.` are skipped, `..` goes up, names are their bytes. The in-memory card can't be the judge, being the card under guard |

Two guards in `tests/CMakeLists.txt` leave a fuzzer out without a word when FatFs isn't there
(`if (EXISTS .../ffunicode.c)`, `if (TARGET fatfs_host)`): they go in this step, so that a
fuzzer lost with FatFs fails the build instead.

A third guard does the same to ext4: without `e2fsck` and `mkfs.ext4` on the machine
(`if (E2FSCK_EXE AND MKFS_EXT4_EXE)`) configure warns, `sos_ext4_twin()` returns without a
word, and no test over ext4 is built. While FatFs's runs were there, that machine still tested
a real file system. From this step it would test none and say every test passed, so in this
step's last pull request the missing programs stop the configure, and `docs/development.md`
names the package. CI installs it already.

### 18.4 What the table changes in §17

- **The oracle is already wrong for the default image.** Over ext4 `/home/../sys/x` is
  `/sys/x`; `fat_model.h` reads it as `/home/sys/x`. From this step the fuzzers check both
  readings, and ext4's alone from step 7, in the pull request that changes `path.c`: with the
  old oracle `/SYS/x`, unprotected on ext4, would stop the fuzzers and both wolfSSH twins.
- **The tests run the layer as the firmware no longer does.** Six files ask the in-memory card
  for FatFs's own lock (`fs_mem_own_lock(true)`, "as the firmware's backend"). ext4 has none:
  they stop asking in this step.
- **The fold's tests change before step 7.** Those over the in-memory card change in this
  step, with the card (the table in §18.2). Those over FatFs's fold change in step 5:
  `fs_fat_fold.c` goes there and `ffunicode.c` in step 6, and from step 5 `fs_name_fold()` is
  the identity in every image. Step 7 removes what is by then dead, and `test_fs_layer.c`,
  the one test that still calls it, is edited then.
- **Step 5 takes `timeconv_to_fat()`**, which §6 lists and §17's row doesn't name, with its
  cases in `test_timeconv`.
- **Step 4 needs this step's moves first.** Every FatFs test runs through the tables
  (`fatfs_host` is built with them and links `dirtable_host`), five call them directly
  (`test_glob_fatfs`, `test_rm_fatfs`, `test_samepath_fatfs`, `test_script_held`'s FatFs run,
  `maildir_bench`), and eleven tests of other things stub the tables' heap calls. With the
  behaviour tests moved, thirteen targets still link `fatfs_host` when step 4 comes: the
  checker's five test programs, which go in step 3 after it, and eight that go in step 5
  (`test_freecount`, `test_fatfs_sync`, `test_cardfs`, `test_mail_folder`,
  `test_mail_folder_fatfs`, `test_path_fatfs`, `test_fs_layer_fatfs`, `test_fs_fat`). Step 4
  builds `fatfs_host` without the tables for all thirteen, as `fatfs_host_plain` is built
  today, deletes the tables' own tests and nothing else, and takes the tables' three stubs out
  of `tests/fs_fat_board_stubs.c`.
- **Step 3 breaks more than two tests.** `test_stage` uses the checker, as the judge of its
  cuts, until this step gives it another. `namehash.c` and the checker's sources are also
  listed in targets that don't use them (three of mail's FatFs targets, `test_mail_change`,
  `test_mail_cmd`, `test_mail_cmd_psram` and two twins), and `test_fullcheck` links the health
  check's wiring.

So the order is 1, then all of 2, then 4, 3 and 5: after step 2 the three deletions take
tests of FatFs's own subject, the cases on the heap's pressure calls that go with the tables,
and nothing else.

### 18.5 Step 2's pull requests

1. This table.
2. The in-memory card takes ext4's rules, the differential test compares it with ext4 over a
   wider pool of names, the shared tests lose their FAT side, and the tests stop asking for
   FatFs's lock.
3. The model of how ext4 reads a path, beside FatFs's in the fuzzers' card: it follows the
   card's change at once, so that the fuzzers' judge isn't blind to the card's rule for long.
4. The small moves: SFTP's two, `tar`, the patterns, the Lua runs, mail's power cuts, the
   layer cases of `test_fs_fat`.
5. `du`, `tail`, the log's writer and the commands that hold a log file, `samepath`.
6. `rm`.
7. `stage`, with its cuts on the ext4 RAM disk.
8. The fuzzers and the guards: mail's two onto the in-memory card, the three guards.

To settle in the pull request that meets it: whether `du`'s figure equals the blocks an ext4
card loses (extents and index blocks are the card's, not the file's); whether `tar xf -f` over
ext4 still passes through an `.old` name; what refuses `rmdir /` over ext4 and what `tail /`
says there. (Settled in the second: the in-memory card lists in the order of its slots, above.
Settled in the fourth: `tar xf -f` over ext4 still passed through `.old`, by the three steps of
`files_install_part()`; since 2026-12 it replaces the file by one rename
([archives.md](archives.md) §6.4). What refuses `rmdir /` over ext4: SFTP's
`rmdir` and `remove` never reach the card, since `sftp_fs.c`'s `entry_kind()` refuses an entry
whose stat has no name, as the root's has none; the layer's `fs_remove()` of the root reaches the
backend's remove, which refuses any path that names a directory by itself (`FS_INVAL`), the root
among them. `test_sftp_fs`'s `the_root_is_no_entry_to_change` holds both, on the in-memory card
and the twin: no changing call reaches the card for the SFTP ones. Settled in the fifth: `du`'s figure is what an
ext4 card lost but for the blocks of an extent tree, which no size shows: `du` counts a file's or
a directory's size rounded up to a block, and lwext4 makes a directory two blocks (an index root
and a leaf) and keeps the blocks it grew to when its entries go; a directory grown block by block
between its files' blocks needs a block of extents past its inode's four, which `du` doesn't
count. `test_du`'s twin holds it exactly, against ext4's free blocks and each entry's
`i_blocks` (`fs_mem_ext4_blocks()`). `tail /` over ext4 says "invalid name", as over FatFs:
`tail.c` gives that answer itself for a directory named by itself, the root, so it stays.)

## 19. Writes that don't fit the card's sectors (2026-12-25)

Asked by the user after the script's download (`http-gzip.md` §7) showed what ragged pieces
cost: can the file layer deal with them, so that the layers above needn't?

### 19.1 Where the time went

A write that begins or ends inside a 512-byte sector must send that sector whole.
`ext4_block_writebytes()` read it from the card, changed its bytes in the block device's
buffer (`ph_bbuf`) and wrote it back: one read at each ragged end of every write. A 4 KB piece
that begins 100 bytes into a sector was two reads and three writes: the sector it begins in,
the whole sectors (one call up to the file system block's end and one after it, which the
card driver sends as one command), the sector it ends in. Each read also ended the driver's
open multi-block write.

Most of those reads fetched what the buffer had just held. A file written piece by piece
goes on in the sector its last piece ended in, and that sector was the last thing written
from `ph_bbuf`. And behind a file's last bytes there is nothing to keep.

### 19.2 The change (lib/lwext4/SOS-CHANGES.md, "a sector written in part")

- The block device knows which sector `ph_bbuf` holds as the card has it: the one last read
  into it or written from it. It is set in the two functions through which every read and
  write of lwext4's passes, and ended by any other write over that sector, any failed
  read into the buffer or write, and a mount. No new buffer: a sector number and a flag.
- A write that covers a sector in part reads it only if the buffer doesn't hold it.
- A file's last bytes that begin at a sector's edge, or run over one, end in a sector that
  isn't read: zeros follow them up to its end (before: whatever the card held there),
  unless the buffer holds that sector. When it does, or when they begin inside their last
  sector (it is read then), what was behind them stays. So the bytes behind a file's end are
  zeros or old bytes, as before; nothing reads them.

Nothing is held back. The same sectors are written in the same order as before, so what a
power cut leaves is what it left before, but for the bytes behind a file's end. One
sector is remembered, not one per file: two files written in turn each still read the sector
they go on in (their ends' reads are gone).

What it must not get wrong is a buffer that no longer matches the card. Everything lwext4
writes passes `ext4_bdif_bwrite()`, the file data, the cache's blocks and the journal alike.
`sd format`, `sd trim` and `sd bench` write the card past lwext4, on an unmounted volume, and
every mount begins with nothing remembered. The code in `src/fs/ext4_card.c` that fills the
buffer itself (the partition table's read at an attach, the shape check at a mount, a
format's first writes) says so (`ext4_block_forget()`). The file layer allows one writer of
a file. `tests/test_ext4_held.c` holds the memory to a device that fails reads and writes:
another write over the sector, a failed write of it or of anything else, a failed read, a
new start.

### 19.3 Counted

`tests/test_fs_ext4_ragged.c`, through the file layer on the RAM disk; card reads / write
calls, with the commit's writes:

| Written | Before | With the change |
|---|---|---|
| 338 × 4096 bytes, whole | 2 / 392 | 2 / 392 |
| 100 bytes, then 338 × 4096 (as a decoder gives them) | 678 / 1069 | 1 / 1069 |
| 25 × 4000 bytes | 48 / 100 | 1 / 100 |
| 100 × 1000 bytes | 198 / 303 | 1 / 303 |
| 1000 × 100 bytes, one open file | 1189 / 1197 | 1 / 1197 |
| 1000 × 100 bytes, an open for each | 1190 / 1197 | 2 / 1197 |
| 2000 × 96 bytes | 2252 / 2259 | 2 / 2259 |
| two files in turn, 100 × 1000 bytes each | 395 / 601 | 197 / 601 |
| rewritten in the middle, 10 × 4096 bytes | 20 / 45 | 11 / 45 |

The test holds the reads of a file appended to alone to 4, and reads every file back; among
them a file cut shorter inside the remembered sector and appended to, another file's ragged
end between two appends, and a removed file's blocks taken by a new one.

### 19.4 On a board

dev-3 (Pico Plus 2 W, encrypted card, 36 MHz), a measuring image with a switch for the change,
one run of each, every file's SHA-256 right, no card errors, the full check of the unmounted
card clean afterwards:

| | Before | With the change |
|---|---|---|
| 1.38 MB in 4 KB pieces that begin 100 bytes into a sector | 6.2 s | 5.2 s |
| `gunzip` to 1.38 MB | 6.1 s | 5.7 s |
| 1 MB through `io.open` in 1000-byte pieces (before #1738) | 14.6 s | 12.6 s |
| 1000 appends of 100 bytes, an open for each | 6.8 s | 6.8 s |
| `cp` of 1.38 MB (whole pieces) | 4.1 s | 4.0 s |

The same 1.38 MB in whole 4 KB pieces takes about 2 s. Flash: 336 bytes more on the Pico
Plus 2 W, 208 on the Pico 2 W; no SRAM.

### 19.5 What it leaves

- **The write commands.** The card driver sends a write of one sector as a command of its
  own and ends the open multi-block write for it, so a ragged piece stays three commands.
  With a changed rule in the driver (one sector goes on in, and opens, a multi-block write)
  the first row above was 3.7 s and `gunzip` 3.5 s in the same run. That was tried on a
  second make of card, where it changed nothing (1.75 s with and without it): the gain is
  the slow old card's. It would be a change in `lib/sdcard` with its own risk, and it
  was dropped.
- **Whole pieces are still twice as fast.** The sector two ragged pieces share is written
  twice whatever the rule. A writer of much data that can fill its buffer before writing
  should: `fetch`, `sos.http`, `io.open`, `gunzip`, `gzip`, `unzip` and `tar` do
  (`docs/design/archives.md`).
  What that gave the archive commands, on a Pico 2 W with a 64 GB card (one tree with a
  1.38 MB text file and six smaller ones, two runs each, seconds before and with):

  | Command | Before | Whole pieces |
  |---|---|---|
  | `gunzip` of the 1.38 MB file | 4.24, 4.49 | 2.60, 2.54 |
  | `unzip` | 5.72, 6.66 | 3.52, 3.52 |
  | `tar xzf` | 5.55, 5.56 | 3.50, 3.54 |
  | `tar xf` (plain) | 4.78, 4.74 | 4.33, 4.65 |
  | `tar czf` | 5.69, 5.71 | 4.86, 4.86 |
  | `tar cf` (plain) | 3.41, 3.38 | 2.99, 2.98 |

  A plain archive gains least: its files' data was already written in whole sectors, only
  not at the blocks' edges.
- **Small writes.** A write of less than a sector rewrites that sector each time. Only a
  buffer in the writer changes that.

### 19.6 Reads that don't fit the blocks

The same on the way in. `ext4_fread()` read a request in three parts, each a read of the card
of its own: up to the first block's end, the whole blocks, the rest in the last block. A 4 KB
read that begins 512 bytes into a block was two reads, though its blocks lie one after the
other on the card, and one that begins inside a sector three. And `ext4_block_readbytes()`
read the sector a piece begins in, which the piece before it had ended in.

The change (`lib/lwext4/SOS-CHANGES.md`, "a read across blocks"):

- The first part takes the blocks that follow its block on the card with it, the request's
  last, partial one too; the whole blocks take a last, partial block that follows them. Blocks
  that don't follow each other are read apart, as before.
- A sector the block device's buffer holds (§19.2) isn't read again.

Counted by the same test, card reads for a file of 1.38 MB read to its end:

| Read | Before | With the change |
|---|---|---|
| 4096-byte pieces from byte 0 | 340 | 340 |
| 4096-byte pieces from byte 512 | 675 | 338 |
| 4096-byte pieces from byte 100 | 1013 | 676 |
| 1000-byte pieces | 4067 | 2704 |
| 1024-byte pieces | 1352 | 1352 |
| 16 KB pieces from byte 512 | 254 | 85 |
| 64 KB pieces from byte 52 | 87 | 44 |

A piece that begins inside a sector still ends inside one, and that sector is a read of its
own: two reads a piece, where a piece at a block's edge is one. The test holds the counts,
reads files whose blocks lie in turn on the card in pieces of several sizes, and reads a
sector again after it was written over. `tests/test_ext4_held.c` holds the remembered sector
to the device for reads as for writes. SOS writes no holes, but a card written elsewhere has
them: `tests/test_ext4_checks.c` reads files that e2fsprogs laid out with holes, blocks out
of the file's order and a range never written, from every block's start and from inside it,
against what debugfs dumps.

On a board the gain is smaller than the counts, since most of a read's time is the bytes
coming over the bus and not the command. A Lua script reading the same 1.38 MB file through
`io.open` on a Pico Plus 2 W (36 MHz SPI, one board and card, two rounds each, images built
the same way), in seconds:

| Read | Before | With the change |
|---|---|---|
| 4096-byte pieces from byte 0 | 2.03, 1.94 | 2.00, 2.01 |
| 4096-byte pieces from byte 512 | 2.24, 2.21 | 1.98, 1.98 |
| 4096-byte pieces from byte 100 | 2.51, 2.55 | 2.20, 2.17 |
| 16 KB pieces from byte 512 | 2.09, 2.10 | 1.88, 1.91 |
| 64 KB pieces from byte 52 | 2.37, 2.29 | 1.94, 1.94 |

So a tenth to a sixth less for reads off the blocks' edges, and nothing for those on them.
