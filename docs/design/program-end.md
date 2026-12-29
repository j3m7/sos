# Ending a program without a reset of core 1: design note

Status (2026-12-28): **a design, nothing of it is built.** Step 1 of [multitasking.md](multitasking.md) §6. Plus 2 W only. §8 has two questions. Read for it: main at
7df0d04ed.

## 1. The problem

Core 1 is reset after every native program, however it ended, before its memory is freed (native.md §4). With a second program on that core the
reset would end that one too. This step takes the reset away and changes nothing else: there is still one program at a time, and it ends with the same
messages as now.

**If it can't be done safely, several programs can't share core 1.** So it comes first.

## 2. How a program ends today

| | What happens on core 1 | Needs the reset? |
|---|---|---|
| It exits, or makes a call after a stop | the call brings core 1 back into the runner, which returns to its loop | no: only `core1_end()` asks for it |
| It calls from a stack that isn't its own | the same: the runner sees it in the frame (`box_frame()`) | no |
| It faults | the fault handler notes it and waits (`contained_wait()`) until core 0 has reset the core | **yes** |
| It makes no call for 1 s after a stop | nothing: core 0 resets the core under it (`stop_poll()`) | **yes** |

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

**A fault.** `hardfault_entry` moves the main stack pointer to the fault stack and lifts its limit. It keeps both now, notes the fault as today, and
if it is the program's (`fault_containable()`), puts them back and leaves. The runner ends the program, and core 0 reads the note when the task is
over. A fault of the runner's or of an interrupt still resets the chip.

**A cut.** Core 0 rings a doorbell, an interrupt from one core to the other that neither SOS nor the parts of the SDK it uses take. The handler
on core 1 looks where it came from:

- from the program: it leaves to the runner;
- from the runner: it does nothing. The runner looks at the stop flag before it goes back into the program, and in each of its waits.

The doorbell has the priority of the other interrupts, so it never cuts into one of them, nor into the pause for a flash write. The supervisor call is above it.
A cut comes 1 s after the stop, as now.

**Core 0 frees nothing until core 1 has said that the task is over.** If that doesn't come within 100 ms of the doorbell, something is wrong in the runner: core 0 resets
the core as today, and logs a warning.

## 4. What may be left behind

The reset cleared all of it. Now each has to be dealt with by name:

| Left behind | What it could do | What is done |
|---|---|---|
| A supervisor call that couldn't push its frame, still pending | it is taken after the fault as the runner's, and the program runs again | cleared in the fault handler (`SHCSR.SVCALLPENDED`), and a call from the runner counts only when `box_go()` is making it. *Seen in the experiment* |
| Floating point registers still to be saved | they are written into memory of the next owner | nothing new: `box_switch_init()` has them saved at once |
| An interrupt's floating point values in s0 to s15 | the program reads them | `FPCCR.CLRONRET`, new here. *Seen in the experiment on core 0; to be shown on core 1* |
| The fault's cause, whose bits stay set | the next fault is given the wrong cause, or isn't taken for the program's | `CFSR`, `HFSR` and `SFSR` are cleared after reading |
| Rounding and other settings in `FPSCR` | the runner works out floats with them | set to 0 on every way back |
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
| `core/core1_box.c` | `box_go()` says how it came back; the common way out; the doorbell's handler; `CLRONRET`; a call from the runner has to be expected |
| `core/fault.c` | the contained fault of a program leaves instead of waiting. The rule in `fault_rule.h` stays |
| `core/core1.c` | no `hold()` in `core1_end()` for native programs; a cut rings and waits; the fault is collected when the task is over |
| `native/run_core1.c` | two more ends: faulted, cut |
| `core/flashop.c` | nothing. Its case for a core that waits in the fault handler stays for scripts |

**Scripts** use the same switch, and have a tick that enters their code. They keep the reset at first and follow in a second pull request. Until they do, the end of a script would
end a program beside it (step 3 of the overview). Python goes with Lua. Card jobs have no box and aren't reset today.

**Core 1 stays up** between programs, as between scripts and card jobs, until it is parked after 30 s. A start then doesn't have to launch it.

**Cost, estimated:** under 1 KB of flash and 32 bytes of RAM. No time while a program runs.

## 6. Tests

**In QEMU,** with the experiment's frame around `core1_box.c` and the fault handler's new part. It has no doorbell, so the test sets another interrupt pending.

- Each way to end, and after each a well-behaved program that checks what it finds: registers, floating point, its results.
- Faults: a write outside, running data, a full stack, a call with a bad stack pointer, a stack where only half of a floating point frame fits, the Non-secure state.
- A cut at any place: the interrupt comes after 1, 2, 3 ... instructions of a program that computes, calls and faults, and once inside the runner.
- 1,000 ends in a row, mixed. The main stack pointer is the same after each.
- **Each repair of §4 taken out once,** to see a test fail. A test that passes without its repair proves nothing.

**Host tests** for the fault rule and for core 0's side of a cut.

**On dev-3,** test images, with a count of core 1's resets:

- every program of `sdk/tests/hostile`, each followed by `dirty`, which looks at its memory, and a new one that looks at its registers;
- 1,000 short programs that exit, fault and are stopped in turn, with 16 KB of memory each, while the card is written and SSH is used;
- a flash write (a setting is changed) while a program faults, and while one is cut;
- then a script, a card job and the compiler, as today;
- free memory before and after, and the time of a start and an end against main.

The run of 1,000 takes a few minutes. No soak.

## 7. Go or stop

**Go,** when on dev-3 all of §6 ends as it should with **no reset of core 1**, the board doesn't restart, no memory is missing, and a program alone isn't slower than on main.

**Stop,** when an end needs the reset and nobody can say why. "It happens rarely" is a reason to stop: with several programs it would end the others without a trace.

## 8. Questions

1. **Scripts in a second pull request of this step?** *Recommended.* They need the same, but their tick makes them harder, and native programs show first whether it works.
2. **The QEMU tests in the repository,** as part of `just pr-ready` when the switch or the fault handler changes? *Recommended.* They found what the board only answered with
   a restart. Not in CI until it is known whether its QEMU is new enough.

## 9. Not verified

- That the way back from the fault handler works with SOS's own handler and its stack. The experiment had one of its own.
- That leaving after a fault from the Non-secure state works on core 1. On core 0 it did, in the experiment.
- That the doorbell's interrupt is free in every image, and its time.
- The costs in §5.
