# A boxed call on core 0: design note

Status (2026-12-28): **a design, nothing of it is built.** It is step 2 of [multitasking.md](multitasking.md) (§4 there),
which the user agreed to. §9 has the questions that are left. A prototype holds in QEMU and on dev-3 (§7), outside SOS.

## 1. What it is for

The web server's request parser (`httpd/http_req.c`) reads bytes that anyone on the network can send, with all of core 0's
rights. In a boxed call it has none: it can write its request and its stack, and nothing else. A bug in it then costs one
request, not the board. The parser is small and fuzzed, and no such bug is known: it is first because it proves the mechanism.

| It stops | It doesn't stop |
|---|---|
| a function that was taken over from reaching keys, other connections, the hardware | a wrong answer within the rules of §5: another path than was asked for, which then passes every check a path passes |
| a crash or an endless loop from taking the board down | the time until the limit: about 50 ms for each such request |
| | reading the image: the box can read all of it, so nothing secret may be in it |

**Not in it:** zlib (step 2b), certificates, SSH, and anything that needs the heap or calls back into SOS.

## 2. The call

```c
typedef enum { BOXCALL_OK, BOXCALL_FAULT, BOXCALL_TIMEOUT, BOXCALL_BAD } boxcall_end_t;

// Core 0, thread mode, not nested. fn sees the image, its stack, `rw` and `ro`.
boxcall_result_t boxcall(boxcall_fn_t fn, core1_span_t rw, core1_span_t ro, uint32_t a, uint32_t b, uint32_t c);
```

1. Core 0 writes the function's first frame on the box's stack and loads the box's MPU table.
2. A supervisor call enters the function: unprivileged, on the process stack, every register cleared.
3. It ends by a supervisor call of its own, a fault, or the time limit. Each is an exception, whose handler
   returns to where core 0 went in, whatever state the function or its stack is in.
4. Core 0 puts `memguard.c`'s table and its floating point settings back, and looks at how it ended.

Host tests get a `boxcall()` that calls the function directly, so the server's tests stay as they are.

## 3. The memory

| Region | Unprivileged code | Privileged code: interrupts during the call |
|---|---|---|
| the image in flash | read, run | read, run |
| the box's stack, 2 KB, one for all boxed calls | read, write | read, write |
| `rw`: the request (`http_req_t`) | read, write | read, write |
| `ro`: the server's chunk, the bytes that came in | read | read |
| the vector table | nothing | read |
| the code in RAM | nothing | read, run |

Six of eight regions. The last two are there for the interrupts, so that they still can't change code or vectors. What they lose
during a call is only `memguard.c`'s "data can't be run".

- **The parser needs nothing else.** In today's images it calls only `mem*` and `str*`, all in flash, and has no local array, so
  it doesn't read the stack guard. A later function that does needs a region for it. A check at link time is worth it only then.
- **32-byte edges.** The MPU has no finer step, and a table is refused, not rounded. The request and the chunk are
  allocated with room to align them: up to 62 bytes more each.
- **Peripherals** are in no region, so they fault. The coprocessors are not memory: see §4.

## 4. What it changes in SOS

**One switch for both cores.** `core1_box.c` has the same way in and out for programs on core 1. I propose to make it serve
both, with its state per core, and to add what it lacks: leaving a function that hasn't asked to end. Step 3 of the overview, ending
a program without a reset of core 1, needs the same thing. The Pico 2 W gets the file too, for core 0 only.

**The supervisor call's vector** is shared by the cores. Core 0 sets it at boot, and the handler goes by the core's number.

**The hard fault handler** (`fault.c`) gets one case ahead of the others: core 0, a boxed call running, and the fault taken from
thread mode on the process stack. It then ends the call. Everything else, an interrupt's fault during the call too, resets
the board with its record, as now. The rule goes to `fault_rule.h`, where host tests reach it.

**The time limit** is SysTick, which neither SOS nor the SDK uses. Each core has its own.

- It has the lowest priority, so it never cuts into another interrupt and always finds the function itself.
- It ticks every 5 ms and ends the call at the tenth tick. It counts ticks and not the clock: a long interrupt
  then counts once, and can't use up a good request's time.
- It runs only during a call.

**Settings of core 0.** Each closes a hole that a test showed (§7):

| Setting | When | Without it |
|---|---|---|
| Coprocessors 0, 4 and 7 for privileged code only (`CPACR`) | at boot | the function drives the GPIO pins, those of the card and the Wi-Fi chip too. The SDK opens them to all code |
| Floating point registers saved at once, not late (`FPCCR.LSPEN` off) | during a call | a late save to a bad address is the *interrupt's* fault: the board resets |
| `FPCCR.CLRONRET` | during a call | the function reads an interrupt's values in s0 to s15 |
| A pending supervisor call is cleared, and the way in is armed | on leaving | the function runs a second time, or the board resets |
| The Non-secure state has no memory | at boot | not tried without. Core 1's box does it |

`core1_box.c` already has the first two and the last. It has no `CLRONRET`, so a program on core 1 may see
floating point values of an interrupt there. That is to be tested, and it gets the setting with the shared switch.

## 5. The answer isn't trusted

`http_req_t` stays in the function's hands from piece to piece, so after a call anything may be in it.

- **No pointers in it.** `target` and `host` become offsets into `buf`. A pointer would have to be checked at each use.
- **`http_req_ok()`,** privileged, before core 0 reads anything else:
  - the state is one of the three, and the flags are 0 or 1, read as bytes;
  - refused: the status is one of the five that the parser gives;
  - done: both texts start and end inside `buf`. The target is printable ASCII without spaces, since a
    redirect copies it into a header. The host has no control characters.
- A bad answer is treated as a fault.

It is pure code of about 30 lines. The fuzzer gets a second target that fills the struct with random bytes.

## 6. When a call ends badly

- **The client** gets 400 and the connection closes, as for any request that can't be read.
- **The log** gets one line with the cause and the address, as for a program: at most one a minute, with a count, since a stranger
  can cause it at will.
- **`httpd`** shows the count beside its others.
- **Nothing is turned off.** The next request starts with a cleared request and the whole box.

A fault like this resets the board today, and is noticed. The log line and the count take that place.

## 7. What was tried

The prototype is on the local branch `boxcall-qemu` (`experiments/boxcall`), with `http_req.c`, `mpu.c` and `core1_regions.c` as they are. 35 cases,
most of them hostile, pass in QEMU, and in 20 rounds on dev-3, run from RAM without SOS.

**Two of the cases are new since the overview,** and both found something:

- **The late save.** The function uses floating point and puts its stack pointer where only half of a frame fits. The next interrupt that
  uses floating point then faults. Without the repair QEMU reported a fault in the interrupt, and the chip reset. The earlier
  runs couldn't show it: the test of `core1_box.c` ran first and had turned late saves off.
- **The GPIO coprocessor.** Without the repair the function read the pins on the chip. QEMU has no such coprocessor and can't show it.

| On dev-3 at 150 MHz, from RAM | Cycles | Time |
|---|---|---|
| An empty boxed call | 692 | 4.6 µs |
| A browser's request, boxed | 10,263 | 68 µs |

The parser took about 100 bytes of stack. Outside the box the same request took 9,793 cycles in the overview's run.

## 8. Steps and tests

| | What | Judged by |
|---|---|---|
| 1 | The switch for both cores, with leaving by force. No caller on core 0 yet | The QEMU tests, moved from the experiment. On the Plus 2 W the hostile programs and scripts that core 1's box has already |
| 2 | `boxcall()`, the fault rule, the time limit, core 0's settings; `crash box ...` in test builds | Host tests of the rule and the table. On both boards: each way to end badly, under Wi-Fi traffic, and the board goes on. An interrupt's fault during a call still resets it |
| 3 | The parser in the box, the offsets, `http_req_ok()` | Host tests and fuzzing. On both boards: pages load as before, a parser that faults on purpose (test builds) gives 400, and the time of a request before and after |

Each is a pull request of its own. The board runs take minutes, no soak.

**Cost, estimated:** 2.3 KB of RAM for good, up to 62 bytes for each request and for the chunk while they are in use, and 2 to 3 KB of flash.

## 9. Questions

1. **One switch for both cores (§4)?** *Recommended.* The other way is a file of its own for core 0: nothing on core 1 is touched
   now, but there are two copies of the hardest code, and step 3 of the overview would change core 1's anyway.
2. **A bad end gives 400 and a log line, and the server goes on (§6)?** *Recommended.* The other way is to stop the web server after
   a few: safer against someone who keeps trying, but it gives a stranger a way to turn it off.
3. **The QEMU tests in the repository,** run by hand and by `just pr-ready` when the switch changes, about 5 s? *Recommended.* Not in CI at
   first: whether its QEMU is new enough hasn't been looked at.

## 10. Not verified

- The call inside SOS: with the Wi-Fi driver's interrupts, code in flash, and the way back to `memguard.c`'s table.
- That SOS and its libraries run with the coprocessors closed to unprivileged code. All of core 0's code is privileged, so
  nothing should notice.
- The Pico 2 W: the prototype ran only on dev-3. It is the same chip.
- The sizes in §8.
