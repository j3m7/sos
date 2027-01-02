# A script's own memory on the Plus 2 W: an arena, the MPU on core 1, a fault that ends the script

> **Since 2027-01-01** Lua and Python are out of the firmware: `src/lua`, `src/script` and `src/python` are gone
> ([#2204](https://github.com/j3m7/sos/issues/2204)). Lua is a program now ([apps/lua](../../apps/lua/README.md)). Where this note speaks of
> them it describes the time before; commit `4442babfd` is the last with that code.

Status (2026-12-22): reviewed by an independent agent on 2026-12-19, whose findings are folded in;
amended on 2026-12-22 so that native programs on core 1 can use the same parts later (§13).
All four steps of §8 are built. The user's decisions are in §4 and §10; no question is open. Input to #415
(the Lua security model); prompted by #1442.

What was built differs from the plan in places; each section says where. The plan itself was
written without a board run: its figures come from main at 52481a9a and a Plus 2 W release
image built from it; what rests on the chip's documentation and not on a measurement is listed in
§11.

## 1. The problem

Lua's C code on core 1 grew a lot in December: `sos.la` (967 lines of matrix arithmetic),
`sos.screen`, the stop tick. A slip in that code can do two things today:

- **Write outside the script's memory.** The write lands in core 0's heap, its statics or its
  stack, nothing notices, and the board fails later somewhere unrelated. This is the class index
  arithmetic produces, and the one that is hardest to trace back.
- **Fault.** Any hard fault on either core records itself and resets the whole chip
  (`core/fault.c`). #1442 was this: `s:key()` read a "key" far outside the screen object, the
  read hit an unmapped address, and dev-3 reset under geom's editor. Core 0 had done nothing
  wrong and lost its SSH sessions anyway.

The goal is that a bug in a script's C code costs the script and nothing else: it can't write
core 0's memory, and when it faults, the script ends with a message and the board keeps running.

## 2. What the chip offers

Each core of the RP2350 has its own MPU with 8 regions (`MPU_TYPE.DREGION` is 8), and SOS uses
neither: with `PICO_USE_STACK_GUARDS` the SDK guards stacks with the stack limit register
(MSPLIM) on this chip, not with an MPU region.

What shapes the design:

- **A region is one contiguous range**, with base and limit on 32-byte boundaries.
- **Regions must not overlap.** An address in two regions faults.
- **All of SOS runs privileged.** With the default map left on for privileged code
  (`PRIVDEFENA`), an address in no region behaves as it does today, and a region can only make
  its range read-only (or non-executable), not unreadable. Without the default map, an address
  in no region faults, and every range core 1 uses has to be listed.
- **The MPU can stay off inside the hard fault handler** (`HFNMIENA` clear), so the handler's
  own writes need no region.
- **It costs no time.** The checks are in hardware. Core 0's MPU stays off.

## 3. What stands in the way today

Switching the MPU on over today's layout would protect almost nothing, or fault at once, for five
reasons.

**3.1 A script's blocks are mixed into the shared heap.** `lua_mem_alloc()` calls
`heap_realloc()`, so core 1 runs newlib's malloc itself and writes the allocator's bookkeeping
anywhere in the heap, between core 0's blocks. With `lua -p` it is the same in the PSRAM pool,
which the file jobs, the editor and the directory tables share. No set of 8 ranges separates a
script's blocks from the rest.

**3.2 The statics core 1 writes are scattered through `.bss`.** From the image's symbols (at
52481a9a; `script_job` has grown since, and step 2 lists them again):

| Where | Statics core 1 writes | Bytes |
|---|---|---|
| `script_host.c` (shared with core 0) | `script_job`, `script_req`, `lua_out` | 1,636 |
| `core/core1.c` | `core1_task` | 16 |
| `core/loopwake.c` | `wake` (core 1 wakes the main loop) | 16 |
| `lua_core1.c` | `mem`, `main_L`, `running_L`, `next_timer_id`, `http_open`, `tick_alarm` | 41 |
| `lua_guard.c` | `landing` (its `setjmp` buffer), `panic_cap`, `panic_msg` | 168 |
| `lua_screen.c`, `lua_dir.c`, `lua_stdin.c`, `lua_input.c`, `lstrlib_sos.c` | flags and function pointers | about 30 |

They sit between 0x200021c4 and 0x200220ee, among everything else. Two of them start from a value
that isn't zero (`tick_alarm` is -1, `sos_match_ticks` a count), so they are in `.data`.
`lib/lua` itself has no writable statics in use. The list is from reading symbols, not from
watching writes: §5.5's test build is what proves it complete.

**3.3 Float conversions allocate behind Lua's back.** Lua formats floats with the C library's
`snprintf` (`-Dsnprintf=__real_snprintf`) and reads them with its `strtod`
(`sos_lua_strtod()`). Formatting goes through newlib's `_dtoa_r`, reading through `_strtod_l`,
and both through `_Balloc`, which takes memory from the shared heap under `heap_lock` and keeps
it in the library's one global state (`_impure_data`, 288 bytes in `.data`). Nothing on core 0
uses these routines, so there is no race today, but under protection every float a script prints
would fault.

**3.4 The stop tick installs its handler from core 1.** `tick_start()` claims a timer alarm and
writes the shared vector table (`irq_set_exclusive_handler()`) the first time a script runs.
Both are writes to core 0's statics.

**3.5 SDK calls on core 1 write the SDK's statics.** Three were found in review:

- **Sleeping.** `sos.sleep` and the timers call `sleep_ms()` and `sleep_us()`
  (`lua_core1.c`), which put an alarm in the SDK's default alarm pool: writes to
  `default_alarm_pool` and its entries, made while holding the pool's spin lock.
- **Spin locks are bytes in RAM.** On the RP2350 the SDK's spin locks are software ones
  (`PICO_USE_SW_SPIN_LOCKS`), each a byte of `_sw_spin_locks[32]` in `.bss`. So taking any spin
  lock, or any mutex built on one, is a write to core 0's statics.
- **The SDK's `snprintf`.** SOS's own C files on core 1 use it for error messages and key names.
  Each call stores a pointer in a static (`lazy_vsnprintf`) unless the build sets
  `PICO_PRINTF_ALWAYS_INCLUDED`.

## 4. Decisions (the user, 2026-12-19)

1. **Plus 2 W only.** "The pressure on the plain pico 2's peak is already too much." The Pico 2
   W keeps today's shared heap, its 128 KB limit and today's fault behaviour. None of §5's arena,
   MPU or containment is built for it.
2. **On the Plus 2 W a script runs in PSRAM by default**, and SRAM is what a script asks for.
   This reverses the choice of 2026-12-07 (psram.md §10.2, answer 8), made when PSRAM scripts
   measured 1.6 to 2.3 times slower; the user accepts that cost for the default.
3. **The SRAM default is lowered** from 128 KB, to 64 KB (§10, answer 1).

## 5. The design

### 5.1 The arena

On the Plus 2 W each script gets one block, the arena, and a private TLSF over it (`lib/tlsf`,
already in the Plus 2 W image for the pool). `lua_mem_alloc()` allocates from that TLSF and from
nowhere else.

- **The runner owns the memory, Lua what is in it.** `core/core1.c` takes a task's memory at its
  start and frees it once the task has been collected, however it ended: a small SRAM block of
  the size the kind asks for, and the arena. An SRAM arena is one piece with that block. The
  runner knows nothing of what is inside: the request payload, the output ring and the TLSF are
  Lua's. It replaces `alloc_buffers()` and `free_buffers()` in `script_host.c`. The sizes come from
  the task's kind and its client, not from constants in the runner: another kind may want more
  than a script's 2 MB (§13).
- **Whether it fits** is asked by the runner too, in the same place, for one piece of each. What
  a script needs and the words of a refusal stay `lua_mem.c`'s.
- **Size:** the script's limit. `-m <size>` is the arena's size for one run.
- **Where:** the PSRAM pool by default; the heap for an SRAM script, taken with
  `heap_alloc_reserved()` so the 64 KB reserve stays.
- **The allocator's control block** (3,188 bytes) goes in SRAM, as the pool's does: in the
  script's SRAM block, beside the request payload and the output ring, which grows from 6 KB to
  about 9.3 KB (18 KB with §5.3's reserve). For an SRAM script the arena is part of that same block.
- **The limit becomes the arena.** A script can't outgrow it, and can't take from core 0 as it
  grows: `may_grow()`'s looks at the heap (`mallinfo()` under `heap_lock`, every 4 KB) go away.
  `used`, `peak` and `limit` stay as Lua counts them, for `sos.mem().script`; `lua ps` goes on
  showing where the state is and its limit.
  TLSF's headers and fragmentation come out of the arena, so a script gets a little less than
  the limit says.
- **The end of a script** frees the arena whole. `lua_close()` still runs when the script ended
  in order (to-be-closed values send their requests); after a fault or a hard stop it doesn't,
  and nothing is lost.
- **Core 1 never enters the shared allocators.** No malloc, no pool call, so it never holds
  `heap_lock`, the SDK's malloc mutex or the pool's lock. §5.6 and §5.7 rest on this.

What changes for the person: the arena is held whole while the script runs. `mem` shows the
arena under `lua`, not what the script has taken so far. In PSRAM that is 2 MB of 8 MB. In SRAM
it is why the default comes down (§5.2).

- **`psram-march` changes.** Today it sets a script's limit aside from the pool's free bytes
  (`psramcheck_board.c`). A running script's arena is already out of the pool, so the check
  would count it twice: while a PSRAM script runs it keeps nothing more, and with none running
  it keeps the default 2 MB as now.
- **One piece.** A script needs its arena in one block. The pool has to have 2 MB contiguous at
  the start, or the script is refused as today ("not enough free PSRAM to start a script in
  it"), now for the whole arena and not for 24 KB. The admission check asks the pool and the heap
  for their largest free block, not only their free bytes.
- **`-m`'s upper end** stays 8 MB in the parser, but an arena that size can never be had (the
  pool is a little under 8 MB and shared), and an SRAM arena is at most the heap's largest free
  block above the reserve, less about 18 KB for the script's block: some 70 to 90 KB under the
  load of §5.2's figures. A size that doesn't fit is refused at the start with the largest that
  would. `man lua`'s
  `lua -p -m 8M` example goes.

### 5.2 Where a script runs, and the options

| | Pico 2 W | Plus 2 W |
|---|---|---|
| `lua <file>` | shared heap, 128 KB limit (unchanged) | PSRAM arena, 2 MB |
| `lua -s <file>` | accepted, same as without | SRAM arena, 64 KB |
| `lua -p <file>` | refused, as today | PSRAM arena; refused if the PSRAM doesn't answer, as today |
| `-m <size>` | the limit, as today | the arena's size, 16 KB to 8 MB |

- **`-s` is new** and is the user's wording of 2026-12-07 ("choose SRAM when invoking lua").
  `-p` stays accepted on the Plus 2 W so cron lines and habits keep working.
- **Cron follows the default**, so on the Plus 2 W a cron task moves to PSRAM unless its line
  says `-s`. A script that faults ends as a failed task with the fault's message, like any error.
- **Autorun** is started in SRAM explicitly today and takes no options (`script_host.c`, #1137).
  On the Plus 2 W it moves to PSRAM with the default (§10, answer 2): an autorun script is
  usually there for as long as the board is up, and in SRAM it would hold its whole 64 KB arena
  out of the heap all that time. It still takes no options.
- **A Plus 2 W whose PSRAM doesn't answer** has no pool: a script without `-p` runs in an SRAM
  arena, as with `-s`.
- **Why 64 KB:** the heap is 376 KB, and dev-3 measured 168 KB held with three idle SSH sessions
  (docs/system.md). Above the 64 KB reserve that leaves 144 KB. A 128 KB arena with the 32 KB
  stack and the 18 KB block (9.3 KB and §5.3's 8.5 KB) needs 178 KB and would be refused where a script
  starts today; a 64 KB one needs 114 KB and fits. The arena and the block are one piece of about
  82 KB; under load dev-3's largest free block was 88 to 107 KB (docs/system.md), so it fits there
  too, with little to spare.

`script_opts.c` takes `-s`; `man lua`, docs/lua.md and psram.md §6 follow.

### 5.3 Float conversions

Two ways, and the first PR of step 2 decides between them by tracing the library.

**A. Newlib on core 1's own state.** Core 1 gets a `struct _reent` of its own (288 bytes, in
§5.4's section), set up afresh for each script. Lua's `snprintf` and `strtod` become
`_snprintf_r()` and `_strtod_r()` on it (`lua_port.h`), so the library's writes (the
conversion's result, its cache of big numbers, `errno`) land there and not in `_impure_data`.
The review traced this toolchain's library (newlib 4.6.0) and found what it takes:

- **The allocator calls** go through `_malloc_r()`, `_calloc_r()`, `_realloc_r()` and
  `_free_r()` with the state as first argument. The link wraps the four: a call carrying core
  1's state is served from core 1's memory, any other goes to newlib as today. `--wrap` does
  catch these references between the library's own objects.
- **A reserve of its own, not Lua's arena.** `_Balloc`'s callers assert that it succeeded. With
  the arena as the script's hard limit, a full arena is an ordinary state ("not enough
  memory"), and a float converted just then would hit the assertion. So the library's blocks
  come from a few KB set aside in the script's SRAM block. What it needs is bounded, because
  numerals are (`LUA_NUMERAL_MAX`) and a format's precision is (99); the bound is measured.
- **`__errno()`.** One range-error path in `_strtod_l` stores through `__errno()`, which
  answers with the global state's. It is wrapped too, to answer with core 1's when called on
  core 1 while a Lua task runs there (not by core number alone: the card jobs run there too,
  without this state). Core 0's calls keep the global one.
- **`__assert_func()`.** The SDK's prints through stdio and stops at a breakpoint. SOS defines
  its own, which goes the way of a panic (§5.6).

That is five wraps of the C library's internals, checked against one library version; the heap
walk in `bgcheck_board.c` already carries a warning of the same kind.

**B. SOS's own conversions.** Float to text (`%.15g`, `%.17g`, and `string.format`'s `%e`,
`%f`, `%g`, `%a` up to precision 99) and text to float, written without allocation and with no
state, as `lua_date.c` did for `strftime`. The host's `snprintf` and `strtod` are an exact
oracle, so it can be tested and fuzzed to the last bit. More code to write; nothing in it
depends on the toolchain.

**Decided: A** (`src/lua/lua_fp.c`). The trace of 4.6.0's objects found nothing beyond the list
above. Where the text above differs: the state is in the script's SRAM block beside the reserve,
not in §5.4's section, and formatting is `_vsnprintf_r()`, reached through `CMakeLists.txt`'s
`-Dsnprintf`. The reserve is 8 KB. The most held was 5,448 bytes, found by running the image's
own code in an emulator over a few hundred thousand conversions chosen to be hard, and 4,528 on
the board after some 6,000; that is testing, not a proof. On the board every digit was the one
main prints. Left to step 3: `__assert_func()`, with the panic path it goes to, and clearing the
pointer to the state (`fp`) when core 1 is reset under a script. `fp` and `last_peak` belong in
§5.4's section, and `lua_fp_peak()`, which follows `fp` on core 0 for a test build's `mem`, then
checks it like the rest.

**The Pico 2 W since 2026-12-30** (`src/lua/lua_fp_heap.c`). It has no reserve: 8.5 KB from every script
would be too much there. The state is the script's own, and its blocks come from the heap, 8 KB at
most and out of the heap's reserve too, since Lua's garbage can't be collected from inside a conversion. An allocation
that fails ends the conversion with "not enough memory" (before, the library's assertion reset the board).
All blocks are freed then and at the script's end; before, those of the first floats stayed in the heap until a
restart. `tests/qemu/test_fp_heap.c` makes every allocation of 13 conversions fail in turn, with the
board's own C library.

### 5.4 The statics core 1 writes, and what core 0 trusts

- **One linker section** holds every static of §3.2, aligned to 32 bytes at both ends and placed
  at the end of `.bss`, just under the heap. A macro marks them in the source. The section is
  zero-filled: a static that needs another first value gets it when the task starts
  (`sos_match_ticks`; `tick_alarm` moves to core 0). Harmless on the Pico 2 W, so it is built
  for both boards.
- **The tick's alarm and handler** are claimed and installed once by core 0, at boot. Enabling
  the interrupt stays per core, on core 1, which writes only the interrupt controller.
- **Sleeping** on core 1 stops using the SDK's alarm pool: `sos.sleep` and the timers wait on
  core 1's own alarm (the tick's), with `__wfe()`. The tick comes every 50 ms and today's sleeps
  are 5 ms steps, so the alarm is set to whichever is first, the next tick or the sleep's end,
  and the sleeper reads the clock again after each wake (core 0's wakes reach it too).
- **The build sets `PICO_PRINTF_ALWAYS_INCLUDED`**, so the SDK's `snprintf` writes no static.
- **No spin lock and no mutex in the code of a kind that keeps to its box** (§5.5). After the
  three changes above none is left in Lua's path (to be confirmed by the test build). The
  protection enforces it: the lock bytes are in region 0, so an attempt to take one faults
  before the lock is held.
- **Core 0 stops trusting that section.** A script's bug can write anything there, protection or
  not, and core 0 acts on what it finds in it: pointers it follows or frees, lengths, counts and
  selectors (the request's type, an offset used as an index), strings it expects to be
  terminated, the output ring's indexes, the job's settings, and the task's state itself. Core 0
  keeps its own copies of what it set (the block's pointers, the job's settings, the state it
  last saw) outside the section, checks that a pointer core 1 hands over lies
  inside core 1's stack or arena, and bounds every length, string and index before use. It copies
  what it is about to check once, checks the copy and uses only the copy: a word read twice from
  memory core 1 can write may differ the second time. The checks assume hostile values, not just
  a slip's, so that a later kind can rest on them (§13). This is
  #415's "what core 0 trusts from core 1"; the field-by-field audit of `script_host.c` is part of
  the step, and the review's first list for it is kept out of this public note.

**Built (2026-12-23), with these differences:**

- **What core 0 writes left the section.** Besides core 0 keeping copies, the shared state is split by
  who writes it: the job's settings, the answers, the buffers' addresses, the ring's read index
  and the stop flag are ordinary statics of core 0's, which core 1 reads. So the protection
  covers them, and the section holds only what core 1 writes: the request, the ring's write
  index, what the script leaves at its end, the heartbeat, the wake bits, and the statics of the
  code that runs there (about 900 bytes).
- **The task's state is outside too.** The runner changes it before and after the kind's entry,
  where the MPU is off, so with §5.5 on a script's bug can't make core 0 take it for finished. Until
  then it can, as before.
- **A request is copied once**, into core 0's own memory, where it is also answered; requests are
  numbered instead of flagged, so each side writes one word of the exchange.
- **`sos.http`'s options are packed into the payload** (`script_http_ask.c`). The body stays where the
  script has it, and core 0 copies it after checking that it lies in the script's memory
  (`core1_owns()`): on the Pico 2 W, with no arena, that is only "in the heap".
- **Each kind has its own part of the section** and clears it before a task starts; §3.2's list was
  short of `lua_dir.c`'s two function pointers and `lua_screen.c`'s second static.
- **The tick and the sleep are the runner's** (`core/core1_tick.c`): a kind names a function to call
  every 50 ms (`core1_kind_t.tick`). `sos.sleep` is now exact instead of in steps of 5 ms.

### 5.5 The MPU on core 1

**Built with §5.6 and §5.7 (2026-12-24), first in test builds, then in every build** (`core/core1_mpu.c`, `core/fault.c`,
`core1_kind_t.boxed`). What differs from the text below is listed at the end of §5.7.

**Replaced on the Plus 2 W (2026-12-25, [script-box.md](script-box.md)):** a script's interpreter
runs without privilege there, under a table that lists all it may touch, so the write guard of
this section is gone: its read-only regions, `core1_mpu_plan()` and `core1_regions_except()`.
The arena, §5.4's section, the contained fault (§5.6) and the hard stop (§5.7) stay. The text
below is the write guard as it was.

Write protection, with the default map on: core 1 may read everything and may write only its
stack, the script's SRAM block, the arena and §5.4's section. Everything else in SRAM and PSRAM
is covered by read-only regions.

| Region | Covers | Access |
|---|---|---|
| 0 | 0x20000000 to the section: vectors, `.data` (with the code that runs from RAM), `.bss` | read-only, executable |
| 1, 2, 3 | the heap around core 1's stack and the script's block, up to the end of core 0's stack at 0x20082000 | read-only, no execute |
| 4, 5 | the PSRAM pool below and above the arena | read-only, no execute |

Six regions for a PSRAM script, four for an SRAM one (its arena is in the script's block). Two
are spare.

- **The runner owns it** (`core/core1.c`). A task kind says it keeps to its box and names its
  writable ranges; the runner programs the regions just before the kind's entry and turns the
  MPU off when the entry returns. Other kinds (`psram test`, the card jobs) run without.
- **The table is a list of regions with their permissions**, made by a pure function: ranges in,
  regions out. Lua's kind asks for "everything read-only but these ranges", as above. The
  function takes the other form too, "these ranges, each with its own permissions" (read, write,
  execute, and whether unprivileged code has them), which a native kind needs (§13).
- **Alignment:** core 1's stack, the script's block and the arena are allocated on 32-byte
  boundaries, so a window is exactly the block.
- **Memory attributes** are set for ordinary memory (`MPU_MAIR0`); left at reset they would mark
  the regions as device memory.
- **A violation** is a MemManage fault, which arrives at the hard fault handler as today (the
  separate handler stays off). The record gains the address (`MMFAR`, or `BFAR` for a bus
  fault).
- **Test builds first.** A test-only call in `sos` makes core 1 write, read and overflow where
  it shouldn't, to prove each fault; then the Lua tests, the smoke run and the apps (vlm, foil,
  geom, tui) run under it on dev-3 until nothing faults. A write §3.2 missed shows up here as a
  fault with its address.
- **Release builds** get it once that is quiet.

### 5.6 A fault ends the script

With §5.5 on, a fault on core 1 means core 0's memory is as core 0 left it: the script could
not have written it. Then carrying on is sound, and this step depends on the MPU being on in the
same build. Without it, a fault may follow a stray write that already damaged core 0, and
resetting stays the right answer.

- **The handler:** a hard fault on core 1, in a kind that keeps to its box, taken from thread
  mode, is not a reset. The handler writes the record (program counter, link register, fault
  status, address) to a static, marks the task faulted, wakes core 0 and stays in a loop.
  For this the entry code passes on where the fault came from (`EXC_RETURN`), and each core gets
  its own handler stack: today both share `fault_stack`, and core 0 may fault while core 1 sits
  in its loop.
  `EXC_RETURN` also says which stack holds the exception frame. Today's entry takes the main
  stack's pointer and nothing else, which is right while all code runs there. The handler picks
  the main or the process stack by it, and reads the frame only if it was stacked (no stack
  overflow and no stacking error in the fault status) and all of it lies in the memory that stack
  may use (today's check is all of SRAM): a fault inside the hard fault handler locks the core
  up.
- **A panic, a failed assertion or a failed stack canary** on core 1, in the same kind and from
  thread mode, takes the same way out. Today all three reset. They are ordinary calls, made with
  the protection still on, so they can't write the record's statics themselves: each puts what
  it is and where into §5.4's section and then traps on purpose (an undefined instruction), and
  the handler reads it from there.
- **Core 0** sees it on its next pass (`core1_poll()`), and in this order:
  1. stops serving the request mailbox, so a half-written request is never served;
  2. resets core 1 (`multicore_reset_core1()`, as parking does) and gives the stack back;
  3. disarms the tick's alarm, which the script's own end would have done;
  4. checks that no spin lock is held (every byte of `_sw_spin_locks` clear, with core 0's
     interrupts off and core 0 holding none) and that `heap_lock` has no owner. If one is, the
     rule of §5.4 was broken: reset the chip, as today;
  5. marks the task done and runs the end-of-job path, which drops the HTTP connection (it
     reads its options from the script's memory, so before the arena goes), a half-done hash,
     the screen (`lscr_step()` closes it when the task is done);
  6. frees the arena, and tells the script's shell and the log, for example
     `lua: geom.lua stopped: bad memory access at 0x1006a3c4 (write to 0x2003f1a0)`.
- **What core 0 waits on from core 1** is bounded everywhere but one place: Tab at the prompt
  (20 ms), the flash pause (1 s), and the reset's own wait for core 1's boot code to answer,
  which has no limit and is the SDK's.
- **Flash writes.** A core stuck in the handler can't answer the pause a flash write asks of it.
  `core/flashop.c` collects a faulted core 1 before it asks. If core 1 faults while core 0 is
  already waiting, the wait runs out after 1 s (`LOCKOUT_TIMEOUT_MS`); flashop then finds the
  fault, collects it and asks once more. The SDK allows that: a pause that ran out is cancelled
  and its mutex released, the reset marks core 1 not running, and a pause asked of a core that
  isn't running passes at once (`multicore.c`, SDK 2.3.1). Core 1 can't fault after it has
  acknowledged a pause: it waits in RAM code with its interrupts off.
- **Still a reset:** a fault in an interrupt handler on core 1 (the tick, the flash pause), a
  fault that can't be told from one (a bus fault reported late carries no address and may
  arrive after an interrupt began), any fault on core 0, a fault in a kind without a box, and
  step 4's failure.
- **A stack overflow on core 1** (MSPLIM) is contained the same way. Its frame isn't valid, so
  the message has no address.
- **The log and `health`.** The fault is logged at error level with its whole record. The
  `core1` health check then warns until the next boot (§10, answer 4), and `sos.health` carries
  it, as the log's history scrolls. For Lua a contained fault is never the script's own mistake:
  it is a bug in the C code under it. That doesn't hold for every kind: native code can fault by
  itself, so each kind's own text says what a fault means for it.
  - **The text** is short, because a check's text holds 63 characters (`HEALTH_TEXT_MAX`):
    `geom.lua faulted at 0x1006a3c4; 2 since boot`, with a long name cut to fit. The address
    written and the rest are in the log line.
  - **The count and the last fault** are kept in core 0's own memory, not in §5.4's section, and
    outside the check's state, which `bgcheck_judge_core1()` clears whenever core 1 is idle.
  - **Which verdict shows:** a task that ignores a stop (FAIL) comes first, then the fault's
    warning, then what the check says today. So the warning stays while later scripts run and
    while none does, and since a verdict is logged when it changes, it is logged once.
- **Autorun:** a contained fault is not a reset, so the "skip autorun after a crash" rule
  doesn't see it, and the script starts again at the next boot (§10, answer 3). It starts once
  per boot, and the faults that still reset keep today's rule.

### 5.7 A hard stop

lua-stop.md parked resetting core 1 under a script stuck in one long C call, because core 1
could be inside the allocator and its blocks couldn't be found afterwards (its B.1 and B.2).
The arena removes both: core 1 holds no allocator lock, and the script's memory is one block.
(Its B.1 also expects to read which hardware spin locks are held; on this chip they are bytes in
RAM, checked as in §5.6.)
The reset is §5.6's path with no fault: `lua stop` on a script that ignored the stop for 10 s
(`BGCHECK_CORE1_STOP_US`) resets core 1 and reports it. lua-stop.md's B.3 to B.5 stand as
written. How long a stop may be ignored belongs to the task's kind: 10 s is Lua's, whose hook
sees the stop by itself in all but long C calls. It is built with the contained fault (§8, step
3), being mostly the same code.

**As built (§5.5 to §5.7), where it differs:**

- **The runner makes the box from what it owns**, core 1's stack and the task's memory, so a kind
  names no ranges: `core1_kind_t.boxed` is all it says. Its `patience_s` is how long it may ignore
  a stop, and its `cut` is called on core 0 when its task was cut off, with the reason.
- **"Is it a boxed task's fault?" is asked of the hardware:** core 1, its MPU on, thread mode, and
  not a late bus fault. No flag says so that could be wrong. (A task that runs an unprivileged
  program says so, and then only faults of the program's are contained: native.md §4.)
- **The arena can still be run as code.** A window has no region, so the default map's permissions
  hold there. Everything outside core 1's windows and the first region is no-execute.
- **An address is a write** when the MPU gave it: core 1 may read everything.
- **The faulted core 1 is reset before anything is logged**, since a log line can write flash and
  come back to the same place. Its stack is given back when the task ends, not at the reset: core
  0 may be in the middle of a request that reads it.
- **psheap's lock is checked with the other two.**
- **When the hard stop comes** is a pure function (`core/core1_stoprule.h`). A heartbeat starts the
  10 s again; one wait that goes on doesn't count, but a new one is no progress; time in which core 0
  didn't look hardly counts. 60 s after the stop the task is cut off whatever it does. Only a
  prompt that waits for its next line is left alone. The `core1` check no longer fails for a task
  that will be cut off.
- **A failed assertion in the C library is a panic now**, on both cores and in release builds too,
  with the expression as its message. It printed a line and hung until the watchdog.
- **`sos.fault(how)`** (test builds, Plus 2 W) provokes each case ([development.md](../development.md)).

On dev-3 (1b437b63): the smoke run passes with it on; 15 provoked faults each ended the script alone,
with an SRAM and a PSRAM arena and at the prompt; a fault in the tick's interrupt reset the board; a
script stuck in C ended 10 s after Ctrl-C.

## 6. What it doesn't cover

- **The Pico 2 W.** It has no arena and no box: Lua's C code runs privileged there, and nothing
  of §5.5 to §5.7 exists on it.
- **What a script may ask of core 0.** On the Plus 2 W the interpreter runs without privilege
  ([script-box.md](script-box.md)): it can't turn the MPU off, reach a peripheral, write the flash or read past the firmware
  in it, or read core 0's memory outside the two spans it is given. Its requests to core 0 still carry
  all of its user's rights, and core 0's side has not been read again with a hostile script in
  mind (script-box.md §8, §10 step 6).
- **Reads and writes inside the script's own memory.** An index that stays inside the arena
  reads or damages the script's own data. (The arena and the block are cleared at each start
  now, so it no longer returns what an earlier user of the memory left.) The host tests under ASan
  and MSan are the tool for these.
- **DMA.** The MPU checks only core 1's own accesses, not a DMA transfer's. A script can start
  none: the peripherals are closed to it.
- **§5.4's section and the script's SRAM block** are writable by design. What core 0 reads there is
  checked for safety, not for truth: a damaged heartbeat, for one, can put off the hard stop, up to
  the 60 s limit. Beyond it only while core 0 itself has the prompt open and the heartbeat says
  "waiting for a line" (script-box.md §3): leaving the prompt ends that.
- **The Pico 2 W**, by decision.

## 7. Costs

| What | Cost |
|---|---|
| Default scripts on the Plus 2 W | 1.6 to 2.3 times slower (psram.md §6 and §8, measured for `-p`), and core 0 slows more beside one |
| PSRAM while a script runs | its whole limit: 2 MB by default |
| SRAM while a script runs | 32 KB stack + 18 KB block; an SRAM script adds its whole arena |
| SRAM scripts | the default limit comes down from 128 KB |
| Image, Plus 2 W | the MPU setup, the fault path, §5.3's wraps or its own conversions; TLSF is already there |
| Image, Pico 2 W | the section's alignment padding; `-s` in the parser |
| Two paths in `lua_mem.c` | the shared heap (Pico 2 W) and the arena (Plus 2 W), each with tests |

Not measured: whether the arena's TLSF, with no lock and no heap walks, changes a script's
speed. It is measured in step 1 against main, with psram.md's fixed-work script.

## 8. Build order

Each is one PR; each stands alone.

1. **The arena, `-s`, and the new defaults** (§5.1, §5.2). §5.2's heap figures are measured again
   first: they predate the web server (#1441) and the heap ext4 now keeps for a write (#1514).
   Speed against main on dev-3; the Pico 2 W as the control.
2. **Float conversions** (§5.3, its own PR), and **the section, the tick, sleeping and what core
   0 trusts** (§5.4).
3. **The MPU, the contained fault and the hard stop, in test builds** (§5.5 to §5.7), until dev-3
   runs quiet. The hard stop may be a PR of its own, right after the other two.
4. **All of it in release builds**: the MPU and the contained fault together (§10, answer 5), and
   the hard stop with them.

The hard stop was optional and last until 2026-12-22, when the user agreed to build it with the
contained fault: a native program has no other way to be stopped (§13).

Steps 1 and 2 change no behaviour on a fault. The protection arrives with step 3 and reaches
people with step 4.

## 9. Tests

- **Host:** `lua_mem` over an arena (the limit, a block that grows to half the arena,
  fragmentation, the end of a script); the region table as a pure function, in both its forms
  (§5.5: aligned, sorted, never overlapping, adjacent ranges, each range's permissions);
  `script_opts` with `-s`; the fault record's wording; core 0's checks against a forged length, path,
  ring index and task state; with §5.3 B, the conversions against the host's, fuzzed.
- **dev-3, test build, under the MPU:**
  - each of §5.5's provoked faults ends the script with the right address and leaves SSH
    sessions up; so do a panic, an assertion and a canary on core 1;
  - a fault from the tick's handler still resets;
  - `lua stop` on a test-only call that never returns and never looks for a stop: core 1 is reset
    after 10 s, nothing leaks, and a script starts;
  - `sos.sleep` and the timers, and how long a 5 ms sleep takes; error messages and `s:key()`'s
    names; `tonumber` of numerals that underflow and overflow; a float formatted with the arena
    full;
  - a fault with a screen open, with an HTTP request in flight, with `sos.input` waiting, at the
    prompt, in a background script and in a cron task;
  - a config save right after a fault, and one racing it; a fault on core 0 while core 1 sits
    in its handler;
  - 100 faults in a row, then `health heap-walk`, the pool's check, the spin lock bytes and the
    alarm: nothing leaked, and a script starts;
  - `psram-march` with a script holding its arena; `health` and `sos.health` after one fault and
    after two; autorun in PSRAM, and an autorun script that faults at two boots running;
  - the Lua tests, smoke and the apps run with no fault.
- **dev-3, release:** smoke; the speed figures of step 1.
- **Pico 2 W control:** smoke, and the image's sizes against main.

## 10. Answers (the user, 2026-12-19)

Asked after the review, one at a time.

1. **The SRAM arena's default: 64 KB.** It starts in every state there are figures for (§5.2).
   What the scripts in use peak at was not measured first; step 1 measures it for the record.
2. **Autorun on the Plus 2 W: PSRAM, with the default.** It takes no options, as before (§5.2).
3. **An autorun script that faults: left as it is.** It is contained and runs again at the next
   boot; contained faults are not counted towards skipping it (§5.6).
4. **A contained fault and `health`: the `core1` check warns until the next boot** (§5.6).
5. **Release builds get the MPU and the contained fault together** (§8, step 4), not the MPU
   first: alone, the MPU would turn any write this note missed into a reset of the board. The
   user's words: "Both together, I'm the only user".

## 11. Not verified

- **The MPU's behaviour as §2 describes it** is from Arm's documentation for the Cortex-M33
  (docs/README.md lists it) and the SDK's register header, not from a run on this chip. One
  point is unsettled even on paper: `loop_wake()` uses exclusive accesses, which work across the
  cores only in main SRAM, and whether a region's attributes change that.
- **§5.3 A's list.** The review traced the library's objects and found the paths listed there;
  it tied the `__errno()` call to a range-error path by inference, and nothing was run.
- **§3.2's and §3.5's lists** (see there). Not looked at: the floating point coprocessor's saved
  state, and the stack trace hooks of a `SOS_STACK_TRACE` build, on core 1.
- **What the reset does with a request word left in core 1's mailbox** (§5.6's flash race). The
  review reads the boot code as draining it; nothing was run.
- **Speed** of a script in an arena, in either memory.

## 12. Alternatives considered

- **The MPU without an arena.** It could cover only the statics and core 0's stack. The heap,
  where a stray write from a heap block most likely lands, would stay open.
- **A fixed region for Lua, set aside at link time.** The simplest regions, but the memory is
  lost to core 0 even with no script running.
- **A header on each block** (lua-stop.md B.2) finds a dead script's blocks but leaves them
  mixed with core 0's, so it gives the hard stop and nothing else.
- **Opening a gate:** turning the MPU off inside trusted functions (the allocator, float
  conversion). Core 1 would hold core 0's locks again, which §5.6 can't allow.
- **Float conversions as requests to core 0.** Sound, and far too slow: a request waits for a
  pass of the main loop, and scripts print floats in loops.
- **Deny everything not listed** (the default map off). It also stops stray reads of core 0's
  heap, at 7 or 8 regions and with every read on core 1 to account for. The preparation is the
  same, so it can follow once write protection has run quiet.
- **Core 1 unprivileged, or in the non-secure state.** A real boundary: every `sos` request
  becomes a call across it. For the security model (#415), not for this. Planned since
  2026-12-25 in [script-box.md](script-box.md), where requests stay a mailbox.

## 13. Later: native programs on core 1

The user's long-term goal (2026-12-22) is to run compiled programs on core 1, and in the end a C
compiler that compiles itself on the board. That is a project of its own, with its own note; none
of it is built by this one. It is why some parts above are kept general:

| Part | Lua | A native program |
|---|---|---|
| The arena (§5.1) | TLSF over it, 2 MB by default | code, data, heap and stack; more for a compiler |
| The MPU (§5.5) | privileged, read-only but for its ranges | unprivileged: only the ranges listed |
| The contained fault (§5.6) | on the main stack | on the process stack, which it can point anywhere |
| The hard stop (§5.7) | the fallback after 10 s | the usual way: a native loop polls nothing |
| Core 0's checks (§5.4) | against a slip in C code | against code that means it |

Among what a native kind needs besides, from reading the documentation and the SDK (nothing was
run):

- **It runs unprivileged.** The default map serves privileged code only (`PRIVDEFENA`), so for
  an unprivileged program an address in no region faults: core 0's memory, the flash, the
  peripherals and PSRAM's uncached address are out of reach without a region each.
- **It asks through a supervisor call.** The handler on core 1 is privileged and passes the
  request to core 0; the program is stopped meanwhile, so it can't change what is being checked.
- **Coprocessors are outside the MPU.** Each core's `CPACR` says who may use them, and the
  SDK opens the GPIO coprocessor (0) to unprivileged code too, which would let such a program
  drive pins. A failed check of the redundancy coprocessor (7) raises the non-maskable interrupt
  on both cores, until a reset. Both are closed to unprivileged code before a native program
  starts.
