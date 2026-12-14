# Card jobs on core 1: design note

Status (2026-12-14): **draft**, not reviewed. It came out of a conversation about an on-board
ext4 checker. The user decided four things then (§13):

- the checker runs on core 1 while the card is unmounted;
- the full check is the Plus 2 W's only, with a lighter check on the Pico 2 W;
- card maintenance tasks are a family;
- core 1 is a general-purpose task runner, not Lua's.

Everything else here is a proposal. §12 lists the questions that are still open.

Terms:

- **Task:** one piece of work that core 1 runs from start to end: a Lua script today; a card
  job (below); later a wasm module, JavaScript or other runtimes (§13, 4).
- **Runner:** the code on core 0 that owns core 1: it starts a task, watches it, stops it,
  and parks core 1 when nothing runs (§3). No task kind owns core 1.
- **Card job:** a task that works on the whole card while it is unmounted: a surface scan, a
  capacity test, a file system check, maybe a format.
- **Hold:** `sdcard.c`'s claim on the unmounted card, which `sd check` and the ext4 test command
  take today (the `checking` flag, `sdcard.c:694`). While the card is held, nothing mounts it,
  and the other `sd` commands refuse.

## 1. Why

Card maintenance takes a long time. `sd format` on a 64 GB card takes about 30 s with ext4
(ext4.md §5.6). One read pass over the whole card takes hours (§6). Today such work either
blocks the main loop or is cut into steps of a few ms that a shell job takes in turn:

- **Blocking the main loop** stops SSH, the network and the console. Mount-time recovery and
  `sd format` do this, and they feed the watchdog from the block hook to survive it
  (`sdcard.c:127`, `sdcard.c:279`).
- **Steps** keep the board responsive, but they turn every algorithm into a state machine.
  `sd check` is one (sd-check.md §6), and so is its health-check form, with 6 ms steps
  (`sdcard.h:110`). A checker that makes several passes over the card is hard to write and
  review that way.

Core 1 is free whenever no task runs, and it is held in reset 30 s after the last one ends
(`lua_host.c:909`). A card job on core 1 can be written as a plain program: loops over the
card, one pass after another. Core 0 keeps the main loop, the watchdog, SSH and the console.

**Core 1 isn't Lua's.** Today the code reads as if it were: Lua's files start core 1
(`lua_core1_start()`), park it (`lua_core1_stop()`), and lend it to `psram test`
(`lua_core1_lend()`, test builds only). This note moves that ownership into a runner that
belongs to no task kind (§3). Lua becomes the runner's first client, card jobs its second, and
later runtimes plug in the same way. The card jobs (§5-§8) are the first users that aren't
Lua, which is why the runner is built here.

## 2. What exists to build on

| Piece | Where | Use here |
|---|---|---|
| Launching core 1 on demand, its stack from the heap, `multicore_reset_core1()` to stop it | `lua_core1.c:2049-2072` | Moves into the runner (§3) |
| Parking core 1 after 30 s with no script | `park_check()`, `lua_host.c:909` | Moves into the runner, for every task kind |
| A non-Lua program on core 1, launched and reset by its own code | `psramtest_board.c:144-252` | Becomes a runner client, like any other task |
| The hold, and raw access to the volume through it, decrypted on an encrypted card | `sdcard_ext4_test_begin/read/write/sync/end`, `sdcard.c:2012-2058` | Becomes the card job's block interface (§5.4) |
| A job's state, cancel flag, heartbeat and output ring shared between the cores | `lua_bridge.h` (`lua_job_t`, `lua_beat_t`, `lua_out_t`) | Same shape, its own copy (§5.2) |
| Waking core 0's loop from core 1 | `loop_wake(WAKE_CORE1)`, wake-on-event.md §3.3 | Output and the job's end |
| Core 1 paused for flash writes | `flash_safe_execute_core_init()` | Called first thing on core 1, as Lua and `psram test` do |
| The `core1` health check's heartbeat | health.md §9.5 | Fed by the job, per block |

## 3. The core 1 runner

A small module on core 0 (`src/core/core1.c`) that owns core 1, whatever it runs. It knows
nothing about Lua, the card or any runtime. A task kind describes itself to it:

```c
typedef struct {
    const char *name;               // for messages: "Lua", "sd scan", ...
    void (*entry)(void *arg);       // runs on core 1; returns when the task is over
    size_t stack;                   // bytes of stack the kind needs (Lua: 32 KB; a card job: 8 KB)
} core1_kind_t;
```

What it does, and who does it today:

| The runner | Today |
|---|---|
| `core1_start(kind, arg)`: refuses if a task runs ("core 1 is running <name>"). Otherwise it takes the stack from the heap, launches `entry`, and waits for `multicore_lockout_ready()` | `lua_core1_start()`; `psram test`'s own `core1_start()` |
| On core 1, before `entry`: `flash_safe_execute_core_init()` and painting the stack | `core1_main()`, `core1_entry()`, each their own copy |
| `core1_running()`, `core1_task_name()`: what runs now, for refusals and `health` | `lua_job.state`, `lua_core1_up()`, `lua_core1_lent()` |
| The heartbeat: a word the task adds to, and a "waiting" mark, read by the `core1` health check | `lua_beat` (`lua_bridge.h`), Lua's only |
| `core1_wake()`: core 1 wakes core 0's loop | `loop_wake(WAKE_CORE1)`, called from Lua's code |
| The task's end: `entry` returns, then the runner marks it done and wakes core 0 | `LJ_DONE` in `core1_main()` |
| `core1_reset()`: a task that won't stop is held in reset, and its kind is told so it can clean up | `multicore_reset_core1()` in `lua_core1_stop()` and in `psram test` |
| Parking: core 1 is held in reset and its stack freed 30 s after the last task, whatever the kind | `park_check()`, Lua's only |
| The stack's peak, per kind | `lua_core1_stack_peak()` |

**What stays with each kind:** its own shared state with core 0 (Lua's request mailbox and
output ring in `lua_bridge.h`, a card job's rings in §5.2), its cancel flag and how it reacts
to it, and its own rules for memory. A runtime that keeps a warm state between tasks (Lua's
interactive prompt) holds core 1 for as long as that state lives, as one task.

**One task at a time.** That's how core 1 works today, and the user doesn't want several at
once yet. Cron's Lua entries that come due while core 1 is busy are refused and logged, as
now, whatever kind is running.

**What Lua gives up:** `lua_core1_start()`, `lua_core1_stop()`, `lua_core1_lend()`,
`lua_core1_up()` and `park_check()` go. Lua calls `core1_start(&lua_kind, job)` for each
script or prompt. The `core1` health check reads the runner's heartbeat, so its words change
from "script" to "task" (health.md §9.5). `psram test` becomes a kind too, and its private
launch code goes.

## 4. The rules for card jobs

1. **Only an unmounted card, held for the whole job.** The job takes the hold before core 1
   starts and gives it back after core 1 has stopped. Nothing on core 0 touches the card
   meanwhile, so the card passes from core to core with no lock. ext4.md §4.6's mutex isn't
   needed: card jobs don't call the file layer. If that mutex is later built for core 1's
   file calls, a hold still keeps everyone else out.
2. **A card job allocates nothing on core 1.** Core 0 allocates the job's state, its
   buffers and its working memory before the start, and frees them after the end; the runner
   does the same for the stack. Card jobs then need no allocator of their own on core 1,
   unlike a runtime such as Lua (`lua_mem.h`).
3. **Core 1 calls only code that is safe on core 1.** That means the driver, the encryption
   layer, the job's own code, and nothing that reaches `log_msg()`, the shells, the network or
   `wdog_feed()`. `log_msg()` is the one to watch: its lock disables interrupts on the calling
   core only (`main.c:155`), and the driver's error path reaches it
   (`put_out_error_message()`, `sdcard.c:98`). §5.4 says how messages get out.
4. **Every job can be stopped between blocks.** Ctrl-C, the shell going away, or the
   configuration being erased set a cancel flag. Core 1 checks it at least once per block it
   moves. A job that doesn't stop within a time limit is reset (§5.5).
5. **The watchdog is core 0's.** No task on core 1 feeds it, and a stuck task never
   restarts the board. The `core1` health check reports it instead, from the runner's
   heartbeat (§3), as it does for a stuck script today (health.md, "`core1`: a heartbeat
   while a script runs").
6. **Core 1 runs one task** (§3). A card job is refused while any task runs, and other tasks
   are refused while a card job runs.

## 5. The frame

### 5.1 Starting

`sd <job> ...` on core 0, as a shell job:

1. **Refuse** if the card is mounted ("run 'sd unmount' first") or held (`sd check`, a
   format, another card job), or if a task is running on core 1 (`core1_running()`). A parked
   core 1 is fine.
2. **Take the hold** (rule 1). The card is opened as `sd check` opens it: an encrypted card is
   decrypted with this board's key, and a refused card stays refused.
3. **Allocate** the job's memory (rule 2). If that fails, give back the hold and say why.
4. **Start the task:** `core1_start(&card_job_kind, job)`. The runner launches it and waits
   for core 1 to accept flash lockouts (§3). If it refuses, free the memory, give back the
   hold, and pass on its reason.

### 5.2 Shared state

One structure, in the style of `lua_bridge.h`:

Whether the task is running or over is the runner's to say (§3). The card job's own part:

```c
typedef struct {
    volatile bool cancel;            // core 0 asks the job to stop
    const card_job_ops_t *ops;       // which job (§6-§8); set by core 0 before the start
    void *work;                      // the job's working memory, allocated by core 0
    size_t work_len;
    uint64_t sectors;                // the view's size (§5.4)
    // Progress, written by core 1, read by core 0 at any time (single words: no tearing):
    volatile uint32_t pass, passes;
    volatile uint64_t done, total;   // in the job's own unit (sectors, inodes, ...)
    // Set by core 1 before its entry returns:
    int result;                      // the job's verdict
    char summary[160];
} card_job_t;
```

There are two rings, each written by core 1 and drained by core 0:

- **Report lines** for the shell (and the summary for the log), like `lua_out`, 2 KB.
- **Log lines**: the driver's messages and the job's own warnings, as whole lines that core 0
  passes to `log_msg()`. When the ring is full, lines are dropped and counted, and the summary
  gives the count. The driver must never wait on core 0.

Core 1 calls `core1_wake()` when a ring passes half full or was empty, as `sos_lua_write()`
does today (`lua_core1.c:99-107`). The runner wakes core 0 at the task's end.

### 5.3 Running

The kind's `entry` calls the job's `run(job)` and returns. The runner has already done what
every task needs on core 1 (flash lockouts, the painted stack), and it marks the end. The job
adds to the runner's heartbeat once per block.

The kind asks for an 8 KB stack, to start with. The jobs here are loops with no deep
recursion: directory trees are walked with an explicit stack in `work`. `-fstack-usage` over
the call graph (ext4.md H3) settles the size. The runner reports the stack's peak per kind.

### 5.4 Block access

The hold's ext4-test calls become general, outside `SOS_EXT4_TEST`:

| Call | What it reads |
|---|---|
| `sdcard_hold_read_raw(lba, n, buf)` | The card's own sectors: no decryption, the header included |
| `sdcard_hold_read(lba, n, buf)` / `_write` | The volume: past the header and decrypted on an encrypted card, as the file system sees it |
| `sdcard_hold_sync()` | The driver's sync |

**What changes in `sdcard.c` for core 1:**

- `put_out_error_message()` and `error_message_printf()` (`sdcard.c:98-123`) write to the card
  job's log ring when called on core 1 (`get_core_num() == 1`), and to `log_msg()` otherwise.
  The fault hook's lines (`sdcard.c:398`) go the same way.
- The bus counters (`sdstat.h`) are written only by whichever core holds the card. Core 0
  reads them for `sd info` and the `sd-bus` health check. The 32-bit counts are read whole,
  but the two 64-bit sector totals (`sectors_read`, `sectors_written`) can tear while core 1
  writes them. `sdcard_counters()` reads them until two reads agree.
- `wdog_feed()` in the read and write paths (`sdcard.c:279`, `sdcard.c:417`) is skipped on
  core 1. `sdcard_long_call()` and the format's feeding are core 0's.
- The encryption buffer `cs->buf` and the cipher state stay where they are. While the card is
  held, only the holder uses them.

**What core 0 must not do while a card job holds the card:**

- `sdcard_poll()` already returns at once while `checking` is set (`sdcard.c:1106`).
- `sdcard_owner_gone()` (`sdcard.c:2123`) calls `crypt_off()`, which frees the cipher state
  that core 1 is using. With a card job running, it sets `cancel`, waits for DONE (or resets
  core 1, §5.5), and only then turns the layer off.
- `sd speed <MHz>` and `sd fault` settings are refused while the card is held. The speed
  setting is refused already, since the other `sd` commands are.

The SPI driver polls its DMA and takes no interrupts (`lib/sdcard/sd_driver/SPI/my_spi.c`), so
it works from core 1 as written. Its per-bus mutex is already there. This is still to be
confirmed on a board in phase 1.

### 5.5 Ending

When the runner reports the task over, core 0 drains both rings, prints the summary, logs
it, and then:

1. Frees the job's memory. The runner keeps core 1 for its next task, or parks it after 30 s
   (§3).
2. Ends the hold as `sd check` does: the card is left unmounted by hand, its key forgotten,
   and the last line says "the card stays unmounted: 'sd mount' mounts it again".

**Cancel:** Ctrl-C, the shell going away, or `sdcard_owner_gone()` sets `cancel`. The job
stops at its next block and reports what it got through.

**A job that doesn't stop** within 5 s of `cancel` is stuck. The likely cause is the driver
waiting on a card that stopped answering. Core 0 calls `core1_reset()`. After that reset, the
card and the bus are in an unknown state: the chip select may be low, and a DMA transfer may be
running. So before the hold is given back, core 0 aborts the SPI's DMA channels, raises CS and
marks the card uninitialized (`STA_NOINIT`). The next `sd mount` then starts the card from
scratch. The log says so: "sd: <job> didn't stop; core 1 reset, the card will be started
again".

### 5.6 What the rest of the board sees

| Who | Sees |
|---|---|
| `sd`, `sd info` | "in use: <job>, <done>/<total>, pass <i>/<n>" |
| The other `sd` commands, file commands, SFTP | Refused as during `sd check`: "the card is in use by <job>" |
| `card` health check | `busy`: "<job> running" (`sdcard_health_t.busy`) |
| `core1` health check | The runner's heartbeat, which the job feeds (§3) |
| Any other task: `lua`, cron's Lua entries, later runtimes | Refused by the runner: "core 1 is running <job>" |
| The log writer | Waits, as it does while the card is unmounted |
| `sd-check` health check | Doesn't start: the card isn't "unmounted by hand" while it is held |

### 5.7 In the background

A scan of a large card takes hours (§6), so a card job may run with `&`. It keeps running
when the console's shell moves on, and `jobs` and `kill` work on it as on any shell job. It
ends if its shell ends: logging out of the console cancels it. Whether to allow this is
question 2 in §12.

## 6. Job 1: surface scan (`sd scan`)

**What it does:** reads every sector of the card, raw (`sdcard_hold_read_raw()`, §5.4), and
reports what didn't read well. It writes nothing and doesn't decrypt, so it is the same on
plain and encrypted cards, and the card's key isn't used.

- **Reports:** ranges that failed after the driver's retries, ranges that needed retries,
  and ranges slower than a threshold (a read taking over 10x the card's median time for its
  size). It ends with the totals and the read speed.
- **Unit:** 64 sectors (32 KB) per read. A failed read is retried one sector at a time, so the
  report names the bad sectors themselves.
- **Time:** at 1.7 MB/s (`man sd`, unencrypted reads), 32 GB takes about 5.2 h and 64 GB
  about 10.5 h. So:
  - `sd scan [<from> [<count>]]` scans a range of sectors. On a cancel it prints the next
    sector, so a scan can be resumed later from where it stopped.
  - `sd scan used` (ext4, after the migration) reads only the blocks in use, from the block
    bitmaps through the volume view. On a card that's 10 % full, that is a tenth of the time.
- **Working memory:** two 32 KB buffers (one being read while the other is checked) and the
  list of ranges, capped at 256 entries with "and N more". About 70 KB, or 4 KB with a single
  4 KB buffer on the Pico 2 W if 64 KB is too much next to the reserve.

SD cards remap sectors inside their controller, so a sector that fails now may be remapped
after it's rewritten, and one that reads fine may still be worn. The scan finds what reads
badly **today**: a card that's failing, and the places to look in the file system for damage.
A classic `badblocks` write test isn't offered. On an SD card it mostly adds wear.

The scan is the first card job because it is the simplest. It proves the frame (§5), measures
core 1's read speed, and is useful on its own.

## 7. Job 2: capacity test (`sd probe`)

**What it does:** finds counterfeit cards, which report more space than they have and wrap
writes past their real size onto earlier sectors. It is destructive and runs before
`sd format`, on a new card.

- **Method:** writes a unique 512-byte pattern (a random run id with the sector number, under
  a hash) to a sample of sectors spread over the whole card: every power of two, and 4,096
  sectors spread evenly. Then it reads them all back. A wrapped write shows up as a sector
  holding another sector's pattern. This is the method of `f3probe`, made smaller.
- **Time:** about 8,200 sectors written and read: seconds, not hours. A full write and read
  of every sector (`sd probe full`) is the thorough version: about 9 h to write 64 GB, plus
  the read.
- **After it:** the card's contents are gone. The header is overwritten too, so an encrypted
  card is no longer encrypted. It asks for `yes` as `sd format` does, shows the card's
  identity and size, and ends with "format the card next: 'sd format'".
- **Working memory:** the list of sampled sectors and one sector: under 40 KB.

## 8. Job 3: the ext4 check (`sd check`, after the migration)

`sd check` becomes this job when ext4 replaces exFAT (ext4.md §7 has it reporting the mount
state until then). It is read-only. Repair stays with `e2fsck` on a computer, with
cryptsetup for an encrypted card (`man sd`, REPAIRS AND RECOVERY). Repair on the board is a
separate decision for later.

It checks only volumes of the shape that `sd format` makes (ext4.md §5.5): extents,
`filetype`, `dir_index`, `sparse_super`, `large_file`, and an internal journal. A volume the
shape check refuses isn't checked. It runs after journal recovery: the job mounts nothing, so
a volume with needs-recovery set is reported as such ("recover it first: 'sd mount' replays
the journal") and isn't checked.

### 8.1 On both boards: the light check (§13, 2)

Everything that can be judged from one structure at a time, with no state for the whole
card:

- **Superblock and group descriptors:** magic, sizes, counts against the partition, each
  group's bitmap and table locations inside the group and not overlapping each other.
- **Each group's bitmaps** against its descriptor's free counts, and their totals against the
  superblock's. Padding bits past the end are set.
- **Each inode in use**: mode, size against its blocks, the extent tree's headers, depths and
  counts, and each extent inside the volume and clear of the group's metadata. Link count is
  not zero. Times are not checked.
- **Each directory**: block structure (`rec_len`, `name_len`, alignment), inode numbers in
  range and in use, the entry's file type against the inode's mode, `.` and `..` first, the
  `dir_index` root and its tree's limits and counts.
- **The journal's superblock**: clean, and its size what `sd format` makes.

It doesn't find blocks claimed by two inodes, blocks marked in use that nothing reaches
(lost space), wrong link counts, or directories cut off from the root. Those need the full
check.

**Working memory:** one block buffer, a group's two bitmaps (8 KB at 4 KB blocks), and the
directory walk's stack. About 24 KB of SRAM.

### 8.2 On the Plus 2 W: the full check (§13, 2)

The light check, plus the cross-references, with their tables in PSRAM:

| Table | Size on a 64 GB card | Finds |
|---|---|---|
| Block ownership: one bit per block, set as inodes claim blocks | 16M blocks: 2 MB | A block claimed twice, a block in use but not in the bitmap, a block in the bitmap that nothing claims |
| Link counts: one byte per inode (saturating) | 244,000 inodes: 240 KB | Links against the inode's count; inodes in use that no entry names |
| Directory parents: inode to parent, for directories | 8 bytes per directory | Directories not reached from the root, loops |

A block claimed twice is found in the first pass. Naming the second claimant takes a second
pass over the inodes, made only when there is one.

**Passes:** (1) inodes and their extents, filling ownership and the directory list;
(2) directories, filling link counts and parents; (3) connectivity; (4) the bitmaps against
ownership; (5) link counts against inodes. Passes 1 and 2 read the inode tables and every
directory block: on a 64 GB card about 60 MB of tables, at about 1 MB/s decrypted, so about
a minute, plus the directories.

### 8.3 Tests

These run on the host, over image files. The checker is pure C over a block-read callback,
and it builds for the host as `sd check` does today (`tests/fsck_disk.c`).

- **The judge is `e2fsck -fn`.** Images are made by `ext4_mkfs()` with SOS's parameters, then
  damaged one structure at a time. Every damage that the full check reports, `e2fsck` reports
  too. The light check reports a subset of it.
- **No false reports:** images from ext4.md's H1 cut tests, after recovery, which `e2fsck`
  passes, pass the checker too.
- **Fuzzing:** mutated images (ext4.md H2), under ASan and UBSan. The checker parses
  everything itself and doesn't use lwext4's parsers, because those trust what they read.

## 9. Later candidates

These are not planned. Each is a card job that would fit the frame:

- **`sd test`** (the benchmark), which today makes everything else wait.
- **`sd format`**, the likeliest of these (the user named it). `ext4_mkfs()` and the inode
  tables take about 30 s on a 64 GB card, and SSH pauses meanwhile today. On core 1, the
  partition table, the encryption header and `ext4_mkfs()` would run as a card job under the
  hold, so lwext4 runs on core 1 for that one call while nothing on core 0 uses it. The
  mount after it, and the skeleton of directories made through the file layer, stay on
  core 0. Question 6 in §12.
- **Erasing the card** before a format (SD erase commands), if the driver can send them over
  SPI.
- **Journal recovery**, if E2 shows it takes long. It is part of the mount, so it is harder
  to move.
- **Repair** on the board (§8).

## 10. Size and cost

Estimates, not measurements:

| Piece | Lines | Image |
|---|---|---|
| The runner, with Lua and `psram test` moved onto it (§3) | 300-500, much of it moved | under 1 KB |
| The card-job frame: rings, ending, `sdcard.c`'s core 1 paths | 500-700 | 3-4 KB |
| `sd scan` | 250-350 | 1-2 KB |
| `sd probe` | 300-400 | 1-2 KB |
| The light ext4 check | 1,200-1,600 | 8-12 KB |
| The full check (Plus 2 W builds only) | +1,000-1,500 | +6-10 KB |
| Host tests and the fuzz target | 1,000+ | |

RAM: nothing while no job runs. During a job: the core 1 stack (8 KB), the rings (about 3 KB),
and the job's own memory (§6-§8).

## 11. Phases

1. **The runner** (§3): Lua and `psram test` moved onto it, with no change in what they do.
   Board work: scripts, the prompt, cron's Lua entries, `lua stop` on a stuck script, parking,
   and the `core1` health check, as before. **Lua's speed is measured before and after**
   (§11.1).

### 11.1 Lua's speed, before and after the runner

The runner sits on Lua's paths: the start, the heartbeat in the instruction hook, the wake
after a request, and the end. Lua must be no slower after the move. The measure is
`tools/board/bench.py`'s `lua` group (`tools/board/bench.d/lua.py`), with figures added for
the paths the runner touches:

| Figure | What | Why |
|---|---|---|
| `lua.start` (exists) | `lua -e 'print(1)'` with core 1 already up | The runner's start and end |
| `lua.start_cold` (new) | The same after core 1 was parked: wait `LUA_CORE1_PARK_S` + 5 s, 3 samples | The launch, stack and lockout wait, which move into the runner |
| `lua.request` (new) | 2,000 calls of `sos.time()`, timed inside the script with `sos.uptime()` (core 1's own clock), printed as microseconds per call | One mailbox round trip each: the wake path, with no Wi-Fi round trip in the figure |
| `lua.loop` (exists) | An arithmetic loop | The instruction hook, where the heartbeat moves |
| `lua.loop_inner` (new) | The same loop timed inside the script with `sos.uptime()` | The hook's cost alone, without the start or the network |
| `lua.string`, `lua.hash`, `lua.print` (exist) | Strings; `sos.hash`, which makes 4 KB requests; the output ring | Requests with data, and output |

**Order:**

1. The new figures land first, in their own PR, with no change to Lua or core 1. Their
   "before" figures then come from the same benchmark code as the "after" ones.
2. The baseline: `bench.py run --only lua` on main, on each board (dev-1 and dev-3), with the
   usual `--repeat`.
3. The runner's PR is run the same way, on the same boards and cards, from the same place.
4. `bench.py compare` for each board. Any `lua.*` figure worse by more than the threshold
   (5 %), with samples that don't overlap, is explained or fixed before the merge. The two
   comparison tables go in the PR.

`lua.print` goes through the shell and the network, so it varies more than the others
(docs/benchmarks/README.md). A change in it alone isn't enough to stop the merge.
2. **The card-job frame and `sd scan`**, on both boards. Board work: a scan of a whole card, Ctrl-C,
   resuming, a scan with the card pulled partway, a scan during a flash write (a settings
   change), and `config reset` during a scan of an encrypted card. *Stop:* the driver doesn't
   work from core 1 without changes bigger than §5.4's.
3. **`sd probe`**, tried on a known counterfeit card if one can be had.
4. **After the ext4 migration (ext4.md §8):** the light check on both boards, then the full
   check on the Plus 2 W.

## 12. Open questions

1. **Command names:** `sd scan`, `sd probe`, and `sd check` kept for the ext4 checker.
2. **Background jobs:** may a card job run with `&`, as §5.7 has it? Or is it a console
   foreground job, as `sd check` is today?
3. **Console only?** `sd check` is console only. A scan writes nothing, so it could be allowed
   from SSH for an admin. The probe and anything that writes stay console only.
4. **`sd scan`'s default:** the whole card, or only the blocks in use once ext4 is there?
5. **The light check on the Pico 2 W:** is it worth its 8-12 KB of image, given that
   `e2fsck` on a computer covers more?
6. **`sd format` as a card job** (§9): now, with the ext4 switch, or later?
7. **The runner's home and name:** `src/core/core1.c` with `core1_*` calls, as §3 has it?
   And does Lua keep core 1 warm between scripts, as it does now for 30 s, or start fresh for
   each script? The runner can do either. Starting fresh is simpler, at the cost of one launch
   per script.

## 13. Decisions

The user's, 2026-12-14:

1. **The on-board ext4 checker runs on core 1, with the card unmounted** (§8).
2. **The full check is the Plus 2 W's only; the Pico 2 W gets a lighter check** (§8.1,
   §8.2). Checking the Pico 2 W in passes over ranges is not planned.
3. **Card maintenance tasks are treated as a family.** `badblocks` was named as another
   example, so the frame is general (§5), not a checker's own path.
4. **Core 1 is a general-purpose task runner, not Lua's** (§3). Lua is one workload; wasm,
   JavaScript and others are planned as flash and RAM allow. fsck, and maybe format, are
   things core 1 runs too. The "lend" language of today's code (core 1 being Lua's, given to
   others) goes.
