# Lua and Python without privilege on the Plus 2 W: design note

Status (2026-12-25): a plan, written before any code for main. A throwaway prototype ran on a
Pico Plus 2 W the same day; its figures are in §2 and what it did not show is in §12. Input to
#415 (the Lua security model). It builds on [lua-arena.md](lua-arena.md) (a script's own memory,
the contained fault, the hard stop) and on [native.md](native.md) §4 (the box for native
programs), and replaces lua-arena.md §5.5's write guard.

## 1. Decisions for the user

Each has a recommendation; none is taken.

1. **Is it the only way a script runs on the Plus 2 W?** Recommended: yes, for Lua and Python,
   in every build, once step 4 of §10 has run quiet; release builds get no switch back to the
   privileged way, since a switch is a way out. Test builds keep one, to time both ways.
2. **The start costs 0.1 s for each MB of arena**, because the memory is cleared before the
   script gets it (§6): 0.19 s more at the default of 2 MB, 1 ms with `-s`. Recommended: accept
   it for the first build. A script that wants a quick start asks for a small arena. Clearing
   memory only as it is first used would make the cost follow use; it is not designed here (§6).
3. **The stack.** Core 1's 32 KB must also hold the privileged side now. Recommended: the script
   keeps its 32 KB and the block grows by the privileged part, 2 to 4 KB of heap while a script
   runs (the size is measured in step 2). The other way, 28 KB for the script, is what the
   prototype ran, and it would need Lua's nesting limit of 20 checked again.
4. **The double coprocessor stays open to scripts.** Recommended: yes (§5). It is 2 to 7 times
   faster than doubles in software, and the rule it needs is small.
5. **The Pico 2 W stays without it.** Recommended: yes, as decided on 2026-12-19 for the arena
   (§9). The limits of decision 6 would apply to both boards, since core 0 applies them.
6. **Limits on what a script may ask for** (its starter's files, the network, mail) are not in
   this note. §8 lists what is checked today. Whether some scripts run with less than their
   starter may do (no network, one directory, budgets) is #415's question; recommended: decide
   it after the memory is closed, as a note of its own.

## 2. What was measured

One image on dev-3 (Pico Plus 2 W), a switch at run time, each case three times each way, the
same results both ways in every case.

| | Privileged | Unprivileged |
|---|---|---|
| Lua: integer loop, calls, floats, strings, tables, sort, JSON, linear solve, SHA-256, files | | within 1 %, the runs' own spread |
| Python: the same kind of cases, eight of them | | within 0.5 % |
| A clock read (`sos.uptime()`, `time.ticks_us()`) | 3.1 µs | 5.0 µs |
| An empty supervisor call, there and back | | 1.8 µs |
| 300 `sos.exists` requests | 204 ms | 208 ms |
| Start of `lua -e 'x=1'`, 2 MB in PSRAM | 0.036 s | 0.228 s |
| The same, 4 MB | 0.036 s | 0.42 s |
| The same, `-s` (64 KB in SRAM) | 0.023 s | 0.024 s |
| Heap while a script runs (`mem`) | | the same |
| Stack: the benchmark's deepest | | 4.2 KB of the script's 28 KB, 0.4 KB of the privileged 4 KB |
| Image | | about 1 KB of flash, under 100 bytes of static RAM |

Doubles, 200,000 operations each, the same both ways:

| | Coprocessor | Software |
|---|---|---|
| Add | 0.16 µs | 0.49 µs |
| Multiply | 0.25 µs | 0.45 µs |
| Divide | 0.40 µs | 3.0 µs |

Fifteen attempts from inside a script (a test-only call that reads, writes or runs what it is
told): reading core 0's heap and stack, the flash past the image, the settings store, the boot
ROM, a timer, the other peripherals' bus, the MPU's registers; writing RAM and the watchdog;
turning the MPU off; taking privilege; masking interrupts. Fourteen ended only the script, or did
nothing. The fifteenth, reading the firmware's static variables, was left open in the prototype
and is closed by §4. lua-arena.md's nine fault tests behaved as before. The board never
restarted.

## 3. The box for a script

A script's interpreter is the firmware's own code, so nothing is loaded: the kind's entry is
entered unprivileged, on the process stack, through the switch native programs use (§7). The
runner stays privileged on the main stack. Everything in native.md §4 that is not about a
program's file holds for a script too: the Non-secure state is closed, the stack has a limit the
script can't change, coprocessors 0 and 7 are closed, core 1 is reset after every script before
its memory is freed, a fault ends the script, a fault in the runner's own code resets the chip.

The regions are a list of what is allowed. An address in none of them faults.

| Region | Covers | The script may |
|---|---|---|
| 0 | the firmware image in flash, from its start to its end | read, execute |
| 1 | what a script reads in RAM (§4) | read, execute |
| 2 | the statics core 1 writes (lua-arena.md §5.4) | read, write |
| 3 | the script's part of core 1's stack | read, write |
| 4 | the script's SRAM block | read, write |
| 5 | the arena in PSRAM; none with `-s` | read, write |

Six of the eight regions, five for an SRAM script. Nothing is both writable and executable.

**What the runner does for a script** is three supervisor calls: end, the clock, sleep until a
time. They are a table of the script kinds' own, beside native programs' table: the same entry,
the same checks of the frame, and the runner picks the table by the kind. Their numbers need not
be permanent, since the interpreter and the firmware are one image. The clock and the sleep get
one wrapper for both interpreters (`script_now_us()` and the wait in `script_core1.h`); nothing
else on a script's path reads a peripheral. Requests to core 0 stay as they are, a mailbox in
region 2 that core 0 reads (§8): they are not calls.

**The tick must reach the interpreter unprivileged.** Today the tick's handler calls
`lua_sethook()` on the running state. That function follows pointers kept in the script's
memory and writes where they point, so it can't run in a handler once the script is not
trusted. The handler instead makes the script run a function of its own next: it puts a frame
on the script's stack, checked as every frame is, and a fourth call returns to where the script
was. Python needs nothing: its interpreter polls a flag.

**What privileged code on core 1 trusts** is out of the script's reach: the switch's own
variables and the saved registers go into a linker section that is in no region
(`.core1_priv`), which privileged code writes through the default map.

## 4. Reads of the firmware's memory

- **Static variables.** Today region 0 covers everything from the start of SRAM to core 1's
  statics, readable. That goes. What a script's code does read there is gathered into one
  place, which becomes region 1: the settings and answers core 0 writes for it (the job, the
  answer, the stop flag, the output ring's read index, the task's memory record), the C
  library's few read-only words, and the routines placed in RAM that a script calls
  (code-placement.md). In the prototype's image that was about 2 KB of variables and up to
  3 KB of routines. The rest of `.data` and `.bss` is in no region. The list is found as
  lua-arena.md found its own: a read it missed is a fault with its address, in the test builds.
- **The command line's code and arguments** are on core 0's heap today. Core 0 copies them into
  the script's block before the start.
- **The heap and core 0's stack:** no region. Only the script's stack part and its block.
- **PSRAM:** only the arena. The pool around it, and PSRAM's uncached address, are in no region.
- **Flash:** only the image, which is the same for every board of a release and holds no
  secret of a board. The settings, the host key, the root secret and the other update slot are
  outside it, and the stores are read through the flash's untranslated address, which is in no
  region either. The boot ROM is closed.
- **Peripherals, the processor's own registers, the other core's registers:** no region.
- **The script's own memory** holds nothing left over: the runner clears the arena, the block
  and the stack part before the start (§6).

A script may run any code of the image, with its own rights: firmware code called that way
faults at its first touch of anything outside the regions.

## 5. The double coprocessor

Each core has its own, and core 1's is given to the script: the box opens coprocessor 4 for it
and writes zero to its three state registers before the start, so nothing is left of an earlier
user. Coprocessor 5 stays closed. Native programs keep it closed; the same rule would open it
for them later.

- **The rule:** privileged code on core 1 uses no doubles while a script is in its box: the
  runner, the tick, the fault handler, the pause for a flash write. A build check reads the
  objects for it (none do today). The function the tick makes the script run uses none either.
- **A tick half way through an operation** then leaves the coprocessor as it was, and the
  operation goes on after the return. Should a handler ever need doubles, the SDK's routines
  save and restore an operation they interrupt.
- **A fault half way** ends the script; the next start clears the state. Whether the reset of
  core 1 clears it by itself is not verified, and nothing depends on it.
- **After a script**, what it left in the coprocessor is read by nobody: the other kinds of
  task are the firmware's own.

## 6. What changes for scripts and apps

- **Start time**, by the size of the arena, since all of it is cleared first:

  | Arena | Start, today | Start, unprivileged |
  |---|---|---|
  | `-s`, 64 KB in SRAM | 0.023 s | 0.024 s |
  | 1 MB | 0.036 s | about 0.13 s |
  | 2 MB, the default | 0.036 s | 0.23 s |
  | 4 MB | 0.036 s | 0.42 s |

  A command that is a script pays it at each use. Clearing as memory is first used (a fault in
  the arena above the cleared part clears the next piece and goes on) would make a small script
  start as fast as today. Lua's allocator writes at the far end of its pool when it is set up,
  so the pool would have to be given in pieces; Python's heap is not looked at. A later step if
  wanted.
- **Core 1 is reset after every script**, not 30 s after the last. The start after it costs
  nothing that could be measured (`-s` above). Its stack is freed at once.
- **The stack:** decision 3.
- **Speed:** a clock read costs 1.8 µs more. Nothing else moved.
- **Nothing else** is meant to change: the same `sos` functions, the same limits on memory,
  the same messages for a fault. What was not run under it is in §12.

## 7. How it joins the native box, and what goes

- **The switch moves to `src/core`** as `core1_box.[ch]`, with its names (`box_go`,
  `box_switch_init`, `box_regs_t`), the frame check and the chip check. The loader, the calls
  and native's runner stay in `src/native`. A PR of its own, with no change in behaviour.
- **`box_switch_init()` gets a parameter**, whether the double coprocessor is open to what
  runs; closed for native programs.
- **Every kind with a box has a plan** (`core1_kind_t.plan`), and a script kind's plan is §3's
  table. A kind with a plan has core 1 reset after every task, as today.
- **What goes from the write guard** (lua-arena.md §5.5), once step 4 is in: the read-only
  regions around the stack, the block and the arena; the form of the region table that says
  "everything read-only but these"; the cover of PSRAM's uncached address; and `.boxed`, whose
  readers (the fault and cut-off rules) ask for the plan instead.
- **What stays:** the arena, the statics section, the float conversions that take no lock, the
  contained fault, the hard stop, core 0's checks of what core 1 hands over.
- **lua-arena.md §6's list gets shorter:** "not a security boundary", "reads" and
  "peripherals" go. A DMA transfer is still not checked by the MPU, and a script can start none.

## 8. What remains: the requests to core 0

With the memory closed, a script acts on the rest of the board only through its requests. Core
0 copies a request's fields once into its own memory, checks the copy and uses only the copy
(lua-arena.md §5.4). A payload stays in the script's block: it is read within the copied
length, and copied first wherever its content is checked. `fuzz_lua_bridge` plays a core 1
that writes anything at any moment.

| Requests (`script_bridge.h`) | Done as | What core 0 checks | Limits |
|---|---|---|---|
| Files: `LR_READ`, `LR_WRITE`, `LR_REMOVE`, `LR_RENAME`, `LR_STAT`, `LR_SAME`, `LR_MKDIR`, `LR_LIST`, `LR_DIR_CLOSE`, and the calls on open files (`LR_FILES`, `files/openfiles_abi.h`) | the starter's user; root's script as "nobody" | the file layer tests owner and mode at every call; a path is copied, terminated and resolved; lengths, offsets and file numbers are bounded | 4096 bytes a request; one file and one directory held, 6 files and 2 directories open; an ordinary user's writes stop at the card's reserve |
| `LR_HASH` | a file: as above | length, algorithm, step | one at a time |
| `LR_HTTP_REQUEST`, `_READ`, `_CLOSE` | nobody in particular: any script | HTTPS only; the request is copied, then unpacked; the body must lie in the script's own memory, and is copied; method and headers | one request a script; two such connections on the board; 4096 bytes a read |
| `LR_SCAN`, `LR_RESOLVE`, `LR_PING` | any script | the name's length, the count | 5 s; 20 s; one ping a second |
| `LR_MAIL_LIST`, `LR_MAIL_MOVE` | the starter's user, and only that user's accounts; root's script has none | account and folder; the folder's validity number; the list is copied once | a page of 4096 bytes; 500 messages a move |
| `LR_STDIN`, `LR_INPUT`, `LR_SCREEN` | the terminal of the shell that started it; refused in the background or in a pipe | lengths, every row, the operation | 4096 bytes; 200 rows; 64 keys waiting |
| `LR_TIME`, `LR_TIMESYNC`, `LR_RANDOM`, `LR_INFO` | any script; the system log only for a script root's schedule started | the table's number, lengths | a page of 4096 bytes; a sync once in 300 s for all scripts |
| `LR_LOG`, `LR_WALL` | any script | the level; the text is copied | 10 lines a second, shared |
| `LR_REBOOT` | only a script root's schedule or the boot started | the reason is copied | not in the first 600 s after a start |

A script's output is not a request. On a terminal, escape sequences and control characters
are shown as dots before they are sent; a pipe or a file gets the bytes as written; in the
background only printable text is kept. A screen (`sos.screen`) draws through the editor's own
cells, which show such characters as `?`.

**What nothing limits today**, and decision 6 is about:

- The right to run scripts is tested once, at the start. After it, the network is open to any
  script: no switch per script, no list of hosts, and the firewall looks at incoming packets
  only (firewall.md).
- A script reads and writes whatever its user may.
- No budget on processor time, run time (a scheduled task has one), the number of requests,
  bytes written to the card or bytes sent.

The memory wall changes one thing here: these become the whole of what a script can do,
whatever is wrong in the interpreter. Today a fault in the interpreter's C code is outside all
of them.

## 9. The Pico 2 W

Nothing of this is built for it. A script there shares the heap with the firmware and its
interpreter runs privileged, as lua-arena.md §4 decided: what a script can do is what the
language and its requests allow, and a fault in the interpreter's C code is a fault of the
firmware.

- **Regions are not what is missing**: five of eight would do. Memory is: the wall needs the
  script's memory in one block, which is `-s` on the Plus (64 KB set aside while a script runs).
  The user decided against that on the Pico 2 W on 2026-12-19, for its peak heap.
- **Dropping the privilege without a block of its own** would close the peripherals and the
  flash to a script, but leave core 0's heap writable, and core 0 can then be made to do the
  rest. Not a boundary, so not worth building.
- **What can be had** is everything core 0 does: the checks of §8, and any limit decision 6
  brings.

## 10. Steps

Each is a PR of its own. No step needs a soak; the board runs are short.

| Step | What | Cost | Tests |
|---|---|---|---|
| 0 | The switch moves to `src/core` (§7); no change in behaviour | none | native's host tests and its escape programs on a board |
| 1 | The linker sections of §4 and `.core1_priv`; core 0 copies the command line into the block. Scripts still run privileged | about 100 bytes of RAM for alignment | a build check that the script side's objects name nothing in RAM outside its sections; the Lua and Python tests; one board run |
| 2 | Lua unprivileged in test builds, behind a switch: the plan, the three calls, the tick, the coprocessor and its build check, the privileged part of the stack | about 1 KB of flash | host tests of the plan and the frame checks; on a board: the Lua tests, the apps, §2's attempts and native's adapted, both ways timed |
| 3 | Python the same | small | Python's tests and the same board list |
| 4 | Every Plus 2 W build; the write guard goes (§7); the documents | flash goes down | the full check before a PR, one board run of the apps on a normal image |
| 5 | Core 0's side read again with a hostile script in mind, `fuzz_lua_bridge` widened for what steps 1 to 4 added | none | the fuzzer's own run |

## 11. Names agreed with the other sessions

- With the native box's owner: `core/core1_box.[ch]`, `.core1_priv`, `.plan` for every kind, a
  table of calls per kind, `svc #0` with the number in `r12` as native programs have it.
- With the session that makes Lua's `io` and `os` standard: no request is added or renamed by
  that work; files kept open go through the calls of `files/openfiles_abi.h`, which core 0
  checks one by one; `script_now_us()` is free.

## 12. Not verified

- **The prototype is not the design.** It left the static variables readable, fetched the
  command line through a call made for the test, and let the tick's handler call into Lua
  after a check of one pointer. §3 and §4 replace all three; none of the three replacements
  has run.
- Whether the linker can put region 1's two halves (initialized and zero-filled) side by
  side. If not, it is two regions, seven of eight.
- The size of the privileged part of the stack with a fault inside a tick.
- Only a benchmark and the fault tests ran: not the prompt (`lua` with no file), a script in
  the background, timers, `sos.http`, `sos.mail`, the screen, or any app.
- Python's file case failed for a reason of the test's own, so its file speed is not measured.
- An arena of 1 MB or of 8 MB was not timed; the 1 MB figure is from the rate.
- No host test and no check before a PR ran on the prototype's code.
