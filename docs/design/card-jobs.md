# Card jobs on core 1: design note

Since: `sd trim` (ext4.md §5.8) and `sd bench` (§9.1, #1469, PR #1479) are built and merged.

Status (2026-12-22): every phase of §11 is built and merged, and #1277 is closed: the runner
(#1281, PR #1282), the card hold and core 1's counters (#1286, #1287), the frame and `sd scan`
(#1292, PR #1294), and `sd probe` (#1296, PR #1301). `sd format` as a card job (phase 3; #1303,
"stage 6", PR #1366), run on dev-3 and dev-1; and the ext4 check (phase 5; #1304, "stage 7"),
the light check (PR #1504) and the full one (PR #1518, §8).

As built for phase 3 (§9), decided by the user on 2026-12-16: the encryption header and its new
key are written on core 0 before the task, and the key is shown then, before the long part. Only
the partition table and `ext4_mkfs()` run on core 1, through the ext4 backend's format called
straight, never the file layer, whose entry pair is no lock yet. A format can't be stopped part
way: a cancel gives the prompt back, and the job goes on with no shell, mounting the card when it
ends (the frame's `no_stop` and `after`). Its progress is an estimate of what `ext4_mkfs()` writes
(the inode tables, the journal, the bitmaps), and every block it writes is core 1's heartbeat.
The FatFs build formatted on core 0 as before, until ext4 phase 4 removed it (step 5, PR #1402).

The note was reviewed once by a different agent on 2026-12-14, with its
findings folded in (among them §3.1: core 1 is never reset while a task runs). It came out
of a conversation about an on-board ext4 checker. The user decided four things then:

- the checker runs on core 1 while the card is unmounted;
- the full check is the Plus 2 W's only, with a lighter check on the Pico 2 W;
- card maintenance tasks are a family;
- core 1 is a general-purpose task runner, not Lua's.

After the review, the user answered the note's open questions the same day, each as
recommended. All ten decisions are in §13.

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
  `sd check` is one (sd-check.md §3), and so is its health-check form, with 6 ms steps
  (`sdcard.h:110`). A checker that makes several passes over the card is hard to write and
  review that way.

Core 1 is free whenever no task runs, and it is held in reset 30 s after the last one ends
(`script_host.c:909`). A card job on core 1 can be written as a plain program: loops over the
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
| Parking core 1 after 30 s with no script | `park_check()`, `script_host.c:909` | Moves into the runner, for every task kind |
| A non-Lua program on core 1, launched and reset by its own code | `psramtest_board.c:144-252` | Becomes a runner client, like any other task |
| The hold, and raw access to the volume through it, decrypted on an encrypted card | `sdcard_ext4_test_begin/read/write/sync/end`, `sdcard.c:2012-2058` | Becomes the card job's block interface (§5.4) |
| A job's state, cancel flag, heartbeat and output ring shared between the cores | `script_bridge.h` (`script_job_t`, `lua_beat_t`, `lua_out_t`) | The state, stop flag and heartbeat move into the runner (§3); a card job has rings of its own (§5.2) |
| Waking core 0's loop from core 1 | `loop_wake(WAKE_CORE1)`, wake-on-event.md §3.3 | Output and the job's end |
| Core 1 paused for flash writes | `flash_safe_execute_core_init()` | Called first thing on core 1 by the runner, as Lua and `psram test` do now |
| The `core1` health check's heartbeat | health.md §9.5 | Fed by the job, per block |

## 3. The core 1 runner

A small module on core 0 (`src/core/core1.c`) that owns core 1, whatever it runs. It knows
nothing about Lua, the card or any runtime. A task kind describes itself to it:

```c
typedef struct {
    const char *name;               // for messages: "Lua", "sd scan", ...
    void (*entry)(void *arg);       // runs on core 1; returns when the task is over
    size_t stack;                   // the most stack the kind needs (at most CORE1_STACK)
    bool resettable;                // may be reset while it runs (§3.1); false for most kinds
} core1_kind_t;
```

**Core 1 stays warm between tasks.** The runner launches its own loop on core 1, as Lua's
`core1_main()` is today (`lua_core1.c:2022-2034`): it waits for a task, calls the kind's
`entry` on its one stack, marks the end, and waits again. There is one stack size,
`CORE1_STACK` (32 KB, today's `LUA_CORE1_STACK`). A kind that needs more is refused at build
time, so no task needs a relaunch to grow the stack. The stack comes from its own heap tag,
`HEAP_CORE1`, in place of `HEAP_LUA` for Lua and `HEAP_HEALTH` for `psram test`.

What it does, and who does it today:

| The runner | Today |
|---|---|
| `core1_start(kind, arg)`: refuses if a task runs ("core 1 is running <name>"). If core 1 is parked, it takes the stack from the heap, launches the runner's loop, and waits up to 100 ms for `multicore_lockout_ready()`. Then it hands the task to the loop | `lua_core1_start()`, which doesn't wait for the lockout; `psram test`'s own `core1_start()`, which does (`psramtest_board.c:231-238`) |
| On core 1, once per launch: `flash_safe_execute_core_init()`; painting the stack before each task | `core1_main()`, `core1_entry()`, each their own copy |
| `core1_running()`, `core1_task_name()`, `core1_task_started()`: what runs now and since when, for refusals, `health`, `lua ps` | `script_job.state`, `lua_core1_up()`, `lua_core1_lent()`, the script's name and `run_s` |
| `core1_stop()` and `core1_stop_asked()`: the one cancel flag, which every kind polls, and when it was set | `script_job.cancel`, Lua's only; read by the `core1` health check (`lua_check.c:37-49`) |
| The heartbeat: a word the task adds to, and a "waiting" mark, read by the `core1` health check and by `load`'s core 1 figure | `lua_beat` (`script_bridge.h`), Lua's only; `load` samples `script_job.state` and `lua_beat.waiting` (`main.c:240-265`) |
| `core1_wake()`: core 1 wakes core 0's loop | `loop_wake(WAKE_CORE1)`, called from Lua's code |
| The task's end: `entry` returns, then the runner marks it done and wakes core 0 | `LJ_DONE` in `core1_main()` |
| Parking: 30 s after the last task, whatever the kind, core 1 is reset from its idle loop and its stack freed | `park_check()` and `lua_core1_stop()`, Lua's only, which also only reset an idle core (`lua_core1.c:2064-2065`) |
| `core1_up()`: whether the stack is allocated, for memory admission | `lua_core1_up()`, which `lua_mem_start_admit()` uses (`script_host.c:1379`) |
| The stack's size and peak, for the `stack` health check and `mem` | `LUA_CORE1_STACK` and `lua_core1_stack_peak()` (`health_board.c:84`, `shell.c:778-781`) |

**What stays with each kind:** its own shared state with core 0 (Lua's request mailbox and
output ring in `script_bridge.h`, a card job's rings in §5.2), how it reacts to the stop, and its
own rules for memory. A runtime that keeps a warm state between tasks (Lua's
interactive prompt) holds core 1 for as long as that state lives, as one task.

**One task at a time.** That's how core 1 works today, and the user doesn't want several at
once yet. Cron's Lua entries that come due while core 1 is busy are refused and logged, as
now, whatever kind is running.

**What Lua gives up:** `lua_core1_start()`, `lua_core1_stop()`, `lua_core1_lend()`,
`lua_core1_up()` and `park_check()` go. Lua calls `core1_start(&lua_kind, job)` for each
script or prompt. The `core1` health check, the `stack` health check, `mem` and `load` read
the runner's state, so their words change from "script" to "task" (health.md §9.5).
`psram test` becomes a kind too, and its private launch code goes.

### 3.1 No reset while a task runs

`multicore_reset_core1()` powers the core off where it stands. Anything core 1 held then stays
held: a mutex (malloc's, the SD driver's two, `card.state.mutex` and the SPI bus's), or the
striped spin lock inside `mutex_enter`. The next caller on core 0 then waits forever, and the
watchdog restarts the board. So the runner resets core 1 only when it is idle in the runner's
loop, where it holds nothing. That's how parking works today, and why Lua never resets a
running script (`lua_core1.c:2064-2065`; cron says the same, `cron.c:599-601`).

The one exception is a kind that declares `resettable`: it holds no lock and allocates
nothing, so a reset can't leave anything behind. Only `psram test` does that today. Lua and
card jobs aren't resettable. A task of theirs that doesn't stop is reported by the `core1`
health check, as a stuck script is today, and core 1 stays with it until the board restarts.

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
   core only (`main.c:155`), and `sdcard.c` calls it from the read and write paths a job
   uses. §5.4 says how messages get out.
4. **Every job can be stopped between blocks.** Ctrl-C, the shell going away, or the
   configuration being erased ask the runner to stop the task, and the job checks for that
   at least once per block it moves. Core 1 isn't reset to stop a job (§3.1). A job that's
   slow to stop is inside one driver call, which ends within the driver's own timeouts
   (§5.5).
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
   core 1 is fine. Refuse too while an `sd fault` is armed (test builds): it would fire on
   core 1, `sd fault reboot` included (`sdcard.c:2150-2152`).
2. **Take the hold** (rule 1), in one of two modes:
   - **Volume** (the ext4 check, a format): the card is opened as `sd check` opens it. An
     encrypted card is decrypted with this board's key, and a card that `card_open()` refuses
     (locked, another board's, an unknown format: `sdcard.c:732-738`) stays refused.
   - **Raw** (`sd scan`, `sd probe`): the card is started, and its kind is not looked at. No
     key is needed, so a locked card or another board's can be scanned or probed. Today's
     hold has only the first mode (`sdcard_ext4_test_begin()` gives up on a refused card,
     `sdcard.c:2025-2031`).
3. **Allocate** the job's memory (rule 2). If that fails, give back the hold and say why.
4. **Start the task:** `core1_start(&card_job_kind, job)`. The runner launches it and waits
   for core 1 to accept flash lockouts (§3). If it refuses, free the memory, give back the
   hold, and pass on its reason.

### 5.2 Shared state

Whether the task is running or over, and whether a stop was asked, is the runner's to say
(§3). The card job's own part, in the style of `script_bridge.h`:

```c
typedef struct {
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

The jobs here are loops with no deep recursion: directory trees are walked with an explicit
stack in `work`. They run on the runner's one stack (§3), and `-fstack-usage` over the call
graph (ext4.md H3) shows they fit it with room to spare. The runner reports the stack's peak
per kind.

### 5.4 Block access

The hold's ext4-test calls become general, outside `SOS_EXT4_TEST`:

| Call | What it reads |
|---|---|
| `sdcard_hold_read_raw(lba, n, buf)` | The card's own sectors: no decryption, the header included |
| `sdcard_hold_read(lba, n, buf)` / `_write` | The volume: past the header and decrypted on an encrypted card, as the file system sees it |
| `sdcard_hold_sync()` | The driver's sync |

**What changes in `sdcard.c` for core 1:**

- **Every log line in `sdcard.c` goes through one helper**, which writes to the card job's
  log ring on core 1 (`get_core_num() == 1`) and calls `log_msg()` on core 0. The lines today
  are in `put_out_error_message()`, `put_out_info_message()` and `error_message_printf()`
  (`sdcard.c:98-123`); `read_blocks_logged()` (`sdcard.c:234`), the line a scan hits on every
  bad read; `write_blocks_fed()` (`sdcard.c:285`); and the fault hooks (`sdcard.c:398`,
  `sdcard.c:2154`). A lint keeps new `log_msg()` calls out of the paths core 1 runs.
- **The bus counters** (`sdstat.h`) are written only by whichever core holds the card. While
  a job runs, only the health checks read them (`sd info` is refused while the card is held,
  `sdcard.c:2503-2507`). `sdcard_counters()` copies the whole structure (`sdcard.c:2575`),
  whose four 64-bit totals (`since_init` and `since_boot`, each with sectors read and
  written) can tear while core 1 writes them. It copies until two copies agree.
- **DMA targets:** the blocks a job reads into must be in SRAM (`HEAP_INTERNAL`, as
  `check_zalloc()` does, `sdcard.c:1921-1925`), since the driver's DMA doesn't reach PSRAM.
  The full check's tables can be in PSRAM; its block buffers can't.
- `wdog_feed()` in the read and write paths (`sdcard.c:279`, `sdcard.c:417`) is skipped on
  core 1. `sdcard_long_call()` and the format's feeding are core 0's.
- The encryption buffer `cs->buf` and the cipher state stay where they are. While the card is
  held, only the holder uses them.

**What core 0 must not do while a card job holds the card:**

- `sdcard_poll()` already returns at once while `checking` is set (`sdcard.c:1106`).
- `sdcard_owner_gone()` (`sdcard.c:2123`) calls `crypt_off()`, which frees the cipher state
  that core 1 is using. With a card job running, it asks the job to stop and puts off
  `crypt_off()` until the job's end (§5.5). It doesn't wait: it runs inside `config reset`,
  next to a flash erase, and a wait of seconds there would come close to the watchdog. The
  key stays in RAM until the job stops, at most one driver call later.
- `clocks sd <MHz>` and `sd fault` are refused while the card is held, as every `sd`
  subcommand is already. An `sd fault` armed before the job is refused at its start (§5.1).

The SPI driver polls its DMA and takes no interrupts (`lib/sdcard/sd_driver/SPI/my_spi.c`).
It times out through `time_us_64()` and uses no alarms or `sleep_ms()`, and its DMA channels
are claimed at its start. So it works from core 1 as written. This is still to be confirmed
on a board in phase 1.

### 5.5 Ending

When the runner reports the task over, core 0 drains both rings, prints the summary, logs
it, and then:

1. Frees the job's memory. The runner keeps core 1 for its next task, or parks it after 30 s
   (§3).
2. Turns the encryption layer off if `sdcard_owner_gone()` asked for it meanwhile (§5.4).
3. Ends the hold as `sd check` does: the card is left unmounted by hand, its key forgotten,
   and the last line says "the card stays unmounted: 'sd mount' mounts it again".

**Cancel:** Ctrl-C, `kill`, the shell going away, or `sdcard_owner_gone()` asks the runner
to stop the task (`core1_stop()`). The job stops at its next block and reports what it got
through.

**A slow stop:** core 1 isn't reset to end a job (§3.1). A job that hasn't stopped is inside
one driver call. On a card that stopped answering, that call ends within the driver's own
timeouts: 3 tries of a read, each with 2 s command timeouts tried 3 times, so about 18 s with
the driver's defaults (`sd_card_spi.c:898-907`, `lib/sdcard/sd_driver/sd_timeouts.c`). Until
then, the shell shows "stopping (waiting for the card)". A job also stops by itself after 8
failed reads in a row ("the card stopped answering"), so a pulled card doesn't take 18 s per
block.

A job that still hasn't stopped after a minute is a bug: core 1 is stuck in it. It is left
there, as a stuck script is. The `core1` health check reports it, the card stays held, and a
restart clears it.

### 5.6 What the rest of the board sees

| Who | Sees |
|---|---|
| `sd`, `sd info` | "in use: <job>, <done>/<total>, pass <i>/<n>", then the card's errors. Today every `sd` subcommand is refused while the card is held (`sdcard.c:2503-2507`): `sd` and `sd info` get an exception that reads RAM only |
| The other `sd` commands, file commands, SFTP | Refused as during `sd check`: "the card is in use by <job>"; of a format, also that it can't be stopped and that `sd` shows its progress |
| `card` health check | `busy`: "<job> running" (`sdcard_health_t.busy`) |
| `core1` health check | The runner's heartbeat, which the job feeds (§3) |
| Any other task: `lua`, cron's Lua entries, later runtimes | Refused by the runner: "core 1 is running <job>" |
| The log writer | Waits, as it does while the card is unmounted. Messages wait in the 4 KB RAM history (`log.h:43`); in a long job the oldest are lost, and `log_file_lost()` counts them. The job's summary is logged last, after the hold ends |
| `sd-check` health check | Doesn't start: it returns BUSY while `checking` is set (`sdcard.c:2069-2072`) |

### 5.7 In the background

A scan of a large card takes hours (§6), so a card job may run with `&`. It keeps running
when the console's shell moves on, and `jobs` and `kill` work on it as on any shell job. A
console that locks itself (a logout, or the idle timeout) doesn't end it: a command running
at the console goes on behind the lock (`login.c:329-330`). Ctrl-C, `kill` and the job's own
end are what stop it. `&` is allowed (§13, 6), from the console only (§13, 7).

## 6. Job 1: surface scan (`sd scan`)

**What it does:** reads every sector of the card, raw (`sdcard_hold_read_raw()`, §5.4), and
reports what didn't read well. It writes nothing and doesn't decrypt, so it is the same on
plain and encrypted cards, and the card's key isn't used.

- **Reports:** ranges that failed after the driver's retries, ranges that needed retries,
  and ranges slower than a threshold (a read taking over 10x the card's median time for its
  size). It ends with the totals and the read speed.
- **Unit:** 64 sectors (32 KB) per read, into one buffer. A second buffer would gain
  nothing: each driver call waits for its own transfer to end (`my_spi.c:256-262`), so
  reading and checking can't overlap. A failed read is retried one sector at a time, so the
  report names the bad sectors themselves.
- **Time:** at 1.7 MB/s (`man sd`, unencrypted reads), 32 GB takes about 5.2 h and 64 GB
  about 10.5 h. So:
  - Plain `sd scan` reads the whole card (§13, 8). `sd scan [<from> [<count>]]` scans a
    range of sectors. On a cancel it prints the next
    sector, so a scan can be resumed later from where it stopped.
  - `sd scan used` (ext4, after the migration) reads only the blocks in use, from the block
    bitmaps through the volume view. On a card that's 10 % full, that is a tenth of the time.
- **Working memory:** the 32 KB buffer, in SRAM (§5.4), and the list of ranges, capped at
  256 entries of 16 bytes with "and N more" (4 KB). About 36 KB. On the Pico 2 W it can drop
  to about 8 KB with a 4 KB buffer, if 36 KB is too much next to the reserve.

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
  a hash) to a sample of sectors spread over the whole card: every power of two, and up to
  4,096 sectors spaced by a power of two (so a wrap at a power of two brings two together).
  Then it reads them all back. A wrapped write shows up as a sector holding another sector's
  pattern. This is the method of `f3probe`, made smaller.
- **Time:** about 8,200 sectors written and read: minutes, not hours (2.5 to 5 min on dev-3's
  8 GB card, 2026-12-14: single sectors spread over a card are slow to write). A full write
  and read of every sector (`sd probe full`) is the thorough version: about 9 h to write
  64 GB, plus the read.
- **After it:** the card's contents are gone. The header is overwritten too, so an encrypted
  card is no longer encrypted. It asks for `yes` as `sd format` does, shows the card's
  identity and size, and ends with "format the card next: 'sd format'".
- **Working memory:** the list of sampled sectors and one sector: under 40 KB.

## 8. Job 3: the ext4 check (`sd check`, after the migration)

`sd check` is this job on a card unmounted by hand; on a mounted one it reports the mount's
state (ext4.md §7). It is read-only. Repair stays with `e2fsck` on a computer, with
cryptsetup for an encrypted card (`man sd`, REPAIRS AND RECOVERY). Repair on the board is a
separate decision for later.

It checks only volumes of the shape that `sd format` makes (ext4.md §5.5): extents,
`filetype`, `dir_index`, `sparse_super`, `large_file`, and an internal journal. A volume the
shape check refuses isn't checked. It runs after journal recovery: the job mounts nothing, so
a volume with needs-recovery set is reported as such ("recover it first: 'sd mount' replays
the journal") and isn't checked.

**As built for the light check** (2026-12-22; `src/files/fscheck.c` pure, `sd_check.c` the job):

- **The command**, decided by the user: on a card unmounted by hand `sd check` is this check; on a
  mounted card it reports the mount's state as before and says how to get the check.
- **A journal with changes to replay** is refused, as above, but `sd check force` checks the
  volume as it is and says that some of what it reports may be only those changes: a card whose
  replay fails could be checked no other way.
- **The `sd-check` health row** gives the last result since boot and its age, or that there was
  none; a format, or another card started in the socket (by its CID), forgets it. The error flag
  without damage is a WARN.
- **Block maps are read as well as extents.** `ext4_mkfs()` gives the journal and the root
  directory the old block map, so a checker of extents alone would report every card.
- **The superblock's free counts aren't judged**, unlike this section's first draft: Linux leaves
  them stale after a crash, and `e2fsck` puts them right without calling it a fault.
- **Table blocks with no inode in use aren't read**, so a card's time goes with its files, not its
  size.
- **An entry's inode is looked up** in its group's bitmap and table, through one kept block of
  each.

### 8.1 On both boards: the light check (§13, 2)

Everything that can be judged from one structure at a time, with no state for the whole
card:

- **Group descriptors:** each group's bitmap and table locations inside the group and not
  overlapping each other, and its count of directories against its inodes. The superblock is the
  shape check's (ext4.md §5.5).
- **Each group's bitmaps** against its descriptor's free counts. The group's own structures and the
  padding bits past the end are set.
- **Each inode in use**: mode, links not zero, size against its blocks, its sector count, the
  extent tree's headers, depths, counts and order (or the block map), and each run of blocks
  inside the volume, clear of the groups' structures and in use by the bitmap. Times are not
  checked.
- **Each directory**: block structure (`rec_len`, `name_len`, alignment), inode numbers in
  range and in use, the entry's file type against the inode's mode, `.` and `..` first, no holes,
  the `dir_index` root and its nodes' limits, counts, order and targets. With an index of one level
  (up to 508 blocks) also that each name's hash belongs to the block it is in: a name elsewhere is
  listed, but a look-up doesn't find it. With two levels the ranges come from nodes that are read
  after most of the leaves; those directories aren't judged so.

It doesn't find blocks claimed by two inodes, blocks marked in use that nothing reaches
(lost space), wrong link counts, or directories cut off from the root. Those need the full
check.

**Working memory:** seven block buffers (three bitmaps, a table block, a tree node, a directory's
block, a named inode's table block) and an index's blocks with their hashes: about 33 KB of SRAM.

### 8.2 On the Plus 2 W: the full check (§13, 2)

**As built** (2026-12-22), where it differs from the plan below:

- **One walk, not five.** Ownership, the names found and the directories' parents are gathered in the
  light check's own walk of the inodes. After it come the bitmaps against ownership, the
  directories' way to the root, and the link counts; those read only the block bitmaps and the
  inodes whose count is off. A block held twice costs a second walk, to name its first holder.
- **The link table holds the difference**: names found less the inode's own count, so nothing is
  read again for an inode that is right.
- **The directories' table is a hash**, sized from the group descriptors' counts: 16 bytes a slot, three
  slots for two directories. The tables are measured on core 0 before the job starts (the reads a
  mount makes) and taken from the PSRAM pool in one piece, or the light check runs and says so.
- **Type 0 in a directory's entry** is ext4's "unknown", which `e2fsck` passes. For a file that is
  no problem. lwext4 takes such an entry for a file whatever it is, so for anything else (a
  directory, a link, a device) it is reported: the third kind of damage beyond `e2fsck` (§8.3).
- **Nothing is guessed past damage.** With a file's blocks not all seen, lost space isn't judged;
  with a directory's names not all seen, neither are link counts and cut-off directories. The report
  says which.

The light check, plus the cross-references, with their tables in PSRAM:

| Table | Size on a 64 GB card | Finds |
|---|---|---|
| Block ownership: one bit per block, set as inodes claim blocks | 16M blocks: 2 MB | A block claimed twice, a block in use but not in the bitmap, a block in the bitmap that nothing claims |
| Link counts: two bytes per inode (one would saturate at a directory of 254 subdirectories) | 244,000 inodes: 480 KB | Links against the inode's count; inodes in use that no entry names |
| Directory parents: inode to parent, for directories | 8 bytes per directory | Directories not reached from the root, loops |

The tables grow with the card and with `sd format inodes`: at 256 GB the ownership bits alone are
8 MB, all of the PSRAM. When they don't fit, the light check runs, and the command says so first.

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

- **As built:** `tests/test_fscheck.c`, and `ramdisk_e2fsck()` runs the check on every image of
  every ext4 test that e2fsck passes, the cut sweeps included: finding anything there fails the
  test. Three kinds of damage that e2fsck passes over are reported: a directory's entry
  without a type (§8.2), a tree node of the wrong depth,
  which the kernel and lwext4 refuse, and a group in use flagged as never used (BLOCK_UNINIT),
  which comes from a damaged descriptor.
- **The judge is `e2fsck -fn`.** Images are made by `ext4_mkfs()` with SOS's parameters, then
  damaged one structure at a time. Every damage that the full check reports, `e2fsck` reports
  too. The light check reports a subset of it.
- **No false reports:** images from ext4.md's H1 cut tests, after recovery, which `e2fsck`
  passes, pass the checker too.
- **Fuzzing:** mutated images (ext4.md H2), under ASan and UBSan. The checker parses
  everything itself and doesn't use lwext4's parsers, because those trust what they read.

## 9. `sd format`, and later candidates

**`sd format` becomes a card job once `sd scan` has proved the frame** (§13, 9; phase 3 in
§11). `ext4_mkfs()` and the inode tables take about 30 s on a 64 GB card, and SSH pauses
meanwhile today. On core 1, the partition table, the encryption header and `ext4_mkfs()` (or
`f_mkfs()`, whichever file system `sd format` makes by then) run as a card job under the
hold. The file system code then runs on core 1 for that one call, while nothing on core 0
uses it. The mount after it, and the skeleton of directories made through the file layer,
stay on core 0. The question and the `yes` stay on core 0, before the job starts.
No command holds the card while its question waits: `sd probe`, `sd trim` and `sd bench` look at
the card, give the hold back and ask (`card_job_ask()`), and on `yes` take it again, for the same
card only, and only if it hasn't been mounted or had a card job since.

These are not planned. Each is a card job that would fit the frame:

- **`sd test`** (the benchmark), which today makes everything else wait. The mounted file
  system's side of it (small files, write grouping) can't move: the file layer has no cross-core
  lock. The card's own speed is `sd bench` (§9.1).
- **Erasing the card** before a format (SD erase commands), if the driver can send them over
  SPI. The driver can now (`erase()`, lib/sdcard/SOS-CHANGES.md), and `sd trim` (ext4.md §5.8)
  is the first user: a card job that erases the unmounted volume's free blocks.
- **Repair** on the board (§8).

### 9.1 `sd bench` (experimental, #1469)

`sd bench [<MB>] [erase] [whole]` measures the card itself, with no file system, Wi-Fi or SSH in
the numbers, to compare cards and tune them. It is a card job on the Volume-mode hold, built on
`sd trim`'s free map (files/trim.h) and erase (the driver's CMD32, CMD33, CMD38). The patterns,
timing, verify and result line are files/bench.c's (pure C, host-tested over a card in memory);
the command and the card are files/sd_bench.c's.

**Where it writes.** One region of at most `<MB>` MB (default 64, capped to what is free), taken
from the volume's free blocks as the unmounted, held card's block bitmaps say (the volume must
be one `sd trim` accepts: shape, empty journal, consistent bitmaps). The region is the start of
the free run that holds the most whole erase units (aligned inward to the card's unit, the
unit assumed 4 MB when the card gives none), so an erase of it never reaches a neighbour; with no
whole unit in any run it is the longest free run, and nothing is erased. Groups marked as
never used (BLOCK_UNINIT) are left alone, as in trim. Writes and reads go through the raw hold, on the
card's own sectors (`sdcard_hold_write_raw()`, `_read_raw()`), so there is no decryption: it
measures the card. The file system never sees the blocks: they are free before, during and
after. On an encrypted card the test data is plain and the erased blocks read as garbage, which
shows where the bench was; the command asks for `yes` first, as `sd trim` does.

**`whole`** is for a card with no volume of ours: the region is the card past sector 8192 (the
headers and tables before it are left alone), behind a typed `yes` (it destroys what is there).
A new card is sold formatted (FAT32 or exFAT, under an MBR or a GPT), and benchmarking it is what
`whole` is for, so those are not refused. What is refused, with no question, is an ext4 volume
(a superblock at the card's start, or at a partition of the MBR, an extended one's logical
partitions too, or of the GPT; one whose counts,
block size or state look damaged too: it is somebody's) and an encryption header (at sector 0,
or its backup at sector 4096), and so is an encrypted card (the hold's volume offset). Before
the question the command says what it found, from raw sectors: an MBR with each partition's
type, size and start, a GPT with each partition's type, size and start (the first five and a
count of the rest), a FAT, exFAT or NTFS volume with no table, or "nothing recognisable". The
check is made on core 0 before the question, and again on core 1 before anything is written. The
region is still `<MB>` MB: `whole` says where free space is, not how much to write.

**The bound.** Every write and erase of the run goes through `bench_bound_t` (`bench.h`), set
from the region once it is chosen: a write must lie in `[region_first + card_offset, + region_len)`
and an erase in `[region_first, + erase_len)`. A call outside is not sent, the job fails, and an
erase outside also stops everything sent to the card, so the region arithmetic is not the only
guard. The bound's functions are host tested, and the run is tested through wrappers that call
them as the glue does; `sd_bench.c` itself uses the SDK and has no host build.

**The volume offset** (the card's sector of volume sector 0) is `SDCRYPT_OFFSET` on an encrypted
card and 0 on a plain one, from the card (`sdcard_hold_card()`), not from the erase info, which
reads 0 when it can't be had. `bench_offset_ok()` refuses the job when the two disagree.

**The patterns**, in order: sequential write then read at 512 B, 4 KB, 32 KB and 1 MB a
command, then 4 KB at random places in the region. Every multi-block write (4 KB and up) runs
twice, without and with ACMD23 (SET_WR_BLK_ERASE_COUNT), the second read back to verify. A
pattern runs at most 16384 commands (512 B: 8 MB; the rest cover the region). The data is a
seed and the sector (bench_fill()), checked on every read; the seed differs per pattern, so a
write that never reached the card shows. The latency of a command is the time of the driver
calls in it (the buffer filling and checking between them is not counted); a random 4 KB write
includes the driver's stop of it (the wait for the card to finish), a sequential write stream
is closed once, at the pattern's end, and that sync is in the pattern's time, not a command's.
The latencies go into a fixed log-scale histogram (200 buckets, eight an octave above 8 us, 800
bytes, a percentile at most 12.5% over and never past the largest seen), with p99.9 the
largest below 1000 commands. A pattern's rate is bytes over the sum of its commands' times.

**1 MB is 32 calls.** A job can't hold a 1 MB buffer on a Pico 2 W (the driver's DMA is SRAM only).
A 1 MB command is 32 back-to-back calls of 32 KB, timed as one. A write goes on as one CMD25
(the driver continues a contiguous write); a read is one CMD18 per call, so the 1 MB read is a
little slower than a single CMD18 would be.

**ACMD23.** `sd_card_t.pre_erase_blocks` (lib/sdcard/SOS-CHANGES.md) makes the driver send
ACMD23 with that count before each CMD25 that begins a transfer, never for a single block or for
a write that continues one. The bench sets it to the stream's blocks for a sequential pattern and
to 8 for a random one, 0 otherwise, and 0 at the end of the run, whatever ended it (and at every
hold's begin and end). The with-ACMD23 patterns run after the without ones over the same region,
so an effect of order (the card's state after the first writes) is in them; `erase` clears the
region only once, before the run.

**`erase`** erases the region (plain erase) before the run and reports the time, to show the card
fresh against as it is. **At the end, always:** what was written, rounded up to the erase unit
inside the region's span, is erased, after a stop or a card that gave up too, so no junk is left
as data in use for the card's controller. An erase that never ends (the driver's ABORT) ends
the run, with nothing more sent to the card.

**Output.** A table row for each reported pattern as it ends, then ONE result line beginning
`sd bench: v=1`, in a stable order and form: the card's CID (`cid_mid`, `cid_oem`, `cid_name`,
`cid_rev`, `cid_psn`, `cid_date`), `size_mb`, `bus=spi` (the field a later SD-mode driver
changes, so figures of two buses are never compared as one), `khz`, `fw` (the firmware's commit),
`enc` (plain or encrypted), `mode` (free or whole), `region_mb`, `region_at`, `erase`,
`erase_ms`, `cleanup` (ok, failed, skipped or none), `bad` (sectors that read back wrong) and
`run` (ok, stopped, failed), then per reported pattern `<key>_mbps` (MB of 1048576 bytes a
second, two decimals), `_iops`, and the latencies `_p50`, `_p99`, `_p999`, `_max` in
microseconds; a pattern the region has no command for is `<key>=skipped`, one not reached
`<key>=notrun`, and one with failures or a stop also `_state`, `_failed`, `_bad`. The line is
over 1.5 KB, more than a log line (160) or a report line (160) holds, so the console gets it in
pieces the frame joins (`card_job_say_more()`: no newline between them), and the log gets it in
lines of about 140 characters, the first beginning `sd bench: ` and each next `sd bench+ `.

**The contract.** Root only, refuses a mounted or held card, stoppable between commands (and
between the calls of a 1 MB one), the heartbeat fed at every call and erase chunk, `&` allowed.
A stop prints the pattern and command it got to and still erases what it wrote. The card stays
unmounted after, as for every card job.

**Memory.** About 40 KB of SRAM from the files heap while it runs, none after: the frame's
card_job_t (about 4.4 KB: the two rings) and a work block of about 35.5 KB: a 32 KB buffer (the
largest call, also the free map's block buffer), the bench's state (about 2 KB: the histogram,
800 bytes, and 18 results of 56) and the trim's (about 0.4 KB). The command says the figure. A
Pico 2 W whose files heap has less refuses with "not enough memory", as every card job does.

**Risk.** It writes only to blocks the volume's bitmaps show free; a volume that fails the checks
is refused before anything is written, and `whole` refuses an ext4 volume and an encrypted card
and says what else it found before it asks. What it cannot
know is a card whose bitmaps are stale (a volume left mid-write: the journal check catches
that), and a card that erases more than its range (the unit alignment is the protection).
Written blocks the cleanup could not erase stay free to the file system and hold test data. The
numbers are the driver's, not the bare card's: they include its per-block CRC, the CMD13 after
every single-block write and its retries.

### 9.2 `sd health` (experimental)

`sd health [<hex argument>]` reads a card's vendor health block with CMD56 (GEN_CMD) on the
unmounted card: the driver's `read_vendor()` (lib/sdcard/SOS-CHANGES.md), called through
`sdcard_hold_vendor_read()` in a Raw-mode hold. **Read only:** CMD56's bit 0 is its direction (1
reads, 0 writes a block to the card), and an argument with it clear is refused by the command, by
the hold's call and by the driver, each before anything is sent. The default argument is 1
(SanDisk industrial, Longsys); sdmon (github.com/Ognian/sdmon) uses `0x110005FB` for Micron and
others for ADATA, Transcend, Innodisk and Swissbit, which the user may give.

**Why a card job.** It is one 512-byte read, but a card that doesn't have the command makes the
driver wait on its timeouts: 2 s for the card to be ready, 2 s for the start token, and a retry
or a stop after them, which on a card that has stopped answering can add up to more than the
watchdog's 8 s on core 0. On core 1 the frame holds the card from mounts and the other `sd`
commands meanwhile and a cancel works. The job has no progress to show; it prints the card's line,
the R1 and the block as hex and ASCII (32 lines through the report ring, which waits for room).

**Decoding** (`files/cardhealth.c`): only when the block's first bytes are a signature known,
and each decoding labelled "decoded per sdmon; unverified on this card": SanDisk (`D` then `S` or
`W`: date made, health status in percent used, feature revision, generation, power-on count,
product string), Longsys (`0x70 0x58`: bad blocks, spare blocks, wear, remaining life, TB
written) and Micron (`M` `E`: percentage step, TLC and SLC utilization). The offsets and widths
are sdmon's, which has them from cards and vendor notes; Micron's own TN-SD-02 could not be
fetched when this was written, so nothing is decoded from it. Nothing is checked against a card
of ours. The ADATA, Transcend, Innodisk and Swissbit layouts of sdmon, and its two-step method
(a CMD56 write, then a read: Kingston, Apacer) are not done: the last needs a write, which this
command never sends.

**Failure.** An illegal command, no answer, no data or a bad CRC is said plainly ("the card
doesn't answer CMD56 reads"), the command fails, and none of it counts as an error of the card
(no `sd-bus` counter, no health warning). After a failure that was sent, the hold's call reads
sector 0 through the library's own read (so it isn't counted as a failure), and says whether the
card still reads. It never starts the card again: that would allocate and read the card's
headers on core 1 (§4, rule 2). A failed probe marks the card not initialized (flags only), as the hold's end does, so the
next mount (core 0) sends CMD0 and starts it; if that fails, the card is taken out and put in.

**A card left wedged (#1489).** A card that answered CMD56 with R1 0x00 and never sent the
start token was left so that every later mount failed ("card not ready"), until it was taken out
and put in (dev-3, a SanDisk SK64G). The driver now ends the data phase (CMD12; if the card
still holds DO, CS high and 80 clocks; if it still does, CMD0, and the card is marked not
initialized), and the mount's CMD0 retries wait for a card that answered not-idle to release DO.
Whether that gets such a card back is for a board to say: on dev-3's SK64G it did not (`sd mount`
still failed "card not ready" after 21 ms, so the card ignored CMD0 with DO high). If the card is
waiting for the data of a write, only data ends that, and the man page says a reseat may be
needed. **`sd health --unstick`** is the opt-in last resort for it (never by default): after a
CMD56 that answered and sent no data, the driver sends one block of 0x00 with a deliberately wrong
CRC16 (the correct one XOR 0xFFFF), so that a card that checks CRCs rejects it with data response
0x0B and writes nothing, then CMD13, the end of the data phase and CMD0. It is refused when the
driver's CRC checking is off (the block would be written). The job prints the data response and
its meaning, CMD13's R2 and whether CMD0 answered idle (`sdvendor_unstick_line()`). A card that
answers 0x05 has taken the block as data. The
hold's states
that send nothing (a stop by `config reset`, a card left by a stuck erase, a card not up, a
refused argument) each have their own words; the logic and the words are `files/vendor_read.c`,
host-tested (`tests/test_vendor_read.c`).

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

RAM: nothing while no task runs and core 1 is parked. During a job: the runner's 32 KB
stack, the one Lua uses today (§3); the rings (about 3 KB); and the job's own memory
(§6-§8).

## 11. Phases

1. **The runner** (§3): Lua and `psram test` moved onto it, with no change in what they do.
   Board work: scripts, the prompt, cron's Lua entries, `lua stop` on a stuck script, parking,
   `load`'s core 1 figure, and the `core1` and `stack` health checks, as before. **Lua's speed
   is measured before and after** (§11.1).
2. **The card-job frame and `sd scan`**, on both boards. Board work: a scan of a whole card,
   Ctrl-C, resuming, a scan with the card pulled partway, a scan during a flash write (a
   settings change), `config reset` during a scan of an encrypted card, and a scan of a card
   this board can't open. *Stop:* the driver doesn't work from core 1 without changes bigger
   than §5.4's.
3. **`sd format` as a card job** (§9). Board work: formats of both kinds of card, with SSH
   sessions open throughout, and a format cut by a reset.
4. **`sd probe`**, tried on a known counterfeit card if one can be had.
5. **After the ext4 migration (ext4.md §8):** the light check on both boards, then the full
   check on the Plus 2 W.

### 11.1 Lua's speed, before and after the runner

The runner sits on Lua's paths: the start, the heartbeat in the instruction hook, the stop
flag the hook reads, the wake after a request, and the end. Lua must be no slower after the
move. The measure is `tools/board/bench.py`'s `lua` group (`tools/board/bench.d/lua.py`), with
figures added for the paths the runner touches:

| Figure | What | Why |
|---|---|---|
| `lua.start` (exists) | `lua -e 'print(1)'` with core 1 already up | The runner's start and end |
| `lua.start_cold` (new) | The same with core 1 parked: wait `LUA_CORE1_PARK_S` + 5 s, check that `mem` says core 1 is parked (`shell.c:781`), then time it. 3 samples | The launch, the stack and the lockout wait, which move into the runner |
| `lua.request` (new) | 2,000 calls of `sos.time()`, timed inside the script with `sos.uptime()`, printed as microseconds per call | One mailbox round trip each (`LR_TIME`): the wake path, with no Wi-Fi round trip in the figure |
| `lua.loop` (exists) | An arithmetic loop | The instruction hook, where the heartbeat and the stop flag move |
| `lua.loop_inner` (new) | The same loop timed inside the script with `sos.uptime()` | The hook's cost alone, without the start or the network |
| `lua.string`, `lua.hash`, `lua.print` (exist) | Strings; `sos.hash`, which makes 4 KB requests; the output ring | Requests with data, and output |

`sos.uptime()` reads the chip's shared microsecond timer (`time_us_64()`, `lua_core1.c:311`),
so a script can time itself without the network. That departs from bench.py's rule of one
clock, the workstation's (`bench.py:22-25`), which is there to compare releases that lack
`time`. These figures compare two builds of the same code on the same board, so the board's
clock serves. The module says so where it takes them.

**Besides the speed:**

- The image's size and static RAM, from the build (§10 says the runner costs under 1 KB).
- Free heap with core 1 parked and with it warm, from `mem`: the stack's heap tag changes
  (§3), and the total must not.
- `load`'s core 1 figure while a script runs, which reads the runner's state after the move.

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
(docs/benchmarks/README.md). A change in it alone isn't enough to stop the merge. Core 1
stays warm between tasks (§13, 10), so `lua.start` is held to the same limit as the rest.

## 12. Open questions

None. The seven questions of the first draft were answered on 2026-12-14 (decisions 5 to 10
in §13). The one about the Pico 2 W's light check was already settled by decision 2.

## 13. Decisions

The user's, 2026-12-14:

1. **The on-board ext4 checker runs on core 1, with the card unmounted** (§8). This
   replaces ext4.md's decision §12, 2 ("no checker on the board at first") for after the
   migration; ext4.md §7 points here.
2. **The full check is the Plus 2 W's only; the Pico 2 W gets a lighter check** (§8.1,
   §8.2). Checking the Pico 2 W in passes over ranges is not planned.
3. **Card maintenance tasks are treated as a family.** `badblocks` was named as another
   example, so the frame is general (§5), not a checker's own path.
4. **Core 1 is a general-purpose task runner, not Lua's** (§3). Lua is one workload; wasm,
   JavaScript and others are planned as flash and RAM allow. fsck, and maybe format, are
   things core 1 runs too. The "lend" language of today's code (core 1 being Lua's, given to
   others) goes.

Answers to the open questions, the same day, each as recommended:

5. **The commands are `sd scan`, `sd probe` and `sd check`** (§6, §7, §8).
6. **A card job may run in the background with `&`** (§5.7).
7. **Every card job is console only**, as `sd check` and `sd unmount` are. A scan isn't
   allowed from SSH.
8. **Plain `sd scan` reads the whole card**, raw, so it works on any card. `sd scan used`
   and a sector range are the faster forms (§6).
9. **`sd format` becomes a card job after the runner and `sd scan` work on both boards**
   (§9, phase 3 in §11). It isn't tied to the ext4 migration.
10. **The runner is `src/core/core1.c` with `core1_*` calls, and keeps core 1 warm** for
    30 s after a task, on one 32 KB stack (§3).
