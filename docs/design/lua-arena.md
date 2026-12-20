# A script's own memory on the Plus 2 W: an arena, the MPU on core 1, a fault that ends the script

Status (2026-12-19): draft for review. Nothing is built. The user's decisions so far are in §4;
what is still open is in §10. Input to #415 (the Lua security model); prompted by #1442.

Nothing here was run on a board. The figures come from main at 52481a9a and a Plus 2 W release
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

Switching the MPU on over today's layout would protect almost nothing, for four reasons.

**3.1 A script's blocks are mixed into the shared heap.** `lua_mem_alloc()` calls
`heap_realloc()`, so core 1 runs newlib's malloc itself and writes the allocator's bookkeeping
anywhere in the heap, between core 0's blocks. With `lua -p` it is the same in the PSRAM pool,
which the file jobs, the editor and the directory tables share. No set of 8 ranges separates a
script's blocks from the rest.

**3.2 The statics core 1 writes are scattered through `.bss`.** From the image's symbols:

| Where | Statics core 1 writes | Bytes |
|---|---|---|
| `lua_host.c` (shared with core 0) | `lua_job`, `lua_req`, `lua_out` | 1,636 |
| `core/core1.c` | `core1_task` | 16 |
| `core/loopwake.c` | `wake` (core 1 wakes the main loop) | 16 |
| `lua_core1.c` | `mem`, `main_L`, `running_L`, `next_timer_id`, `http_open`, `tick_alarm` | 41 |
| `lua_guard.c` | `landing` (its `setjmp` buffer), `panic_cap`, `panic_msg` | 168 |
| `lua_screen.c`, `lua_dir.c`, `lua_stdin.c`, `lua_input.c`, `lstrlib_sos.c` | flags and function pointers | about 30 |

They sit between 0x20002b00 and 0x200220a2, among everything else. `lib/lua` itself has no
writable statics in use. The list is from reading symbols, not from watching writes: §5.5's test
build is what proves it complete.

**3.3 Float conversions allocate behind Lua's back.** Lua formats floats with the C library's
`snprintf` (`-Dsnprintf=__real_snprintf`) and reads them with its `strtod`
(`sos_lua_strtod()`). Both go through newlib's `_dtoa_r` and `_Balloc`, which take memory from
the shared heap under `heap_lock` and keep it in the library's one global state
(`_impure_data`, 288 bytes in `.data`). Nothing on core 0 uses these routines, so there is no
race today, but under protection every float a script prints would fault.

**3.4 The stop tick installs its handler from core 1.** `tick_start()` claims a timer alarm and
writes the shared vector table (`irq_set_exclusive_handler()`) the first time a script runs.
Both are writes to core 0's statics.

## 4. Decisions (the user, 2026-12-19)

1. **Plus 2 W only.** "The pressure on the plain pico 2's peak is already too much." The Pico 2
   W keeps today's shared heap, its 128 KB limit and today's fault behaviour. None of §5's arena,
   MPU or containment is built for it.
2. **On the Plus 2 W a script runs in PSRAM by default**, and SRAM is what a script asks for.
   This reverses the choice of 2026-12-07 (psram.md §10.2, answer 8), made when PSRAM scripts measured
   1.6 to 2.3 times slower; the user accepts that cost for the default.
3. **The SRAM default is lowered** from 128 KB. The figure is open (§10).

## 5. The design

### 5.1 The arena

On the Plus 2 W each script gets one block, the arena, and a private TLSF over it (`lib/tlsf`,
already in the Plus 2 W image for the pool). `lua_mem_alloc()` allocates from that TLSF and from
nowhere else.

- **Size:** the script's limit. `-m <size>` is the arena's size for one run.
- **Where:** the PSRAM pool by default; the heap for an SRAM script, taken with
  `heap_alloc_reserved()` so the 64 KB reserve stays.
- **The allocator's control block** (3,188 bytes) goes in SRAM, as the pool's does: in the
  script's SRAM block, beside the request payload and the output ring, which grows from 6 KB to
  about 9.3 KB. For an SRAM script the arena is part of that same block.
- **The limit becomes the arena.** A script can't outgrow it, and can't take from core 0 as it
  grows: `may_grow()`'s looks at the heap (`mallinfo()` under `heap_lock`, every 4 KB) go away.
  `used`, `peak` and `limit` stay as Lua counts them, for `lua ps` and `sos.mem().script`.
  TLSF's headers and fragmentation come out of the arena, so a script gets a little less than
  the limit says.
- **The end of a script** frees the arena whole. `lua_close()` still runs when the script ended
  in order (to-be-closed values send their requests); after a fault or a hard stop it doesn't,
  and nothing is lost.
- **Core 1 never enters the shared allocators.** No malloc, no pool call, so it never holds
  `heap_lock`, the SDK's malloc mutex or the pool's lock. §5.6 and §5.7 rest on this.

What changes for the person: the arena is held whole while the script runs. `mem` shows the
arena under `lua`, not what the script has taken so far. In PSRAM that is 2 MB of 8 MB, and the
`psram-march` check already sets a running script's whole limit aside. In SRAM it is why the
default comes down (§5.2).

A script needs its arena in one piece. The pool has to have 2 MB contiguous at the start, or the
script is refused as today ("not enough free PSRAM to start a script in it"), now for the whole
arena and not for 24 KB.

### 5.2 Where a script runs, and the options

| | Pico 2 W | Plus 2 W |
|---|---|---|
| `lua <file>` | shared heap, 128 KB limit (unchanged) | PSRAM arena, 2 MB |
| `lua -s <file>` | accepted, same as without | SRAM arena, 64 KB proposed (§10) |
| `lua -p <file>` | refused, as today | accepted, same as without |
| `-m <size>` | the limit, as today | the arena's size, 16 KB to 8 MB |

- **`-s` is new** and is the user's wording of 2026-12-07 ("choose SRAM when invoking lua").
  `-p` stays accepted on the Plus 2 W so cron lines and habits keep working.
- **Autorun and cron follow the default**, so on the Plus 2 W they move to PSRAM unless a cron
  line says `-s`. Autorun has no line to put it on (§10).
- **A Plus 2 W whose PSRAM doesn't answer** has no pool: a script runs in an SRAM arena, as with
  `-s`.
- **Why 64 KB:** the heap is 376 KB, and dev-3 measured 168 KB held with three idle SSH sessions
  (docs/system.md). Above the 64 KB reserve that leaves 144 KB. A 128 KB arena with the 32 KB
  stack and the 9.3 KB block needs 169 KB and would be refused where a script starts today; a
  64 KB one needs 105 KB and fits.

`lua_opts.c` takes `-s`; `man lua`, docs/lua.md and psram.md §6 follow.

### 5.3 Float conversions

Core 1 gets its own C library state: a `struct _reent` of its own, set up afresh for each
script. Lua's `snprintf` and `strtod` become `_snprintf_r()` and `_strtod_r()` on it
(`lua_port.h`), so the library's writes (the conversion's result, its cache of big numbers,
`errno`) land in core 1's state, not in `_impure_data`.

The memory those routines allocate is asked through `_malloc_r()`, `_calloc_r()`,
`_realloc_r()` and `_free_r()` with that state as their first argument. The link wraps the four:
a call that carries core 1's state goes to the script's arena, any other goes to newlib as
today. The cache dies with the arena, and the state is set up again before the next script.

This keeps newlib's correctly rounded conversions and touches no Lua source. Its risk is that
the wraps sit on every allocation in the firmware (one compare each), so it gets its own PR with
the heap tests. The alternatives are in §12.

### 5.4 The statics core 1 writes, and what core 0 trusts

- **One linker section** holds every static of §3.2, aligned to 32 bytes at both ends and placed
  at the end of `.bss`, just under the heap. A macro marks them in the source. Harmless on the
  Pico 2 W, so it is built for both boards.
- **The tick's alarm and handler** are claimed and installed once by core 0, at boot. Enabling
  the interrupt stays per core, on core 1, which writes only the interrupt controller.
- **Core 0 stops trusting that section.** A script's bug can write anything there, protection or
  not, and today core 0 follows pointers it finds in it: `lua_req.data` and `lua_out.buf` (which
  core 0 writes through), `lua_req.opts` and the strings it points to. Core 0 keeps its own
  copies of the pointers it set, outside the section, and checks that a pointer core 1 hands
  over lies inside core 1's stack or arena, which is a simple range check once there is an
  arena. Lengths and the ring's indexes are checked the same way. This is #415's "what core 0
  trusts from core 1"; the audit of `lua_host.c` for it is part of the step.

### 5.5 The MPU on core 1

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
  MPU off when the entry returns. Other kinds (`psram test`, the card jobs to come) run without.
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
- **Core 0** sees it on its next pass (`core1_poll()`): it resets core 1
  (`multicore_reset_core1()`, as parking does), gives the stack back, runs the end-of-job path
  (`finish()`, which already drops a half-done request, the HTTP connection, the screen), frees
  the arena, and tells the script's shell and the log, for example
  `lua: geom.lua stopped: bad memory access at 0x1006a3c4 (write to 0x2003f1a0)`.
- **Flash writes.** A core stuck in the handler can't answer the pause a flash write asks of it.
  `core/flashop.c` collects a faulted core 1 before it asks; after the reset the SDK no longer
  counts core 1 as running.
- **Still a reset:** a fault in an interrupt handler on core 1 (the tick, the flash pause), any
  fault on core 0, a fault in a kind without a box, and a fault after which core 0 finds a lock
  held by core 1 (a hardware spin lock, `heap_lock`). The last can't happen if §5.1's rule
  holds; it is checked, not assumed.
- **A stack overflow on core 1** (MSPLIM) is contained the same way. Its frame isn't valid, so
  the message has no address.
- **Autorun:** a contained fault is not a reset, so the "skip autorun after a crash" rule
  doesn't see it (§10).

### 5.7 A hard stop

lua-stop.md parked resetting core 1 under a script stuck in one long C call, because core 1
could be inside the allocator and its blocks couldn't be found afterwards (its B.1 and B.2).
The arena removes both: core 1 holds no allocator lock, and the script's memory is one block.
The reset is §5.6's path with no fault: `lua stop` on a script that ignored the stop for 10 s
(`BGCHECK_CORE1_STOP_US`) resets core 1 and reports it. lua-stop.md's B.3 to B.5 stand as
written. Optional, and last.

## 6. What it doesn't cover

- **Not a security boundary.** Lua's C code runs privileged and could turn the MPU off. This
  catches bugs; it does not hold code that is trying to get out. Running core 1 unprivileged or
  in the non-secure state would, and is a different size of project (§12).
- **Reads.** A stray read of core 0's memory succeeds. #1442 would have run exactly as it did
  until the bus fault; §5.6 is what would have kept the board up.
- **Reads and writes inside the script's own memory.** An index that stays inside the arena
  reads or damages the script's own data. The arena is not cleared at the start, so such a read
  can return bytes an earlier user of the memory left there, as today. The host tests under ASan
  and MSan are the tool for these.
- **Peripherals, and PSRAM's uncached address.** A stray write to a peripheral register, or to
  the pool through its second address (0x15000000), is not caught. Both are far from where a
  script's pointers live.
- **§5.4's section and the script's SRAM block** are writable by design.
- **The Pico 2 W**, by decision.

## 7. Costs

| What | Cost |
|---|---|
| Default scripts on the Plus 2 W | 1.6 to 2.3 times slower (psram.md §6 and §8, measured for `-p`), and core 0 slows more beside one |
| PSRAM while a script runs | its whole limit: 2 MB by default |
| SRAM while a script runs | 32 KB stack + 9.3 KB block; an SRAM script adds its whole arena |
| SRAM scripts | the default limit comes down from 128 KB |
| Image, Plus 2 W | the MPU setup, the fault path, four allocator wraps; TLSF is already there |
| Image, Pico 2 W | the section's alignment padding; `-s` in the parser |
| Two paths in `lua_mem.c` | the shared heap (Pico 2 W) and the arena (Plus 2 W), each with tests |

Not measured: whether the arena's TLSF, with no lock and no heap walks, changes a script's
speed. It is measured in step 1 against main, with psram.md's fixed-work script.

## 8. Build order

Each is one PR; each stands alone.

1. **The arena, `-s`, and the new defaults** (§5.1, §5.2). Speed against main on dev-3; the Pico
   2 W as the control.
2. **Float conversions on core 1's own state** (§5.3), and **the section, the tick's handler and
   what core 0 trusts** (§5.4).
3. **The MPU and the contained fault, in test builds** (§5.5, §5.6), until dev-3 runs quiet.
4. **Both in release builds.**
5. **The hard stop** (§5.7), if wanted.

Steps 1 and 2 change no behaviour on a fault. The protection arrives with step 3 and reaches
people with step 4.

## 9. Tests

- **Host:** `lua_mem` over an arena (the limit, a block that grows to half the arena,
  fragmentation, the end of a script); the region table as a pure function (windows in, regions
  out: aligned, sorted, never overlapping, adjacent windows); `lua_opts` with `-s`; the fault
  record's wording.
- **dev-3, test build:** each of §5.5's provoked faults ends the script with the right address
  and leaves SSH sessions up; a fault from the tick's handler still resets; a flash write (a
  config save) right after a fault; `health heap-walk` and the pool's check after each; a second
  script starts afterwards; the Lua tests, smoke and the apps run with no fault.
- **dev-3, release:** smoke; the speed figures of step 1.
- **Pico 2 W control:** smoke, and the image's sizes against main.

## 10. Open questions for the user

1. **The SRAM arena's default.** 64 KB is proposed from the heap's figures; nobody has measured
   what the SRAM scripts in use (vlm, foil) peak at. Measure in step 1, then pick.
2. **Autorun on the Plus 2 W** follows the default into PSRAM and has no command line for `-s`.
   Leave it, or give it a way to ask for SRAM?
3. **An autorun script that faults** is contained and so runs again at the next boot. Leave it
   (the board stays up either way), or count contained faults towards skipping it?
4. **Release builds:** the MPU and the contained fault together in one step (as §8 has it), or
   the MPU first?

## 11. Not verified

- **The MPU's behaviour as §2 describes it** is from Arm's documentation for the Cortex-M33
  (docs/README.md lists it), not from a run on this chip.
- **That the four wraps of §5.3 see every allocation** `_snprintf_r()` and `_strtod_r()` make in
  this toolchain's newlib. The symbols are there (`_snprintf_r`, `_strtod_r`, and `_Balloc`
  calling `_calloc_r`); the paths were not traced. Step 3's test build faults on any that were
  missed.
- **§3.2's list** (see there).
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
- **SOS's own float conversions.** No library state at all, but correctly rounded conversion in
  both directions is a lot of new code to get exactly right.
- **Deny everything not listed** (the default map off). It also stops stray reads of core 0's
  heap, at 7 or 8 regions and with every read on core 1 to account for. The preparation is the
  same, so it can follow once write protection has run quiet.
- **Core 1 unprivileged, or in the non-secure state.** A real boundary: every `sos` request
  becomes a call across it. For the security model (#415), not for this.
