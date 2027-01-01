# Two programs on core 1, taking turns

**Since 2026-12-29 up to four can run: §11.** The rest of this note is about two, as it was designed.

Status (2026-12-29): **being built: §7 says what is done.** Step 2 of [multitasking.md](multitasking.md), on the Plus 2 W only. Step 1, ending a program without a reset
of core 1 ([program-end.md](program-end.md)), is in main. An independent review of the first draft found errors in ending one of the two and in what there is once, and a second look found gaps in the repair. Both are worked in. §9 has the user's answers, §10 says what is not verified.

## 1. What it gives, and what not

Two native programs run at once. While one waits for a key, a file, the network or a time, the other has core 1. If both compute, each has half of it.

- A mail reader stays open in one SSH session, and in another you use the IRC client, or compile.
- A scheduled `mail sync` runs beside an open mail reader.

**What stays as it is:**

- **Two connections for the whole board** (`TLS_MAX_USER_CONNS`), whoever opens them: programs, `fetch`, `http` (since then root may open one more). The IRC client holds one all the time and a mail sync takes one while it runs. A
  third is refused, a scheduled sync's too. A connection needs 64 KB of free SRAM to start, so more than two isn't planned.
- **A script or a card job needs core 1 alone.** With a mail reader open, `lua` is refused as today, and so is `sd check`. A script beside programs is step 3.
- **One terminal shows one program.** A full-screen program can't be put aside with Ctrl-Z today, so two of them take two SSH sessions. A program without a full
  screen can run with `&`.
- No pipes between two programs, no `ps` and `kill` (step 4).

## 2. The runner takes turns

**To `core1.c` it stays one task.** The places' kind (`places_kind`, core1_places.c) holds core 1 as long as any program runs, and has two *places* for programs. Scripts, card jobs and parking
keep the rules they have. A second program is put into the free place of the running task; `core1_start()` isn't called for it.

**Each place has a small stack for the runner,** 2 KB, at the bottom of core 1's (12 KB in all since 2026-12-30, 36 before). The code that serves a program's calls (`run_core1.c`) keeps its shape, with its waits as
loops. A wait hands over to the other place instead of putting core 1 to sleep. (The first draft turned every wait into a state; this is less new code for the same.)

- **What the hand-over saves:** r4 to r11, lr, s16 to s31, the stack pointer and its limit. The limit is lifted first, then the pointer moves, then the new limit is set: an interrupt in between would fault otherwise.
- **The loop that started the task stays on core 1's own stack:** it gives the turns, so a hand-over goes through it. Only it returns to `core1.c`, with the limit core 1 got at its launch. The two small stacks are for the places.
- **How deep they get** is measured for each by itself: `core1_stack_use()` gives the loop's part and the deepest place's (`mem` shows both).

**When a program gives way:** at a call that has to wait; when the other one begins, is to end, or gets what it waited for; and after 10 ms, if the other one has something to do. Not at each call. Core 0 rings for what it has
(`core1_place_news()`), and core 1's own timer rings the same bell for the end of a sleep and of the 10 ms, so a program that never makes a call is taken out as well (step 6). While the other place is empty, or waits for core 0,
the timer is off: a program alone loses nothing.

**Its part for each.** "At once" has two limits, or a program that sleeps for a microsecond again and again would take all of core 1 (found in the review of step 6):

- One that was given core 1 keeps it for 0.1 ms at least before the other's wait can end its turn.
- The time each has had is counted. (At first one that was 10 ms ahead came back only when the other had caught up; §11 has the order that replaced this.) A new program begins even with the other, and one that waited for long is owed 20 ms at most.

**A program needs room on its stack** for what the chip puts there when it is taken out: 104 bytes. One that has less left at that moment ends with "stack overflow". A ring could do that before too, but now it can happen at any time while another
program runs.

**Nothing to do:** when both places wait, and only then, core 1 sleeps, until core 0 wakes it or the earliest sleeper's time comes. That idle wait alone owns the tick and its alarm. Today `nap()` turns them on and off for its program, and with
two the end of one nap would take the other's alarm away.

**Before going into a program,** if the last one was the other:

- the MPU's table (247 cycles, measured in multitasking.md §4.1);
- the bounds the fault handler goes by (`fault_contain()`), set by core 1 now, together with the table;
- which program the time counts for.

**What there is once today** and has to be there for each program:

| | Where |
|---|---|
| The stop flag. Every wait on core 1 obeys it, so a Ctrl-C would stop both | `core1_task.stop` |
| "Is it over?", which `run_host.c` asks as `core1_running()` | its files, its end, its shell's job, its screen |
| How long it has ignored a stop, whether it was rung for, and why | `core1.c` |
| Memory: the block and the arena. Core 1's runner gives out one, and only while it is idle | `core1.c` |
| The MPU's table | `core1.c` |
| The heartbeat: what it waits for, and its progress. With one, a program that waits would make the other's computing count as idle | `core1_pulse` |
| The time on core 1, for `time`: the runner says whose it is, and the sampler counts it for that line | `meter.c` |

For native programs all of these move to the place. `core1_stop()` still means the whole task, and marks both: the commands that wipe the board need that. They call nothing but
`core1_poll()` while they wait, so the stop rule, the ring and the end of the task have to run from there, not from `native_poll()`.

**The end of the task.** Only core 0 ends it, once both places are empty. From then until core 1 has returned and core 0 has collected it, the task is *ending*, and so it is after a stop
for all of it. A new program waits for that, a moment, and isn't put into a place nobody looks at any more.

## 3. Ending one of the two

**The bell only says "look".** Today the doorbell's handler decides itself whether the program is to be left. With two programs and one bell that goes wrong: a ring for B that comes while the runner is about to
go into A would be used up, and nobody would look at B again. So:

- Core 0 writes a mark in the place, and rings. The mark lies outside what the start of a program fills in, which would wipe it.
- If a program runs, the handler saves it where it stands, as at a call, and goes back to the runner. It decides nothing.
- If the runner runs, the ring is counted. The runner reads the count first and then the marks. The way into a program compares the count with the one read, and turns back if there was a ring since.
- After a ring the runner hands over to a place that is marked. That place's own stack leaves whatever wait it stands in, and says that its program is over. Every wait looks at its own place's mark and stop flag.
- A stop rings too when the other place is taken: a program that waits would see its flag only in its next turn, and the other may compute for long.
- The other program goes on exactly where it was.

**Only a place's own stack says that its program is over,** as the last thing it does, and touches nothing of it afterwards. So core 0 can free the memory. Nobody else can say it: the other stack could be used for a new program while the old one's
loop still stands on it. Before it says so, it takes its protection table out of the MPU: what was the program's code is read-only for the runner as well, and may be the next program's data. This works too while the other program computes. A start clears its own place's mark and never the bell.

**"Interrupted" isn't a call.** `box_go()` gets one more answer for it. Whoever gets it goes back into the program untouched: no look at its registers as if it had asked for something, and no answer written into them. That
goes for the start-up routine that fixes a program's addresses, and for **scripts**: they use the same bell, and `core1_user.c` ends a script today at any answer it doesn't know. A script goes on unless it is marked.

**What is new in it:** a program is interrupted at any instruction and goes on later. Its registers are complete then: the hardware has put one half on its stack, floating point included, and the way back to the
runner saves the other. Step 3's timer needs the same.

**Then as in step 1:** its files and connections are closed, its memory is freed at once, also while the other one runs, and its shell says why.

**The stop rule for each.** How long a stop may be ignored (`core1_stoprule.h`) is counted per program: 1 s for native ones. The wait for the bell's effect ends with *that* program. Were it to wait for
the whole task as today, core 1 would be reset 100 ms after every clean cut.

**The last resort** resets core 1 and so ends both. Each shell is told. It hasn't come on a board yet.

**A fault of the runner's own** resets the board, as today.

## 4. Core 0

`run_host.c` kept almost 40 variables for *the* program. All of it is one structure for each now (step 2), and with it:

| | Today | With two |
|---|---|---|
| Files | one table, 6 files | one each |
| Connections | one table, 2 connections | one each, but 2 open on the whole board (§1) |
| Full screen (`taskscreen.c`) | one on the board | one for each program, in different sessions |
| The question at the terminal, standard input, the output's end | one | one each |
| The number by which a shell's job knows its program | one | the same kind, looked up in both places |
| Core 1's time for `time` | sampled, for one line | sampled as before, for the line the runner names |

**Who asks** follows from the place, never from anything the program says.

**Was still shared after step 2,** found in its review, and is settled in step 4:

- **A question belongs to a shell and a function, not to a job.** Two programs started with `&` from one shell can both wait for a line. When one ends, `shell_question_drop()` drops the other's
  question too, and that program is then stopped as if its shell had gone. The question is looked up by its job as well now (`shell_question_drop_by()`).
- **The one full screen has no owner.** A program that ends unseen forgets the screen, also when it is the other's; while one has it, the other's read of its input gets `EBUSY`, its wait on connections
  looks at the other's keys, and its request to open a screen waits without an answer. `run_host.c` asks whether *this* program has the screen (`taskscreen_is_open(job)`), and each may have
  one, in two sessions.
- `core1` showed the age of the task and not the program's: done in step 3.

**Fair turns.** In each pass of its loop core 0 serves one request of each program at most, and starts with a different one each time. That is enough for two: nobody waits for
more than one request of the other's. A budget by time, as multitasking.md §3 has it, comes with four programs, or earlier if a measurement asks for it.

**Measure first.** `load polls` has one row for all of `native`. The time for each kind of call is added to it: how many, average, longest. If one kind holds the loop too long, it is split up before
the second program comes.

Measured on dev-3 on 2026-12-29 (at 150 MHz, encrypted card, a program that makes every call about files, someone typing over SSH):

| Call | Average | Longest |
|---|---|---|
| `rename` onto a file that is there | about 200 ms | 219 ms |
| `unlink` of a file of 2 MB | one call | 181 ms |
| `mkdir` | 74 ms | 84 ms |
| `fsync` | 70 ms | 86 ms |
| `write` of 4 KB | 6 ms | 84 ms, when it commits what came before |
| `read` of 4 KB | 4 ms | 11 ms |
| others about files | under 6 ms | 18 ms; `open` once 42 ms, in the compiler |

These are with the card's encryption in a fixed place in flash (code-placement.md); in an unlucky build they took two to three times as long. At 218 MHz the longest was 166 to 200 ms. While the compiler runs, a typed character waits 27 to 30 ms, as with nothing
running (22 to 25 ms); under the program that does nothing but these calls, one in ten waits 115 ms or more.

**Nothing is split up before the second program.** With one request of each program in a pass, the worst pass gets longer only when both make one of the long calls at once, and programs seldom do. To cut a commit of ext4 into steps is a large
change to the file system, for the four programs' step if it is needed then. Connections and the mail reader's screens aren't measured yet: that is owed before the second program with a connection.

**Memory:**

- **PSRAM.** The pool is a little under 8 MiB. When this was written a program got what its file asked for, or 2 MiB if it didn't say, the compiler took about 4.6 MB, the mail program 1.4 MB and the IRC client 180 KB. (Since 2027-01-01: a heap of 1 MB if it doesn't say; the compiler takes 1.9 MB with its code, mail 1.2.)
  With what the file system holds, that is close to all there is. **It may fit, and may not:** the free memory also has to be in one piece. It is tried on dev-3 before anyone relies on it.
- When there isn't enough: `native: cc: not enough memory: 1.2 MB is free in one piece, it needs 4.6 MB (native -m <size> asks for less)`.
- **SRAM.** About 7 KB more for the second one's mailbox and output, a few KB for its table of files and its arguments, and what its connection takes when it has one.

**Files.** The board has 16 open files, 12 of them for ordinary users. Two programs with 6 each could take all 12, and everybody else's file commands would then fail. It stays so for now (§9).

**Two programs on the same data** aren't new: cron and a shell can already work on one file. A file open for writing can't be opened for writing a second time, and the mail programs use that as their
lock ([mail-program.md](mail-program.md) §6).

## 5. What the user sees

- **Starting:** `native prog` as today. A third is refused: `core 1 has two programs already ('core1')`.
- **While the other one computes,** a new program begins all the same, and both have half of core 1 as long as both compute.
- **Ctrl-C** stops the program of that shell and no other.
- **`core1`** lists both, numbered. `core1 stop` stops the only one; with two it asks for the number: `core1 stop 2`. Who may stop what doesn't change.
- **cron** starts a program when a place is free, and skips it otherwise. While a program that was stopped hasn't ended yet, which takes a second or two, cron waits for it even
  if the other place is free: its memory may be what the next one needs. A scheduled program can take the memory a compile needs.
- **`user del`, `poweroff`, taking the card out:** each goes over both.
- **`health` and `load`:** core 1 is busy while either runs. Two programs that wait are no reason for a warning.

## 6. Safety between the two

What keeps a program from SOS keeps it from the other one:

- **Memory:** only its own two regions are open to it. The other's memory is as closed as core 0's.
- **Registers:** all are its own or cleared: the general ones, floating point, the flags, the stack limit. Step 1's test (`dirty`) looks at them after an end; here it has to run *between* two calls of the other.
- **Coprocessors** stay closed for both, so there is nothing to switch. (Since 2026-12-31 the one for doubles is open to programs, and its state is switched: scripts-beside-programs.md §4.)
- **What can be seen:** how fast the other one runs, from its own waits. The two share the flash and PSRAM cache, so one can measure the other. This isn't defended against.

## 7. Steps

Each a pull request of its own, with a review:

| # | What | Judged by |
|---|---|---|
| 1, done | The time for each kind of call in `load polls` | figures from dev-3, while someone types over SSH |
| 2, done | Core 0's side as a structure for each program, and one place each where it asks for a program's end and for its stop. Still one program. (Its memory and its table stay with `core1.c` until 3, where the places come) | no change to be seen, the same times |
| 3, done | The runner's stacks and turns, the bell that only says "look". SOS still starts one program; QEMU's and the PC's tests run two | step 1's tests on the board; two programs in QEMU; one is as fast as before |
| 4, done | The second program, without a full screen of its own beside another's: start, stop, `core1`, `&` | §8, without screens (`sdk/tests/two-board.py`) |
| 5, done | Two full screens; cron | the rest of §8 |
| 6, in this change | Core 0 rings when it has something for a program that waits, and the alarm when a sleep ends: that one has its turn at once (§9, 5). And the alarm after 10 ms, for two that both compute: planned for step 3 of [multitasking.md](multitasking.md), but one that begins needs it, or a program that computes would keep it out | a key is answered while the other one computes; how much slower that one gets |

In 2 and 3 nothing changes for the user, so a mistake in them shows before two programs can hide it.

## 8. Tests

**In QEMU,** with the real switch and fault handler: two programs that call, sleep, fault and are cut, with the ring at any instruction: in the runner, on the way in, in the marked program and in the other one, which has to
go on with every register as it was. `run.sh repairs` gets the new rules.

**On the PC:** the order of turns, the states, and core 0's side with two programs, one ending while the other has a request open, a file open or a screen; a start while the task is ending.

**On dev-3:**

- every hostile program beside a good one, which has to finish with the right result;
- 1,000 starts and ends in one place while a program in the other keeps checking its own memory;
- two full screens in two sessions; one ends, the other goes on;
- a mail sync from cron beside an open mail reader; a compile beside it, if the memory is enough;
- a program that computes for a minute beside one that is stopped: it is gone within 2 s;
- a program alone, timed against main. **Not slower than the runs differ,** or the step isn't done.

No soak without the user's word.

## 9. Answers (the user, 2026-12-29)

All as recommended:

1. **One user may have both places.** Others then wait, until they or root look at `core1`.
2. **Two full screens at once,** in two sessions.
3. **6 open files for each program,** though two can use up the 12 of ordinary users. A larger table would cost memory all the time.
4. **First come, first served,** no priorities, also for `&` and cron.
5. **What core 0 has for a waiting program may interrupt one that computes,** as a sixth pull request after the other five. With §3 a ring can do that at any time. Core 0 rings for an answer, a key, room for the output, a piece
   of the file. The waiting program has its turn at once, while a calculation in the other place stands still for a moment. A sleep that ends isn't core 0's doing, so for that the alarm has to interrupt too. Then only
   two programs that *both* compute need step 3's timer. (It came with this pull request after all: §7.) The price: a program is interrupted more often, and how much that slows it is measured.

## 10. Not verified

- The time of a switch inside SOS, and what the shared cache costs when both run from PSRAM.
- That the compiler and the mail reader fit together on a board in use.
- That 2 KB is enough for each of the runner's stacks, with an interrupt on top. It is measured, in step 3.
- How much SRAM two programs with TLS connections take.
- How long core 0's calls take, by kind (§7, 1).

## 11. Up to four (2026-12-29)

The number is `CORE1_PLACES` (`src/core/core1_places.h`). Stops, the end of the task and `run_host.c` already went over all places. The turns needed a new order.

**Whose turn is next** (`next()` in `core1_turns.c`). Going around the places in order, as with two, isn't fair with three: one that wakes every few milliseconds beside two that compute left one of those with 2 % of the
core, as the turn always went on to the other, which gave it back at once. A first repair kept the turn for the one that had it, and failed for a program that works in bursts (both found in review, with QEMU). Now the
order goes by the time each has had (`had`):

- Of those that compute, the one that has had least is next. It gives way once it is half a turn's length ahead of another, which makes turns of 10 ms. So those that compute have equal parts, however the others work and wait.
- One whose wait is over comes before them. It counts as one that computes as soon as it is taken out of its work, so long work after short waits gains nothing. Of several such, the one that had its last turn longest ago.
- After the turn of one that waits again, one that computes has a moment (0.1 ms). Beside others that compute, one that wakes has its turn after about 0.15 ms, 0.3 ms at most; 0.4 ms when a second one wakes as often, 0.6 ms with a third (QEMU).
- A new program begins even with the one that has had most. One that is started again at once, over and over, therefore gets more than its part (also with the order before): core 0 needs milliseconds for a start, which keeps that small.
- The debt of §2 is gone: with this order it changed nothing.
- One that waited for long may be 20 ms behind at most: it can't save up time. One that computes keeps all it is short of.

**Cost, measured on dev-4.** The first five rows are from before the order above and the faster flash mode, the others from the image with both:

| | |
|---|---|
| Fixed RAM | 1 KB for each place |
| SRAM for each program that runs | 10 KB, its screen, files and connections not counted |
| Computing beside two, three that wait | 2 % slower, for each number |
| Computing beside three that compute | 4.1 times as long |
| A typed character in a shell, beside none to four that only make calls about files | 27 to 33 ms in the middle, 234 ms at most |
| Computing beside one that waits; that sleeps 50 us at a time; that computes | 0.2 %; 37 %; 102 % slower |
| Two that compute beside one that wakes about every millisecond | 10.3 s and 10.4 s: equal parts |
| A key in a full screen, alone and beside one that computes | 15 ms in the middle for both, 88 and 29 ms at most |
| The mail reader, a mail sync, Tetris and the compiler, two connections, four shells | all four end well; 49 KB of SRAM in one piece left meanwhile, 0.3 MB of PSRAM |

**What sets the limit in practice** isn't the number of places:

- **PSRAM:** about 8 MB in one piece. A program whose file doesn't say what heap it needs took 2 MB when this was written, so three of those fitted. Since 2027-01-01 it has a heap of 1 MB, and four fit (*board*).
- **Connections:** two for the whole board, as before.
- **Files:** 6 for each program and 12 for all ordinary users, as before (§9, 3).

A budget by time for core 0's turns (§4) wasn't needed: the figures above are with one request of each program in a pass.
