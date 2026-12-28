# Several programs, a fair loop and boxed calls: overview

Status (2026-12-27): **an overview, nothing of it is built.** The user agreed to the three areas and to the order
of §6 in a conversation the same day. Each step gets a design note of its own before its code. §7 has the
questions for the user, §8 what is not verified.

## 1. Where SOS stands

| | Core 0 | Core 1 |
|---|---|---|
| Runs | one loop, which calls every poll in turn (`src/main.c`) | one task from start to end: a Lua script, a native program, a card job ([card-jobs.md](card-jobs.md)) |
| Takes turns | cooperatively: jobs work in small steps | not at all: a second task is refused |
| Wakes | on events ([wake-on-event.md](wake-on-event.md)) | when its task starts, or its answer is there |
| Privilege | all of it | the runner has it. Native programs don't, nor do scripts on the Plus 2 W |
| A fault | resets the board | of a boxed task: ends the task, and core 1 is reset |

A program reaches files, the network and the screen by a call: the runner checks it and puts it in a mailbox, and
core 0's loop serves it ([native.md](native.md) §5).

**What this doesn't give:**

1. A mail reader that is open holds core 1, although it mostly waits. A scheduled sync is skipped meanwhile.
2. Core 0 serves whoever comes in the loop's order. Nothing measures what one call costs, or shares time out.
3. Code on core 0 that reads a stranger's bytes can reach everything if it is taken over.

## 2. Several programs on core 1

**The idea:** the runner becomes a small scheduler. While one program waits for core 0, another runs. Each has its
own memory, registers and mailbox, and the MPU's table is loaded again at each switch. The programs don't change: a
call that waits looks the same to them.

**What exists:** a program is position independent and lies in two blocks, code and data, so few of the 8 MPU
regions are needed. Its registers are kept whole during a call. The connection calls don't block
([program-net.md](program-net.md) §9).

**What has to change:**

- **Ending one program.** Today core 1 is reset after every native program. That isn't only for faults: it also makes sure
  that nothing of the program is left in the core, such as a late save of its floating point registers (native.md
  §4). With others running, each of these has to be done without the reset, which stays as the last resort.
- **State for each program.** `run_host.c` holds one task, one request, one table of files and one of connections, as
  statics. All of it becomes one per program. Which mailbox a request came in says who asks, never the program.
- **Memory.** An arena is 2 MB unless the program or the command line says otherwise, and the Plus 2 W has 8 MB of
  PSRAM, shared with scripts, mail and archives. So about three programs of that size fit at most. Programs
  that need less have to say so. A running program can't be moved, so gaps may stay too small to use.
- **SRAM.** Each program's block holds the mailbox's 4 KB, 2 KB of output and its registers: about 7 KB.
- **What else runs there.** Card jobs run with privilege and may hold locks. At first they get core 1 alone.
- **Limits.** Files, connections, memory and time for each program, so that one can't take them all. What a program
  *may* do (capabilities) is a later effort of its own (program-net.md §4).
- **Control.** List the programs, stop one, see its time and memory, choose which one has the terminal. The shell's
  `jobs`, `fg` and `kill` are the place for it.

**In two stages.** First a switch only when a program waits: enough for a mail reader beside an IRC client. Then a
timer, so that a program that only computes can't keep the others out.

**Not in it:** programs that start or talk to one another, threads, shared libraries, swapping to the card, the
Pico 2 W (it has no PSRAM and no native programs).

## 3. A fair loop on core 0

wake-on-event.md settled when the loop wakes, and lets batch jobs give way to typing. It left the order within a
pass alone. With several programs core 0 also has to decide whose request is next.

- **What helps already:** a call moves 4 KB at most, a program has one request at a time, and a call can be answered
  "not yet" and looked at again in a later pass.
- **Measure first.** `load polls` times each section of the loop, and all programs' calls are in one row, `native`.
  Missing is the time by kind of call: how many, average, longest. Later the same by program.
- **Then share.** Programs take turns, a different one first in each pass, within a time budget for all of them
  together. Turns are counted by time and not by requests: a card write costs far more than reading a clock.
- **Typing goes first,** by the check batch jobs use (`loop_step_more()`).

**The limit of it:** the loop can't interrupt a step. If one card call takes 50 ms, everyone waits 50 ms, however
fair the order. The measurement shows which calls have to be split up.

**Not in it:** threads or a preemptive scheduler on core 0, and priorities, unless a measurement asks for them.

## 4. Boxed calls on core 0

**The idea:** core 0 drops its privilege for one function that reads untrusted bytes. The MPU opens only that
function's memory and the code, on a stack of its own. The function ends with a supervisor call, core 0 is
privileged again, and it checks the result before using it. Interrupts go on during the call.

[core0-mpu.md](core0-mpu.md) §8 left out parsers without privilege, because SSH and TLS share the heap, lwIP and wolfSSL's
state with everything else. That still holds. This is for functions that share nothing: bytes in, an
answer out.

**What it takes:**

- **A fault ends the call,** not the board: the caller gets an error.
- **A time limit,** by a timer's interrupt, for a function that never returns.
- **A distrustful caller.** A pointer or length in the result may be anything, and a function pointer in it must
  never be called.

**The first two:**

| | Why | Mind |
|---|---|---|
| The web server's request parser (`httpd/http_req.c`) | small, no heap, no outside state, fuzzed; it reads strangers' bytes. It proves the mechanism | `target` and `host` in its result are pointers |
| Decompression (`files/gz.c`, zlib) | other people's code on untrusted data, used by `gunzip`, `tar`, `unzip` and `man install`. It shows what the box costs in speed | zlib's state holds its allocator's function pointers: afterwards the memory is freed as a whole, without `inflateEnd()` |

Certificates (wolfSSL) would be worth the most and are the hardest: a possible third, after a look at what memory
they need.

**Cost, estimated:** 2 to 3 KB of RAM, most of it the stack, and 2 to 4 KB of flash, once for all boxed calls. A
parser's own memory is opened to it where it is, so it isn't needed twice.

## 5. What the areas share

- **The supervisor call, the MPU tables and the fault rules** of core 1's box serve both §2 and §4. Two copies that
  drift apart would be a risk of their own, so step 2 looks at what can be shared.
- **Tests without a board.** Mistakes in switching and in faults depend on timing and are hard to repeat on a board.
  `just test-sdk` already runs programs in an emulator (unicorn). Whether QEMU can run the switch, the MPU and the
  faults themselves, as YasOS does with its kernel, is to be found out in step 2.

## 6. Steps

| # | What | Boards | Judged by |
|---|---|---|---|
| 1 | The time of each kind of call on core 0, in test builds | Plus 2 W | A program reads, writes and syncs files while someone types over SSH: which call is the longest, and what typing feels of it |
| 2 | The boxed call, with the request parser | both | Functions that write outside, loop for ever, overflow the stack or return bad pointers: each ends in a refused request, and the board goes on. The time a call adds |
| 2b | Decompression in the box | both | Its speed against today's |
| 3 | Ending one program without a reset of core 1 | Plus 2 W | The hostile programs of `sdk/tests/hostile`, with one program at a time; nothing of a program is left for the next |
| 4 | Two programs, switching when one waits; fair turns and limits; the shell's commands | Plus 2 W | An IRC client beside a program that copies files; neither reaches the other's memory; one ends and the other goes on |
| 5 | The timer | Plus 2 W | A program that only computes beside one that is used |

- Each step is worth having by itself, and the work can stop after any of them.
- Step 2 depends on none of the others and could go first.
- If step 1 finds calls that hold the loop too long, splitting them comes before step 4.

## 7. Questions for the user

1. **How many programs at once?** Recommended: design for a small fixed number, 4, and start with 2.
2. **Do Lua scripts share core 1 with programs?** Recommended: not in step 4, but nothing in the design should rule it
   out. Until then a script needs core 1 to itself, as now.
3. **The arena's default of 2 MB:** smaller, or as it is with each program saying what it needs? Recommended: decide
   after measuring the IRC client and the mail reader.
4. **How long may one call hold the loop?** Recommended: set it after step 1. A figure is needed to say which calls
   have to be split.
5. **Boxed calls on the Pico 2 W too?** Recommended: yes. It has the same exposure, and the cost is under 1% of its heap.

## 8. Not verified

- The costs in §4, and what a switch or a boxed call takes in time.
- That core 1 can be cleaned of a program without a reset (step 3). If it can't, §2 has to be thought over.
- That a fault and a time limit on core 0 can end a call safely while interrupts, the Wi-Fi driver's among them,
  go on.
- That QEMU's model of the chip is near enough for §5.
- How much of the PSRAM is really free on a board in use.
