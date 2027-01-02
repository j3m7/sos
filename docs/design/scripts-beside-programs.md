# Lua and Python scripts beside programs, and several at once

> **Since 2027-01-01** Lua and Python are out of the firmware: `src/lua`, `src/script` and `src/python` are gone
> ([#2204](https://github.com/j3m7/sos/issues/2204)). Lua is a program now ([apps/lua](../../apps/lua/README.md)). Where this note speaks of
> them it describes the time before; commit `4442babfd` is the last with that code.

Status (2026-12-30): **approved by the user and built, all six PRs of §9:** up to four scripts and programs run at once, a script's stack in PSRAM when SRAM is short. §12 has their decisions. Pico Plus 2 W only: the Pico 2 W keeps one script at a time,
with the same Lua from the same source. Read for it: main with four places for programs ([two-programs.md](two-programs.md) §11), at e79de80a6. One independent review is worked in.

This is step 3 of [multitasking.md](multitasking.md) and what follows from it. A study on the PC came first (§11). It compared an interpreter that is a program on the card with the firmware's own
interpreter. This note is about the second: **a script takes one of the four places on core 1, and its interpreter stays in the firmware.**

## 1. What it gives

- **Step 1: one script beside up to three programs.** The mail reader stays open while a script runs, and cron no longer skips a script because of it.
- **Step 2: several scripts,** Lua and Python mixed, up to four with the programs together.

All that belongs to a script is in a structure of its own since step 1.

**What stays as it is:**

- What a script may do: all its user may, root's too ([permissions.md](permissions.md)).
- `sos.*`, the prompt, the limits `-m`, `-s` and `-p`, and the gate `/sys/bin/lua`.
- Python is off in normal images. Everything here holds for both languages, and is tested with both in a test build.
- A card job such as `sd check` needs core 1 alone. It is refused while a script or program runs, and they while it runs.
- Two connections for the whole board, and 12 open files for all ordinary users together, 6 for each script or program.

## 2. How a script runs in a place

Today `core1_user_run()` ([script-box.md](script-box.md) §3) holds core 1 from a script's start to its end. It becomes the code of a place, as `native_entry()` is for a program: it enters the script with
`core1_place_go()` and waits with `core1_place_wait()`. The turns, the bell and the stop rule are there already and go over all places.

| | Today | As a place |
|---|---|---|
| Waits for core 0's answer, or for room in its output | a loop with `wfe` in the script's own code | two calls to the runner (`ASK`, `ROOM`), so another has core 1 meanwhile |
| Sleeps, waits for a line at the prompt | calls to the runner | the same calls |
| Wakes core 0 | writes core 0's wake bits itself | the runner does it, in `ASK` and in a call `WAKE` when output begins or passes half of its buffer |
| Stop | one flag for core 1; a timer runs Lua's `lua_tick()` in the script every 50 ms, always | a flag for each script, in its answers (§3.1); the runner has `lua_tick()` run every 50 ms once a stop is asked, and once a second before that |
| Its heartbeat and "waits for" | one record on core 1 for all | the place's for the wait, and the beats in the script's own memory, for the stop rule and `health` |

**Why the 50 ms timer goes.** Core 1's alarm belongs to the turns now. Lua's tick only sets a hook that looks for a stop, so without a stop there is next to nothing to do. With one, core 0's bell takes the script off core 1, and
the runner, before the script goes on, puts the function on its stack as it does for a noted tick today (script-box.md §3.1). It is repeated because the script may change coroutines before the hook runs. The
alarm then has a third reason to ring, next to "a turn is over" and "a sleep ends". Python looks at a flag by itself and needs none of it.

**What the calls trust.** `ASK` gets the number of the request and `ROOM` the output counter the script saw. The runner compares them with the counters in *its* structure for this place. A script that gives a wrong number
waits for longer or not at all, and nobody else notices.

**What has to change in the turns and stops:**

- **The runner gets a look at a stop.** After a ring `core1_place_go()` goes straight back into a program that isn't marked. For a script whose next `lua_tick()` is due it returns to the runner. Asking a stop makes it due at once.
- **A stop is for one script.** Ctrl-C and `kill` call `core1_stop()` for scripts today, which would stop every place. They call `core1_place_stop()`. All that asks `core1_stop_asked()` for a script, on both cores, asks for this script's flag.
- **Core 0 rings for a stop also when the script is alone.** The tick that comes once a second would find it late.
- **Core 0 says when there is news.** A place that waits is given a turn only if `core1_place_news()` was called for it. So that goes with every answer, with room in the output, and with a line, a Tab and the end at the prompt. A plain wake,
  as today, would leave the script waiting while a program computes.
- **A stopped script that waits isn't about to leave.** The turns give a stopped program that waits its turn at once, because its wait ends then (`core1_place_leaves()`). A script's may not: core 0 still owes it an answer, or it is at its
  prompt. The others would be interrupted again and again until then. For a script only the mark that takes it off core 1 counts. A stop is news for it instead: it gets one turn soon,
  in which a sleep or a wait for room ends, and one that still waits for core 0 goes back to waiting.
- **The runner's record of a script is the place's,** its wait for a line included, which exists once today. After Ctrl-C at the prompt core 0 takes the stop back only when the *runner* says that the script waits for a line
  (`core1_not_in_line_wait()`), since the script's own word could be false. In a place that question has to go to the place, or a script could shake off a stop. The stop rule asks there too.
- **Whose mistake a fault is.** In an interpreter it is the firmware's and `health` counts it. In a program it isn't. The place says which.

**Once a second without a stop.** `health` warns today when a script is in one C call for long, because Ctrl-C waits for it. It goes by the script's beats, and Lua's come from the hook that the tick sets. So the runner has `lua_tick()` run once a
second in a script that computes, by the same alarm. `health` looks at the beats and waits of a script that is alone on core 1. Beside another task it says nothing of a long C call: a stop is still kept for each. Python beats by itself. A script can write false beats, as today, and only hides its own warning with that.

**Core 1's own stack gets smaller.** It is 36 KB, because scripts and card jobs run on it. In places mode the lowest 8 KB are the four places', and the loop above them needs little. A script brings its own stack (§5), so
places need about 12 KB. The first program then costs 23 KB of SRAM and not 47. If core 1 is up with the other size, it is parked and launched again: nothing runs then. Measured on dev-4
(2026-12-30, PR 3) after two and four programs, hostile ones and flash writes: the loop and its interrupts 344 bytes of their 4 KB, the deepest place 1,164 of its 2 KB.

**The runner's stack for a script** goes from 4 KB to a place's 2 KB, with interrupts on top. That is enough: measured on dev-4 (2026-12-30, PR 4) with hostile scripts beside the watcher program, the deepest place used 1,164 bytes, the loop 312 of its 4 KB, and a script's own stack 3.6 of its 32 KB.

## 3. What belongs to whom

### 3.1 Four kinds of memory

| | What | Who writes | Who can read |
|---|---|---|---|
| **Private** | the script's registers while it stands still, the copy of its variables (§3.3), the coprocessor's state (§4), core 0's record of the script | the runner; core 0 its record | no script or program |
| **Answers** | the job, where the script's memory is, core 0's answer, the output counter `tail`, the stop flag: 1.4 KB | core 0 | this script |
| **Its own** | stack, arena, payload, output, its request, what it leaves at the end, its beats | the script | this script |
| **Shared** | the image in flash, the code in RAM, a few read-only variables | nobody while scripts run, but for core 0's word on what core 1 does | all scripts |

The first two and the third's small parts are one piece of SRAM from the heap, in this order, each on a 32-byte border. Private lies in no region of the table, so the script can't touch it: `native_task_t` is kept from programs in the same way.

**Why answers can't stay where they are.** Today they are fixed variables that every script may read. With two scripts, one would read the other's file names and answers. They can't be copied at a change of turns either, because core 0
writes them at any time. So each script gets a read-only region with its own. **What a script writes for core 0** moves as well: core 0 reads that while another script has core 1.

**How the code finds them.** `script_job`, `script_ans` and the others become names for `script_me->...`, so the code that uses them stays. `script_me` is one of the script's variables (§3.3), set by the runner. A script that damages it only harms itself,
because the table decides what it reaches. **That holds only if nobody with privilege follows it.** The runner and core 0 take a script's memory from its place. The runner's look for a line, `script_line_sent()`, uses these names
today and has to change, or a script could make the runner read anywhere and reset the chip. What the runner looks at for a script, its stop flag
too, it finds through the place. Such functions move to files of their own, and the check after the link refuses `script_me` in those. On the Pico 2 W it is a constant address.

**Why the shared part is safe.** No script can write it. It holds the C library's locale, the stack guard's value, and which kind of task core 1 has. All of that can be read by a script today. A script reads nothing there about another script, and
three things that would have allowed it leave the shared or writable part: the answers, the heartbeat and core 0's wake bits.

### 3.2 The regions

Core 1's protection unit has 8. The table in use is that of whoever has the turn.

| Region | Script | with its stack in PSRAM | `-s` | Program |
|---|---|---|---|---|
| image: read, run | 1 | 1 | 1 | |
| code in RAM: read, run | 1 | 1 | 1 | |
| shared variables: read | 1 | 1 | 1 | |
| its answers: read | 1 | 1 | 1 | |
| its variables: read, write | 1 | 1 | 1 | |
| stack: read, write | 1 | 1 | 1 | |
| payload, output, request: read, write | 1 | 1 | 1 | |
| arena: read, write | 1 | 1 | with the payload | |
| a program's code, a program's data | | | | 2 |
| **Sum** | **8** | **8** | **7** | **2** |

**Eight of eight leaves nothing spare,** but no case here needs a ninth. A table with more than 8 is refused, and the script doesn't start: a region is never left out quietly. Should a later feature need one more, for instance memory that
two of them share, this gives way, in this order:

1. **Stack and payload come from one piece of the heap,** 54 KB. In PSRAM the stack lies right below the arena with the same rights, so those two can be one region as well. The price is speed or a refused start, never protection.
2. **Code in RAM and shared variables become one region.** They lie side by side and no script can write either, but core 0 writes some of the variables, and they could then be run as code. That gives up a rule that holds today, so it needs the
   user's yes.

An address in no region faults, whether it is another script's, a program's, core 0's or a register of the chip. PSRAM's second, uncached address is in no table either. The rule of today stays: nothing can be both written and run.

### 3.3 The interpreters' variables

An interpreter keeps some state in fixed variables, and all scripts run the same code, so they all use the same addresses. **Their values are swapped when core 1 goes from one script to another.** Once the mailbox is out of them
they are few: about 300 bytes for a Lua script, 1.5 KB for a Python one. A script that writes to any other fixed address faults, and a check after every link looks for such names (`cmake/core1-reads.cmake`), so the list is nearly complete. That check doesn't see what a function of the C library
keeps for itself, and it accepts variables of the runner. It is narrowed to the parts a script really has. What the library keeps shows as a fault in the tests.

- **Only between two scripts.** `loaded` says whose values are in place. Script, program, the same script again: nothing is copied. While the program runs, that memory is in no region of its.
- **Who copies:** the runner, just before it lets a script go on, if `loaded` isn't this one. It copies the values there to the private part of `loaded`, then this script's from its own private part. `loaded` is empty during the copy and set after it.
- **An interrupted copy.** Only the runner changes turns, never an interrupt, so nobody else runs in between. A pause for a flash write goes on where it was. If core 1 has to be reset, the last resort after something is wrong in the runner,
  every script and program is ended anyway and `loaded` is cleared. Core 0 must not read these variables, or it would see another script's or a half copy. It does in one
  place today, for the memory used to print numbers (`lua_fp_peak()`). That figure goes into what the script leaves for core 0.
- **A new script** starts with a private copy of zeros, so its first turn overwrites what the last one left. One that is over has `loaded` cleared and isn't copied out.
- **Lua's and Python's lie on either side of what both have,** each part on a 32-byte border. The linker's order changes for that. A script's region covers its own language's and the common part. What a Python script left in Python's part can't be read by a Lua script.
- **The note about a failed check** (`trap` in `fault.c`) is written by the script just before it faults, and is cleared today whenever core 1 changes tables. A change of turns in between would lose the
  message, even with one script. It is one of the swapped variables: each script has its own, and a new one starts with none. The fault handler
  reads it only for a fault of a script, so a program's fault can't pick up a script's message.

Cost, estimated: 1 to 2 µs for two Lua scripts, 4 to 8 with Python, in a turn of 10,000.

**What else is cleared between owners:**

| | |
|---|---|
| r0 to r12, s16 to s31 | loaded from the script's private part, or zero at the start |
| s0 to s15 | in the frame on the script's own stack, or cleared by the chip on the way back (`FPCCR.CLRONRET`) |
| status bits, stack pointer and limit | set at each entry |
| SRAM piece | cleared by core 0 before the start |
| arena | cleared by the runner before the start, in pieces, with a look after each whether another is due |

For programs all of this is in main today ([program-end.md](program-end.md) §4).

### 3.4 Core 0's side

Protection on core 1 is worth nothing if core 0 can be asked to do the damage.

- **Core 0 knows which script asks from its own list,** never from anything in the request.
- **The body of a web request** is the one address a script passes to core 0. `core1_owns()` checks it against *the* task's memory today. For a place that check would accept any address in the heap, core 0's own memory too, and a script could send it to a server.
  It has to know the asking script's payload, stack and arena, and nothing else. This comes before the first script in a place.
- **What is open belongs to one script:** files, the held file or directory, a web request, a question to the user, the screen, a hash. The hash that is being computed and its file
  are there once today (`script_hash.c`): a second script could add to the first one's and read the result. It ends with that script. The request is copied once and checked, as now.
- **About 70 variables of `script_host.c`** become one structure for each script, as was done for programs in #1885.
- **Lookup and ping** get their own state for each script too, or one could make another wait 20 s. A Wi-Fi scan stays single for the board; a second one waits for its turn, 5 s at most.
- **One request of each script or program in a pass,** as for programs today.
- **Ten log lines a second** for each script and not for all, so a noisy one doesn't drop the others' lines. `sos.clock_sync` and `sos.wall` keep their limit for the whole board.

## 4. The double coprocessor

Lua's numbers with a fraction are doubles, and the chip's coprocessor makes them 3 to 7 times faster than software. Scripts had it first; programs have it too since 2026-12-31 (#2104).

- **Access changes with the turn:** open for scripts and programs, closed for what else runs in a place (unpacking). It is one register write on the way in.
- **Its state** is 24 bytes, and a script can be interrupted in the middle of an operation. It is saved and restored when another one that has it gets its turn, whether script or program. Whose state is in it is noted apart from whose variables are in place (`computes` and `loaded` in `core1_turns.c`), so between a script and a program no variables are copied. The SDK does
  this for an interrupt that uses doubles, half-done operations included, but not as functions one can call. We write our own with the same six instructions (`double_fma_dcp.S`).
- **Privileged code on core 1 must not compute with doubles.** A check after each link holds the runner's files to that today (`cmake/core1-doubles.cmake`). The turns and the programs' runner now run between a script's turns, so they join its list: `core1_turns.c`, `run_core1.c`, `run_call.c`.
- **A new script or program** gets zeros, and nothing starts with the coprocessor open and no room for its state (`core1_place_start()`).
- **The remains of an operation** stay in it between turns while its owner is noted. So privileged code that computes doubles would have to save the owner's state first and note that nobody's is in it: else that owner could read what it left.

## 5. Memory, and how many

SRAM for each script, from the sizes in the code:

| | KB |
|---|---|
| stack | 32 |
| payload 4, output 2, Lua's allocator 2.4, reserve for printing numbers 8.5 | 17 |
| answers, request, private part, core 0's record (1.5) | 4 |
| **with its stack in SRAM** | **53** |
| **with its stack in PSRAM** | **21** |

Core 1's own 12 KB come on top, once. dev-4 has 245 KB free with nothing running, of which 64 must stay free for logins and TLS (`heap_reserve()`).

Core 0's record is from the heap while a script runs: its name, its open question or line, and the file it reads on in. Without a script a place keeps 264 bytes. All of it was static at first, 7.1 KB for the four places.

**The stack stays 32 KB:** `LUAI_MAXCCALLS`, how deep a script may nest calls in C, is set for it. A smaller one would break scripts that run today.

**SRAM or PSRAM: the board decides at the start.** In SRAM if 64 KB above the reserve are left afterwards, which is what one more TLS connection needs. Else in PSRAM,
in one piece with the arena and right below it, so that the arena starts at its place in the cache all the same. If a large `-m` leaves no room for it there, it is in SRAM after all, as long as the reserve stays. On an otherwise idle board that means the first script has a fast stack
and the others a slower one. Programs have their stacks in PSRAM too. `-s` asks for fast memory, so there the stack is in SRAM, or the script is refused.
`ps` shows when a script has the slower kind: `slow stack` beside its memory.

How much slower, on dev-4 (2026-12-30, PR 5): one image with test commands and Python, SRAM held back for the second column, medians of ten, a request's of 24. Its times are not those of a release.

| | Stack in SRAM | Stack in PSRAM | |
|---|---|---|---|
| Lua: integer loop | 1,948 ms | 1,961 ms | +1 % |
| strings | 799 ms | 835 ms | +5 % |
| `math.sin()` loop | 1,753 ms | 1,814 ms | +4 % |
| calls of Lua functions (fib) | 252 ms | 259 ms | +3 % |
| `gsub` with a function | 127 ms | 137 ms | +7 % |
| sort with a function | 287 ms | 335 ms | +17 % |
| `gsub` in `gsub`, 12 deep | 135 ms | 240 ms | +78 % |
| a file lookup | 1,104 µs | 1,184 µs | +7 % |
| a bare request | 317 µs | 324 µs | +2 % |
| a start | 0.19 s | 0.20 s | |
| Python: integer loop | 1,502 ms | 1,566 ms | +4 % |
| strings | 276 ms | 299 ms | +8 % |
| calls of functions (fib) | 70 ms | 80 ms | +14 % |

**Strings can cost much more than the 5 % there.** PR 6 measured another loop, `("%d"):format(i):rep(2)` 5,000 times into a table and one `table.concat()`: 541 ms with the stack in SRAM, 886 in PSRAM, so 1.64 times as long. That is over the 1.5 of §10. The user
decided on 2026-12-30 to keep PSRAM stacks all the same, as the other way is a refusal, and to add an option with which a script refuses to start without a fast stack (`-f`, also in a script's first line).

**Another place for the stack was tried and not taken** (dev-4, 2026-12-31). The first stack frame began right below the arena, as today, or 2 to 8 KB further down. Release settings with test commands, times against a stack in SRAM. A, B and C are three link orders, medians of five rounds.
D has C's code at the same places and only another test script, medians of three. 8 KB is one way of the cache, so it is the same place as 0 and shows the spread.

| | Past the cache | 0 (today) | 2 KB | 4 KB | 6 KB | 8 KB |
|---|---|---|---|---|---|---|
| Strings: A, B, C | | 1.17, 1.39, 1.43 | 1.08, 1.22, 1.21 | 1.26, 1.41, 1.37 | 1.10, 1.19, 1.19 | 1.12, 1.40, 1.51 |
| D | 3.49 | 1.56 | 1.29 | 1.35 | 1.19 | 1.52 |
| Strings in `gsub`, 4 deep: A, B, C | | 1.47, 1.41, 1.42 | 1.41, 1.21, 1.28 | 1.34, 1.37, 1.43 | 1.23, 1.27, 1.36 | 1.51, 1.44, 1.44 |
| D | 3.15 | 1.30 | 1.28 | 1.33 | 1.32 | 1.29 |
| `math.sin()` loop: A, B, C | | 2.26, 2.72, 2.17 | 1.34, 1.01, 0.98 | 1.03, 1.02, 0.96 | 1.02, 1.04, 1.08 | 2.11, 2.58, 2.11 |
| D | 4.37 | 1.03 | 1.14 | 1.01 | 1.02 | 1.02 |
| Integer loop: D | 2.38 | 1.01 | 1.01 | 1.01 | 1.01 | 1.01 |
| Strings beside a second script: A, B, C | | 1.20, 1.40, 1.57 | 1.18, 1.23, 1.35 | 1.27, 1.35, 1.37 | 1.27, 1.18, 1.28 | 1.25, 1.44, 1.58 |
| D | 3.15 | 1.46 | 1.27 | 1.36 | 1.17 | 1.46 |

- **The place stays:** the user decided on 2026-12-31 to leave it. The rule, fixed before B and C were timed: no slower than today beyond the spread in any case, and clearly faster in the strings 4 deep every time. 6 KB met it in A, B and C and not in D. In plain strings it was faster than today all four times, by 6 to 23 %.
- **Between C and D only the script differs,** and the sines go from 2.17 to 1.03 times. So where a script's own objects lie probably counts as much as where the code does. That isn't proven.
- **The cache's counters explain the times.** In D strings had 416,000 more misses with the stack at 0 than with it in SRAM, and 123,000 more at 6 KB: 0.40 and 0.47 µs for each.
- **Past the cache** (PSRAM's address at 0x15000000) an access takes about 0.29 µs, each time. A stack there is no way out.
- **What lies there.** The interpreter's loop, 12 KB, covers every place of the 8 KB at least once, and lay at the same place in every order, since the hot code is pinned. The stack's topmost 1 KB meets it twice at 0 and 2 KB, so in both ways of the cache, and once at 4 and 6 KB. At 4 KB `gsub` and `find` are there too, at 6 KB
the pattern matcher. That is a part of the reason only: 2 KB did nearly as well as 6.
- **Measure again after the hot code has moved** (#1883): then all of this lies elsewhere.
- **How the counters are read.** `xip_ctrl_hw->ctr_acc` counts accesses to flash and PSRAM, `ctr_hit` the hits, both for the two cores together; writing clears them, and they stop at 2^32. Misses are the difference, less what core 0 adds: 370 a ms, from a script that only sleeps. Accesses past the cache seem to
count as hits: a stack there raised both by the same number.

**Nested calls between C and the script are the one bad case (+78 %).** The stack is what C code uses; Lua's own calls are in the arena. So it shows where a C function calls the script back: a little in a sort, much when that call goes into C again, and so on, 12 deep in the test. What helps then:

- a loop with `string.find()` or `gmatch()` in place of a `gsub()` whose function calls `gsub()` again: nothing is nested, whatever memory the stack is in
- starting it again when more SRAM is free, for example with fewer SSH sessions open
- `lua -s`, which always has the stack in SRAM, if 64 KB are enough for the script

64 KB as the threshold stays (the sequencer for the user, 2026-12-30).

**PSRAM:** 7.99 MB in one piece. A script has 2 MB by default, so three fit, and the fourth needs a smaller `-m`. The arena's size and the default don't change.
The free part needn't lie in one piece: beside two scripts of 2 MB, 3.9 MB were free in two pieces of at most 1.9 MB (*measured*, dev-4, 2026-12-31), and a program with the 2 MB that were usual then was refused with that figure (since 2027-01-01 it is a heap of 1 MB, which fits). One with `-m 1700K` fits.

**The places are shared: four for scripts and programs together,** first come, first served, as decided for programs. Places of their own for scripts would cost 2 KB of stack and 1 KB of RAM each, all the time, for a number that memory rarely allows.

What a refused start says:

| | |
|---|---|
| Step 1, a script runs | `a script is already running (one at a time; see 'ps')`, as today |
| No place | `core 1 has no place for another script ('ps')` |
| PSRAM | as today: `not enough free PSRAM ...`, or the `-m` that would fit |
| SRAM | as today: `not enough free memory to start a script (mem shows it)` |
| A card job has core 1 | as today: whose it is |

## 6. What one script can do to the others

**Nothing to their memory, results or end.** It can take its share of what is shared, as a program can:

| It ... | The others |
|---|---|
| faults anywhere | go on; it alone ends, with the message of today |
| computes for ever | get their turns: if one other computes, each has half; if three do, each has a quarter |
| ignores a stop | go on; it is taken off core 1 after the same 10 s without a sign of life, or 60 s in all |
| uses up its memory | aren't touched: its arena is all it can have. It gets "not enough memory" |
| goes too deep | go on: the stack's limit faults first |
| floods core 0 with requests, or never takes an answer | are served in the same pass, one request each |
| prints without end | aren't touched: its own ring fills and it waits |
| takes the last connection, or keeps 6 files open | are refused one, as with programs today |

**It can measure how busy the others are,** by its own speed, since all share one flash cache. `ps` shows everyone the same.

### 6.1 How that is tested

There are three kinds of hostile script. The programs in `sdk/tests/hostile` stay as they are and run beside scripts too.

- **`sos.fault(how)`** in test builds: Lua itself does the forbidden thing. New are addresses of a neighbour: its stack, arena, payload, answers and private part.
- **The small assembly tasks of `box_user.c`,** which run without privilege as a script does. They become places. They look at every register, the coprocessor and the variables for what another left, call with false numbers and false stack pointers, and write `script_me`.
- **Lua and Python scripts:** loops, nesting, memory, output and requests without end, a pattern that backtracks for ever.

**Each runs beside a watcher program, and from PR 6 on beside a watcher script too.** A watcher fills its memory with a pattern, computes doubles and integers with a known result, reads a file, and checks all of it in a loop. It passes if nothing is ever wrong and its turns don't stay away.

| Where | What |
|---|---|
| PC | the table for each case of §3.2, no region over another's or private memory; what core 0 does for two scripts, with requests and hashes in turn; an HTTP body in another's arena and in core 0's heap; `script_me` pointing anywhere while the script asks for a line; a script that says its line is done after Ctrl-C and runs on; `fuzz_lua_bridge` with two scripts, one of which writes anything |
| QEMU | a change of turns at every instruction of two scripts, variables and registers checked after each; stop, fault and end during it; a stop during a long sleep beside a program that computes; a copy with a pause in the middle |
| dev-4 | all of the above beside the watchers. The coprocessor, which QEMU doesn't have: two scripts compute doubles while a test build ends their turns after 1 to 200 cycles in the operation |

The scripts, the watchers and what runs them on a board are in `tests/scripts-beside` and `tools/board/beside.py`. On main of 2026-12-30, one script at a time, every script, in Lua and in Python, ended as it must on dev-4, and a watcher after each found nothing changed.

**Not tested: a script that takes the last connection.** It needs a server that boards can reach and that keeps connections open. The PC with the tests is behind an address translation, so that would be a small server on the internet or another board on the same network.

**Each protection is taken out once** to see its test fail: the clearing, the copy, the coprocessor's state, the region with the answers, the check of the HTTP body, a hash for each script.

## 7. What users see

| | Step 1 | Step 2 |
|---|---|---|
| `lua`, the prompt | starts beside programs. An open prompt holds a place and its memory, and programs start beside it | several prompts in several sessions |
| `lua <file>`, by name, in `sh` | beside programs; refused while another script runs | beside scripts too |
| `lua <file> &` | a job of this session, as today; one script at a time | several |
| `lua -b`, autorun | one, as today | several. Its output is in the log under its name |
| cron | skips a script only if another script runs or no place is free | only for want of a place or memory, and says which |
| `<command> \| lua f`, `lua f \| <command>` | as today | as today |
| `lua a \| lua b` | refused, as today | refused. It comes with pipes from program to program (multitasking.md, step 4), for both |
| `ps` | a row for the script beside the programs' rows. Its CPU time is exact, no longer sampled | a row for each |
| `kill <id>`, Ctrl-C | end that one only | the same |
| `time`, `health` | the script's own time; `health` warns of a script that is long in one C call while nothing else runs on core 1 | the same |
| `user del` | stops the user's script and programs | all of them |

The manual pages `lua`, `python`, `ps`, `cron`, `jobs` and `native` say "one at a time" or "core 1 alone" today. Each PR that changes this changes them.

## 8. The Pico 2 W

It has no arena, no box and no places. A script has core 1 to itself there, with privilege, and keeps its 50 ms tick. The interpreters' source is the same: `script_me` is a constant address and the waits are the loops of today. PR 1 and 2 touch its code, so both run on such a board.

## 9. Steps

Each is a pull request of its own that leaves main working. None needs a soak.

| PR | What | Tests | Board |
|---|---|---|---|
| **Step 1** | | | |
| 1 | Core 0's record of a script in one structure, its hash included. No change in behaviour | the host tests of today | both kinds: the Lua smoke tests |
| 2 | The mailbox in the script's own piece, the region for answers, the waits and the wake as calls, the variables sorted (§3.1, §3.3). Still one script, alone | table, fuzzer, requests | both kinds: Lua and Python tests, times against main |
| 3 | The places' task belongs to `src/core` and no longer to native programs: rows, `kill`, names and the kind of fault for each place. Core 1's stack of 12 KB | the programs' tests | dev-4: `two-board.py`, `ends-board.py`, `kill-board.py`; the stack's depth |
| 4 | A script as a place, one at most; access to the coprocessor with the turn; the stop without the 50 ms tick; `core1_owns()` for a place | QEMU, PC | dev-4: hostile scripts beside the watcher program, times, the depth of the place's stack |
| 5 | The stack in PSRAM when SRAM is short, and `ps` saying so | who gets what | dev-4: times both ways |
| **Step 2** | | | |
| 6 | `loaded`: variables and coprocessor swapped; the limit of one goes; lookup and ping for each; several `lua -b`, `&`, cron; the manual pages | QEMU at every instruction, fuzzer with two | dev-4: all of §6.1, Python in a test build |

Another session works on the turns and the programs' runner. PR 3 changes its files, so it is agreed with it first.

**Time on dev-4:** each run some minutes to half an hour, one to three flashes. Asked for each time.

## 10. When we stop and ask

| Measured on dev-4 | Expected | Stop and ask at |
|---|---|---|
| A script alone against main, **with the hot code at the same positions in the flash cache** (below) | the same | more than 3 % slower, beyond the spread between runs. It counts for computing, a file lookup, a hash and the start |
| One bare request to core 0 (`sos.time()`), 218 MHz, at the same positions too | 210 to 225 µs | more than 240 µs |
| The start of a script, 2 MB | 0.23 s | more than 0.26 s |
| A script beside one program that waits | 2 % slower | more than 5 % |
| Two scripts that compute, each | 2.1 times as long, as programs | more than 2.4 times |
| Change from script to script | under 10 µs | more than 50 µs |
| Lua with its stack in PSRAM | up to 1.3 times slower | more than 1.5 times: then no PSRAM stacks, and two scripts at most in practice |
| SRAM for a script | 54 or 22 KB | more than 60 or 28 KB |
| The place's 2 KB stack under a script | under 1 KB used | more than 1.5 KB |
| Flash for all of it | a few KB | more than 12 KB |

**The 3 % limit holds at equal code positions** (the user, 2026-12-30), for every step. A build moves the code behind each change, and where a loop lies in the 16 KB flash cache can cost more than any change
here. PR 2 on a Pico 2 W, the string script (`lua.string_inner`, 150 MHz, medians of nine):

| | Hot code at main's positions | Hot code at PR 2's positions |
|---|---|---|
| Main (1c8b95d10) | 766 ms | 1,032 ms |
| PR 2 | 772 ms | 1,036 ms |

So PR 2's own code costs under 1 %, and its positions 35 %. **As linked, string-heavy scripts take about a third longer on a Pico 2 W than with the main before it,** until a later change moves the code again. Main's own
time went from 761 to 932 ms by linking it in another order. The Pico 2 W has no fixed places for hot code ([code-placement.md](code-placement.md) §5).

How a step is measured: both builds as linked, timed by the board. Within 3 %: done. Over it: compare the positions of the hot functions, and measure again with them equal
([code-placement.md](code-placement.md) §4). The PR states both figures, the one as linked too.

**A bare request has a limit of its own** (the user, 2026-12-30): 240 µs on dev-4. The wait is a call into the runner now, about 4 µs of the 6 that 3 % would be. PR 2 on dev-4, medians of nine, timed by the board:

| | Main, at main's positions | PR 2 there | Main, at PR 2's positions | PR 2 there |
|---|---|---|---|---|
| A bare request | 208 µs | 225 µs (+8.2 %) | 223 µs | 224 µs (+0.1 %) |
| A file lookup (`lfs.attributes`) | 851 µs | 859 µs (+0.9 %) | 853 µs | 877 µs (+2.7 %) |
| `sos.hash` of 4 KB | 2,609 µs | 2,631 µs (+0.8 %) | 2,627 µs | 2,625 µs (-0.1 %) |
| A start | 0.19 s | 0.19 s | 0.19 s | 0.19 s |

Before a repair PR 2 took 241 and 233 µs, against 214 and 215 on main. Core 0 never waits for the script: it answers two requests in a pass, and its pass had become longer, right after each answer, while core 1 read the
runner's code from flash. So the runner's way in and out runs from RAM ([code-placement.md](code-placement.md) §5).

PR 4 on dev-4, against main (28b9715f7) with its hot code at the same positions, the sine library's too, both in one session. Medians of nine, a request's of 27:

| | Main | PR 4 |
|---|---|---|
| A bare request | 252 µs | 249 µs |
| `sos.uptime()`, the shortest call of the runner's | 4.4 µs | 5.3 µs |
| A file lookup | 927 µs | 923 µs |
| `sos.hash` of 4 KB | 2,738 µs | 2,732 µs |
| Integer loop | 1,921 ms | 1,915 ms |
| Strings | 692 ms | 687 ms |
| `math.sin()` loop | 2,935 ms | 2,101 ms |
| A start | 0.19 s | 0.19 s |

**A request is over the limit.** The user's limit for it is 240 µs. PR 4 takes 248.7 µs, main 252.2 µs at the same positions. The user accepted that for PR 4 on 2026-12-30. With main of that morning (f77844aae), at other positions, it was 237 µs in main and 236 in PR 4.

Beside a program, a second SSH session open in every case, as it alone costs a request 7 %:

| PR 4 | No program | One that waits | One that computes |
|---|---|---|---|
| A bare request | 267 µs | 275 µs (+3 %) | 323 µs |
| Integer loop | 1,921 ms | 1,925 ms | 3,880 ms |
| Strings | 691 ms | 693 ms | 1,369 ms |
| `math.sin()` loop | 2,120 ms | 2,111 ms | 4,348 ms |

**`sos.uptime()` is a known price:** 4.4 to 5.3 µs, about 20 %, accepted by the user with the request. Core 1 answers it itself, and each such call now looks whose turn it is, which takes 0.8 µs.

What PR 4 taught about speed:

- **Where Lua's code lies in flash moves the figures by 11 to 38 %,** with the same code. On the day of the merge, main moved nearly all of it by 0x1360 bytes: strings went from 687 to 762 ms, `math.sin()` from 2,101 to 2,901 ms, the integer loop by nothing. Main with its code at the new positions had 761 and 3,314 ms. So builds are compared at equal positions only. Fixed positions for the hot code are #1883.
- **Where a script's memory starts in the cache decides how fast it computes.** Flash and PSRAM share 16 KB. Beside a program that only waited, a script started 32 bytes further down and computed sines 1.6 times slower, though the program did nothing. All arenas start at one place now; `core1_mem.h` says how it was chosen, and how to measure again. The gain for sines in the first table is probably this.
- **The runner and the turns run from RAM,** 2.9 KB. From flash a request took 273 to 282 µs. `cmake/core1-fast.cmake` checks it after each link.
- **A call reads the clock once.** It read it four times, and a wait switched the timer off and on again: 4 µs of a request.

PR 6 (d4973d39a) against main (20a91ee54) on dev-4, release images with their code at equal positions, three link orders in two rounds, medians of all 30 samples:

| | Main | PR 6 | |
|---|---|---|---|
| A bare request | 284.6 µs | 290.3 µs | +2.0 % |
| A start | 215 ms | 217 ms | +1.1 % |
| Strings | 716 ms | 725 ms | +1.2 % |
| `math.sin()` loop | 716 ms | 719 ms | +0.4 % |
| Integer loop | 1,917 ms | 1,918 ms | 0.0 % |
| `sos.hash` | 1,085 KB/s | 1,089 KB/s | +0.3 % |

**A request at about 290 µs was accepted by the user for PR 6** on 2026-12-30, over their limit of 240 µs. Main is over it too, at 285 against 252 when PR 4 was measured. Most of that is probably where core 0's code lies in the flash cache: the same main takes 254 µs in one link order
and 281 and 292 in the two others. The build flags of that day touch nothing on a request's path, and the path has about 130 more instructions. Getting back under 240 µs belongs to the fixed places for hot code (#1883).

PR 6 on dev-4: one image with test commands that count the turns, no main beside it. How many times as long the same work takes as alone; medians of three (loop), nine (strings) and seven:

| Beside | Integer loop | Strings | `math.sin()` | Bare requests |
|---|---|---|---|---|
| a script that waits a second at a time | | 1.01 | 1.00 | 0.78 |
| one that wakes every ms | | 1.12 | 1.08 | 0.82 |
| one that computes | 2.00 | 1.98 | 2.04 | 1.14 |
| one that walks through 32 KB | | 2.18 | 2.10 | 0.96 |
| one that builds strings | | 2.05 | **2.84** | 1.54 |
| a program that sleeps | | 1.00 | 1.00 | 1.07 |
| a program that computes | 2.02 | 2.08 | 2.03 | 1.37 |
| two that compute, stack in PSRAM | | 5.11 | 3.13 | 1.01 |
| three that compute, stack in PSRAM | | 6.81 | 4.24 | 1.02 |

- **The turns are fair.** By the scheduler's own count each gets 0.50, 0.33 or 0.25 of the core, in turns of 10 ms. A script that only reads the clock was away for 10.2 ms at most beside one that computes, 20.3 beside three, 15.3 beside two and one that logs.
- **2.84 is over the 2.4 above.** The script had half of the core, so the rest is the cache, which both share.
- **Beside a program that sleeps, a request takes 14 % longer in the release images,** over the 5 % above, and not because of PR 6: main (f37750143) goes from 292 to 333 µs, PR 6 (9c50d563b) from 288 to 329, medians of ten at equal positions. The first figure is with a second SSH session open that does nothing, since the program needs one. Without it they take 275 and 268. Where the 41 µs go isn't known yet.
- **In the last two rows** the strings pay for the stack in PSRAM as well: 5.11 is 3.1 times what they take alone with it there, 6.81 is 4.2 times.

**At once, whatever the figure:** a watcher finds a wrong value, core 1 has to be reset, or the board restarts. The work goes on only when the reason is known, repaired, and the whole test has passed again. "It happens
rarely" is no reason.

## 11. Why not the interpreter as a program

From the study, on the PC and in an emulator, with no board:

- **Speed.** Lua compiled with our own compiler needs 1.3 to 4 times as many instructions as GCC's. With GCC it would be about as fast as today, but the loader doesn't take GCC's files.
- **PSRAM.** 200 to 290 KB for each script, for the interpreter's code. In the firmware it is there once.
- **Calls.** About 12 new ones, permanent, for `sos.*` and the prompt, and an HTTP client in the program.
- **Two versions.** The Pico 2 W has no programs, so its Lua would stay in the firmware.
- **The one gain** is about 220 KB of flash, and 1.7 MB of the update slot are free.

A third way is one interpreter in flash that finds its data through a register ([processes.md](processes.md) §5). Nothing would have to be swapped then. It needs its own C library and the same new calls. This design doesn't stand in its way.

## 12. Decisions (2026-12-29)

All as recommended:

1. **Four places for scripts and programs together,** first come, first served. Memory is the limit long before a fifth place would be.
2. **The board puts a script's stack into PSRAM when SRAM is short,** instead of refusing the script. It is in SRAM whenever there is room, and `ps` shows when it isn't.
3. **2 MB stays a script's default memory.** Three such scripts fit. 1 MB would let four in, but break scripts that need more and don't say so.
4. **Step 2 follows step 1 without another question,** if no figure of §10 says stop. The user hears when one script runs beside programs, to try it, and may say stop then.

## 13. Not verified

- Every time and size marked as estimated, and all of §10's expectations for scripts: they come from programs' figures or from the model.
- That the coprocessor's six instructions keep a half-done operation while another script uses it in between. The SDK relies on that for an interrupt. The test with 1 to 200 cycles is there for it.
- That nothing else in the interpreters or the C library holds state for one script only. The check after the link sees names, not what a function keeps for itself; script-box.md §12 has what is known.
- How long core 0's pass gets with four scripts that all ask.
- Why a bare request still takes 17 µs longer at main's positions of the code, and no longer at PR 2's. The call into the runner is about 4 of them. The rest isn't explained.
