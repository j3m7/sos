# Two programs on core 1, taking turns when one waits

Status (2026-12-29): **a design, nothing of it is built.** Step 2 of [multitasking.md](multitasking.md), on the Plus 2 W only. Step 1, ending a program without a reset
of core 1 ([program-end.md](program-end.md)), is in main. §9 has questions for the user, §10 says what is not verified.

## 1. What it gives, and what not

Two native programs run at once. While one waits for a key, a file, the network or a time, the other has core 1.

- A mail reader stays open in one SSH session, and in another you use the IRC client, or compile.
- A scheduled `mail sync` runs beside an open mail reader. Today cron skips it.

**What stays as it is:**

- **A program that computes keeps core 1** until its next call. The other one waits, however long that is. A compiler calls often, a program that only calculates doesn't.
  The timer of step 3 ends this.
- **A script or a card job needs core 1 alone.** With a mail reader open, `lua` is refused as today, and so is `sd check`. A script beside programs is step 3.
- **One terminal shows one program.** A full-screen program can't be put aside with Ctrl-Z today, so two of them take two SSH sessions. A program without a full
  screen can run with `&`.
- No pipes between two programs, no `ps` and `kill` (step 4).

## 2. The runner becomes a small scheduler

**To `core1.c` it stays one task.** The kind `native` holds core 1 as long as any program runs, and its entry is a loop over two *places*. Scripts, card jobs and
parking keep working by the rules they have. A second program is put into the free place of the running task; `core1_start()` isn't called for it.

Only core 0 ends the task: once both places are empty it tells the loop to return. If the loop decided that by itself, it could
return just as core 0 fills a place.

**A place's life:**

| State | Core 1 | Next |
|---|---|---|
| empty | leaves it alone | core 0 puts a program there |
| clearing | clears its data memory, 64 KB at a time | loading |
| loading | waits: core 0 reads the file | ready |
| ready | goes into it when its turn comes | a call, a fault, the end |
| asks | waits for core 0's answer | ready |
| prints | waits for room in its output | ready |
| sleeps | waits for its time | ready |
| over | never touches it again | core 0 collects it: empty |

- **After every call the other place is looked at first,** also after one the runner answers itself, like the clock. So a program gives way at each call, not
  only when it has to wait.
- **Nothing to do:** core 1 sleeps until core 0 wakes it or the earliest sleeper's time comes. One alarm is enough.
- **One stack.** The waits are loops deep inside a call today (`print()`, `ask()`, `nap()`). Each becomes a state, so the runner never waits in the middle of
  one program's call, and one stack does for both.

**The switch itself** is small, because a program already stands still in `box_regs_t` at each call. What changes hands before going into the other one:

- the MPU's table (247 cycles, measured in multitasking.md §4.1);
- the bounds the fault handler goes by (`fault_contain()`), set by core 1 now, together with the table;
- which program the time counts for.

If the same program goes on, none of it is needed.

## 3. Ending one of the two

**A mark in each program's registers.** Today one variable says which program is to be cut off (`cut` in `core1_box.c`). With two, a second cut could overwrite the
first. So the mark moves into `box_regs_t`. The way in looks at it, and so does the doorbell's handler. Scripts use the same.

**One that isn't running.** Say B is to end while A computes. B's memory can't be freed until it is certain that the runner won't touch B again, and the runner can't say
so: A has the core. The doorbell answers it. Its handler finds one of three things:

| It finds | It does |
|---|---|
| B running | leaves B, as today |
| A running | the runner stands still in its call into A, so it isn't touching B. The handler marks B as over |
| the runner itself | nothing. The runner sees the mark before it touches B again |

For this the runner has to look at the places anew each time it comes back from a program, and keep no pointer to the other one across that.

**Then as in step 1:** its files and connections are closed, its memory is freed, its shell says why. The other program goes on.

**The stop rule for each.** How long a stop may be ignored (`core1_stoprule.h`) is counted per program: 1 s for native ones. A program that waits because the other one
computes hasn't ignored anything, but may be marked over all the same.

**The last resort** resets core 1 and so ends both. Each shell is told. It hasn't come on a board yet.

**A fault of the runner's own** resets the board, as today.

## 4. Core 0

`run_host.c` keeps almost 40 variables for *the* program. All of it becomes one structure for each, and with it:

| | Today | With two |
|---|---|---|
| Files | one table, 6 files | one each |
| Connections | one table, 2 connections | one each |
| Full screen (`taskscreen.c`) | one on the board | one for each program, in different sessions |
| The question at the terminal, standard input, the output's end | one | one each |
| The number by which a shell's job knows its program | one | the same kind, looked up in both places |
| Core 1's time for `time` | sampled, for one line | the runner adds up each program's own |

**Who asks** follows from the place, never from anything the program says.

**Fair turns.** In each pass of its loop core 0 serves one request of each program at most, and starts with a different one each time. That is enough for two: nobody waits for
more than one request of the other's. A budget by time, as multitasking.md §3 has it, comes with four programs, or earlier if a measurement asks for it.

**Measure first.** `load polls` has one row for all of `native`. The time for each kind of call is added to it: how many, average, longest. If one kind holds the loop too long, it is split up before
the second program comes.

**Memory:**

- **PSRAM.** A program gets 2 MB, or more if its file asks for it, as today. The compiler takes about 4.6 MB. The mail reader asks for 2.4 MB of heap, about 3 MB in all. Together 7.6 MB of the pool's
  8.4 MB, of which the file system had 0.25 MB on dev-3. **It fits, but barely,** and only while the free memory is in one piece.
- When there isn't enough: `native: not enough memory: 1.2 MB is free in one piece, it needs 2 MB`.
- **SRAM.** About 7 KB more for the second one's mailbox and output, and its connections' TLS state when it has any.

**Files.** The board has 16 open files, 12 of them for ordinary users. Two programs with 6 each could take all 12, and everybody else's file commands would then fail (question 3).

**Two programs on the same data** aren't new: cron and a shell can already work on one file. A file open for writing can't be opened for writing a second time, and the mail programs use that as their
lock ([mail-program.md](mail-program.md) §6).

## 5. What the user sees

- **Starting:** `native prog` as today. A third is refused: `core 1 has two programs already ('core1')`.
- **While the other one computes,** a new program can't begin. After 2 s its shell says so: `native: waiting for core 1: /home/alice/primes is computing`. Ctrl-C ends the wait.
- **Ctrl-C** stops the program of that shell and no other.
- **`core1`** lists both, numbered. `core1 stop` stops the only one; with two it asks for the number: `core1 stop 2`. Who may stop what doesn't change.
- **cron** starts a program when a place is free, and skips it otherwise, as now. A program that has just been stopped doesn't hold up the other place.
- **`user del`, `poweroff`, taking the card out:** each goes over both.
- **`health` and `load`:** core 1 is busy while either runs. Two programs that wait are no reason for a warning.

## 6. Safety between the two

What keeps a program from SOS keeps it from the other one:

- **Memory:** only its own two regions are open to it. The other's memory is as closed as core 0's.
- **Registers:** all are its own or cleared: the general ones, floating point, the flags, the stack limit. Step 1's test (`dirty`) looks at them after an end; here it has to run *between* two calls of the other.
- **Coprocessors** stay closed for both, so there is nothing to switch.
- **What can be seen:** how fast the other one runs, from its own waits. The two share the flash and PSRAM cache, so one can measure the other. This isn't defended against.

## 7. Steps

Each a pull request of its own, with a review:

| # | What | Judged by |
|---|---|---|
| 1 | The time for each kind of call in `load polls` | figures from dev-3, while someone types over SSH |
| 2 | Core 0's state as a structure, still with one program | no change to be seen, the same times |
| 3 | The runner's waits as states, the mark in the registers, still with one place | step 1's tests; one program is as fast as before |
| 4 | The second place: start, stop, `core1`, cron, screens | §8 |

2 and 3 change how things are built and nothing else, so a mistake in them shows before two programs can hide it.

## 8. Tests

**In QEMU,** with the real switch and fault handler: two programs that call, sleep, fault and are cut, with the ring at any instruction, above all while the *other* one runs. After each switch
every register is looked at. `run.sh repairs` gets the new rules.

**On the PC:** the order of turns, the states, and core 0's side with two programs, one ending while the other has a request open, a file open or a screen.

**On dev-3:**

- every hostile program beside a good one, which has to finish with the right result;
- 1,000 starts and ends in one place while a program in the other keeps checking its own memory;
- two full screens in two sessions; one ends, the other goes on;
- a mail sync from cron beside an open mail reader; a compile beside it;
- a program that computes for a minute beside one that is stopped: it is gone within 2 s;
- a program alone, timed against main. **Not slower than the runs differ,** or the step isn't done.

No soak without the user's word.

## 9. Questions

1. **May one user have both places?** Recommended: yes. Today one user can hold all of core 1. The price is that others then wait, until they or root look at `core1`.
2. **Two full screens at once, in two sessions?** Recommended: yes. Without it a mail reader and an IRC client can't be open together, which is what this step is for.
3. **Files:** two programs can use up what ordinary users have. Recommended: leave 6 each and see. The alternative is a larger table for the board, which costs memory all the time.
4. **A program with `&` or from cron while someone wants the place:** recommended: first come, first served, no priorities.

## 10. Not verified

- The time of a switch inside SOS, and what the shared cache costs when both run from PSRAM.
- That the compiler and the mail reader fit together on a board in use. The figures above are added up, not tried.
- How much SRAM two programs with TLS connections take.
- How long core 0's calls take, by kind (§7, 1).
