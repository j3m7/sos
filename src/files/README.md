# files: SD card and file commands

The SD card library ([no-OS-FatFS-SD-SDIO-SPI-RPi-Pico](https://github.com/carlk3/no-OS-FatFS-SD-SDIO-SPI-RPi-Pico))
provides the SPI driver (`lib/sdcard`), copied into the repository with SOS's changes listed in
its `SOS-CHANGES.md` (docs/design/sd-vendor.md). The file system on the card is ext4, through
lwext4 (`lib/lwext4`) behind the file layer (`src/fs`); SOS used the library's FatFs until it went
in ext4 phase 4 (docs/design/ext4.md §17). Only the part the SPI slot needs is copied: the
top-level `CMakeLists.txt` lists the sources, the SDIO driver and the library's crash handler are
left out, and `sd_stubs.c` has the one name the rest still refers to (the crash handler's
`capture_assert()`).

## `sdcard.c`: the card

- **Hardware:** `sdcard.c` supplies the library's hardware configuration (`hw_config.h`):
  SPI0 (SCK GP18, MOSI GP19, MISO GP16, CS GP17) at 25 MHz.
- **Log lines:** every line of `sdcard.c` goes through `sd_log()`, which knows its core
  ([card-jobs.md](../../docs/design/card-jobs.md) §5.4): on core 0 it calls `log_vmsg()`; on
  core 1, where a card job calls the driver and `log_msg()` isn't safe, it hands the formatted
  line to the job's sink (`sdcard_log_core1()`), or drops and counts it when there is none
  (`sdcard_log_core1_dropped()`). `tools/lint-sd-log.py` keeps the log's own calls out of the
  card's core 1 code (`sdcard.c`, `sdcrypt.c`, `readahead.c`, `sdstat.c`, `sdfail.c`,
  `sdfault.c`).
- **Mounting:** `sdcard_mount()` mounts the card the first time something needs it: a file
  command, SFTP, or the TLS root certificates. Not after `sd unmount` (or a card job): then
  `mount()` refuses everyone until `sd mount`, a card put in (card detect) or a confirmed
  format clears `unmounted_by_hand` (#766). Tab completion never mounts it
  (`sdcard_mounted()`): it lists directories only once the card is mounted.
- **A card that stops answering** (#191): the block hooks flag the driver's "not there" errors
  (`note_failure()`: no response, no device, not initialized; not CRC or write errors), and
  `settle_lost()` drops the dead mount outside any file system call (`drop_card()`: what
  `sd unmount` does without its flag), from `sdcard_poll()` in the main loop and before any
  mount. The quiet retry or the next file command then mounts the card afresh.
- **Card detect** (#191, `sd_card_detect` in the configuration, `sd detect`): the socket's
  switch, active low with the internal pull-up (not a pull-down: RP2350-E9 can hold a floating
  pad high against one). `sdcard_poll()` reads it each pass and debounces it (50 ms): taken out
  drops the mount, put in mounts the card (after `sd unmount` too: "card put in after sd unmount: mounted <card id>"). With detect,
  the minute retry doesn't try when the switch says there's no card. The library's own detect
  support isn't used: it logs an error at every status check while the socket is empty. The pin
  is claimed in core/pins.h (`pins_claim(gpio, "SD card detect")`), so `pin` shows the owner.
- **`card_open()`:** the part of a mount before the layer's (`fs_mount()`, `fs/fs_vol.h`):
  `card_initialize()` (which
  detects the card's kind on a real initialization), then the retries for a card locked for
  lack of a key or of memory and the detection of a forgotten kind, and the refusal of a
  locked or unsupported card. `mount()` and a card job's hold in Volume mode start with it;
  afterwards `card_read()` reads the volume, decrypted on an encrypted card. These helpers
  (`card_status()`, `card_initialize()`, `card_read()`, `card_write()`) call the driver and the
  block hooks directly, as the library's glue does, so sdcard.c includes no `diskio.h`.
- **`sd check`** (`cmd_check()`, docs/design/ext4.md §7): root's. On a card unmounted by hand,
  and with `force`, it is the file system's check, a card job (`fscheck.c` below). Else it
  mounts the card if it can and reports what the mount found
  (`fs_ext4_mount_info()`: the journal replayed or not, the superblock's error flag) and
  whether it is read-only after an error (`fs_ext4_read_only()`); a read-only card or the error
  flag fails the command. `sd check fix` says it isn't implemented yet. The exFAT checker and
  its repair, which ran as a shell job over the unmounted card, went in ext4.md §17's step 3.
- **A card job's hold** (`sdcard_hold_*`, [card-jobs.md](../../docs/design/card-jobs.md) §5.1,
  §5.4): the unmounted card for a job on core 1, with `checking` set. Every
  begin initializes the card afresh (`forget_card()` first). Raw mode starts the card without
  refusing its kind (a locked card or another board's is read as it is) and turns the layer off
  straight after, so no key is held; Volume mode opens it with `card_open()`.
  `sdcard_hold_read_raw()` reads the card's own sectors through `read_blocks_logged()`;
  `_read()` and `_write()` go through `card_read()` and `card_write()`, so through the layer.
  Every call checks the view's size. `sdcard_owner_gone()` during a hold sets `hold_stop`, which
  refuses every later read and write, and asks the hold's task on core 1 to stop
  (`core1_stop()`, only when that task is the one running); `crypt_off()` waits for
  `sdcard_hold_end()`, since core 1 may be inside the cipher. `_end()` leaves the card as
  `sd unmount` does, unmounted by hand by the job's command. `sd format` is a card job too
  (Format mode), so a hold is the only thing that sets `checking`.
- **`sd` command:** card information, a benchmark, and, as root only, the SPI clock,
  formatting (encrypted unless `plain`; an encrypted format shows the card's key once, as it
  starts), unmounting, and a report of the file system's state (`sd check`).
- **File dates:** the ext4 backend's clock is the C library's `time()`, the system clock's seconds
  (`time/README.md`).

## `sdcrypt.c` and the encryption layer: encrypted cards (pure C, host tested)

```
lwext4 ─► sdcard.c layer ──► driver          physical sector 0     header (plain)
          (sector n = card sector n + 8192;  physical sector 4096  header backup
           XTS-AES-128 on the way through)   physical 8192 ...     the encrypted volume
```

- **Format** (`files/sdcrypt.h` has the byte layout): each logical sector is encrypted with
  XTS-AES-128 under the card's data key, tweak = the logical sector number, little-endian
  (dm-crypt's `plain64`, so `cryptsetup --type plain --cipher aes-xts-plain64 --key-size 256
  --offset 8192` opens it). The header holds a random card id and the data key encrypted with
  AES-256-GCM under the board's card key; the GCM associated data covers the fields before the
  nonce.
- **The card key** (`cardkey.c`) is HMAC-SHA256 of the configuration's owner secret, keyed
  with a base key derived from the board's root secret (`KEYPROV_SD_WRAP_BASE`, derived at
  boot before the key provider locks and held in RAM). It's computed when a card is opened or
  formatted and wiped afterwards. No owner secret (nothing saved: a board never set up, or after `config
  reset`) means no card key: encrypted cards stay locked, and an encrypted `sd format` makes
  the owner secret and saves the configuration. A header with wrap id 1 (the device key of
  older firmware) is recognised and refused.
- **The layer** sits in `sdcard.c`'s existing block hooks (`card.read_blocks` etc.), so the file
  system and everything above it don't change. Reads are decrypted in place; writes are
  encrypted into a small buffer a chunk at a time, since the caller's buffer must stay as it is.
  The sector count the file system sees is 8192 smaller.
- **Memory:** the layer's state and its write buffer (4 KB, on the Pico 2 W 2 KB; 7.5 or 5.5 KB together) are allocated
  from the heap (`files` in `mem`) only while needed: for the moment it takes to look at a
  card's header, and from then on while an encrypted card is in use, until it is unmounted,
  taken out or reformatted. A board with a plain card or none doesn't hold it. If the memory
  isn't there the card can't be looked at: the mount fails saying so and the next mount tries
  again. Opening a header also needs about 1 KB at a time for the cipher's state (the card
  key's HMAC, then AES-GCM), on the heap rather than the stack, since detection runs under
  whatever file call started a card initialization. It is wiped before it's freed and counted
  with wolfCrypt's (`net` in `mem`). Without it the card is refused the same way. A plain card
  needs neither: its sectors hold no header, so the card key isn't computed.
- **Detection** (`detect()`) runs after every card initialization (`init_layer` wraps the
  driver's `init`), so the layer always matches the card that's in, and again at mount if the
  kind was forgotten. The rules are in `sdcrypt_card_open()` (host tested): sector 0 a header
  that opens → encrypted; otherwise the backup at 4096 if it's a header, unless sector 0 is a
  boot sector or MBR (0x55AA: a plain card, or a PC formatted it). A backup that opens is
  copied back over sector 0 once the volume has mounted through it (not before: a card reused
  elsewhere can keep an old backup). A header the key doesn't open, or of an unknown version, makes the
  card *locked*: every read and write is refused (logged once per initialization, told to the
  shell at each try) and `sd format` is the way out. `sd unmount` forgets the key.
- **`sd format`** writes a new header (both copies) and turns the layer on before the format
  (`fs/ext4_format.c`), so the volume is written encrypted. `sd format plain` also clears the
  backup header, which the format doesn't overwrite, so the card can't look encrypted again.
  `sd format erase` first erases the whole card and reads samples of it back, on core 1 as the
  job's first pass (`card_erase.c`, shared with `shred`), then writes the header again. A card
  that fails either isn't formatted.
- **Speed:** AES is wolfSSL's Thumb-2 assembly (the inline version, `thumb2-aes-asm_c.c`,
  enabled for `aes.c` in `CMakeLists.txt`; issue #59): about 1.1 / 1.0 MB/s encrypted write and
  read. Its two 1 KB tables stay in flash on a Pico 2 W, and the XIP cache holds them; on the
  Plus 2 W they are in RAM with the code (docs/design/code-placement.md §2). wolfCrypt's C AES
  managed about 690 / 650 KB/s with its 8.4 KB of tables in SRAM, and a third of that with them
  in flash, where varied data kept missing the XIP cache.
- **Old data:** the format writes only the file system's structures, so formatting a used plain
  card encrypted leaves its old files readable in the clear until they're overwritten.
- **Host tool** `tools/host/sdcrypt.c` (OpenSSL's libcrypto) reads a card or image on a PC with
  the key shown when the card was formatted, kept in a file; `tests/test_sdcrypt.c` checks the device code against
  it and decrypts a test image with it.

## `readahead.c`: read-ahead in the card layer (pure C, host tested)

It was made for FatFs, which read directories, the FAT and the allocation bitmap one sector per
call, each call one card command: 0.78 ms a sector on dev-1 (encrypted), against 0.46 ms each
for 8 read together (#357, #1007).

Under ext4 it stays on (docs/design/ext4.md §9.5; decision 49 there): lwext4 reads its
metadata a block (8 sectors) at a time through its cache, which goes straight to the card, but a
file read in pieces under a block reaches the card a sector per call, in sequence. A `cat` of a
2 MB file took 3.8 s with it against 7.5 s without on dev-3's encrypted card.

- **When:** a single-sector read of the sector after the last one, or just past the run held,
  reads the next 8 in one command and keeps them; the reads that follow come from RAM. A read
  that doesn't follow on (a seek) reads only its sector, so random access costs what it
  did. Multi-sector reads (file data) go through untouched.
- **Above decryption:** it holds what the volume's sectors read as. Every write through the
  layer updates the copies it holds; a failed write, or any write from outside the layer (an
  encryption header), drops them. It starts over when the card's kind or the mount changes.
- **Sync:** a write can stay open on the card (CMD25) after the layer was told it worked, and the
  copies held already have its new sectors; every sync goes through `card_sync()`, which drops
  them if the sync fails, so the next read asks the card.
- **Memory:** 4 KB from HEAP_FILES (`heap_alloc_reserved`, so not the heap's reserve), taken when
  the card is mounted and given back, wiped (it holds decrypted sectors), with the layer's own
  (`crypt_off()`). Without it, every read goes to the card as before. Reads while the card is
  unmounted (a card job's hold) don't use it.
- **Errors:** a read-ahead that fails (a bad sector further on) reads the one sector asked for
  alone, and no read-ahead is tried again until the next mount. The failed read-ahead still
  counts and logs as a failed read (`sd-bus` health), like any other.
- **Counters:** the card's read counters (`sd info`, `health state-dump`) include the sectors read
  ahead that the file system never asked for, and count a read-ahead as one read.
- **`sd fault read <n>`** (test builds) fires at the layer, per read request (the file
  system's), before the read-ahead: the request fails whether or not its sector is held, and
  the read-ahead is left as it was.
- **Tests:** `tests/test_readahead.c` against a fake card: commands per scan, the volume's end,
  failures, and random reads and writes checked against the card's contents.

## `bounce.c`: card sectors through SRAM (pure C, host tested)

The card's transfers reach SRAM only (psram.md §3.2). Under ext4, lwext4 hands the layer its
cache blocks (PSRAM on the Plus 2 W) and callers' own buffers. So `sdcard_volume_read()` and
`_write()` send a PSRAM buffer through an SRAM one, a chunk at a time.
- **Which SRAM buffer:** on an encrypted card the layer's own, `cs->buf`. On a plain card, a
  4 KB one taken at mount on a board with PSRAM, and given back with the layer's memory.
- **Encrypted writes:** an encrypted card's writes need no copy, since they are encrypted into
  `cs->buf` anyway.
- **Read-ahead:** a chunk of one sector goes through it like any other read of one (above);
  its own buffer is SRAM.
- **Tests:** `tests/test_bounce.c` against a fake card: every length over three chunks, that
  the card only ever sees the SRAM buffer, and a failed chunk stops the call.

## `card_job.c`: the card-job frame on core 1 ([card-jobs.md](../../docs/design/card-jobs.md) §5)

A card job is a long job on the unmounted card, run as a task on core 1 (`core/core1.h`) while
a shell job on core 0 shows it. `card_job_begin()` refuses on a shell other than the console,
while another job runs, while a task runs on core 1, and while an `sd fault` is armed (it would
fire on core 1); then it takes the card's hold (`sdcard_hold_begin()`, Raw or Volume as the job
says) and the job's memory in one block from `HEAP_FILES`, in SRAM (a DMA target), zeroed.
`card_job_run()` sets `sd_log()`'s core 1 sink and starts the task; each job's task kind is its
own (`CARD_JOB_KIND("sd scan")`), so core 1's busy messages and the `core1` check name the
command ("sd scan running 6 s, 117 blocks/s").

Two rings of whole lines, 2 KB each, written by core 1 and read by core 0: report lines for the
shell (`card_job_say()`, which waits for room unless a stop was asked), and log lines from the
driver (the sink, never waited on: a full ring drops the line and counts it, and the summary's
log line says how many). Core 1 wakes core 0 (`core1_wake()`) when a ring was empty or passes
half full. The shell job draws a progress line (`shell/progline.h`) twice a second, and shows
and logs the summary when the task ends; then the memory is wiped and freed and the hold ends,
leaving the card unmounted by hand. A cancel (Ctrl-C, `kill`, the session's end) asks the task
to stop and waits `CARD_JOB_STOP_WAIT_MS` for it; one that hasn't stopped by then is left to
`card_job_poll()` (main loop), which finishes it and logs its summary, after "stopping (waiting
for the card)". While a job runs, `sd` and `sd info` show `card_job_progress()` and the card's
errors; other card users are told "the card is in use by <job>" (and of a format, that it can't
be stopped); the `card` health check is busy with "<job> running".

## `scan.c`, `sd_scan.c`: `sd scan` (card-jobs.md §6; `scan.c` pure C, host tested)

`scan.c` reads and judges: 64 sectors a read, a failed read read again one sector at a time,
retries seen in the driver's counters around each read (a failed block whose sectors all read
alone counts as retried), a stop asked seen before every read, slow reads (not retried)
against the median of the full reads so far (a histogram of quarter octaves), problems merged
into ranges and reported as each range closes, 256 lines at most, and a stop after 8 failed
reads in a row. `sd_scan.c` is
the card job: the arguments, `sdcard_hold_read_raw()` and `sdstat` for the reads and retries,
the progress, the line that says where to go on from, and the summary.

## `probe.c`, `sd_probe.c`: `sd probe` (card-jobs.md §7; `probe.c` pure C, host tested)

`probe.c` writes and judges: each sample (sector 0, the powers of two, up to 4,096 spaced by a
power of two, the last sector; or every sector with `full`, in 64-sector blocks) gets its own pattern from the
run id and its sector number in pass 1, and is read back in pass 2 as good, overwritten (another
sample's pattern: the card wraps), lost or failed. The real size comes from the gcd of the distances
overwritten samples' data came, or from the first lost or failed sample when every one after it
is bad too; a card that fails 8 reads or writes in a row is given up on, and where it began
failing is the size it seems to have. Consecutive samples of one kind make one range, 256 lines at most; a stop is
seen before every read and write, and 8 failures in a row give up. `sd_probe.c` is the card
job: the question and its `yes` with the card already held (`sdcard_say_held()`), the run id
(`get_rand_64()`), `sdcard_hold_write_raw()` and `_read_raw()`, the summary and the verdict.
The frame's `pass_names` and `last` are the probe's: "pass 1/2 writing", and "format the card
next: 'sd format'".

## SOS's changes to FatFs's directories (gone)

The directory seek (#1036, `ffx_dir_seek()`) and the fix for an exFAT directory stretched by two
clusters at once (#1083) were SOS's changes to FatFs's `ff.c`. They went with the FatFs backend
and `lib/fatfs` in ext4 phase 4 (docs/design/ext4.md §17, steps 5 and 6); over ext4 a listing
goes back to its place with `fs_dir_seek()` (`src/fs`).

## `fscheck.c`, `sd_check.c`: `sd check` on an unmounted card (card-jobs.md §8; `fscheck.c` pure C, host tested and fuzzed)

- **`fscheck.c`** reads an ext4 volume of SOS's shape over a block-read callback, never lwext4,
  and says what is wrong: the light check one structure at a time, the full one also across the
  volume, when the caller gives it room for its tables (`fscheck.h` lists what each judges). Nothing is written. Every loop ends, and asks for a stop at each read: an inode's blocks may not add up
  to more than it has, and the nodes of an extent tree lie in disjoint ranges.
- **`sd_check.c`** runs it on core 1 through the card-job frame, with about 32 KB of SRAM and,
  on a board with PSRAM, the full check's tables there (`fscheck_tables_bytes()`), and
  leaves the result for the `sd-check` health row (`fullcheck_sd_set()`).
- **Tests:** `tests/test_fscheck.c` damages one structure at a time with `e2fsck -fn` as the judge;
  `ramdisk_e2fsck()` runs the check on every image of every ext4 test; `fuzz_fscheck`.

## `files.c`: the file commands

`cd`, `pwd`, `cat`, `cp`, `mv`, `rm`, `mkdir`, `echo`, in any shell (`> file` is the
shell's redirect, a quiet `tee`: `pipe_file_*()` here); `ls` is `ls.c`'s, below. Each shell has
its own working directory (`shell_t.cwd`).

- **Arguments:** the path commands take their words (`runv`, shell.h), each path one word, so a
  quoted or escaped name may hold spaces (`cat 'my file'`, `cp a\ b c`). `path_args()` checks
  the count (an empty word counts as missing) and prints the command's usage line;
  `resolve()` makes each word absolute against the working directory. `pwd` and `echo` take the
  joined text (`run`). `tests/test_files.c` runs them from typed lines over a card in memory.
- **The card:** through the file layer (`src/fs`, #1196), as the command's shell
  (`files_cred(sh)`): Tab lists with `fs_opendir()`/`fs_readdir_name()`,
  `cat` and `cp` read and write `fs_file_t` handles in their
  jobs (`cp`'s in the PSRAM pool on the Plus 2 W, `FS_HEAP_FILES` in `fs/fs.h`; a handle holds
  no buffer and is no DMA target), and `mkdir`, `mv`, `cp`'s `.part` and tee's file go through `fs_mkdir()`,
  `fs_rename()`, `fs_remove()` and `fs_open()`. `pipe_file_open()` takes the line's shell for
  it. Each failure is worded with `fs_strerror()`: `FS_ACCES` is "permission denied", and a file that is run
  without an execute bit is `FS_NOEXEC`, "not marked to run: chmod +x".
  `files_sync_if_due()` syncs a layer handle about once a second.

- **Jobs:** `cat` and `cp` run as shell jobs, a bounded amount of work per main-loop pass
  (see `shell/`). Ctrl-C stops them, and a stopped `cp` removes its partial copy.
  `cp -r` names what it makes by path: in a directory someone else may change, a copy goes where the name leads at that
  moment. Only the mode it gives a made directory at the end is for that very directory.
- **Open files:** `files_hold()`/`files_release()` (`holds.h`) count the holders of open files:
  running jobs, SFTP transfers, a staged write while its `.new` is open (`stage.c`), Lua's
  held file (`script/script_held.c`), a program's open files (`openfiles.c`) (#849). `files_holders()` is the count the refusals show. While a file is held it can't be removed or renamed, and the card
  can't be formatted or unmounted. A hold is the card it was taken on (`files_card()`, i.e.
  `fs_card_id()`, 0 while none is mounted): one from a card since pulled and mounted again no longer counts, so a
  forgotten holder (an idle SFTP handle, the pager) doesn't keep `sd format` or
  `sd unmount` refusing, and its late release doesn't release a newer holder (#446).
- **A card that changes under a job (#446):** after a pull and a remount, a path names a file on
  the card mounted then. Work that carries a path from one pass to the next asks
  `files_card_changed(hold)` first and stops with "the card changed", touching nothing: the
  `.part` deletes of `cp`, `tar x`, `tar c`, `gunzip`/`gzip` and `fetch` (and gzip's input
  delete), `tar c`'s directories opened again by path, tee's and `>`'s late open (the card is
  taken at the line's parse, `pipe_file_check()`), `stage.c`'s close, commit and abort, and
  `man install`. The editor refuses the first save onto another card and saves on a second Ctrl-S.
  Lua's writes: below and `src/lua/README.md`. Work done within one call needs no check.
- **The test of owner and mode** (docs/design/permissions.md §3, §4): every call on the card, from
  the file commands, SFTP (`ssh/sftp_fs.c`) and Lua, is tested inside the file layer (`src/fs`)
  against the caller's credential, with each directory on the way needing search. `/sys` (system
  data: the log files, the manual pages, the time zone bundle), `/var/conf` (settings: TLS
  roots, saved secrets) and `/var` itself are root's by owner and mode, not by path. The path rule is gone:
  a root shell's `sh`, cron's scripts and the `--from` installs take a file from anywhere, as the file's
  mode lets them. The log writer, `man install` and `timectl zone install` write `/sys` as
  `FS_SYSTEM`, from any shell, since their sources are fixed (docs/design/fs-layout.md §3.1). The
  card paths are in `core/cardpaths.h`. **`files_note_change(sh, path)`** only records a change
  by root's shell in the auth log (once per command line); it allows and refuses nothing.
  **Running a file** (`sh`, a Lua script, a cron line, the boot script) is `fs_open()` with
  `FS_O_EXEC`: read and execute for the credential, root needs an execute bit somewhere. The places
  that do it are the ones named in `tools/lint-run-files.allow`, which `tools/lint-fixed-creds.py`
  holds the code to.
- **`files_cred(sh)`:** the shell's user's credential (docs/design/users.md §7), which the file
  layer (`src/fs`) checks inside every call (owner and mode). `FS_ROOT` for a shell where
  `shell_user_is_root()` says (the console's root, for now); `FS_USER` ("nobody", uid 65534)
  for the shells of Lua and for no shell (cron's runner has its entry's user's record); any other user a record of their own (uid
  and gid, no flag). **`files_cred_of(uid, console)`** is the same without a shell (SFTP's
  session). The records beyond those two are a fixed table of 16 (`files.c`), made when a uid
  first asks and never freed or moved: a job keeps the pointer after its shell is gone, and
  a removed user's record stays, with no flag, until the board restarts. A full table gives
  out `FS_USER`, never another user's record or root's. Privilege is the flag, never `uid ==
  0`: root over SSH has uid 0 and no flag. Nothing checks owners or modes yet, and no backend
  records a credential's uid on the files it makes (lwext4 makes every inode with uid 0).
- **`files_make_dirs(who, path, self)`** makes each missing directory on the way to `path` (and
  `path` itself when `self`) through the layer as `who`, as the installs and `tls roots add`
  need on a card that lacks `/sys` or `/var`. A directory already there passes, even one `who`
  may not change (`/var` for a user); one `who` may not make is `FS_ACCES`. `man install` and
  `timectl zone install` pass `FS_SYSTEM` (fixed sources), `tls roots add`, `sd test` and
  `psram` (root commands) their shell's cred.
- **`files_install_part()`** puts a finished `.part` in place by one rename through the layer,
  as the shell (`files_cred(sh)`): with `FS_RENAME_REPLACE` when the caller replaces (`cp`, `-f`),
  so the name has the old file or the new one whenever the power goes. After a failure one look
  at the target decides: an old file that couldn't be replaced, whatever the reason (open, not
  the caller's to replace, a full or failed card), stays, and so does the `.part`, which is said
  (`FILES_KEPT`); a directory there, or nothing, and the caller deletes the `.part`. Before the
  rename the `.part` takes the old file's mode, and for root its owner (`fs_take_mode()`, with
  the caller's mode for a new name); the rename is made only when that was read and given, and
  a failure there is answered as the rename's. Its callers: `cp`, `tar c`, `fetch`, `sign`,
  `pkg build`, `scp`/`sftp` downloads. `gzip` and `gunzip` use `files_install_part_as()`: the
  `.part` takes the input's mode, and for root its owner, also over an existing output.
- **A `.part` is known by its identity, not only its name.** `files_open_new()` makes it and gives
  its `fs_id_t`. `files_install_part()` installs, and
  `files_remove_made()` removes, only while the name is that file; else the command says that it is left, and why, or
  that it is gone. On a changed card nothing is touched. `sign` also reads it back by that test.
- **`samepath`** looks names up through the layer; `samepath_stat_t` holds an `fs_stat_t`.

## `ls.c`: ls

GNU `ls`'s layout: names alone, sorted, in columns on a terminal (`shell_has_terminal()`,
`shell_width()`) and one a line into a pipe or a file; `-l` a line each, its columns as wide as
what is in them, the date from the entry's UTC seconds (0 included) in the saved zone.

- **Order:** by code point (`glob_compare()`, as a pattern's matches), capitals before small letters. The
  layer lists in hash order, so a directory is read whole, and closed, before it is printed.
- **Memory:** entries go into 2 KB blocks and an array of pointers, `HEAP_BULK` and keeping the
  heap's reserve, but for the first of each (taken with the job). When no more can be had, or at
  4096 entries, what is held is sorted and printed and the reading goes on: everything is
  listed, in sorted parts, with one message.
- **Work per pass** is bounded, sorting included: a heap sort, an entry in as it is read, 16
  out between two looks at the clock; a step ends after 20 ms, or when someone types.
- **Differences from GNU:** a time names its zone (docs/time.md), errors are worded as SOS's
  other commands', `-l` has no link count and no `total` line (the file layer gives neither), and
  names aren't quoted.

## `tail.c`: `tail [-n <n>] <file>` and `tail -f` (host tested on the card in memory and over ext4)

`tail <file>` reads only the file's last 4 KB (as much as `| tail` keeps), drops the part line at
its front, and prints the last n lines; it's a job, sized by `shell_write_space()`. `tail -f` then
polls every 500 ms (#715, docs/design/jobs.md §4.2). It never holds a handle between polls: each
poll stats the file, and only if it grew opens, seeks, reads at most 4 KB and closes in the same
step (more is read at the next step without waiting), all through the file layer as the shell
(`files_cred()`), the handle on the reading function's stack. A handle kept open would block every
writer of the file but the log's (the layer's open-file table refuses an open to write while the
file has a reader, `src/fs/README.md`); under FatFs it stopped card logging too (#493). Nor is a
reader that never holds the file revoked by a rotation (`tests/test_logreaders_cmds.c`). Shrunk:
`truncated`, from the start. Gone, or the card changed (`files_card_changed()`): ends. `FS_BUSY`
(a writer has the file open): tried at the next poll. No files hold is taken: nothing stays open.

## `sums.c`: `sha1sum`, `sha256sum`, `sha512sum`

[Design](../../docs/design/archives.md) §4. Its own command table (`sums_commands`, after
`files_commands` in `shell.c`); one `runv` handler for the three, picking the algorithm by
`argv[0]`. A shell job like `cat`: 4 KB read and hashed (wolfCrypt's `wc_Hash*`, on core 0) per
read, for `STEP_US` per pass, one file at a time, holding files (`files_hold()`). The job (two
file handles of the layer, opened as the shell, `files_cred()`; the 4 KB read buffer, the
hash state: about 5 KB, and with `-c` the list's handle and line buffer, 4 KB more) comes from
`HEAP_FILES`. The command fails (`shell_job_failed()`) where coreutils exits 1: a file not verified
or not read, or a list with none.
Each output line waits for `shell_write_space()` (up to 1 KB). `-c` reads the list
a block at a time into `sums_parse.c`'s line splitter (not `f_gets()`, whose UTF-8 build fills
fewer bytes than asked), resolves each name against the list's directory, and counts each
result. `tests/test_sums.c` runs it from typed lines over the layer's backend in memory
(`src/fs/fs_mem.c`), with the host's wolfCrypt.

**Pipes** ([binary-pipes.md](../../docs/design/binary-pipes.md); #343, #390): the three are
flagged `SHELL_STDIN`. After a `|`, with no name or `-`, the job hashes what is piped in
(`from_pipe`): `read_some()` takes it with `shell_read_in()` (0 bytes: come back next pass) and
prints `<hex>  -`. That path doesn't mount the card. `-c` with no list or `-` reads the list from
the pipe the same way (`list_pipe`, in `check_next()`), and its names resolve against the
working directory, since there is no list file to be relative to. `SHELL_IN_FAILED` (the command
before failed or was stopped) gives no hash of a cut stream (`input failed`, and the line
fails); a piped list cut that way is checked as far as it came, then said to be incomplete
(`list_failed`) and the line fails, so it never reads as all verified. Messages go through
`shell_ewrite()` (`say()` with a command name), never down the next pipe; the hashes and `-c`'s
per-file results are output.

`sha256sum` hashes each file on the SHA-256 block when `sha256hw_begin()` gets it (the job's
`hw` flag), else with wolfCrypt; a piped input too. The block is taken in `start_hash()` (from
`open_file()`, or when a pipe's job starts) and released in `close_file()`, which finishing, a
read error, Ctrl-C and the end of the session all go through. `tests/test_sums.c` runs most
tests with the block taken by "someone else" (wolfCrypt, as before) and some with it free.

## `sha256hw.c`: the SHA-256 block (sha256sum, fetch)

[Design](../../docs/design/archives.md) §4.3. A wrapper over the SDK's `pico_sha256`:
`sha256hw_begin()` takes the block without waiting (the bootrom's SHA-256 boot lock, a hardware
lock that both cores and the bootrom respect) and starts a hash; `sha256hw_update()`,
`sha256hw_finish()`, `sha256hw_abort()`. One holder at a time, for a whole hash (the block keeps
the state between job steps); a `held` flag is tested first, since `pico_sha256_try_start()`
clears its state before trying the lock. Fed by the CPU a word at a time (4-byte aligned
buffers), no DMA: the job waits for each 4 KB chunk anyway, and DMA would claim a channel.
The first successful begin hashes two FIPS 180-2 vectors on the block; a wrong answer is logged
once (`sha256: the SHA-256 block gave a wrong answer; hashing in software`) and the block is
never used again. Core 0 only; TLS, SSH and Lua's `sos.hash` stay on wolfCrypt. Host tests:
`tests/test_sha256hw.c` (and `test_sha256hw_broken`, the same file built for a broken block)
over `tests/fake_sha256.c`, a fake `pico_sha256` made with wolfCrypt.

## `verify.c`, `signkey.c`, `sign.c`: firmware images and signing keys

[Design](../../docs/design/signing.md). Three jobs over the same parts: `imgread.c` reads an image through a
sector at a time (its shape by `core/updimg.c`, its board and largest size by `core/updboard.c`, its hash), and
`keyload.c` reads a key file (`core/keyfile.c`, which also writes them), works out the public half
(`core/k1key.c`) and wipes it. `core/updtrust.c` says what the board makes of a key, for `update install` too. Each call that takes up to 0.4 s
is a step of its own. `sign` shows and writes no signature that `core/k256.c` hasn't found right. `tests/test_verify.c`,
`test_signkey.c` and `test_sign.c` run them from typed lines (`tests/sign_fixture.h`), and `tools/sign-cross.sh` compares
`sign` with picotool on every image `tools/features.sh` builds.

## `sums_parse.c`: checksum lists (pure C, host tested and fuzzed)

How a name is shown (GNU's `\` escape for `\n`, `\r` and `\\`; other control
characters as `?`, but as they are in a hash line), a list split into lines of up to 4 KB (`line <n>: too long` beyond), each line parsed (GNU text and
binary, the escape form, BSD with the command's own tag, hex of either case and the right
length), and `sums_name_safe()`: no absolute name, no `..` component (split at `/`; a name is its
bytes, so `...` and `.. ` are names). `tests/test_sums_parse.c`; fuzz target `sums`.

## `gzip.c`, `unz.c`, `gz.c`, `gzw.c`, `bigjob.c`: gunzip, zcat and gzip

[Design](../../docs/design/archives.md) §5. zlib is the submodule `lib/zlib`, built from the list
in `cmake/zlib.cmake` for both the firmware and the host tests (`Z_SOLO`, `ZLIB_CONST`, SYSTEM
includes, no SOS warnings).

- **`gz.c` (pure C, host tested and fuzzed):** a gzip file's bytes in, the data out, on
  `inflate` (windowBits 15 + 16). It reads the members one after the other, looks at the bytes
  between them itself (another member's `1f 8b`, zero padding, or garbage), and never makes more
  output per call than the caller's buffer holds, whatever the pieces the input comes in. zlib's
  memory (~40 KB: its state and 32 KB window) comes from `gz_zalloc()`, under `HEAP_ZLIB`, all of
  it in `gz_init()`: the window, which zlib would take only at the first output, is taken there
  and lent to zlib when it asks, so a heap check made before `gz_init()` covers it (#761).
  `tests/test_gz.c` decodes the files GNU gzip made in `tests/data/archives/`
  (`tools/make-archive-fixtures.sh`) in pieces of many sizes; `tests/fuzz/fuzz_gz.c` checks that
  any input decodes the same in one piece and in pieces.
- **`unz.c`:** what stands in front of `gz.c` for its callers (`gunzip`, `tar`, `pkg`, `unzip`,
  `http_read()` and `man install`; the time zones still call `gz.c`), so that decoding can move to core 1
  ([service-places.md](../../docs/design/service-places.md) §2). The same functions, with one more
  answer, `UNZ_WAIT`: not yet. A caller then ends its step and waits for `WAKE_CORE1`; and it takes the
  input's end for the data's only once `unz_pending()` is false. Today `unz.c` decodes in the call and
  never says so. `tests/unz_late.c` does, at random: the callers' tests run a second time with it, as
  `<name>_late`.
- **`gzw.c` (pure C, host tested and fuzzed):** the other way, data in and one gzip member out,
  on `deflate` with windowBits 12 + 16 and memLevel 6 (~54 KB, `GZW_HEAP`, under `HEAP_ZLIB`;
  zlib's defaults would take ~262 KB). The header is `gzip -n`'s: no name, date 0. Never more
  output per call than the caller's buffer. `tests/test_gzw.c` reads its output back with
  `gz.c` and GNU gunzip (when the host has it) at every level; the gz fuzz target round-trips
  its input through both.
- **`gzip.c`:** the commands, as shell jobs: each step reads 4 KB, inflates or deflates into
  4 KB, or writes that out (gunzip: to `<name>.part`, gzip: to `<name>.gz.part`, synced once a
  second; zcat: as `shell_write_space()` allows), until `STEP_US`, at least one of them a step.
  The .part is installed (`files_install_part_as()`) only after `unz_finish()` or `gzw_done()`; an
  error, Ctrl-C or the session ending deletes it. gunzip has one decoder for all its files. Refused when the heap would keep less than
  64 KB free. The card through the file layer (`src/fs`, #1196), as the shell
  (`files_cred(sh)`): `fs_file_t` handles in the job, failures worded by `fs_strerror()`; the
  root is still not looked up. `tests/test_gzip.c` runs all three over a card in memory.
- **Pipes** ([binary-pipes.md](../../docs/design/binary-pipes.md) phase 2; #345): `-c` (gunzip
  and gzip) writes to the command's output instead of a `.part` (`to_out`, zcat's only way) and
  never deletes the input. After a `|`, all three are flagged `SHELL_STDIN`: with no file or
  `-`, the input is the pipe (`from_pipe`: `shell_read_in()` in the step, 0 bytes means come
  back next pass; the card isn't mounted for it) and the output is the command's. gzip refuses
  to write compressed data to the terminal (`-c` or a piped input without `> <file>` or
  `| <command>` after it, by `shell_output_piped()`). Into a pipe, a step writes what
  `shell_write_space()` allows; to the terminal, half of it (`\n` becomes `\r\n`). With the output
  going out, an error (a bad gzip stream after the data before it, `input failed` for
  `SHELL_IN_FAILED`) marks the line failed with `shell_job_failed()`: what went down is
  incomplete. Messages go through `shell_eprintf()`, never down the pipe.
- **`bigjob.c`** (shared with `fetch`): one archive job at a time across the shells.
  `bigjob_try_begin()` returns the running job's name when another holds the slot, and the
  caller says so with `shell_bigjob_busy()` (`busy: <command> is running in another shell`, or
  `in job <n>` / `in the foreground` when one of this shell's jobs holds it).

## `tar.c`, `tarread.c`, `extract.c`, `tar_parse.c`, `tar_create.c`, `tar_write.c`: tar t, x and c, to and from pipes

[Design](../../docs/design/archives.md) §6.

- **`tar_parse.c` (pure C, host tested and fuzzed):** an archive's bytes in, in pieces of any
  size, its entries and their data out (`tar_feed()`: header, data pointing into the input, end,
  error). ustar (with its prefix), GNU (`L`/`K` long names, base-256 numbers), pax (`x`: path,
  size, linkpath; `g` skipped) and v7 headers; the checksum unsigned or signed; two zero blocks
  end it. An entry with pax `GNU.sparse.*` keys comes `refused`. No allocation: long names and pax records go into fixed buffers (`TAR_NAME_MAX`,
  `TAR_PAX_MAX`), and an entry whose name doesn't fit comes with `refused` set rather than a
  cut name. `tar_name_clean()` is §6.3's name rules as a pure function (leading `/`, `..`, `.`
  and empty components, `path_name_check()` on each component). `tests/test_tar_parse.c` reads
  the archives GNU tar, bsdtar and python's tarfile made in `tests/data/archives/tar/`
  (`tools/make-archive-fixtures.sh`, `tools/craft-tar.py`) whole and in pieces;
  `tests/fuzz/fuzz_tar.c` checks that any input reads the same in pieces and that every name
  the rules accept stays under the target.
- **`tarread.c`:** the archive read a piece of work a call (`tarread_step()`), from the card or a pipe:
  4 KB read, inflated into 4 KB when it starts with gzip's magic (`unz.c`), or fed to the parser, which
  gives an entry or a piece of its data. While the caller writes a file, its data comes in whole 4 KB
  pieces.
- **`tar.c`:** the command, as a shell job: each step calls `tarread_step()` and lists an entry, or hands
  it or its data to `extract.c`, until `STEP_US`. `tests/test_tar.c` runs it over the card in memory, and again
  over ext4.
- **`extract.c`:** what an archive's entry becomes on the card, apart from the archive's format, for
  `tar x` and `unzip`. `extract_skip()` (an entry that was to be extracted and isn't) makes the
  command fail at its end; `extract_pass()` (an existing file, a link) doesn't. A file's data goes
  to its `<name>.part`; with no room for one beside the file within `partname.h`'s 253 bytes
  (`part_name()` says so: a directory path of about 247 bytes or more), to
  `<target>/<cmd>-<8 hex digits>.part` (#1427; archives.md §6.4), which stays private there
  and is renamed only while it is the file the run made (its `fs_id_t`). Each file is renamed into place, over an
  old one with `FS_RENAME_REPLACE` (`-f`). An entry's path may have 511 bytes
  (`EXTRACT_PATH_LEN`); the archive's and the target's are typed, 255. The job holds the
  paths (`dest`, `part`, `work`): none is on the stack, and the last parent found whole is
  kept as a length and a keyed hash. The joined path is checked again with
  `path_resolve()`, every create is tested by the layer, and the archive itself
  is never a target. The paths this run created are kept as sorted 64-bit hashes, so a file it
  made is replaced without `-f` (a name is its bytes: one differing only in case is another
  file). A directory made with no record in the pool below (on the way to a file, or by its
  entry with no room there) has a second hash, of its path with its identity (`seen_made()`):
  an entry that comes for it later is that directory's only if what the name leads to then
  has that identity (`dir_made()`), else it takes what is there as a directory from before
  the run. The card through the file layer (`src/fs`, #1196), as the shell (`files_cred(sh)`),
  failures worded as before. Dates: a file's as its `.part` closes, with its mode
  (`fs_close_as()`, no second lookup of the name, #681; a `.part` in the target directory
  closes with the date alone, `fs_close_at()`), a directory's as it is made
  (`fs_set_times()`; over FatFs nothing
  dated a directory again afterwards, ext4.md decision 21). The directories to date at the end
  are in a pool in the job (`EXTRACT_DATES_POOL`, 4,352 bytes: 20 bytes and the path below the
  target for each; one that doesn't fit is dated as it is made). The 20 bytes hold the
  directory's identity (`fs_id_t`), taken in the pass that made it: the end looks at what the
  name leads to and sets the date and mode in the same pass, only on that directory
  (`dir_still()`), and the log says once when one was left as it is. A stop finishes the first
  `EXTRACT_STOP_DIRS` (16) of them in its one pass and leaves the others as they were made,
  or with the entry's mode where that allows less (`stop_dirs()`, #1748; a record's `DIR_OPEN`
  marks a directory made on the way to an entry, 0755). An entry whose date the parser
  can't read keeps the extraction's, said once an archive (#1330). `tests/test_tar.c` tests it
  through `tar x`.
- **`tar t`/`tar x` from a pipe** ([binary-pipes.md](../../docs/design/binary-pipes.md) phase 3;
  #347): the mode word without `f`, or `f -`, after a `|` (`from_pipe`; refused with `tar: no
  archive` when nothing is piped in). The step reads with `shell_read_in()` (0 bytes: come back
  next pass). Gzipped or not is known only from the first two bytes, so `sniff()` reads until
  they're in; the command checked the heap for the worst case (the job plus `GZ_HEAP`) before
  the job started, and a decoder that no longer fits fails there, before anything is created.
  `SHELL_IN_FAILED` ends the job with `input failed`. `tf`'s lines are output (`shell_write()`,
  as fast as `shell_write_space()` lets it, so `| grep` and `| more` work); messages go through
  `shell_ewrite()`, never down a pipe or into a `>` file.
- **`tar_write.c` (pure C, host tested):** the other way: the header blocks for a file or a
  directory (ustar, 0644/0755, uid/gid 0, no user names; the name split into ustar's prefix
  where it can be, a pax `x` record with `path` where it can't; sizes from 8 GB in base-256)
  and the end (two zero blocks, padded to GNU's 10240-byte record). `tests/test_tar_write.c`
  reads its headers back with `tar_parse.c` in any split and has GNU tar and bsdtar list and
  extract them (`tests/tar_tools.h`; skipped when the host lacks them); the tar fuzz target
  round-trips its input as a name.
- **`tar_create.c`:** `tar cf`/`czf` as a shell job (`tar.c` reads the words): each step
  reads a directory entry and writes its header, or reads 4 KB of a file and writes it (through
  `gzw.c` for `cz`), until `STEP_US`. The walk's stack is in the job: per level an
  `fs_dir_t`, the entries read from it and its path's length, at most 16 levels; at most 4
  directories are open at a time, so a deep walk leaves room in the layer's `FS_HANDLES` (32,
  shared with SFTP and the other jobs): a level closed to make room is opened again on the way
  back and read past what it gave. Skips the archive and its `.part`, files being written (`FS_BUSY` at
  the open), unreadable files, and an entry whose whole path is over 511 bytes (`ABS_LEN`; the
  paths typed on the line are 255 at most). The card through the file layer, as the shell
  (`files_cred(sh)`). Output to `<archive>.part`, put in place by `files_install_part()`. The
  card's dates are UTC, so they go into the headers unconverted. `tests/test_tar.c`
  makes archives on the card in memory, has GNU tar and bsdtar list and extract them, and extracts
  them again with `tar xf`.
- **`tar c` to the output** ([binary-pipes.md](../../docs/design/binary-pipes.md) phase 4; #350):
  the mode word without `f`, or `f -` (`to_out`, `tar_create()` given no archive). Refused when
  the output is the terminal (`shell_output_piped()` false): it needs `> <file>`, `| <command>` or
  `f <archive>`. No `.part` and no install: `put()` fills a 16 KB queue (`QUEUE`, one piece of
  work's worth) from the heap, and `send_queue()` empties it as far as `shell_write_space()`
  allows before each piece, so the walk waits for the next command to read. A stop leaves the
  stream cut (`the archive is incomplete`, `shell_job_failed()`). The summary line and every
  message go through `shell_eprintf()`/`shell_ewrite()`; with `v` the names do too when the
  archive is the output (#365, as GNU tar does), and are output otherwise (`say()`).

## `unzip.c`, `zip_parse.c`: unzip

[Design](../../docs/design/archives.md) §11.

- **`zip_parse.c` (pure C):** the end record, a directory entry and a local header read from bytes
  the caller has. An entry comes out with its kind, sizes, date, mode and, when it can't be
  extracted, why (`refused`).
- **`unzip.c`:** the command, as a shell job: the end record looked for from the end back, the
  directory checked whole, then each entry listed or handed to `extract.c` (as `tar x`), its data
  stored or through `unz.c` without gzip's header. A file whose size or CRC-32 is wrong is dropped
  (`extract_file_drop()`) and the run goes on. `tests/test_unzip.c` runs it over the card in memory
  and over ext4, `tests/fuzz/fuzz_unzip.c` on any input (`tests/unzip_host.h` is both's shell).

## `stage.c`: staged writes and the sweep at mount (pure C over the file layer, host tested)

Files SOS keeps under `/sys`, `/var/conf`, `/var/mail` and `/var/lua` are written through a
stage (docs/design/fs-layout.md §4):
- **`stage_open()`** opens `<tmp>/<n>.new` in the staging directory with the target's protection
  (`stage_dir_for()`, which takes the cred: `/sys/tmp`, `/var/conf/tmp`, or for `/var/mail` and
  `/var/lua` the stager's own `/var/tmp/<uid>`, made 0700 and theirs if missing, root's and the
  system's `/var/tmp/0`: permissions.md §5). `<n>` is 8 hex digits, a
  counter; `.new` is created only if new. The caller writes with `fs_write(&st.f, ...)`.
- **Who:** `stage_open()` takes the caller's cred (`src/fs/fs.h`), kept in the `stage_t`, and
  every name the stage changes goes through the layer as that cred: `FS_SYSTEM` for `man
  install` and `timectl zone install` (fixed sources), `files_cred(sh)` for `tls roots add`. The sweep and `sd format`'s layout take `FS_SYSTEM`.
- **State:** the stage's own is in the caller's `stage_t` (ext4.md §4.6, rule 7), the layout
  check's failing path in a buffer the caller passes; only the name counter is shared, as a hint
  (`.new` is created only if new).
- **Results** are the layer's `fs_err_t`, worded by `fs_strerror()`: a changed card is
  `FS_STALE`, a target outside a staged tree `FS_INVAL`, a name taken `FS_EXIST`.
- **`stage_close()`** (optional) closes it for a caller that checks the complete file first
  (`stage_new_path()`): `timectl zone install` reads the whole bundle before it commits.
- **`stage_commit()`** renames `.new` over the target in one call: `fs_rename()` with
  `FS_RENAME_REPLACE` when the target is there, one journal transaction that moves the old file
  to the ext4 backend's removal directory, which removes it (ext4.md §5.2, patch 3). A cut leaves
  the old file or the new one at the target. **`stage_commit_new()`** never replaces
  (`FS_EXIST`). **`stage_abort()`** removes `.new`.
- **`stage_sweep()`** runs at each mount of an adopted card (`owners_mount()`, below). It empties
  `/sys/tmp`, `/var/conf/tmp` and the files at `/var/tmp`'s top, and **`stage_sweep_dir()`** one
  user's `/var/tmp/<uid>` as that user, at most 16 files a directory and mount: a `.new` a cut left, and the
  `.dst`, `.old` and `.new` files an image from before the replace by one rename left, which it
  removes and never acts on. It logs only a directory it can't read, or no memory to sweep
  (`sd: staging: ...`).

Callers: `man install` (each page), `timectl zone install` (download and `--from`), and `tls roots add`.
`tests/test_stage.c` runs on the layer's card in memory and, as `test_stage_ext4`, on an ext4 RAM
disk, where it cuts power after every write of a commit, and of a sweep. It checks the target is
the old file or the new one, whole, that the old file a replace displaced doesn't stay in the
removal directory, and runs `e2fsck -fn` on every cut image.

- **The layout** (`stage_layout()`): each directory of permissions.md §5 with its mode, all root's.
  `stage_make_layout()` makes it for `sd format`, narrows the top and `lost+found`, and
  `stage_put_right()` sets a directory's owner and mode only where they differ.
- **The gates** (`stage_gates()`, docs/design/groups.md §5): `/sys/bin/<runtime>`, an empty regular
  file per runtime whose owner, group and mode say who may start it; `stage_gate_put()` makes a
  missing one (root's, at its default mode: Lua's 0755, a new runtime's 0700; a failure removes
  what it made) and leaves one that is there as it is, or with `reset` (`sd adopt`) puts its owner
  and mode back. `stage_make_layout()` and the mount's repair (`repair_gates()`, owners.c) make
  them, after the directory. `stage_gate_allows(starter, gate, &why)` is the test: the starter's
  credential and groups against the file's owner, group and mode by `fs_access_ok()`, read as
  the system and never mounting a card. With no card, one that isn't adopted, no such file or one
  that can't be read (a read error, not a regular file) it is closed to all but root, `why`
  saying which (`FS_NOCARD` for the first two). Lua's start asks it (`gate_refusal()`, script_host.c).

## `owners.c`: whose the card is, the repair, the homes (pure C over the file layer, host tested)

docs/design/permissions.md §5, §6. `sd format` writes `/sys/owners` (`owners_write()`): the
configuration's id, 8 bytes from the owner secret (`cardkey_owners_id()`), as 16 hex digits.
At every mount `sdcard.c` calls `owners_mount()` with the id and the configuration's users:
- the file is compared (`owners_read()`) and the layer told (`fs_set_card_owners()`): a card
  without it, or naming another configuration, is *not adopted*. The layer then refuses every
  ordinary credential on every path (`FS_ACCES`, worded by `fs_strerror()`: src/fs/README.md),
  and nothing runs from it: cron (`cron_port_card_adopted()`) and the boot script ask
  `fs_card_not_adopted()`. Nothing below touches such a card;
- the layout is put right (made where missing, owner and mode where they differ), and each
  user's home (`/home/<name>`) and staging directory (`/var/tmp/<uid>`; root's `/var/tmp/0`)
  made 0700 and theirs, or put right; one whose owner is someone else is left alone. Each change
  goes to the log (`sd: owners: ...`);
- the sweep: `stage_sweep()` as the system, then each `/var/tmp/<uid>` as its user's own record
  (`files_cred_own()`), as the system when the number is no user now, not at all for a user with
  no record this boot.
The gates (`/sys/bin/<runtime>`) are made if missing (`repair_gates()`), never put right: their
owner and mode are root's choice (groups.md §5.2). `sd adopt` resets them (`adopt_gates()`).
`owners_user_add()` is `user add`'s part (`sdcard_owners_user_added()`), on a mounted adopted card.
`owners_adopt()` is `sd adopt`'s part (docs/design/permissions.md §6; `cmd_adopt()` in `sdcard.c`
asks root and calls it), on a mounted card whose file names another configuration: every home
(directory of `/home`) is kept only for a user with its name and its owner's uid, else given to
root at 0700 (`stage_put_right()`; the inside isn't walked); root's scheduled entries are switched
off, and every other user's removed, through the hook it is given (`cron_switch_all_off()`); every `/var/tmp/<uid>` is emptied as
the system (`empty_tree()`: files, links not followed and directories, to any depth the path buffer
holds, failing before the id if it can't); an entry of `/home` that isn't a directory is given to root
too; the top-level entries that aren't root's are named; then
`owners_write()` and `owners_mount()` as at a mount. The directories are read with
`fs_dir_tell()`/`fs_dir_seek()`, one entry at a time with none open while it is changed, up to
512 entries each (more: refused before the id is written). A card without the file is refused.
Step 6 will add the per-user mail directories to it (a TODO marks the place). Each line goes to
the shell and the log (`sd: adopt: ...`).
`files_home_dir()` (files.c) is where a user's shell, SFTP session and `cd` alone start: the home
(`/home/<name>`, root's `/root`) when it is a directory of theirs, else `/`. `tests/test_owners.c`, and its ext4 twin.

A `~` typed at the shell is the same home (`shell_home()`, files.c), but a line with one is refused where
`files_home_dir()` gives `/`.

## `openfiles.c`: open files for core 1 (pure C but for the layer, host tested)

The files and directories that a program on core 1 has open, by number, and the calls on them: open, read,
write, seek, stat, rename and so on, in C's terms. It knows no mailbox, core or shell: the owner passes a
request, 4 KB for its data and the credential, calls it again on the next pass while it isn't finished, and
closes what is left open at the end. Native programs use it (docs/design/native.md §12). The calls' numbers,
flags, errors and structures are in `openfiles_abi.h`, a promise to programs on the card. Built with `NATIVE`
or `PYTHON`. `tests/test_openfiles.c`, its ext4 twin, and `fuzz_openfiles`.

## `path.c`: paths (pure C, host tested)

- **`path_resolve()`** turns a path typed in a shell into an absolute one, with `.` and `..`
  resolved against the working directory.
- **`path_names_dir()`, `path_ends_in_dots()`** look at a path as typed, since the resolver
  drops how it ends: a trailing `/` means a directory, and nothing is removed or moved by the name
  `.` or `..`, as on Linux. A command checks with them (`asdir.h`) before it uses the resolved path.
- **`path_is_protected()`** decides whether a path is protected (`/sys` and what's in it,
  `/var` itself, `/var/conf` and what's in it) the way the card reads it: `/` alone separates,
  and a name is its bytes (`/SYS`, `/sys.` and `/sys\x` are other names, not protected), so
  `//sys/x` and `/docs/../sys/x` are protected. `..` is read both ways: as `path_resolve()` goes
  up and as FatFs stayed put on exFAT, which has no `..` entries; that only refuses more.
- **Fails closed:** a path too long to check counts as protected.
- **`path_name_check()`** checks one name a user or an archive gives (each component of a name in
  a tar archive) before anything is created under it, by Linux's rules (#1426): not empty, `.` or
  `..`, no `/`, at most 255 bytes. Every other byte is a name's.
- **`path_remote_name_check()`** is for a name a server or a sender suggests (a download's URL, a
  mail attachment, an IMAP folder): the same, and no control characters (C0, DEL, C1).

## `bigjob.c`: one archive job at a time (pure C, host tested)

`fetch`, `gunzip`, `zcat`, `gzip` and `tar` ([archives.md](../../docs/design/archives.md)
§5.2) each hold tens of KB of heap while they run, so they take turns across all shells and
jobs: `bigjob_try_begin(name, shell_job_owner(sh))` admits one (NULL) or names the one running,
which the command reports with `shell_bigjob_busy()`; `bigjob_end()` with the owner kept from
its start when the job ends, however it ends. The owner is the line's, so it follows a job
through Ctrl-Z, `bg` and `fg`.

## `sdstat.c`: the bus's counters (pure, host tested)

The `sd-bus` health check's counters (docs/design/health.md §9.9, §9.10): `sdcard.c` adds what
passes its wrappers, and the driver's own report lines are counted here, by the function they come
from: its debug lines (`debug_message_printf()`, with `USE_DBG_PRINTF` on `sd_card_spi.c` alone)
and its error lines (`sdstat_error_line()`, from `sdcard.c`'s `error_message_printf()`). **What
the driver calls from inside itself counts and returns**: no formatting, no log, no call into
`sdcard.c`, the file system or the log files, no waiting. The `sdstat-leaf` host test checks that
`sdstat.c` references nothing but `countcheck_sd_kind()`.

## `sdfail.c`: the failure that is kept (pure, host tested)

A card that stops answering fails every call after it, and the log in RAM (4 KB) is soon full of
those. `sdstat.failed` keeps the first failure of the last run of them: what was asked, where,
the driver's code, the time, the card job, the clock and the sectors written since the card was started.
A write that works ends a run (not in a format, where lwext4 lets go of its blocks after the write
that failed), and so do a mount that works and a card job that has the card; a read ends only a run
that began with a read. A start of the card alone doesn't: the retry of every minute can start a
card that then gives no data. The record stays until another run begins. `sd info` shows it, mounted or
not, and `format_run()` words a failed format with it. Of a run's failed writes `sdcard.c` logs
the first `SDFAIL_WRITES_SAID`, then one line for the others: when a write works, the card is
started again, its job ends, or a second after the last (`sdcard_poll()`).

The log writer's quiet remount waits a minute after any mount attempt
(`sdcard_last_mount_us()`), so a failed mount (about 4 s on a card that won't initialise) and
the retry never fall in one main-loop pass: together they reached the 8 s watchdog on dev-1.

## `card_check.c`: the card's health checks

The card's checks for `health` ([docs/design/health.md](../../docs/design/health.md) §9.3,
§9.9), moved here from `core/` by #287; `core/health_board.c` lists them. Each is a step function
(`health_step_t`, `HEALTH_MORE` until it's done) that reads, and a pure judge that words the
result.

- **`card`** (`card_check_step()`, background, every 6 hours; `core/statecheck.c` judges): it
  yields to whatever owns the card (`sdcard_health_state()`'s `busy`, or files held while
  mounted) and never mounts one. On a mounted card it looks at `/sys/log` and `/var/conf/tls`,
  and when roots were approved (`certs_hash` in the settings) hashes `/var/conf/tls/roots.pem`
  2 KB a step with wolfCrypt against that hash, holding the files layer (`files_hold()`) in
  between so a format or unmount waits. A card that changed between steps (its mount `generation`) ends it as a SKIP.
- **`sd-bus`** (`sdbus_check_step()`, background, every 10 minutes; `core/countcheck.c`
  judges): the counters `sdcard.c` and `sdstat.c` keep in RAM since the last initialization
  (failed reads and writes, retries, timeouts, the clock). Nothing is sent to the card.
- **`sd-check`** is in `core/` (`fullcheck_sd_step()`, `fullcheck_judge_sd()`): what
  `sd_check.c` last left there with `fullcheck_sd_set()`.
- **Test builds** (`SOS_TEST_COMMANDS`): `card_check_dump()` and `sdbus_check_dump()` give
  `health state-dump` the lines the two background checks read.

## `sdfault.c`: injected write and read faults (test builds only, host tested)

`sd fault fail <N>`, `sd fault reboot <N>` and `sd fault read <N>`, in images built with
`-DSOS_TEST_COMMANDS=ON` only, for testing how the card's writes fail on a board ([design
§10.4](../../docs/design/sd-check.md#104-fault-injection), usage in
[development.md](../../docs/development.md#test-commands-sd-card-write-faults)). `sdfault.c`
counts writes and decides. `write_blocks_fed()` in `sdcard.c`, through which every card write
reaches the driver (the file system's, the layer's chunks, the header writes), asks it once per
write. It fails the write, or closes the driver's open multi-block write and resets the board
(`fault_test_reset()` in `core/fault.c`, so the next boot says why). `read_blocks_logged()` asks
it once per read too: `sd fault read <N>` fails read N with a CRC error without reading the card,
for the `sd-bus` health check. In other images, neither the hook nor the file is built.
`tests/test_sdfault.c` covers the counting.
