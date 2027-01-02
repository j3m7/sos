# Lua and Python without privilege on the Plus 2 W: design note

> **Since 2027-01-01** Lua and Python are out of the firmware: `src/lua`, `src/script` and `src/python` are gone
> ([#2204](https://github.com/j3m7/sos/issues/2204)). Lua is a program now ([apps/lua](../../apps/lua/README.md)). Where this note speaks of
> them it describes the time before; commit `4442babfd` is the last with that code.

Status (2026-12-25): steps 0 to 5 of §10 are built. Every Plus 2 W image runs Lua and Python
without privilege and in no other way; the Pico 2 W is as it was. Step 6, core 0's side read again, was done on 2026-12-26 (§8). The user's decisions are in §1. A throwaway
prototype ran on a Pico Plus 2 W the same day, before any code for main; its figures are in §2
and what it did not show is in §12. Input to
#415 (the Lua security model). It builds on [lua-arena.md](lua-arena.md) (a script's own memory,
the contained fault, the hard stop) and on [native.md](native.md) §4 (the box for native
programs), and replaces lua-arena.md §5.5's write guard.

## 1. Decisions (the user, 2026-12-25)

All six are answered; nothing is open. Building: steps 0 to 4 of §10 were approved by the user
on 2026-12-25, and step 5 the same day but for its merge, which the user decides on the results
of its board run; the user approved that merge too, and step 6 on 2026-12-26.

1. **It is the only way a script runs on the Plus 2 W**, for Lua and Python, with a switch
   back to the privileged way in test builds only, to time both ways. A switch in a release
   build would be a way out. The plan's timing, not part of the answer: it becomes so with
   step 5 of §10, once the test builds have run quiet. (As built in step 5 the switch is gone
   from test builds too: nothing uses the privileged way on the Plus 2 W any more, so there
   is nothing left to switch back to. The two ways were timed in steps 3 and 4, §6.)
2. **The slower start is accepted for the first version.** It costs 0.1 s for each MB of
   arena, because the memory is cleared before the script gets it (§6): 0.19 s more at the
   default of 2 MB, 1 ms with `-s`. A script that wants a quick start asks for a small arena.
   Clearing memory only as it is first used would make the cost follow use; it is not
   designed here (§6).
3. **The stack is made bigger.** The script keeps its 32 KB, and core 1's block grows by the
   privileged part, 2 to 4 KB of heap while a script runs; the size is measured in step 3.
   The prototype's way, 28 KB for the script, is not taken.
4. **The double coprocessor stays open to scripts** (§5).
5. **The Pico 2 W stays without it** (§9), as decided on 2026-12-19 for the arena.
6. **A script has all the rights of the user who started it** (§8), and none runs with less:
   no switch for the network, no limit to one directory, no budgets. Left for later on
   2026-12-25, decided on 2026-12-27 (#415). Two limits on network requests are a question of
   their own (#1799).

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
script can't change, coprocessors 0 and 7 are closed, what a script can leave in the core is undone at its end
([program-end.md](program-end.md) §4), a fault ends the script, a fault in the runner's own code resets the chip.

The regions are a list of what is allowed. An address in none of them faults.

| Region | Covers | The script may |
|---|---|---|
| 0 | the firmware image in flash, from its start to its end | read, execute |
| 1 | what a script reads in RAM (§4) | read, execute |
| 2 | the statics core 1 writes (lua-arena.md §5.4) | read, write |
| 3 | the script's part of core 1's stack | read, write |
| 4 | the script's SRAM block | read, write |
| 5 | the arena in PSRAM; none with `-s` | read, write |

Nothing is both writable and executable. As built, region 1 is two regions: the code placed
in RAM (read, execute), then the statics a script reads (read only, with a 32-byte edge
between, `__core1_reads_data`). That makes seven of the eight regions, six for a script
without an arena of its own. Since [scripts-beside-programs.md](scripts-beside-programs.md) §9, PR 2, there is one
more, read only: what core 0 tells this script, at the front of its SRAM piece. And region 2 holds
only the script's own language's statics with those every task has.
Core 0 writes bytes of the script's own choosing into those statics, a path or a line typed
to it, and they must not be something it can run.

**What the runner does for a script** is four supervisor calls: end, the clock, sleep until a
time, and the return from the tick's function (§3.1). They are a table of the script kinds'
own, beside native programs' table: the same entry, the same checks of the frame, and the
runner picks the table by the kind. Their numbers need not be permanent, since the interpreter
and the firmware are one image. The clock and the sleep get one wrapper for both interpreters
(`script_now_us()` and the wait in `script_core1.h`); nothing else on a script's path reads a
peripheral. Requests to core 0 stay as they are, a mailbox that core 0 reads (§8), now in the script's
block. Since the same PR waking core 0 and waiting for it are calls too (`WAKE`, `ASK`, `ROOM`: `core1_user.h`).

**What privileged code on core 1 trusts** is out of the script's reach: the switch's own
variables and the saved registers go into a linker section that is in no region
(`.core1_priv`: the mark `CORE1_PRIV`; it lies just before region 2 with 32-byte edges of its
own, so that while the write guard still exists one region can cover both for a script that
runs with privilege), which privileged code writes through the default map. Regions 0 and 1 are
read-only for the runner too, as a native program's code is: only core 0 writes what lies in
region 1.

**Region 2 has a part of the runner's**, which a native program can't reach and a script can.
Each item either moves or stops being believed:

| The runner's static | What happens to it |
|---|---|
| the tick's record (`core1_tick.c`), from which the handler sets the alarm | moves to `.core1_priv` (step 2, done; while scripts run with privilege the write guard leaves that part writable with the statics); the sleep is a call (step 3, done) |
| the heartbeat and what the task waits for (`core1_pulse`) | stays writable, since the interpreter writes it. Core 0 believes "waiting for a line" only while it has a line open for that script itself, and nothing a script writes holds back the limit of 60 s for a stop (step 2, done: below) |
| the record a panic leaves before it traps (`fault.c`) | stays writable. Core 0 prints one of its words as a number and follows the other only if it points into the image, as today |
| the wake bits (`loopwake.c`) | were writable, at the cost of one pass of the main loop for a false wake; in `.core1_priv` since the calls above |
| the error number for Python's maths (`lua_fp.c`) | stays writable: the script's own |

As built (step 2): a kind says through `at_prompt` whether core 0 has its prompt open. For
scripts that is core 0's own state: the question the shell holds for the prompt's next line,
or a line typed that core 0 hasn't handed over yet, and never once the prompt is to be left
(Ctrl-D, `core1 stop`, the user's removal). `core1_wait_seen()` is what core 0 takes the
heartbeat's wait for: a line only with that, and nothing for a value that is no wait. The
stop rule, the `core1` health check and the "still stopping" message go by it. Beats and
waits still restart the patience of 10 s, never the 60 s. A stop from elsewhere at the
prompt can't be taken back from the prompt: whatever is typed after it runs nothing, and
the stop stays asked. (`load` and `time` still count a core 1 that says it waits or sleeps
as idle: those figures are the task's word.)

What is left: at an open prompt a script that says it waits for a line and runs instead is
not cut off by its owner's Ctrl-C, since core 0 can't tell whether the line before has
ended: the word for that is the script's too. It holds core 1 and its own memory for as
long as its user stays at the prompt, as an honest prompt left open does. Leaving the
prompt, the session ending, or anybody's `core1 stop` closes that, and the limits run. The
way to close it, in step 4 (Python has no prompt): the wait for a line becomes a call like the sleep. The
privileged side marks "in the line wait" in `.core1_priv`, waits for core 0's words itself,
and takes the mark away before it returns; core 0 then goes by that mark, not the heartbeat.

As built (step 4): the call is `CORE1_USER_CALL_LINE`. The runner sets its mark, asks the kind's
`line` whether core 0 has sent a new line or wants the prompt left (a function of the firmware,
run with privilege, which may read only what the task can't write), waits for core 0's wake
between two looks, and takes the mark away. For a task without privilege core 0 takes "waiting
for a line" from that mark alone (`core1_user_in_line()`); the heartbeat's word for it counts
for nothing there. The stop rule, the health check and the "still stopping" message all go by
it. And a Ctrl-C at the open prompt of such a script asks for a stop when the script is not
inside that wait: it still runs the line before, whatever it said of it. An honest prompt is
then on its way to its wait (a few instructions, or at its start the clearing of its arena,
in which no script code runs), where a stop does nothing and the next line takes it back. A
line typed meanwhile is handed over only once the runner says the script is in its wait, so
a line can't take back a stop from a script that isn't. Run on a Plus 2 W in a test build (`sos.fault("line")`: the prompt says its line is over
and runs for 40 s, saying that it waits): its owner's Ctrl-C ended it after the patience, 10.1 s,
with "ignored a stop for 10 s" in the log, and so did a line typed 4 s after that Ctrl-C,
which ran nothing; with privilege the same prompt ran on, as it had since step 2.

As built (step 3), in `core/core1_user.[ch]`: a kind says that its entry can run without
privilege (`core1_kind_t.user`; Python's does, Lua's not until step 4), and core 0 decides at
each start. In test builds of the Plus 2 W it does, with a switch back for timing (`core1 user
on|off`, on at boot); no other build has the code. (Until step 5: since then every Plus 2 W
build has it, and no switch.) The runner then takes core 1's stack as 32 KB
for the task and 4 KB above it for itself and the handlers, with the main stack's limit at the
border, so that going too deep there is a fault and not a write into the task's part. Three of
the four calls are in: the end (where the entry returns to), the clock and the sleep, by `svc
#0` with the number in `r12`. The clock and the wait a task's code uses ask first whether they
run without privilege (`core1_now_us()`, `core1_wait_until()`; a script's `script_now_us()`),
since the same code runs both ways. A call with the stack pointer outside the task's stack
part, or one the runner doesn't know, ends the task with a message, as a fault does. The sleep
call first takes the event its own way in has set, or the wait would end at once and a
sleeping script would spin.

Before a start core 0 reads the chip's settings that keep Non-secure code from the flash and
OTP, as before a native program (`box_chip_ok()`): code without privilege can go Non-secure,
whatever its kind.

What is cleared before the entry: the block when core 0 takes it, before it is laid out; the
arena by the runner on core 1, 0.19 s for 2 MB; the stack part by the runner's paint; every
script's statics and each language's, whichever language starts (the last script may have been
in the other one); the panic's record and Python's error number with them. The
heartbeat's counters and the wake bits are not: they count what the firmware did, and hold
nothing of a user's.

A fault of the task is reported as before, with one difference in words: a read can fault now,
so the message says "address" where the write guard's said "write to". It still counts as a
fault of the firmware's C code in the `core1` health check, which a native program's doesn't.

Measured on a Pico Plus 2 W with a test image (2026-12-25, one run, three rounds each way with
the switch): a Python benchmark's computing cases (integers, calls, floats, `math`, strings,
lists, a sort, allocation) are within 1.5 % of each other with and without privilege, with the
same results; so are files, a request to core 0, a hash, sleeping and printing, within 2 %
(the sleeps compared are as long as Python's are today, §12). A
read of the clock is the one thing that costs: 7 µs more each (20,000 reads took 296 ms, 148 ms
with privilege), the price of the call. A start takes 0.19 s longer with the default arena of
2 MB (0.24 s against 0.045 s for `python -e pass`), 0.39 s longer with 4 MB, and nothing
measurable with the arena in SRAM (`-s`): all of it is the clearing, by decision 2. The runner
and the handlers used 448 of the 4096 bytes of their part of the stack; that is without a tick,
so the size stays until step 4 has measured one. Text made from doubles and `math`'s results
print the same both ways. 62 small programs ran in the box, the native box's attempts to get
out among them (`core1 user list`): each ended only its task, the board did not reset, and a
script, Lua and the C compiler ran after them.

**Where the code being the image makes a difference** to native.md §4:

- A script can jump to any instruction of the image, the switch's own `svc` and its write of
  the privilege bit included. The first counts as a call of the script's, because the handler
  decides by the exception's return value alone, never by a number or an address; the second
  does nothing without privilege. That rule of the handler's is why this is safe, and it stays.
- Nothing left over means region 2 as well, the runner's part included, and the registers:
  all of them start at zero, the floating point unit's too.
- The check of the security attribution on core 1 is in `src/core` with the chip check.

### 3.1 The tick

Today the tick's handler calls `lua_sethook()` on the running state. That function follows
pointers kept in the script's memory and writes where they point, so it can't run in a handler
once the script is not trusted. The handler instead makes the script run that function itself,
next, and a call returns to where the script was. Python needs none of it: its interpreter
polls a flag.

1. **Only when the tick interrupted the script itself**: the handler's own return value says
   thread mode on the process stack. A tick that hits the runner while it serves a call, or
   the switch between the two stacks, only leaves a note, and the runner acts on it before it
   enters the script again. The handler needs that return value, so the script kinds get a
   small entry in assembly.
2. **The new frame goes on the script's stack part and nowhere else.** The stack pointer is
   the script's to set, and it may point at the arena or at region 2. The frame check is
   against the stack part alone, and for room above the stack's limit; if either fails, this
   tick is skipped. A fault of the handler there would be the firmware's and reset the chip.
3. **What was interrupted is kept by the privileged side**: the old stack pointer and return
   value in `.core1_priv`, never on the script's stack. The interrupted frame may hold
   floating point registers and the new one doesn't, so the handler returns with a return
   value of its own.
4. **The interrupted frame is in memory the script can write while its function runs.** It is
   checked again before the return to it, as native's runner checks after each call, so that
   a changed status word can't fault inside the return.
5. **One at a time.** A second tick meanwhile only leaves the note. The return call with
   nothing to return to ends the script.
6. **The new frame's status word** has the Thumb bit and nothing else.

As built (step 4), in `core/core1_tick.c` and `core/core1_user.c`: where a build can run tasks
without privilege the alarm's handler has a few lines of assembly around it, which hand the C
part the handler's own return value and leave with the one it gives back. For a task with
privilege nothing changes: the kind's function is called from the handler. For one without, the
decision is `core1_user_tick_way()` (rules 1 and 5) and the place of the new frame
`core1_user_tick_at()` (rule 2), both pure and tested on the host. The new frame is 32 bytes
just below the interrupted one: registers zero, the return address a stub that makes the
runner's call "the tick's function is done", the program counter the kind's function. The
handler moves the process stack pointer to it and leaves with the return value of a frame
without floating point registers. The interrupted stack pointer, its return value and the eight
words of its frame are in `.core1_priv`; the call puts those eight words back as the hardware
wrote them before the task goes on there, so the function can change neither where the task
continues nor its status word. The registers a function must keep (r4 to r11, s16 to s31) are
the function's to keep, as in any call: one that doesn't spoils only its own script. A tick
that meets the runner is noted, and the runner enters it before the task runs again, the first
one before the entry itself. (One that lands between the runner's look and the switch, or on
another handler above the task, stays noted until the task's next call or the end of the
next tick's function: at worst one period late.) A tick during a tick's function is dropped. A tick is skipped
while the task's stack pointer is not in its stack part or has less than 32 bytes above the
part's start; the stop check it would have installed then doesn't come, and the stop rule's
patience ends such a script.

What follows for a kind's tick function: it is the task's code, on the task's stack, so it
needs a little room there and must compute no doubles (it runs between two instructions of the
script, which may be half way through a double operation; §5). Lua's only sets the hook.
Python's kind has the alarm for its sleeps and nothing to run (`core1_tick_nothing`), which is
never entered.

Run on a Plus 2 W in a test build, 2026-12-25 (`core1 user <program>`, programs in
`native/box_user.c`): a tick function that spoils every register a function may, with the
task in integer code and in floating point code; one that rewrites the interrupted frame's
program counter and status word (rule 4: the task went on where it was, three ticks each);
the task's stack pointer moved into the arena and to 56 bytes above its stack's start (rule 2:
three of four ticks skipped, nothing written there); moved into PSRAM below the stack (the
stack limit's fault, before any tick); a tick's return and a line wait asked for out of turn
(rule 5: the task ended). With a tick the privileged part of the stack went 528 bytes deep, of
4096; without one 456, and 456 after each of Lua's thirteen deliberate faults (`sos.fault`),
the one inside the tick's function among them. Lua's benchmark got its tick every 50 ms, none
skipped.

## 4. Reads of the firmware's memory

- **Static variables.** Today region 0 covers everything from the start of SRAM to core 1's
  statics, readable. That goes. What a script's code does read there is gathered into one
  place, which becomes region 1: the settings and answers core 0 writes for it (the job, the
  answer, the stop flag, the output ring's read index, the task's memory record), the C
  library's few read-only words, and the routines placed in RAM that a script calls
  (code-placement.md). In the prototype's image that was about 2 KB of variables and up to
  3 KB of routines. The rest of `.data` and `.bss` is in no region. The list is found as
  lua-arena.md found its own: a read it missed is a fault with its address, in the test builds.

  As built (step 1): the span is the start of `.data` on the Plus 2 W, from
  `__core1_reads_start` to `__core1_reads_end`, both on a 32-byte boundary
  (`config/ld/section_default_data.incl`; since step 3 with a third boundary where the
  code ends, and a region for each part, §3). First the code that runs from RAM (but for two pieces
  of the SDK's just before the span, core0-mpu.md §4, and since 2026-12-30 AES, there too), the SDK's and the hot code's alike, about 8.4 KB: it is code of the image like any in flash.
  Then the statics marked `CORE1_READS` (`core/core1_statics.h`), 1.4 KB: the job, the answer,
  the output ring's read index (these three are in the script's own memory since), the task's state and memory record, the stack guard's value.
  They start at zero like any static, but being in `.data` their zeros are in the image. A
  check after every link (`cmake/core1-reads.cmake`) reads the linker's map and the objects of
  the script side: a section of theirs in RAM outside this span and core 1's statics, or a
  name they use there, fails the build. It found two statics of the script side outside:
  `sos.json`'s null marker, now among Lua's statics, and the padding Lua's `string.dump`
  writes from, which is no longer in the image (`src/lua/lua_bytecode.c`). The check sees only what
  the script side's own objects name: what a function they call reads (§12) it can't see.

  The stack guard's value is among them, and both cores share it: a script can read the value
  core 0's functions are guarded with. That is so today, and stays so while there is one value.
- **The command line's code and arguments** were on core 0's heap. Core 0 copies them into
  the script's block before the start (step 1): the block is asked that much larger, and the
  copy lies after the language's own part. `core1` shows the arguments from a copy of core 0's
  own, since a script may write its block.
- **The heap and core 0's stack:** no region. Only the script's stack part and its block.
- **PSRAM:** only the arena. The pool around it, and PSRAM's uncached address, are in no region.
- **Flash:** only the image, which is the same for every board of a release and holds no
  secret of a board. The settings, the host key, the root secret and the other update slot are
  outside it, and the stores are read through the flash's untranslated address, which is in no
  region either. The boot ROM is closed.
- **Peripherals, the processor's own registers, the other core's registers:** no region.
- **The script's own memory** holds nothing left over: the arena, the block, the stack part and
  all of region 2 are cleared before the start (§6), and the registers start at zero.

A script may run any code of the image, with its own rights: firmware code called that way
faults at its first touch of anything outside the regions.

## 5. The double coprocessor

Each core has its own, and core 1's is given to the script: the box opens coprocessor 4 for it
and writes zero to its three state registers before the start, so nothing is left of an earlier
user. Coprocessor 5 stays closed. Native programs kept it closed until 2026-12-31 (#2104); the same rule opened it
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

As built (step 3): `box_switch_init(true)` opens coprocessor 4 and clears it; native programs
pass false. The check after every Plus 2 W link is `cmake/core1-doubles.cmake`: the objects of
the runner, the switch, the tick, the fault handler, the MPU's code, the wake, and the SDK's
launch and flash pause must call none of the compiler's double routines. It reads whole
objects, so it also holds core 0's code in those files to the rule.

## 6. What changes for scripts and apps

- **Start time**, by the size of the arena, since all of it is cleared first:

  | Arena | Start, today | Start, unprivileged |
  |---|---|---|
  | `-s`, 64 KB in SRAM | 0.023 s | 0.024 s |
  | 1 MB | 0.036 s | about 0.13 s |
  | 2 MB, the default | 0.036 s | 0.23 s |
  | 4 MB | 0.036 s | 0.42 s |

  Since 2026-12-31 PSRAM is cleared past the cache (`src/core/core1_clear.c`), more than twice as fast: 0.071 s instead of 0.173
  for the default script, whose start takes 0.11 s instead of 0.20 to 0.22 (dev-4, `lua -e`).

  A command that is a script pays it at each use. Clearing as memory is first used (a fault in
  the arena above the cleared part clears the next piece and goes on) would make a small script
  start as fast as today. Lua's allocator writes at the far end of its pool when it is set up,
  so the pool would have to be given in pieces; Python's heap is not looked at. A later step if
  wanted.
- **Core 1 is reset after every script** (until 2026-12-28: [program-end.md](program-end.md)), not 30 s after the last. The start after it costs
  nothing that could be measured; that was measured for `-s` only. Its stack is freed at once.
- **The stack:** as today for the script, 32 KB (decision 3).
- **Speed:** a clock read costs 1.8 µs more. Nothing else moved.
- **Nothing else** is meant to change: the same `sos` functions, the same limits on memory,
  the same messages for a fault. What was not run under it is in §12.

As measured with steps 3 and 4 (a Plus 2 W test build, the same image with the switch off and
on, 2026-12-25):

| | Lua, privileged | Lua, without | Python, privileged | Python, without |
|---|---|---|---|---|
| start, `-s` | 0.018 s | 0.018 s | 0.006 s | 0.006 s |
| start, 2 MB | 0.028 s | 0.224 s | 0.045 s | 0.242 s |
| start, 4 MB | 0.028 s | 0.420 s | 0.085 s | 0.478 s |
| 20,000 clock reads | 95 ms | 135 ms | 120 ms | 161 to 215 ms |
| 50 sleeps of 10 ms | 503 ms | 504 ms | 505 ms | 506 ms |

Computing, files, requests to core 0, hashes and printing took the same time both ways: Python's
cases within 1.4 %, three rounds each. Lua's can't be put in one figure: on this board a Lua
run is at one of two speeds for its whole length (integer loop 2.8 s or 5.0 s, allocation 5.8 s
or 7.1 s), with privilege as often as without (three slow runs of five, each way), and within
each speed the two ways are 2 % apart at most. That spread is the flash cache's
(code-placement.md), not this design's; it is why one round each way says nothing.

## 7. How it joins the native box, and what goes

- **The switch is in `src/core`** as `core1_box.[ch]` (step 0, done), with its names (`box_go`,
  `box_switch_init`, `box_regs_t`), the frame check (`core1_box_frame.c`), the chip check
  (`core1_box_chip.[ch]`) and core 1's attribution check (`core1_box_sau.c`). The loader, the
  calls and native's runner stay in `src/native`.
- **`box_switch_init()` gets a parameter**, whether the double coprocessor is open to what
  runs; closed for native programs.
- **Every kind with a box has a plan** (`core1_kind_t.plan`), and a script kind's plan is §3's
  table. A kind with a plan had core 1 reset after every task, which also made floating point
  registers saved late harmless. Since 2026-12-28 nothing is saved late and there is no reset
  ([program-end.md](program-end.md)).
- **What goes from the write guard** (lua-arena.md §5.5), with step 5: the read-only
  regions around the stack, the block and the arena; the form of the region table that says
  "everything read-only but these"; the cover of PSRAM's uncached address; and `.boxed`, whose
  readers (the fault and cut-off rules) ask for the plan instead.
- **What stays:** the arena, the statics section, the float conversions that take no lock, the
  contained fault, the hard stop, core 0's checks of what core 1 hands over.
- **lua-arena.md §6's list gets shorter:** "not a security boundary", "reads" and
  "peripherals" go. A DMA transfer is still not checked by the MPU, and a script can start none.

As built (step 5): `CORE1_USER` is every Plus 2 W build (`core/core1_user.h`), and the box's
files and the runner are in every such image, with or without native programs. The switch of
the trial is gone (`core1 user on|off`), so on that board a kind that says `.user` runs in no
other way, and a kind with a box that has neither that nor a plan of its own is refused at its
start. Gone with the write guard: `core1_mpu_plan()` and `core1_regions_except()`; `core1_mpu.c`
keeps only loading a table and turning the unit off. `.boxed` stays for now, as the kind's word
that it has a box: on the Pico 2 W Lua's kind has none, and the errno of the float conversions
and the cut-off rule ask it there. One thing follows for a board whose chip settings fail the
check that keeps Non-secure code from flash and OTP (`core1 box check`, native.md): no script
starts there either, as no native program does.

## 8. What remains: the requests to core 0

With the memory closed, a script acts on the rest of the board only through its requests. Core
0 copies a request's fields once into its own memory, checks the copy and uses only the copy
(lua-arena.md §5.4). A payload stays in the script's block: it is read within the copied
length, and copied first wherever its content is checked. `fuzz_lua_bridge` plays a core 1
that writes anything at any moment.

| Requests (`script_bridge.h`) | Done as | What core 0 checks | Limits |
|---|---|---|---|
| Files: `LR_READ`, `LR_WRITE`, `LR_REMOVE`, `LR_RENAME`, `LR_STAT`, `LR_SAME`, `LR_LIST`, `LR_DIR_CLOSE`, and the calls on open files (`LR_FILES`, `files/openfiles_abi.h`) | the starter's user, root's script as root | the file layer tests owner and mode at every call; a path is copied, terminated and resolved; lengths, offsets and file numbers are bounded | 4096 bytes a request; one file and one directory held, 6 files and 2 directories open; an ordinary user's writes stop at the card's reserve |
| `LR_HASH` | a file: as above | length, algorithm, step | one at a time |
| `LR_HTTP_REQUEST`, `_READ`, `_CLOSE` | nobody in particular: any script | HTTPS only; the request is copied, then unpacked; the body must lie in the script's own memory, and is copied; method and headers | one request a script; two such connections on the board; 4096 bytes a read; a timeout of 600 s |
| `LR_SCAN`, `LR_RESOLVE`, `LR_PING` | any script | the name's length, the count | 5 s; 20 s; one ping a second |
| `LR_MAIL_LIST`, `LR_MAIL_MOVE` | the starter's user, and only that user's accounts; root's script has none | account and folder; the folder's validity number; the list is copied once | a page of 4096 bytes; 500 messages a move |
| `LR_STDIN`, `LR_INPUT`, `LR_SCREEN` | the terminal of the shell that started it; refused in the background or in a pipe | lengths, every row, the operation; a question's prompt is one line | 4096 bytes; 200 rows; 64 keys waiting |
| `LR_TIME`, `LR_TIMESYNC`, `LR_RANDOM`, `LR_INFO` | any script; the system log only for a script of root's | the table's number, lengths | a page of 4096 bytes; a sync once in 300 s for all scripts |
| `LR_LOG`, `LR_WALL` | any script | the level; the text is copied | 10 lines a second, shared |
| `LR_REBOOT` | only a script of root's | the reason is copied | not in the first 600 s after a start |

**A request that takes several passes** (mail, HTTP, a scan, a lookup, a ping) belongs to the script
that waits for it. Core 0 lets go of what it holds, the mail lock or the connection, as soon as
nobody waits for the answer: the script took the request back, asked something else in its place, or
is over. A response whose headers were given stays the script's until it is read, closed, the
prompt's line is done or the script ends. After a network request let go of without an answer, that
script's next one starts 5 s later (step 6; `tests/test_script_requests.c`).

A script's output is not a request. On a terminal, escape sequences and control characters
are shown as dots before they are sent; a pipe or a file gets the bytes as written; in the
background only printable text is kept. A screen (`sos.screen`) draws through the editor's own
cells, which show such characters as `?`.

**What nothing limits today**, and stays so by decision 6:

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
- **What can be had** is everything core 0 does: the checks of §8, and any limit #1799
  brings.

## 10. Steps

Each is a PR of its own. No step needs a soak; the board runs are short.

| Step | What | Cost | Tests |
|---|---|---|---|
| 0 | The switch, its frame check and its chip checks move to `src/core` (§7); no change in behaviour | none | native's host tests; its escape programs on a board, with the user's yes as for any board run |
| 1 | The linker sections of §4 and `.core1_priv`; core 0 copies the command line into the block. Scripts still run privileged | 1.5 KB of flash on the Plus 2 W, and 32 bytes of RAM where native programs are built in; nothing on the Pico 2 W | a build check that the script side's objects name nothing in RAM outside its sections; the Lua and Python tests; one board run |
| 2 | The runner's part of region 2 (§3): the tick's record moves, core 0 stops believing the heartbeat's "waiting for a line" and lets nothing put off the 60 s. Scripts still run privileged | none | host tests of the stop rule with a hostile heartbeat; `fuzz_lua_bridge` |
| 3 | Python unprivileged in test builds, behind a switch: the plan, the calls for the end, the clock and the sleep, the coprocessor and its build check, the privileged part of the stack. Python first, since it needs no tick | about 1 KB of flash | host tests of the plan and the frame checks; on a board: Python's tests, §2's attempts and native's adapted, both ways timed |
| 4 | The tick's delivery (§3.1), and with it Lua unprivileged in test builds | a few hundred bytes of flash | host tests of rules 1, 2 and 5; on a board: hostile cases for rules 2 and 4 (a stack pointer in the arena, a frame changed under the function), the Lua tests, the apps, both ways timed |
| 5 | Every Plus 2 W build; the write guard goes (§7); the documents | flash goes down | the full check before a PR, one board run of the apps on a normal image |
| 6 | Core 0's side read again with a hostile script in mind, `fuzz_lua_bridge` widened for what the steps added: a prompt without privilege, calls on open files, requests taken back (done) | none | `tests/test_script_requests.c`; the fuzzer's own run |

## 11. Names agreed with the other sessions

- With the native box's owner, who read this note against native.md: `core/core1_box.[ch]`,
  `.core1_priv`, `.plan` for every kind, a table of calls per kind, `svc #0` with the number in
  `r12` as native programs have it. §3's table of the runner's statics and §3.1's rules are
  that reading's.
- With the session that makes Lua's `io` and `os` standard: no request is added or renamed by
  that work; files kept open go through the calls of `files/openfiles_abi.h`, which core 0
  checks one by one; `script_now_us()` is free.

## 12. Not verified

- **The prototype is not the design.** It left the static variables readable, fetched the
  command line through a call made for the test, let the tick's handler call into Lua
  after a check of one pointer, and left the runner's statics as they are. §3, §3.1 and §4
  replace all four; none of the replacements has run, and §3.1 is from reading only.
- What a function the script side calls reads in RAM: the build check sees only names the
  script side's own objects use. A run without privilege finds the rest, in steps 3 and 4.
  Step 1's review followed the calls in a linked image and found these outside the spans,
  not yet checked for whether a script can make them run: the locale (`__global_locale`,
  from the float conversion), `environ` (from `getenv`, if Lua's `package` library is ever
  opened), the record of the program in `fault.c` (from a failed stack guard: a second fault
  would hide the first one's message), the tick's alarm number (from the sleep, which
  becomes a call), and the allocator's own statics behind the wrapped `malloc`. The task's
  kind, which every `errno` of Python's reads, was one more and is marked now. Step 4's runs
  found the first two: Lua read the locale and asked for the environment at every start. The
  locale's record is among what a script may read now (nothing writes it), and Lua's sources
  no longer ask for an environment (`lua_port.h`). The other three did not come up in the
  cases that ran.
- Python's sleep had no alarm of its own until step 4 and ended at the board's next event. Its
  kind has the tick's alarm now, with nothing to run in it: 50 sleeps of 10 ms take 0.505 s
  with privilege and without.
- Steps 3 and 4 ran their cases on one board, with short scripts: no long run, no script in
  the background, no two logins running scripts in turn, no timers, `sos.http`, `sos.mail` or
  the screen, and no app. Step 5's board run had these on the normal image, all but a long run: the apps
  (files, foil, vlm, geom, the toolkit's demo, web, and mailfilter, which is `sos.mail`), a
  script in the background, two logins in turn, timers, `sos.http` and the screen.
- Of the prototype, only a benchmark and the fault tests ran: not the prompt (`lua` with no file), a script in
  the background, timers, `sos.http`, `sos.mail`, the screen, or any app.
- Python's file case failed for a reason of the test's own, so its file speed is not measured.
- An arena of 1 MB was not timed; its figure is from the rate. Step 5's board run timed 6 MB
  (0.61 s) and 7 MB (0.71 s); one of 8 MB can never be had (lua-arena.md).
- No host test and no check before a PR ran on the prototype's code.
