# files: SD card and file commands

The SD card library ([no-OS-FatFS-SD-SDIO-SPI-RPi-Pico](https://github.com/carlk3/no-OS-FatFS-SD-SDIO-SPI-RPi-Pico))
provides the SPI driver (`lib/sdcard`) and FatFs (`lib/fatfs`; exFAT, SOS mounts no other format,
long file names), both copied into the repository with SOS's changes listed in each copy's
`SOS-CHANGES.md` (docs/design/sd-vendor.md). Only the part the SPI slot needs is copied: the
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
  card's core 1 code (`sdcard.c`, `sdcrypt.c`, `readahead.c`, `sdstat.c`, `sdfault.c`).
- **Mounting:** `sdcard_mount()` mounts the card the first time something needs it: a file
  command, SFTP, or the TLS root certificates. Not after `sd unmount` (or `sd check`): then
  `mount()` refuses everyone until `sd mount`, a card put in (card detect) or a confirmed
  format clears `unmounted_by_hand` (#766). Tab completion never mounts it
  (`sdcard_mounted()`): it lists directories only once the card is mounted.
- **A card that stops answering** (#191): the block hooks flag the driver's "not there" errors
  (`note_failure()`: no response, no device, not initialized; not CRC or write errors), and
  `settle_lost()` drops the dead mount outside any FatFs call (`drop_card()`: what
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
  locked or unsupported card. `mount()` and `sd check` both start with it; afterwards
  `card_read()` reads the volume, decrypted on an encrypted card. These helpers
  (`card_status()`, `card_initialize()`, `card_read()`, `card_write()`) call the driver and the
  block hooks directly, as the library's FatFs glue does, so sdcard.c includes no `diskio.h`.
- **`sd check`** ([design](../../docs/design/sd-check.md)): console only, refused while the
  card is mounted or files are held. It sets `checking` for the whole check: `sdcard_mount()`
  and `sdcard_mount_retry()` then return false without touching the card, and the other `sd`
  subcommands refuse. It unmounts the layer's volume (`fs_unmount()`: nothing left for a path
  call to mount the card from), opens the card with `card_open()`, allocates the
  checker's state and a 16 KB cluster window (8 KB, then 4 KB, if memory is short) from
  `HEAP_FILES`, and runs as a shell job of about 20 ms a step, reading through
  `card_read()`. `sdcard_owner_gone()` (`config reset`) sets `check_stop`, tested before every
  step. Every end (finished, Ctrl-C, stopped, or refused once started) goes through
  `check_end()`: the memory wiped and freed, `crypt_off()`, `STA_NOINIT`, `checking` cleared,
  `unmounted_by_hand` set, and the last line printed and logged. The job's budget (sector
  reads per `fsck_step()`) doubles or halves to keep a step near 20 ms. Report lines lose
  their control characters on the way to the terminal (names come from the card).
- **`sd check fix`** (design §10.3): the same command and job around `fsck_repair.h`
  (`fsck_repair_state_size()` plus the same window). At `FSCK_PLAN` the step prints the check's
  summary and the plan (`fsck_plan.c`), then asks `yes` with `shell_ask()` and ends the job;
  `checking` stays set and the job's memory is kept (`fix_asking`). `on_fix_confirm()` ends it
  through `check_end()` on anything but `yes` (or after `config reset`), else calls
  `fsck_repair_confirm()` and runs the job again: the repair, then the final check. A question
  the console drops unanswered (it locks itself, which ends what runs on it) is ended by
  `check_orphaned()`, called from the `sd` commands, `sdcard_mount()` and the log writer's
  retry. Writes go one sector at a time through `card_write()`, so through the layer and
  `sd fault`'s hook; the first that fails stops the repair. `check_end()` syncs the driver
  after any write. Its lines are logged as `sd: check fix: ...`.
- **A card job's hold** (`sdcard_hold_*`, [card-jobs.md](../../docs/design/card-jobs.md) §5.1,
  §5.4): the unmounted card for a job on core 1, with `checking` set as for `sd check`. Every
  begin initializes the card afresh (`forget_card()` first). Raw mode starts the card without
  refusing its kind (a locked card or another board's is read as it is) and turns the layer off
  straight after, so no key is held; Volume mode opens it with `card_open()`.
  `sdcard_hold_read_raw()` reads the card's own sectors through `read_blocks_logged()`;
  `_read()` and `_write()` go through `card_read()` and `card_write()`, so through the layer.
  Every call checks the view's size. `sdcard_owner_gone()` during a hold sets `hold_stop`, which
  refuses every later read and write, and asks the hold's task on core 1 to stop
  (`core1_stop()`, only when that task is the one running); `crypt_off()` waits for
  `sdcard_hold_end()`, since core 1 may be inside the cipher. `_end()` leaves the card as
  `sd check` does, unmounted by hand by the job's command. Beside it, the ext4 test's
  `sdcard_ext4_test_*` (test builds), which ext4 folds into it.
- **`sd` command:** card information, a benchmark, and, on the console only, the SPI clock,
  formatting (encrypted unless `plain`; an encrypted format shows the card's key once, at the
  end), unmounting, checking and repairing.
- **File dates:** the library's `get_fattime()` and `time()` read the RP2350's always-on timer,
  which `time/timesync.c` keeps equal to the system clock.

## `sdcrypt.c` and the encryption layer: encrypted cards (pure C, host tested)

```
FatFs ──► sdcard.c layer ──► driver          physical sector 0     header (plain)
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
- **The layer** sits in `sdcard.c`'s existing block hooks (`card.read_blocks` etc.), so FatFs
  and everything above it don't change. Reads are decrypted in place; writes are encrypted into
  a 4 KB buffer a chunk at a time, since the caller's buffer must stay as it is. The sector
  count FatFs sees is 8192 smaller.
- **Memory:** the layer's state and its 4 KB write buffer (7.5 KB together) are allocated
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
- **`sd format`** writes a new header (both copies) and turns the layer on before `f_mkfs`, so
  the volume is written encrypted. `sd format plain` also clears the backup header, which
  `f_mkfs` doesn't overwrite, so the card can't look encrypted again.
- **Speed:** AES is wolfSSL's Thumb-2 assembly (the inline version, `thumb2-aes-asm_c.c`,
  enabled for `aes.c` in `CMakeLists.txt`; issue #59): about 1.1 / 1.0 MB/s encrypted write and
  read. Its two 1 KB tables stay in flash, and the XIP cache holds them. wolfCrypt's C AES
  managed about 690 / 650 KB/s with its 8.4 KB of tables in SRAM, and a third of that with them
  in flash, where varied data kept missing the XIP cache.
- **Old data:** `f_mkfs` writes only the filesystem's structures, so formatting a used plain
  card encrypted leaves its old files readable in the clear until they're overwritten.
- **Host tool** `tools/host/sdcrypt.c` (OpenSSL's libcrypto) reads a card or image on a PC with
  the key shown when the card was formatted, kept in a file; `tests/test_sdcrypt.c` checks the device code against
  it and decrypts a test image with it.

## `readahead.c`: read-ahead in the card layer (pure C, host tested)

FatFs reads directories, the FAT and the allocation bitmap one sector per call, and each call
was one card command: 0.78 ms a sector on dev-1 (encrypted), against 0.46 ms each for 8 read
together (#357, #1007).

Under ext4 it is on too (docs/design/ext4.md §9.5; decision 49 there): lwext4 reads its
metadata a block (8 sectors) at a time through its cache, which goes straight to the card, but a
file read in pieces under a block reaches the card a sector per call, in sequence. A `cat` of a
2 MB file took 3.8 s with it against 7.5 s without on dev-3's encrypted card.

- **When:** a single-sector read of the sector after the last one, or just past the run held,
  reads the next 8 in one command and keeps them; the reads that follow come from RAM. A read
  that doesn't follow on (a FAT lookup) reads only its sector, so random access costs what it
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
  unmounted (`sd check`) don't use it.
- **Errors:** a read-ahead that fails (a bad sector further on) reads the one sector asked for
  alone, and no read-ahead is tried again until the next mount. The failed read-ahead still
  counts and logs as a failed read (`sd-bus` health), like any other.
- **Counters:** the card's read counters (`sd info`, `health state-dump`) include the sectors read
  ahead that FatFs never asked for, and count a read-ahead as one read.
- **`sd fault read <n>`** (test builds) fires at the layer, per read request (FatFs's or
  `sd check`'s), before the read-ahead: the request fails whether or not its sector is held, and
  the read-ahead is left as it was.
- **Tests:** `tests/test_readahead.c` against a fake card: commands per scan, the volume's end,
  failures, and random reads and writes checked against the card's contents.

## `bounce.c`: card sectors through SRAM (pure C, host tested)

The card's transfers reach SRAM only (psram.md §3.2). Under ext4, lwext4 hands the layer its
cache blocks (PSRAM on the Plus 2 W) and callers' own buffers. So `sdcard_volume_read()` and
`_write()` (the `SOS_FS_EXT4` build) send a PSRAM buffer through an SRAM one, a chunk at a time.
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
for the card)". While a job runs, `sd` and `sd info` show `card_job_progress()`; other card
users are told "the card is in use by <job>"; the `card` health check is busy with "<job>
running".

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

## `dirtable.c`, `dirtable_ff.c`, `dirtable_board.c`: directory tables (#1008, `SOS_FEATURE_DIRTABLE`)

`dirtable_ff.c` and `dirtable_board.c` are in `src/fs/fat/` since #1198 (FatFs's code, behind the
backend); `dirtable.c` stays here.

An in-RAM index of large directories, so FatFs finds a name or a free run of entries without
scanning the directory ([design](../../docs/design/dir-table.md)). **On by default** since
2026-12-06 (§11 phase 5); `-DSOS_FEATURE_DIRTABLE=OFF` builds without them.

- **`dirtable.c`** (pure C, host tested): one table per large directory (at most 4, 32 KB in all,
  512-byte chunks): sorted 16-bit name keys (`namehash.c`'s FNV-1a, folded), a used-entry bitmap,
  and a map of the directory's cluster numbers (§4.7), so a seek skips the FAT. Marks for
  directories too big or out of memory, eviction, the idle release, the pressure flag.
- **`dirtable_ff.c`**: the hooks' side in FatFs (SOS's hooks in `lib/fatfs/source/ff.c` call it from
  `dir_find()`, `dir_alloc()`, `dir_register()`, `dir_remove()`, `dir_sdi()`, `dir_next()` and
  `LEAVE_FF`). With `SOS_DIRTABLE_VERIFY` (Debug images and host tests) every table answer, hint
  and cluster jump is repeated with a scan; a difference logs "dirtable self-check: ..." (error),
  drops every table and uses the scan's answer.
- **The directory seek in `lib/fatfs/source/ff.c`** (#1036, always built): `ffx_dir_seek()`
  (`fs/fat/ffx.h`), a seek in an open directory by offset. FatFs has none: `f_readdir()` only goes forward. Lua listings
  that open a directory again go to their place with it (`src/lua/lua_held.c`); `dir_sdi()`
  walks the chain to it, or jumps by the table's map.
- **The directory size fix in `lib/fatfs/source/ff.c`** (#1083, a FatFs fix, so the host tests'
  plain FatFs has it too): an exFAT
  directory that one new name stretches by two clusters (512 B clusters and a name of 211 or more
  characters). Unfixed FatFs, R0.16 included, either recorded the size one cluster short (sd
  check: a cut set, lost clusters) or, for a contiguous directory or the root, failed the create
  with `FR_INT_ERR` and lost a cluster. `dir_next()` now counts each stretch before the next.
  Test: `a_name_that_stretches_a_directory_by_two_clusters` in `tests/test_dirtable_diff.c`.
- **`dirtable_board.c`**: SOS's side. Memory comes from `HEAP_DIRTABLE` (`mem` lists it) through
  `heap_alloc_reserved`, and only while the largest free block keeps the reserve + 16 KB.
  `crypt_off()` drops every table (unmount, card lost, format); `sdcard_poll()` runs the pressure
  drop and the 10-minute idle release. Memory refused anywhere else (`heap_alloc_reserved` for
  another tag, TLS admission, a Lua script) raises the pressure flag (`heap_pressure()`), and the
  next poll gives the tables back. On core 0's main loop, admissions (`heap_admits()`) and the
  allocations that fail an operation (`heap_alloc_or_reclaim()`, #1081, #1088) take them back at
  once and try again (`heap_reclaim()`).
- **`sd dirtable on|off|stats`** (test builds): tables on or off (off drops them), and the counters
  (tables, maps, bytes against the budget, lookups, hints, jumps, self-check mismatches).
- **Tests:** `tests/test_dirtable.c` (the module against a model), `tests/test_dirtable_diff.c`
  (FatFs with and without tables, two volumes, image against image), `fuzz_dirtable`, and
  `tests/maildir_bench.c` (sector counts, by hand).

## `files.c`: the file commands

`ls`, `cd`, `pwd`, `cat`, `cp`, `mv`, `rm`, `mkdir`, `echo`, in any shell (`> file` is the
shell's redirect, a quiet `tee`: `pipe_file_*()` here). Each shell has
its own working directory (`shell_t.cwd`).

- **Arguments:** the path commands take their words (`runv`, shell.h), each path one word, so a
  quoted or escaped name may hold spaces (`cat 'my file'`, `cp a\ b c`). `path_args()` checks
  the count (an empty word counts as missing) and prints the command's usage line;
  `resolve()` makes each word absolute against the working directory. `pwd` and `echo` take the
  joined text (`run`). `tests/test_files.c` runs them from typed lines over a card in memory.
- **The card:** through the file layer (`src/fs`, #1196), as the command's shell
  (`files_cred(sh)`): `ls` and Tab list with `fs_opendir()`/`fs_readdir()` (the dates from the
  entry's UTC seconds, a file being written as one with none), `cat` and `cp` read and write
  `fs_file_t` handles in their jobs (internal RAM: the FatFs `FIL` inside is a DMA target), and
  `mkdir`, `mv`, `cp`'s `.part` and tee's file go through `fs_mkdir()`, `fs_rename()`,
  `fs_remove()` and `fs_open()`. `pipe_file_open()` takes the line's shell for it. Each command
  still checks `files_write_allowed()` first, and words a failure with `fs_strerror()`.
  `files_sync_if_due()` syncs a layer handle about once a second.

- **Jobs:** `ls`, `cat` and `cp` run as shell jobs, a bounded amount of work per main-loop pass
  (see `shell/`). Ctrl-C stops them, and a stopped `cp` removes its partial copy.
- **Open files:** `files_hold()`/`files_release()` (`holds.h`) count the holders of open files:
  running jobs, SFTP transfers, a staged write while its `.new` is open (`stage.c`), Lua's
  held file (`lua/lua_held.c`) and mail's open messages, drafts and downloads (`mail/`) (#849). `files_holders()` is the count the refusals show. While a file is held it can't be removed or renamed, and the card
  can't be formatted or unmounted. A hold is the card it was taken on (`files_card()`, i.e.
  `fs_card_id()`, 0 while none is mounted): one from a card since pulled and mounted again no longer counts, so a
  forgotten holder (an idle SFTP handle, the pager) doesn't keep `sd format`, `sd check` or
  `sd unmount` refusing, and its late release doesn't release a newer holder (#446).
- **A card that changes under a job (#446):** after a pull and a remount, a path names a file on
  the card mounted then. Work that carries a path from one pass to the next asks
  `files_card_changed(hold)` first and stops with "the card changed", touching nothing: the
  `.part` deletes of `cp`, `tar x`, `tar c`, `gunzip`/`gzip` and `fetch` (and gzip's input
  delete), `tar c`'s directories opened again by path, tee's and `>`'s late open (the card is
  taken at the line's parse, `pipe_file_check()`), `stage.c`'s close, commit and abort, and
  `man install`. The editor refuses the first save onto another card and saves on a second Ctrl-S.
  Lua's writes: below and `src/lua/README.md`. Work done within one call needs no check.
- **`files_write_allowed(sh, path)`:** every change to the card passes this one check: the
  file commands, SFTP (`ssh/sftp_fs.c`) and Lua's `sos.write` etc. Everything is allowed except
  changes under `/sys` (system data: the log files, the manual pages, the time zone bundle) and
  `/var/conf` (settings: TLS roots, mail accounts), and to `/var` itself (renaming it would
  take `/var/conf` along), which need root's credential (`FS_CRED_ROOT`, held by the console's root alone for now:
  `shell_user_is_root()`). Lua passes no shell (`NULL`) and SFTP asks the rule with its
  session's credential (`fs_may_change()`), so both are refused there. The log writer, `man install` and `timectl zone install`
  write `/sys` through FatFs directly, from any shell, since their sources are fixed
  (docs/design/fs-layout.md §3.1). The card paths are in `core/cardpaths.h`.
- **`files_cred(sh)`:** the shell's user's credential (docs/design/users.md §7), which the file
  layer (`src/fs`) checks inside every change with the same rule (`fs_may_change()`, which
  `files_write_allowed()` asks first, so a refusal can say so). `FS_ROOT` for a shell where
  `shell_user_is_root()` says (the console's root, for now); `FS_USER` ("nobody", uid 65534)
  for the shells of cron and Lua and for no shell; any other user a record of their own (uid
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
  `psram` (console-only commands) their shell's cred, and `mail add`'s account store
  `FS_ROOT` (root's flagged credential).
- **`files_install_part()`** and **`samepath`** look names up and rename them through the layer
  (`files_install_part()` with `files_cred(sh)`); `samepath_stat_t` holds an `fs_stat_t`.

## `tail.c`: `tail [<n>] <file>` and `tail -f` (host tested on the card in memory and over ext4)

`tail <file>` reads only the file's last 4 KB (as much as `| tail` keeps), drops the part line at
its front, and prints the last n lines; it's a job, sized by `shell_write_space()`. `tail -f`
then polls every 500 ms (#715, docs/design/jobs.md §4.2). It never holds a handle between
polls: each poll stats the file, and only if it grew opens, seeks, reads at most 4 KB and closes
in the same step (more is read at the next step without waiting), all through the file layer as
the shell (`files_cred()`), the handle on the reading function's stack where the `FIL` was. The
log writer opens its files with `FA_OPEN_APPEND` at every flush and FatFs's `FF_FS_LOCK` refuses
that while any `FIL` has the file open (#493), so keeping it would stop card logging; nor is a
reader that never holds the file revoked by a rotation (`tests/test_logreaders_cmds.c`). Shrunk:
`truncated`, from the start. Gone, or the card changed (`files_card_changed()`): ends.
`FS_BUSY` (FatFs's `FR_LOCKED`: a Lua script's held file, a writer mid-write): tried at the next
poll. No files hold is taken: nothing stays open.

## `sums.c`: `sha1sum`, `sha256sum`, `sha512sum`

[Design](../../docs/design/archives.md) §4. Its own command table (`sums_commands`, after
`files_commands` in `shell.c`); one `runv` handler for the three, picking the algorithm by
`argv[0]`. A shell job like `cat`: 4 KB read and hashed (wolfCrypt's `wc_Hash*`, on core 0) per
read, for `STEP_US` per pass, one file at a time, holding files (`files_hold()`). The job (two
file handles of the layer, opened as the shell, `files_cred()`; the 4 KB read buffer, the
list's line buffer, the hash state: about 10 KB) comes from `HEAP_FILES`. Each output line waits for `shell_write_space()` (up to 1 KB). `-c` reads the list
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

## `sums_parse.c`: checksum lists (pure C, host tested and fuzzed)

How a name is shown (GNU's `\` escape for `\n` and `\\`; other control characters as `?`), a
list split into lines of up to 4 KB (`line <n>: too long` beyond), each line parsed (GNU text and
binary, the escape form, BSD with the command's own tag, hex of either case and the right
length), and `sums_name_safe()`: no absolute name, no `..` component (split at `/` and `\` as
FatFs splits, and dots-and-spaces components FatFs may read as `..`), no `:` or control
character. `tests/test_sums_parse.c`; fuzz target `sums`.

## `gzip.c`, `gz.c`, `gzw.c`, `bigjob.c`: gunzip, zcat and gzip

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
- **`gzw.c` (pure C, host tested and fuzzed):** the other way, data in and one gzip member out,
  on `deflate` with windowBits 12 + 16 and memLevel 6 (~54 KB, `GZW_HEAP`, under `HEAP_ZLIB`;
  zlib's defaults would take ~262 KB). The header is `gzip -n`'s: no name, date 0. Never more
  output per call than the caller's buffer. `tests/test_gzw.c` reads its output back with
  `gz.c` and GNU gunzip (when the host has it) at every level; the gz fuzz target round-trips
  its input through both.
- **`gzip.c`:** the commands, as shell jobs: each step reads 4 KB, inflates or deflates into
  4 KB, or writes that out (gunzip: to `<name>.part`, gzip: to `<name>.gz.part`, synced once a
  second; zcat: as `shell_write_space()` allows), until `STEP_US`, at least one of them a step.
  The .part is installed (`files_install_part()`) only after `gz_finish()` or `gzw_done()`; an
  error, Ctrl-C or the session ending deletes it. Refused when the heap would keep less than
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

## `tar.c`, `tar_parse.c`, `tar_create.c`, `tar_write.c`: tar t, x and c, to and from pipes

[Design](../../docs/design/archives.md) §6.

- **`tar_parse.c` (pure C, host tested and fuzzed):** an archive's bytes in, in pieces of any
  size, its entries and their data out (`tar_feed()`: header, data pointing into the input, end,
  error). ustar (with its prefix), GNU (`L`/`K` long names, base-256 numbers), pax (`x`: path,
  size, linkpath; `g` skipped) and v7 headers; the checksum unsigned or signed; two zero blocks
  end it. No allocation: long names and pax records go into fixed buffers (`TAR_NAME_MAX`,
  `TAR_PAX_MAX`), and an entry whose name doesn't fit comes with `refused` set rather than a
  cut name. `tar_name_clean()` is §6.3's name rules as a pure function (leading `/`, `..`, `.`
  and empty components, `path_name_check()` on each component). `tests/test_tar_parse.c` reads
  the archives GNU tar, bsdtar and python's tarfile made in `tests/data/archives/tar/`
  (`tools/make-archive-fixtures.sh`, `tools/craft-tar.py`) whole and in pieces;
  `tests/fuzz/fuzz_tar.c` checks that any input reads the same in pieces and that every name
  the rules accept stays under the target.
- **`tar.c`:** the command, as a shell job: each step reads 4 KB, inflates into 4 KB when the
  archive starts with gzip's magic (`gz.c`), feeds the parser, or writes an entry's data to its
  `<name>.part`, until `STEP_US`. Each file is renamed into place by `files_install_part()`
  (`-f`: the old one moved aside first). The joined path is checked again with
  `path_resolve()`, every create goes through `files_write_allowed()`, and the archive itself
  is never a target. Case clashes: the paths this run created are kept as sorted 64-bit hashes;
  when a path exists, the name the card has stored for it (a stat per component) is looked up
  there. The card through the file layer (`src/fs`, #1196), as the shell (`files_cred(sh)`),
  failures worded as before. Dates: a file's as its `.part` closes (`fs_close_at()`, no second
  lookup of the name, #681), a directory's as it is made (`fs_set_times()`); over FatFs nothing
  dates a directory again afterwards (ext4.md decision 21). An entry whose date the parser
  can't read keeps the extraction's, said once an archive (#1330). `tests/test_tar.c` runs it
  over the card in memory, and again over ext4.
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
  directories are open at a time, because FatFs counts open subdirectories in its 16-entry lock
  table (SFTP alone may hold 8): a level closed to make room is opened again on the way back and
  read past what it gave. Skips the archive and its `.part`, files being written (no date yet,
  the test `ls` uses, or `FS_BUSY` at the open), unreadable files. The card through the file
  layer, as the shell (`files_cred(sh)`). Output to `<archive>.part`, put in place by
  `files_install_part()`. FAT dates are UTC on the card (the library's `get_fattime()` calls
  `localtime_r()` with no zone set), so they go into the headers unconverted. `tests/test_tar.c`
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

## `stage.c`: staged writes and the sweep at mount (pure C over the file layer, host tested)

Files SOS keeps under `/sys`, `/var/conf`, `/var/mail` and `/var/lua` are written through a
stage (docs/design/fs-layout.md §4):
- **`stage_open()`** opens `<tmp>/<n>.new` in the staging directory with the target's protection
  (`stage_dir_for()`: `/sys/tmp`, `/var/conf/tmp` or `/var/tmp`). `<n>` is 8 hex digits, a
  counter checked against what's there. The caller writes with `fs_write(&st.f, ...)`.
- **Who:** `stage_open()` takes the caller's cred (`src/fs/fs.h`), kept in the `stage_t`, and
  every name the stage changes goes through the layer as that cred: `FS_SYSTEM` for `man
  install` and `timectl zone install` (fixed sources), `files_cred(sh)` for `tls roots add`,
  `mail compose`, `mail reply` and `mail save`, `FS_ROOT` for `mail sent` (the account file),
  `FS_USER` for the rest of mail (`sync.c`, `change.c`, `outbox.c`, which have no shell and
  write only under `/var/mail`). The sweep and `sd format`'s layout take `FS_SYSTEM`.
- **State:** the stage's own is in the caller's `stage_t` (ext4.md §4.6, rule 7), the layout
  check's failing path in a buffer the caller passes; only the name counter is shared, as a hint
  (a name is used only if its files aren't there, and `.new` is created only if new).
- **Results** are the layer's `fs_err_t`, worded by `fs_strerror()`: a changed card is
  `FS_STALE`, a target outside a staged tree `FS_INVAL`, a name taken `FS_EXIST`.
- **`stage_close()`** (optional) closes it for a caller that checks the complete file first
  (`stage_new_path()`): `timectl zone install` reads the whole bundle before it commits.
- **`stage_commit()`** runs steps 2-5 in one call: the `.dst` record (`new` or `replace`, then
  the target's path), the target to `.old`, `.new` to the target, then the deletes.
  **`stage_abort()`** removes `.new`.
- **`stage_sweep()`** runs at each mount (`sdcard.c`, after the mount line). It settles each set
  by the table in the design note, logs what it did (`sd: staging: ...`), and empties the three
  directories. It leaves a set where a cut inside a rename may have left two entries on the
  same clusters (`needs sd check fix`), and one whose record is outside its tree.

Callers: `man install` (each page), `timectl zone install` (download and `--from`), `tls roots add`,
and mail (state, index, drafts, sent messages, saved parts, `mail sent`'s account file).
`mail add` still writes an account beside its file inside `/var/conf/mail`; it can move to a stage
later.
`tests/test_stage.c` runs on the layer's card in memory and, as `test_stage_ext4`, on an ext4 RAM
disk, where it cuts power after every write of a commit, and of a sweep. It checks the target is
the old file or the new one, whole, and runs `e2fsck -fn` on every cut image.

## `path.c`: paths (pure C, host tested)

- **`path_resolve()`** turns a path typed in a shell into an absolute one, with `.` and `..`
  resolved against the working directory.
- **`path_is_protected()`** decides whether a path is protected (`/sys` and what's in it,
  `/var` itself, `/var/conf` and what's in it) the way FatFs would read it. `\` separates like
  `/`, names match case-insensitively (FatFs folds all of Unicode, but nothing into ASCII, so
  ASCII folding is enough for the protected names), and trailing spaces and dots are ignored.
  So `/SYS.`, `\var\conf\x` and `/docs/../sys/x` are all protected. `..` is read both ways: as
  `path_resolve()` goes up and as FatFs stays put on exFAT, which has no `..` entries. exFAT
  keeps no 8.3 aliases, so there are no other names to check.
- **Fails closed:** a path too long to check, or one with a drive prefix (`:`), counts as
  protected.
- **`path_name_check()`** checks one name that came from outside (the name a download's URL
  suggests, each component of a name in a tar archive) before anything is created under it: not empty,
  `.` or `..`, no `/`, `\`, control characters (C1 too) or `"*:<>?|`, not ending in a space
  or a dot (FatFs would drop them), valid UTF-8, at most 255 UTF-16 units.

## `bigjob.c`: one archive job at a time (pure C, host tested)

`fetch`, `gunzip`, `zcat`, `gzip` and `tar` ([archives.md](../../docs/design/archives.md)
§5.2) each hold tens of KB of heap while they run, so they take turns across all shells and
jobs: `bigjob_try_begin(name, shell_job_owner(sh))` admits one (NULL) or names the one running,
which the command reports with `shell_bigjob_busy()`; `bigjob_end()` with the owner kept from
its start when the job ends, however it ends. The owner is the line's, so it follows a job
through Ctrl-Z, `bg` and `fg`.

## `fsck.c`: checking the card (pure C, host tested)

The checker behind `sd check` ([design](../../docs/design/sd-check.md)), which runs it only
while the card is unmounted (see `sdcard.c` above).

- **Shape:** it reads sectors through a callback and hands back report lines, so it knows
  nothing of SPI, FatFs or the shell. All its memory is a buffer the caller gives it (about
  7 KB plus the cluster window), and `fsck_step()` does at most a given number of sector
  reads, so a check can run as a shell job a slice at a time.
- **What it checks:** the volume is found as FatFs finds it. SOS uses exFAT cards only
  ([exfat-only.md](../../docs/design/exfat-only.md)): a FAT boot sector is refused, its type
  named (FAT12, FAT16 or FAT32), before any pass. An exFAT volume's boot sector is judged as
  FatFs mounts it; then, with `fsck_exfat.c`'s pieces, the boot regions, every entry set, the
  up-case table, every chain (range, loops, end mark, size against chain; NoFatChain runs as
  well as FAT chains), the directory tree (depth, loops, names FatFs refuses, repeated names),
  and the clusters reached against the allocation bitmap (cross-linked, lost, reached but
  free). `fsck.h` lists the rules the design note left open. Names are hashed with the `upcase` function
  the caller passes (FatFs's `ff_wtoupper()` on the board). One entry set reader serves the
  whole walk: coming back from a subdirectory, a fresh one picks the parent up after the
  directory's set.
- **Windows:** a bit per cluster for a whole card doesn't fit beside everything else, so the
  clusters are accounted a window at a time, one pass over the tree per window. The report is
  the same whatever the window size; the tests check that.
- **Tests:** `tests/test_fsck.c` builds FatFs for the host over a RAM disk and makes its images
  with `f_mkfs` as `sd format` does (exFAT; MBR, no partition table, 128 GB GPT images held
  sparse), then breaks one thing per case (with `tests/fuzz/exfat_damage.h`) and expects the
  exact lines; FAT images only to see them refused. `tests/fuzz/fuzz_fsck.c` checks mutated
  images twice with different windows and requires the same answer.

## `fsck_exfat.c`: the card checker's exFAT parts (pure C, host tested)

The exFAT pieces of `sd check` ([design note](../../docs/design/sd-check.md) §4, §5, §6):
`fsck.c`'s walk calls them entry by entry and sector by sector.
No I/O, no malloc; each piece is a small state struct in the caller's memory, and problems come
back as bits with `*_text()` lines. `fsck_exfat.h` lists the rules decided here.

- **Boot region:** `fsck_exfat_vbr()` refuses what FatFs's `mount_volume()` refuses, plus what
  the checker can't read past; `fsck_exfat_boot_*()` take sectors 0-23 once each and check the
  boot checksum and the backup region (reported, not refused).
- **Entry sets:** `fsck_exfat_entry()` takes 32-byte entries and hands back finished sets
  (name, directory flag, first cluster, length, NoFatChain, cluster count) with their problems,
  checked as FatFs's `load_xdir()` reads them; the root's bitmap, up-case and label entries
  too.
- **Name hash:** computed with FatFs's `ff_wtoupper()`, passed in as a function, since FatFs
  finds names by that hash and never reads the volume's up-case table. The table is streamed
  (`fsck_exfat_upcase_*()`, no 128 KB copy): its checksum is checked, and mappings that differ
  from FatFs's are a note.
- **Cluster accounting:** `fsck_window_mark_run()` marks runs into the window and counts
  cross-links; `fsck_bitcmp_*()` give the lost and reached-but-free runs against the bitmap,
  a slice at a time, runs going on across slices and windows.
- **Tests:** `tests/test_fsck_exfat.c` tests the pieces on their own, on images FatFs makes and
  fills and on hand-made entries; `fuzz_fsck_exfat` fuzzes the parsers. The damage cases
  (`tests/fuzz/exfat_damage.h`) run through the whole checker in `tests/test_fsck.c`.

## `fsck_repair.c`: repairing the card (pure C, host tested)

The repairs behind `sd check fix` ([design](../../docs/design/sd-check.md) §10), on top of
`fsck.c`. The command (`sdcard.c`) prints its plan and results with `fsck_plan.c`, below.

- **Shape:** a job of checker runs over the same memory (`fsck_repair_state_size()` plus the
  window): a check whose findings are the plan, a wait for the caller's yes
  (`fsck_repair_confirm()`), a repair run that writes at the checker's hook points, and a final
  check. `fsck_repair_step()` takes the same budget as `fsck_step()`, writes counted in it.
  The hooks reach `fsck.c` through a table, so a plain check links without this file.
- **What it repairs:** lost clusters are freed, and chains longer than their file are ended at
  the file's last cluster (their tail is then freed as lost). Freeing clears bits in the
  allocation bitmap, clusters reached but clear in it get their bit set, the end mark is
  0xFFFFFFFF, and a NoFatChain file's clusters past its run are simply lost clusters. Nothing
  else is changed. Trims are skipped when anything is cross-linked; nothing is freed or trimmed
  when part of the tree couldn't be walked, or when a chain breaks on a free or bad entry.
  `fsck_repair.h` lists the rules.
- **Writes:** one sector each, ordered so that stopping after any of them leaves every file
  reading the same bytes and the volume no worse; a failed read or write stops it at once. A
  bitmap sector's sets and clears go in one write.
- **Tests:** `tests/test_fsck_repair.c` repairs FatFs-made exFAT images damaged by
  `tests/fsck_damage.c`, one kind at a time and in seeded random mixes, and runs the fault
  harness (`tests/fsck_faults.c`) over them: a power cut after every write, every write failing,
  and reads failing. It checks the plan against the damage, what the volume and its files look
  like after every fault and after a full repair, and that a tiny window gives the same result.
  `tests/fuzz/fuzz_fsck.c` repairs mutated images on a copy-on-write disk when the selector's top
  bit is set.

## `fsck_plan.c`: the words of `sd check fix` (pure C, host tested)

What `sd check fix` prints and logs about a plan of `fsck_repair.h`: `fsck_plan_show()` the
lines before the question (what is repaired, what is left alone and why), `fsck_plan_brief()`
the plan on one log line, `fsck_done_line()` what a repair wrote. They follow
`fsck_plan_writes()`'s rules (frees and trims skipped when the tree wasn't all read, trims when
anything is cross-linked). `tests/test_fsck_plan.c` checks the lines.

## `sdstat.c`: the bus's counters (pure, host tested)

The `sd-bus` health check's counters (docs/design/health.md §9.9, §9.10): `sdcard.c` adds what
passes its wrappers, and the driver's own report lines are counted here, by the function they
come from: its debug lines (`debug_message_printf()`, with `USE_DBG_PRINTF` on `sd_card_spi.c`
alone) and its error lines (`sdstat_error_line()`, from `sdcard.c`'s `error_message_printf()`).
**What the driver calls from inside itself counts and returns**: no formatting, no log, no call
into `sdcard.c`, FatFs or the log files, no waiting. The `sdstat-leaf` host test checks that
`sdstat.c` references nothing but `countcheck_sd_kind()`.

The log writer's quiet remount waits a minute after any mount attempt
(`sdcard_last_mount_us()`), so a failed mount (about 4 s on a card that won't initialise) and
the retry never fall in one main-loop pass: together they reached the 8 s watchdog on dev-1.

## `card_check.c`, `fsck_check.c`, `fsck_check_board.c`: the card's health checks

The card's checks for `health` ([docs/design/health.md](../../docs/design/health.md) §9.3, §9.7,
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
- **`sd-check`** (`fsck_check_step()` in `fsck_check_board.c`, the full tier only: `health full`
  or `health run sd-check`): `sd check`'s job without a shell
  (`sdcard_check_health_begin()`, then `sdcard_check_health_step()`), started only on a card
  unmounted by hand and never unmounting one; the first step opens the card as a mount does.
  `fsck_check_judge()` (`fsck_check.c`, pure, host tested in `tests/test_fullcheck.c`) words it:
  PASS with no problems; FAIL on cross-linked clusters or (exFAT) clusters reached but free,
  since the next write can overwrite a file; WARN on other problems or a check that stopped;
  SKIP when it didn't run, saying how to run it (`sd unmount`, then `health run sd-check`).
- **Test builds** (`SOS_TEST_COMMANDS`): `card_check_dump()` and `sdbus_check_dump()` give
  `health state-dump` the lines the two background checks read.

## `sdfault.c`: injected write and read faults (test builds only, host tested)

`sd fault fail <N>`, `sd fault reboot <N>` and `sd fault read <N>`, in images built with `-DSOS_TEST_COMMANDS=ON`
only, for testing repair on a board ([design §10.4](../../docs/design/sd-check.md#104-fault-injection),
usage in [development.md](../../docs/development.md#test-commands-sd-card-write-faults)).
`sdfault.c` counts writes and decides. `write_blocks_fed()` in `sdcard.c`, through which every
card write reaches the driver (FatFs's, the layer's chunks, the header writes), asks it once per
write. It fails the write, or closes the driver's open multi-block write and resets the board
(`fault_test_reset()` in `core/fault.c`, so the next boot says why). `read_blocks_logged()`
asks it once per read too: `sd fault read <N>` fails read N with a CRC error without reading
the card, for the `sd-bus` health check. In other images, neither the hook nor the file is
built. `tests/test_sdfault.c` covers the counting.
