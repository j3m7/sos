# `ps` and `kill`

Status (2026-12-29): **decided; steps 1 (`ps`) and 2 (`kill`) are built, step 3 isn't.** An independent review is worked in. §8 has the decisions. It is the first part of step 4 of [multitasking.md](multitasking.md). Up to four programs, and pipes from
program to program, are the rest of that step and not in this note. Read for it: main at ee703350e.

## 1. What is missing

Several programs can run at once ([two-programs.md](two-programs.md)), and work goes on in the background, from cron and in other sessions. To see and stop it there are two ways, and
neither covers everything:

| | Shows | Stops |
|---|---|---|
| `core1` | what core 1 runs, for the whole board | `core1 stop [<n>]` |
| `jobs` | the background jobs of this shell | `kill %<n>`, for this shell only |

- **`core1 stop 2` meant a place, not a program.** If the second program ends and another starts between looking and typing, the new one is stopped.
- **Nobody sees who uses the processor.** `core1` says how long a program has run, not how much it has computed. Only `time` knows, and only for its own line.
- **A long command on core 0 can't be seen from outside.** A `tar` in the background of another session is in no list. "busy: tar is running in another shell" is all one learns.
- **`core1` says where something runs.** What a user wants to know is what runs.

## 2. What it looks like

```
alice$ ps
   ID USER   WHERE  STATE    AGE    CPU    MEMORY  WHAT
  104 alice  1      waits     12m   3.1s  2920 KB  /var/bin/mail
  107 alice  2 %1   runs       3s   2.8s  4708 KB  /var/bin/cc
  109 bob    cron   runs       1s   0.2s     2 MB  report.lua
alice$ kill 107
stopping 107 /var/bin/cc
```

- **ID:** §3.
- **WHERE:** the shell as `who` names it (0 is the console, `d1` a detached one), with `%1` if it is job 1 there; `cron`, also for a Lua task of its own; `-` for what has no shell: `lua -b`, the script at boot, or a program whose shell has gone.
- **STATE:** `runs`, `waits`, `asks` (for a line from the person), `stopping`, or `ends`: it is over, but holds its place and memory until its shell has taken the last output; for a job of core 0 (step 3) `stopped` and `paused` as in `jobs`. A job that is done isn't listed. `waits` is what the program's runner says about it, so a program that waits in a loop of its own `runs`. After Ctrl-Z a program computes on until it needs the terminal: only its shell's job stands still.
  `ps` shows what the program does, `jobs` that the job is stopped.
- **CPU:** time on core 1 (§5).
- **WHAT:** the path (its first 95 bytes), and a script's arguments; as somebody else's words show anywhere (`termtext_line()`): a line break as a space, a control or an invisible character as `.`. Of another user's only the name (§4).

The table fits 80 columns with short names, and each column is as wide as its longest entry (a user's name has 16 characters at most). WHAT comes last and is cut to the terminal's width. In a pipe it isn't cut, so `ps | grep cc` works.

**`kill <id> ...`** asks each to end, as Ctrl-C does. There are no signals and no `-9`: SOS takes a program out by itself if it hasn't ended after 1 s, so the stronger form has nothing to add. An option is refused with
that explanation. `kill` returns at once, and the program's own shell says that it was stopped, as now. If its job is stopped by Ctrl-Z, that shell says so only at `fg` or `bg`.

**`kill %<n>`** stays, for this shell's jobs only. **The `%` is needed from step 2 on:** a plain number is always an ID, as on Linux. `kill 2` stops nothing and says so: "no program 2; for job 2 of this shell: kill %2". A job of another shell is stopped by its ID. `fg` and `bg` take
only jobs, so the `%` stays optional there.

**`jobs`** shows the ID as well, as `(ID 107)` behind the line, so both lists can be matched.

## 3. The number

- **One count for the whole board,** from 100 upwards since the start of the board, in 32 bits. It never comes round, so a number is never used twice, and nothing has to look for a free one. A board that starts something every minute is at 10,000 after a week.
- **From 100, because of old habit.** `kill 2` has meant job 2 until now, and a job's number has one digit. As no ID is below 100, typing it from habit can't stop somebody's program.
- **A small module of its own counts.** `core1.c` can't: the second program doesn't pass through it (`core1_place_start()`), and step 3's jobs never touch core 1. All three ask the module. A program's `gen`, by which its shell's job finds it, is the same number. Scripts and card jobs get theirs from `core1.c`.
- **One row for each program,** also when several are in one line, as pipes between programs will make it. A job whose line is running a program or script isn't listed beside it: the row says `%1`. `kill <id>` ends that one only, and its line goes on as after `core1 stop` today: what
  reads from it gets the end of its input. `kill %<n>` ends the whole line.
- **It isn't a right.** Whoever knows a number can do no more with it than without.

## 4. Who may see and stop what

By `script_may_control()` ([permissions.md](permissions.md) §8), but for the name, which is everybody's (§8, 5):

| | Its user | Root | Others |
|---|---|---|---|
| ID, user, where, state, age, time, memory | yes | yes | yes |
| Name: the last part of the path, `lua -e`, `sd check`, `unpacking (gunzip)` | yes | yes | yes |
| Path, arguments, code, how far a card job is | yes | yes | no |
| Stop it | yes, from any session | yes | no: "109 was started by bob: only they and root may stop it" |

- **State, processor time and memory are new for others.** They say how busy the board is and whose program it is, which one needs to know when one's own is refused for lack of room. They also tell a little about what the
  other one does: that a program just had a key, say. On a board that people share knowingly this seems right (§8, 2).
- **The name** is a part of the text that each kind marks itself (`core1_row_name()`). A kind that marks none shows `-`, so nothing is shown by mistake. So does a path whose directories fill the 95 bytes that are kept.
- **`health`** is open to everybody and names what runs alone on core 1, and what crashed there. It has the name only, too.
- **A card job** may refuse, as `sd format` does. It asks for root by itself today (`card_job.c`), with the same result; it goes through the same function then.
- **A command line is more than a path** (step 3): it may hold a password. The user sees their own lines whole, root only the first word of others'.
- **`sudo`.** [sudo.md](sudo.md) refuses `kill` as something of the session's own. That stays right for `%<n>`, but `sudo kill 109` is root's to do, as `sudo logout <n>` is. A job that runs under `sudo` counts as root's.
- **In scripts, cron and `watch`** `kill %<n>` is refused. An ID has nothing to do with the session, so `kill <id>` and `ps` have to work there. Today
  the shell refuses `kill` by its name (`SHELL_SCREEN`), before it sees the number: the check now looks at the word after it too. `watch ps` is then a simple `top`.

## 5. The time

**A program:** core 1's loop takes the time at both ends of each turn already, to keep the turns fair (`had`). That figure can't be shown: it is moved when a program starts or has waited for long. A second one beside it, only
ever added to, costs one addition a turn. It counts the runner's work for the program too, and not its waits.

A program that runs alone and only computes has one turn without an end, so its sum would stand still. Core 0 therefore adds the turn that is going on, and reads again if core 1 has changed turns meanwhile. (`load`'s sampler won't do for programs: it looks
every 10 ms, just as long as a turn, and could always meet the same one of two.)

**A script or card job** has no turns, and nothing beside it. The sampler behind `load` looks every 10 ms whether core 1 is busy (`meter_core1_sample()`), and counts it for the line with `time`. The same sample is added up for the task as well. That is coarser, and enough
for a list.

**Core 0's work for a program isn't in it.** A program that only copies files has little time here and keeps the board busy all the same. `time` shows both. A column for core 0 needs a meter for every program: later, if missed.

## 6. How it is built

- **One list.** Core 1's kinds each print their own text today (`.show`, `.stop`, `.stop_nth` in `core1_kind_t`). Instead each fills in one structure per thing that runs: number, user, shell, state, times, memory, what. `ps` alone prints, and decides
  what is hidden, in one place. `kill` looks a number up in the same list and calls the kind's stop.
- **Both boards.** The Pico 2 W has no programs, but it has scripts and card jobs.
- **Nothing new on core 1** but the one addition.
- **Memory:** a number and a time for each place, and no table: under 50 bytes, and 8 more in each background job. Flash: 1 to 2 KB, estimated, less what goes.

**Background jobs on core 0 (step 3)** are in shells' tables, and each is stepped with its own shell's state swapped in. `ps` only reads those tables. To stop one from another shell, `kill` marks the entry, and the job's own shell acts on
the mark in its next pass. So no shell's code ever runs on another's state.

- **It only ends the job,** with the reason "killed", and nothing more. `kill %<n>` also shows the notice and the held output at once, which from outside would write over what the other person is typing. The notice comes at the next prompt instead, as for any job that ends.
- **The mark is looked at for stopped and paused jobs too,** and for one that asks a question. Only running ones are stepped today.
- **A job that is done** isn't there any more for `kill`, though its notice still waits.
- **A shell that goes** takes its jobs and their marks with it.

**A command line of cron's** runs in the foreground of cron's own shell, and nobody has a Ctrl-C for it. So it is listed as well, and `kill` does for it what `cron stop` does.

## 7. Steps

Each is a pull request of its own.

| # | What | Judged by |
|---|---|---|
| 1 | The number, the time and `ps`, for core 1 | Two programs, one waiting and one computing: states and times are right, also for one that computes alone. Another user sees the name and no path. A program alone is as fast as before |
| 2 | `kill <id>`, also in scripts, cron and `watch`; the `%` needed for a job; the ID in `jobs`; then `core1` goes (§8, 1), and with it the messages and manual pages that name it | The number of a program that has ended stops nothing, also when another has its place. The tests that used `core1 stop` |
| 3 | Background jobs of core 0 and cron's lines in `ps`, and `kill` for them from any session of their user | A `tar` in one session, stopped from another; the first shows its notice, also when it is detached |

**Tests on the PC:** every cell of §4's table; `kill 2` (stops nothing, also when there is a job 2), `kill %2`, `kill 104`, `kill 104 107`, `kill -9 104`; a program that ends between `ps` and `kill`; the width of the table with long names.

**On dev-4:** `sdk/tests/two-board.py` and `ends-board.py` with `kill` in place of `core1 stop`, and start times against main.

## 8. Decisions (2026-12-29)

1. **The `core1` command goes, with step 2.** `ps` and `kill` do all it does. Two ways to say the same would have to be explained and kept alike. What only test builds have (`core1 resets`, `core1 box`, `core1 user`) stays there.
2. **Everybody may see everybody's state, processor time and memory,** but not the path or arguments. Before, others saw that something runs, whose it is and for how long. The name was hidden too until decision 5. Since #2152 this holds for the memory in use as well, which is said to two digits and no finer. `shows_use()` in `ps_cmd.c` alone decides it.
3. **Core 0's background jobs too (step 3).** Without them `ps` leaves out what most often runs for long: `tar`, `fetch`, `mail sync`. A person's commands in the foreground stay out: they have Ctrl-C, and their session is in `who`.
4. **A plain number is always an ID, and a job needs the `%`,** as on Linux. The note had recommended to keep `kill 2` for job 2. Decided against: one number would have reached every shell and the other only one's own, with nothing to show the difference.
5. **Everybody may see the names of everybody's programs and scripts** (the user, 2026-12-31). Before, others saw `-`. Paths and arguments stay as in 2, and who may stop what is unchanged.

## 9. Left out

- **`top`:** `watch ps` first.
- **Signals, priorities, parents and children.** A program can't start another.
- **A real pause.** Ctrl-Z would have to take the program's turns away too. It keeps its place and memory either way.
- **Programs that list or stop others.** There is no call for it, and a later note on what programs may do (capabilities) has to come first.

## 10. Not verified

- That the sampled time of a script is close enough to be useful in a list.
- What Ctrl-Z does to a program (§2) is read from the code, not tried.
- The sizes in §6.
- That a detached shell, or one whose output is stuck, still gets a pass soon enough to act on a mark (step 3).
