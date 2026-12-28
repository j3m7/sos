# Several programs, a fair loop and boxed calls: overview

Status (2026-12-27): **an overview, nothing of it is built.** The user agreed to the three areas and to the order
of §6 in a conversation the same day, and answered the questions (§7). Each step gets a design note of its own before
its code. A first experiment with boxed calls ran in QEMU and on dev-3 (§4.1). §8 says what is not verified.

**Since 2026-12-28 the direction is another one:** [processes.md](processes.md), a kernel with everything else in processes. What reads a stranger's
bytes then runs outside the kernel as a whole, so §4's boxed calls and steps 2 and 2b of §6 are **not going to be built**. §2, §3
and what the experiment found (§4.1) still hold and are used there. Its §8 has the steps now, and its §10 asks again
how many programs run at once and whether they may start one another.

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

## 4. Boxed calls on core 0 (dropped)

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

### 4.1 A first experiment

2026-12-27, on the branch `boxcall-qemu` (`experiments/boxcall`), in no image: a boxed call with `http_req.c`, `mpu.c`
and `core1_regions.c` as they are. It ran in QEMU (`mps3-an524`) and on dev-3, there from RAM and without SOS around it.

- **It holds.** 33 cases, most of them hostile: writes and reads outside, running data, turning the MPU off, endless loops, a
  full stack, bad stack pointers, the Non-secure state. Each ends as it should, core 0 goes on, and so do
  the interrupts. The same on both, 20 rounds on the chip.
- **The parser answers the same** in the box as outside, for 3,000 whole and damaged requests.
- **Time at 150 MHz:** an empty boxed call takes 681 cycles, 4.5 µs, 247 of them the MPU's table. A browser's
  request takes 65 µs outside and 70 µs in the box, 7% more. All of it from RAM: code in flash, and putting
  `memguard.c`'s table back, will cost more.
- **Stack:** the parser took about 100 bytes of it, an interrupt's frame included, so 2 KB is ample for it.

**Two mistakes that QEMU found,** both real on the chip when put back:

- A function whose last supervisor call can't push its frame faults first, and the call stays pending. Taken afterwards, it looked like
  core 0's way in: the function ran again in QEMU, and the chip reset. The pending call has to be cleared, and the way in
  has to be armed.
- An interrupt that uses floating point, before the function does, leaves its values in s0 to s15 for it to read.
  `FPCCR.CLRONRET` has the chip clear them. Step 3 should look whether core 1's box needs it too.

## 5. What the areas share

- **The supervisor call, the MPU tables and the fault rules** of core 1's box serve both §2 and §4. Two copies that
  drift apart would be a risk of their own, so step 2 looks at what can be shared.
- **Tests without a board.** Mistakes in switching and in faults depend on timing and are hard to repeat on a board.
  `just test-sdk` already runs programs in an emulator (unicorn). QEMU runs the switch, the MPU and the faults themselves:
  `core1_box.c` works there unchanged, and every case of §4.1 ended as on the chip. What it can't show is time, the
  cache, the Wi-Fi driver and the RP2350's own parts.

## 6. Steps

| # | What | Boards | Judged by |
|---|---|---|---|
| 1 | The time of each kind of call on core 0, in test builds | Plus 2 W | A program reads, writes and syncs files while someone types over SSH: which call is the longest, and what typing feels of it |
| 2 (dropped) | The boxed call, with the request parser | both | Functions that write outside, loop for ever, overflow the stack or return bad pointers: each ends in a refused request, and the board goes on. The time a call adds |
| 2b (dropped) | Decompression in the box | both | Its speed against today's |
| 3 | Ending one program without a reset of core 1 | Plus 2 W | The hostile programs of `sdk/tests/hostile`, with one program at a time; nothing of a program is left for the next |
| 4 | Two programs, switching when one waits; fair turns and limits; the shell's commands | Plus 2 W | An IRC client beside a program that copies files; neither reaches the other's memory; one ends and the other goes on |
| 5 | The timer | Plus 2 W | A program that only computes beside one that is used |

- Each step is worth having by itself, and the work can stop after any of them.
- Step 2 depends on none of the others and could go first.
- If step 1 finds calls that hold the loop too long, splitting them comes before step 4.

## 7. Answers (the user, 2026-12-27)

All as recommended:

1. **How many programs at once:** designed for a small fixed number, 4; the start is 2.
2. **Lua scripts beside programs:** not in step 4, but nothing in the design rules it out. Until then a script needs
   core 1 to itself, as now.
3. **The arena:** fixed sizes to begin with. The aim is that the program's file says what it needs (the user). The file's header
   has fields for the heap and the stack already, and today they can only make the arena larger than 2 MB.
4. **How long one call may hold the loop:** set after step 1.
5. **Boxed calls on the Pico 2 W too:** yes.

## 8. Not verified

- The memory a boxed call costs in SOS (§4), its time with code in flash, and the time of a switch between programs.
- That core 1 can be cleaned of a program without a reset (step 3). If it can't, §2 has to be thought over.
- That a fault and a time limit can end a call inside SOS, with the Wi-Fi driver's interrupts and SOS's own fault
  handler. §4.1 had only a clock's and USB's.
- How much of the PSRAM is really free on a board in use.
