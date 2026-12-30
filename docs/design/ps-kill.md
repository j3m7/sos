# `ps` and `kill`

Status (2026-12-29): **a proposal, nothing of it is built.** §8 has the questions. It is the first part of step 4 of [multitasking.md](multitasking.md). Up to four programs, and pipes from
program to program, are the rest of that step and not in this note. Read for it: main at ee703350e.

## 1. What is missing

Two programs can run at once ([two-programs.md](two-programs.md)), and work goes on in the background, from cron and in other sessions. To see and stop it there are two ways, and
neither covers everything:

| | Shows | Stops |
|---|---|---|
| `core1` | what core 1 runs, for the whole board | `core1 stop [<n>]` |
| `jobs` | the background jobs of this shell | `kill %<n>`, for this shell only |

- **`core1 stop 2` means a place, not a program.** If the second program ends and another starts between looking and typing, the new one is stopped.
- **Nobody sees who uses the processor.** `core1` says how long a program has run, not how much it has computed. Only `time` knows, and only for its own line.
- **A long command on core 0 can't be seen from outside.** A `tar` or `mail sync` in the background of another session is in no list. "busy: tar is running in another shell" is all one learns.
- **`core1` says where something runs.** What a user wants to know is what runs.

## 2. What it looks like

```
alice$ ps
   ID USER   WHERE  STATE    AGE    CPU    MEMORY  WHAT
  104 alice  1      waits     12m   3.1s  2920 KB  /var/bin/pmail
  107 alice  2 %1   runs       3s   2.8s  4708 KB  /var/bin/cc
  109 bob    cron   runs       1s   0.2s     2 MB  -
alice$ kill 107
stopping 107 /var/bin/cc
```

- **ID:** §3.
- **WHERE:** the shell's number as in `who` (0 is the console), with `%1` if it is job 1 there; `cron`; or `-` when its shell has gone.
- **STATE:** `runs`, `waits`, `asks` (for a line from the person) or `stopping`. `waits` is what the program's runner says about it, so a program that waits in a loop of its own `runs`. After Ctrl-Z a program computes on until it needs the terminal: only its shell's job stands still.
  `ps` shows what the program does, `jobs` that the job is stopped.
- **CPU:** time on core 1 (§5).
- **WHAT:** the path, and a script's arguments. `-` for another user's (§4).

The table fits 80 columns with short names, and each column is as wide as its longest entry (a user's name has 16 characters at most). WHAT comes last and is cut to the terminal's width. In a pipe it isn't cut, so `ps | grep cc` works.

**`kill <id> ...`** asks each to end, as Ctrl-C does. There are no signals and no `-9`: SOS takes a program out by itself if it hasn't ended after 1 s, so the stronger form has nothing to add. An option is refused with
that explanation. `kill` returns at once, and the program's own shell says that it was stopped, as now.

**`kill %<n>`** stays as it is, for this shell's jobs.

**`jobs`** shows the ID as well, so both lists can be matched.

## 3. The number

- **One count for the whole board,** from 100 to 9999 and then again from 100, leaving out those in use. A number comes back after 9,900 starts at the earliest, unless the board restarts.
- **From 100, because of `kill 2`.** The `%` may be left out today, and a job's number is at most 4. So a number below 100 is a job of this shell, and the rest are IDs. Neither can be taken for the other.
- **It is given at the start** by `core1.c`, for whatever runs there: a program, a script or a card job. A program's `gen`, by which its shell's job finds it, stays what it is: that one must never repeat while a job may still have it.
- **It isn't a right.** Whoever knows a number can do no more with it than without.

## 4. Who may see and stop what

As `core1` has it today ([permissions.md](permissions.md) §8), by the same function, `script_may_control()`:

| | Its user | Root | Others |
|---|---|---|---|
| ID, user, where, state, age, time, memory | yes | yes | yes |
| Path and arguments | yes | yes | no: `-` |
| Stop it | yes, from any session | yes | no: "109 was started by bob: only they and root may stop it" |

- **State, time and memory are new for others.** They say how busy the board is and whose program it is, which one needs to know when one's own is refused for lack of room. They also tell a little about what the
  other one does: that a program just had a key, say. On a board that people share knowingly this seems right (§8, 2).
- **A card job** may refuse, as `sd format` does.
- **`sudo`.** [sudo.md](sudo.md) refuses `kill` as something of the session's own. That stays right for `%<n>`, but `sudo kill 109` is root's to do, as `sudo logout <n>` is.
- **In scripts, cron and `watch`** `kill %<n>` is refused. An ID has nothing to do with the session, so `kill <id>` and `ps` work there. `watch ps` is then a simple `top`.

## 5. The time

**A program:** core 1's loop takes the time at both ends of each turn already, to keep the turns fair (`had`). That figure can't be shown: it is moved when a program starts or has waited for long. A second one beside it, only
ever added to, costs one addition a turn. It counts the runner's work for the program too, and not its waits.

**A script or card job** has no turns. The sampler behind `load` looks every 10 ms whether core 1 is busy (`meter_core1_sample()`), and counts it for the line with `time`. The same sample is added up for the task as well. That is coarser, and enough
for a list.

**Core 0's work for a program isn't in it.** A program that only copies files has little time here and keeps the board busy all the same. `time` shows both. A column for core 0 needs a meter for every program: later, if missed.

## 6. How it is built

- **One list.** Core 1's kinds each print their own text today (`.show`, `.stop`, `.stop_nth` in `core1_kind_t`). Instead each fills in one structure per thing that runs: number, user, shell, state, times, memory, what. `ps` alone prints, and decides
  what is hidden, in one place. `kill` looks a number up in the same list and calls the kind's stop.
- **Both boards.** The Pico 2 W has no programs, but it has scripts and card jobs.
- **Nothing new on core 1** but the one addition.
- **Memory:** a number and a time for each place, and no table: under 50 bytes. Flash: 1 to 2 KB, estimated, less what goes.

**Background jobs on core 0 (step 3)** are in shells' tables, and each is stepped with its own shell's state swapped in. `ps` only reads those tables. To stop one from another shell, `kill` marks the entry, and the job's own shell acts on
the mark in its next pass, as if its user had typed `kill %<n>`. So no shell's code ever runs on another's state. Its notice and held output stay where they belong.

## 7. Steps

Each is a pull request of its own.

| # | What | Judged by |
|---|---|---|
| 1 | The number, the time and `ps`, for core 1 | Two programs, one waiting and one computing: states and times are right. Another user sees no path. A program alone is as fast as before |
| 2 | `kill <id>`, the ID in `jobs`; `core1` goes (§8, 1) | The number of a program that has ended stops nothing, also when another has its place. The tests that used `core1 stop` |
| 3 | Background jobs of core 0 in `ps`, and `kill` for them from any session of their user | A `tar` in one session, stopped from another; the first shows its notice, also when it is detached |

**Tests on the PC:** the count at its end and with numbers in use; every cell of §4's table; `kill 2`, `kill %2`, `kill 104`, `kill 104 107`, `kill -9 104`; a program that ends between `ps` and `kill`; the width of the table with long names.

**On dev-4:** `sdk/tests/two-board.py` and `ends-board.py` with `kill` in place of `core1 stop`, and start times against main.

## 8. Questions

1. **Does the `core1` command go?** *Recommended: yes, with step 2.* `ps` and `kill` do all it does. Two ways to say the same have to be explained and kept alike. What only test builds have (`core1 resets`, `core1 box`) stays there.
2. **May everybody see everybody's state, time and memory?** *Recommended: yes,* but not the path or arguments. Today others see that something runs, whose it is and for how long.
3. **Core 0's background jobs too (step 3)?** *Recommended: yes.* Without them `ps` leaves out what most often runs for long: `tar`, `fetch`, `mail sync`. Commands in the foreground stay out: they have Ctrl-C, and their session is in `who`.
4. **`kill 2` for job 2 without the `%`:** *recommended: it stays,* since IDs start at 100.

## 9. Left out

- **`top`:** `watch ps` first.
- **Signals, priorities, parents and children.** A program can't start another.
- **A real pause.** Ctrl-Z would have to take the program's turns away too. It keeps its place and memory either way.
- **Programs that list or stop others.** There is no call for it, and a later note on what programs may do (capabilities) has to come first.

## 10. Not verified

- That the sampled time of a script is close enough to be useful in a list.
- What Ctrl-Z does to a program (§2) is read from the code, not tried.
- The sizes in §6.
