# Ending a program without a reset of core 1: design note

Status (2026-12-28): **a design, nothing of it is built.** Step 1 of [multitasking.md](multitasking.md) §6. Plus 2 W only. Read for it: main at
7df0d04ed. One independent review is folded in: it changed §3 to §7. §8 has the user's answers.

## 1. The problem

Core 1 is reset after every native program, however it ended, before its memory is freed (native.md §4). With a second program on that core the
reset would end that one too. This step takes the reset away and changes nothing else: there is still one program at a time, and it ends with the same
messages as now, but for those that say "core 1 was reset".

**If it can't be done safely, several programs can't share core 1.** So it comes first.

## 2. How a program ends today

| | What happens on core 1 | Needs the reset? |
|---|---|---|
| It exits, or makes a call after a stop | the call brings core 1 back into the runner, which returns to its loop | no: only `core1_end()` asks for it |
| It calls from a stack that isn't its own | the same: the runner sees it in the frame (`box_frame()`) | no |
| It faults | the fault handler notes it and waits (`contained_wait()`) until core 0 has reset the core | **yes** |
| It makes no call for 1 s after a stop, or hasn't ended 60 s after one | nothing: core 0 resets the core under it (`stop_poll()`) | **yes** |

So two ways back are missing: one from the fault handler, and one for a program that never calls.

## 3. The way back

When the runner lets a program go on, it makes a supervisor call, and that call's frame stays on the main stack. A program's own call returns to that
frame. **The two new ways do the same from another handler:** they don't return to the program but to the runner.

`box_go()` then says how it came back:

```c
typedef enum { BOX_CALL, BOX_FAULT, BOX_CUT } box_back_t;
box_back_t box_go(box_regs_t *regs);
```

The boxed calls of the experiment were left this way, from the fault handler and from PendSV, in QEMU and on dev-3 (multitasking.md §4.1).

`r0` comes back from the frame, so each way back writes its answer there. A call from the runner counts only when `box_go()` has announced it.

**A fault.** `hardfault_entry` moves the main stack pointer to the fault stack and lifts its limit. It keeps both now, notes the fault as today, and
if it is the program's (`fault_containable()`), puts them back and leaves. A fault of the runner's or of an interrupt still resets the chip.

**Who leaves.** Native programs (their kind's mark, `leaves`) and every task without privilege, which is each script on the Plus 2 W. A test image's boxes with privilege of their
own don't: for them the handler waits for the reset as before.

> **Changed by [two-programs.md](two-programs.md) §3:** the bell only says "look" now, and `box_go()` answers `BOX_LOOK`. Which program is to go is written in its place
> (`core/core1_places.h`) or by a script's runner, and `leaves` is gone. The text below is how it was built first.

**A cut.** Core 0 writes *which* program is to go, by the address of its registers, and rings a doorbell: an interrupt from one core to the other that neither SOS nor the parts of
the SDK it uses take.

- **The handler takes the ring back first, always.** The doorbell stays up until then, and a handler that didn't would run for ever.
- It leaves only when it came from the program that is named. A ring that comes late can't end another.
- **The way into a program looks at the name too,** and comes back at once with `BOX_CUT`. A ring between the runner's last look and its call would be lost otherwise.
- Core 0 alone writes the name, and clears it before each start.

The doorbell has the priority of the other interrupts, so it never cuts into one of them, nor into the pause for a flash write. The supervisor call is above it.
A cut comes when it does today.

### 3.1 The end on core 0's side

**The runner hands over the end,** in the program's own block: how it ended, and the fault's record. Only then it says that the task is over. Core 0 reads both
there, before it reports anything, and makes the log lines and messages it makes today. Whoever looks first does it, the shell's job or `native_poll()`.

- Before, core 0 took the fault from the one record in `fault.c` while the task still ran. That can't stay: the task would be over first, and the message lost. It is
  also one record for all, which the second program of step 2 couldn't use.
- **Memory is freed only after that.** What core 0 still does for a call is dropped as for any stop today.

**The last resort.** When a program that was rung for isn't over after 100 ms, something is wrong in the runner. Core 0 then resets the core as today and logs a warning. It counts at most
20 ms for each look, since a flash write may have paused core 1 in between, and looks first whether the task is over.

## 4. What may be left behind

The reset cleared all of it. Now each has to be dealt with by name:

| Left behind | What it could do | What is done |
|---|---|---|
| A supervisor call that couldn't push its frame, still pending | it is taken after the fault as the runner's, and the program runs again | cleared in the fault handler (`SHCSR.SVCALLPENDED`), and a call from the runner counts only when announced. *Seen in the experiment* |
| Floating point registers still to be saved | they are written into memory of the next owner | nothing new: `box_switch_init()` has them saved at once |
| An interrupt's floating point values in s0 to s15 | the program reads them | `FPCCR.CLRONRET`, new here. *Seen in the experiment on core 0; to be shown on core 1* |
| The fault's cause, whose bits stay set | the next fault is given the wrong cause, or isn't taken for the program's | `CFSR`, `HFSR`, `SFSR` and the Non-secure `CFSR` are cleared after reading |
| Its floating point registers and `FPSCR` | the runner works with them | nothing: `box_go()` uses the unit before its call, so the frame holds the runner's own, and they come back with it |
| The mark that a task faulted (`contained_set`) | the next program is taken for a faulted one | not set for a kind that leaves |
| A ring that wasn't taken | it ends the next program | it names its program, and is cleared at a start |
| Privilege, process stack and its limit | the runner without privilege | put back on every way back, as after a call |
| The Non-secure state's settings | | set before every program, as now |
| The memory table | the runner held to the program's | `core1_mpu_own()` at the end of every task, as now |
| The tick's alarm | an interrupt with nobody to take it | the runner stops it after every sleep; once more at the end |
| Closed coprocessors | | they stay so; set before every task |
| The bounds the fault handler goes by | a fault of the next task is judged by them | set at every start, and cleared at the end, new |
| The heartbeat's "waiting" | the health check believes it | cleared at the end, as now |
| Registers r0 to r12 | | cleared or loaded on every way in, as now |
| Its memory | the next program reads it | cleared before every start, as now |

**The main stack** is as it was at `box_go()`, so nothing is lost there however often a program is left.

**A bus error that is reported late** may come when the program is already over. It would then be the runner's and reset the chip. That is so today for one that arrives in a
call's handler, and none is known to be possible from the memory a program can write.

## 5. What changes where

| File | |
|---|---|
| `core/core1_box.c` | `box_go()` says how it came back; the common way out; the doorbell's handler; `CLRONRET`; the announced call |
| `core/fault.c` | the fault of a kind that leaves goes back instead of waiting. The rule in `fault_rule.h` stays |
| `core/core1.c` | no `hold()` at the end of a kind that leaves; a cut rings and waits; what a fault says in the log can be asked for by the kind |
| `native/run_core1.c`, `run_host.c` | two more ends, faulted and cut, with the fault's record in the program's block |
| `core/core1_user.c` | scripts: the same two ends, and core 1 put in order after each |
| `native/box.c` | test images: its kinds don't leave, and stay as they are |
| `native/box_user.c` | test images: runs like a script, so it leaves; it judges a cut now, not a reset |
| `core/flashop.c` | nothing. Its case for a core that waits in the fault handler stays for the kinds that wait |

**Scripts, the second pull request.** They use the same switch, and have more to put in order, which the reset did before:

- the tick, which enters their code: it is off after every end, its alarm and its marks too;
- the main stack's limit: the runner lowers it to its own part of the stack, and gives back the one core 1 got at its launch. Without that, every later task would run with no limit;
- the prompt: there the runner itself waits, with privilege, so a cut can't take it away. It looks for one each time it wakes.

Core 1 says how a script ended, then waits until core 0 has told whoever started it. Until then the script counts as running, so nobody takes a fault for a good end.
Card jobs have no box and aren't reset today.

**Core 1 stays up** between programs, as between scripts and card jobs, until it is parked after 30 s. A start then doesn't have to launch it.

**Cost, estimated:** under 1 KB of flash and 32 bytes of RAM. No time while a program runs.

## 6. Tests

**In QEMU,** with the experiment's frame around the real `core1_box.c` and the real entry and way out of `fault.c`. It has no doorbell. The test has a flag in its place that the handler must take
back, and an interrupt that comes again until it does.

- Each way to end, and after each a well-behaved program that checks what it finds: registers, floating point, its results.
- Faults: a write outside, running data, a full stack, a call with a bad stack pointer, a stack where only half of a floating point frame fits, the Non-secure state.
- A cut at every instruction of a program that computes and calls (`-icount`: without it QEMU takes interrupts only between blocks), in the runner, before the first entry, and together with a fault or a call.
- A ring for a program that is already over: the next one runs undisturbed.
- 1,000 ends in a row, mixed. The main stack pointer is the same after each.
- **Each repair of §4 taken out once,** to see a test fail. A test that passes without its repair proves nothing.

**Host tests** for the fault rule and for core 0's side of a cut, the last resort included.

**On dev-3,** test images, with a count of core 1's resets that leaves out the one for parking:

- every program of `sdk/tests/hostile`, each followed by `dirty`, which looks at its memory, and a new one that looks at its registers;
- 1,000 short programs that exit, fault and are stopped in turn, with 16 KB of memory each, while the card is written and SSH is used;
- a flash write (a setting is changed) while a program faults, and right after a ring;
- a fault and a cut with the program's screen open, and while core 0 serves a call of its;
- a script, a card job and the compiler straight after a program that faulted and one that was cut;
- for scripts: every program of `core1 user list`, Lua's own faults (`sos.fault`), a script that is cut, each followed by a good one, and scripts and programs in turn;
- free memory before and after, and the time of a start and an end against main.

The run of 1,000 takes a few minutes. No soak.

## 7. Go or stop

**Go,** when on dev-3 all of §6 ends as it should with **no reset of core 1**, the board doesn't restart, no memory is missing, and a program alone isn't slower than on main by more than the runs differ.

**Stop,** when an end needs the reset. If the reason is known and can be repaired, it is repaired and all of §6 runs again. If nobody can say why, the work ends: with several programs a reset would end
the others without a trace. "It happens rarely" doesn't change that.

**Result for native programs (2026-12-28, dev-3, a test build): go.** Core 1 wasn't reset once, and the board didn't restart:

- every hostile program, and each one's successor clean; a program's end with its screen open;
- 1,000 of 1,000 programs in turn (exit, fault, stopped at a call, cut) while the card was written over a second SSH session; the
  same heap and PSRAM in use after as before;
- 60 faults and 10 cuts while settings were written to flash;
- a card job, a program with doubles and the compiler after a fault and after a cut. A script too, which at that point still ended with its own reset.

| Middle of 5 rounds | Without the change | With it, twice |
|---|---|---|
| A start and an end | 42.1 ms | 41.0, 41.2 ms |
| The same with doubles | 65.7 ms | 63.3, 64.9 ms |
| The compiler, a small file | 5.54 s | 5.49, 5.49 s |

`sdk/tests/ends-board.py` does all of it. The last resort, a reset after 100 ms, never came on the board; a host test covers it.

**Result for scripts (2026-12-28, dev-3, test builds): go.** All of the above again, and core 1 wasn't reset once, scripts included:

- the 73 programs of `core1 user list`; eleven faults of Lua's C code, one of them in a tick; Lua's errors, out of memory, stopped in a loop, in a sleep and in a long match; one that hangs, cut off;
- a script, a program and a faulting program in turn, 100 times;
- Python, in an image of its own: an error, a recursion, out of memory, stopped in a loop, and a long calculation that was cut off;
- no task began without its stack's limit, and 100 ends of all kinds left the memory in use the same to the byte.

A short script takes 0.35 s with and without the change.

## 8. Answers (the user, 2026-12-28)

1. **Two pull requests:** native programs first, then Lua and Python, one right after the other.
2. **Lua and Python as programs of their own** are left out for now.
3. **The QEMU tests in the repository,** run by `just pr-ready` when the switch or the fault handler changes: said to the user, who had no objection. Not in CI until it is known whether its QEMU
   is new enough.

## 9. Not verified

- That the way back from the fault handler works with SOS's own handler and its stack. The experiment had one of its own.
- That leaving after a fault from the Non-secure state works on core 1. On core 0 it did, in the experiment.
- The doorbell on the chip, and the time it takes. The code of SOS, the SDK and the Wi-Fi driver doesn't use it.
- The costs in §5.
