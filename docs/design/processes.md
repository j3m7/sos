# A kernel and processes: design note

Status (2026-12-28): **a design, nothing of it is built.** It came out of a conversation with the user, who chose the direction:
a traditional kernel that keeps the file system and the network, a proper process model, and everything else outside. §10 has the questions. It replaces the boxed
calls of [multitasking.md](multitasking.md) §4 and builds on its §2 and §3. Read for it: main at 7df0d04ed.

## 1. The direction

- **The kernel is today's core 0 code,** privileged, in its one loop. It keeps the drivers, ext4, disk encryption, the network, users
  and rights, secrets, the clock and the log. Since the loop stays the only one that touches them, they need no new locks.
- **Programs are processes:** unprivileged, each with its own memory, on core 1 first and later on core 0 too.
- **There is no rewrite.** Things move out of the kernel one at a time, and the work can stop after any step (§8).

**Looked at and left:** a small kernel with drivers and file systems as processes (Tock, Hubris). It would isolate more, but the file
system and network code would have to be taken apart around messages, and the ways the parts can wait for each other grow
with every part.

## 2. What runs today

SOS has no process, but it has seven things that run and are started, limited, listed and stopped each in its own way:

| | Runs on | How many | Shown by | Stopped by |
|---|---|---|---|---|
| A command in the foreground, in steps ([jobs.md](jobs.md)) | core 0 | 1 a shell | nothing | Ctrl-C |
| A background job | core 0 | 3 a shell, 6 on the board | `jobs`, its own shell's | `kill %n` |
| An archive job (`bigjob`) | core 0 | 1 on the board | the refusal of a second | as the job |
| A script ([script-box.md](script-box.md)) | core 1 | 1, with the two below | `core1` | `core1 stop` |
| A native program ([native.md](native.md)) | core 1 | | `core1` | `core1 stop` |
| A card job ([card-jobs.md](card-jobs.md)) | core 1, privileged | | `core1` | `core1 stop` |
| A scheduled task ([cron.md](cron.md)) | either | 1 on the board | `cron status` | `cron stop` |

**What is there to build on:**

| Piece | Where | What it lacks |
|---|---|---|
| The switch into unprivileged code and back, every register kept | `core/core1_box.c` | state for more than one program; leaving one that didn't ask |
| A table of open files, for programs and scripts alike | `files/openfiles.c` | pipes and terminals: files 0 to 2 are special cases in `run_host.c` |
| Connections, in test images | `net/progconn.c` | a place in the same table; listening |
| Calls with permanent numbers | `openfiles_abi.h`, `native/abi.h` | `spawn`, `wait`, `pipe` |
| A program's rights: its starter's, root's as "nobody" | `script_rights.c` | nothing |
| What a line used: time, card, network, memory | `core/meter.c` | it belongs to a shell's line, 4 at a time |

**What stands in the way:**

- **Core 1 is reset after every program,** which can't be done while others run.
- **One of everything:** `run_host.c` keeps its program in about 30 statics, and Lua has one set of statics on core 1.
- **7 KB of SRAM a program,** nearly all of it a 4 KB buffer for calls and 2 KB of output. With 16 processes that would be 110 KB.
- **The long commands are step functions** (34 when jobs.md was written, more now). They can't be run as programs as they are.

## 3. A process

| It has | |
|---|---|
| A number (PID) and a parent | numbers go up and aren't used again soon |
| A user and groups | from its parent; only the kernel changes them (§6) |
| Memory of its own, and a limit | code, and one block of data, heap and stack |
| One table of handles | files, directories, pipes, connections, a terminal: `read`, `write`, `close` and `poll` work on all that can |
| Arguments, environment, working directory | copied at the start |
| A state | starting, ready, running, waiting (for what), stopped, ended |
| Its figures | time on each core, core 0's work for it, card, network, memory: `meter.c`'s, kept by process |
| An exit code | kept until the parent asks. With no parent left the kernel drops it |

**Starting:** `spawn(file, arguments, handles)`. The child gets the handles it is given and no others. There is no `fork`: it needs
memory that can be mapped twice, which the chip can't do.

**Stopping** has two steps. The process is asked: its next wait, or the one it is in, ends with "stop". After 1 s
it is ended. Ctrl-C asks the processes of the line in front, and `kill` asks one.

**Ending:** however it ends, the kernel closes its handles, frees its memory, stores the code and tells the parent.
Children go on without a parent. Those of a session are asked to stop with it, unless it is kept (ssh-detach.md).

**Three kinds have a number:**

| Kind | What | Privilege |
|---|---|---|
| Program | native, from flash or the card | none |
| Script | an interpreter with a file | none; as today on the Pico 2 W (§7) |
| Kernel job | work the kernel does in steps, or a card job: `sd check`, `update`, `wifi scan` | the kernel's |

So `ps` shows all that runs, and `kill` stops all that can be stopped. The `core1` command goes.

**Left out at first:** threads, shared memory, signal handlers, swapping, priorities.

### 3.1 The memory of a call

The program stands still while its call is served. So the kernel can read and write the program's own memory directly, and the 4 KB
buffer for each program goes. This changes a rule of native.md §12.2, "no pointer crosses". In its place:

- Core 1 checks the span against the process's memory, as now.
- Core 0 checks it again, against its own record of that memory, and copies short things such as paths before it looks at them.
- The card can't write from PSRAM directly (psram.md §8.1): `bounce.c`'s one buffer does that for all.

**What a process then costs the kernel: 1 to 1.5 KB,** estimated from today's structures: registers 112 bytes, six files and two
directories 720, the rest its names and figures. Today it is 6.9 KB and 2.3 KB for its files.

## 4. What stays and what goes

| Stays in the kernel | Goes out | Is split |
|---|---|---|
| drivers, ext4, encryption, card jobs | file commands, archive tools | **SSH:** the protocol goes; the login check and the host key stay (§6) |
| TCP/IP, Wi-Fi, firewall, routes, WireGuard, TLS | web server, mail, IRC, `http`, `fetch`, `ping` | **Update:** the download goes; the signature check and the flash write stay |
| users, rights, settings, secrets, random numbers | Lua, Python, compiler, `make` | **Shell:** it goes; a small rescue console stays |
| clock, log, health, scheduler, processes | editor, pager, manual, package manager | |
| commands that manage the board (§4.1) | shell | |

**Cron stays.** The kernel has to read the table itself, so that a task's user and command come from the file and
from nobody's request (§6). All that could move is a timer. Its tasks become processes.

### 4.1 Commands that manage the board

`wifi`, `sd`, `config`, `fw`, `route`, `wg`, `user`, `key` and about 30 more are front ends of kernel code. As programs each would need calls of
its own, permanent ones. Instead there is **one call: "run this command of the kernel's"**, with its words and handles for its
input and output. It runs as a kernel job, as the caller's user, with the checks it has today.

- It is also the way over: a shell outside the kernel can run every command from the first day, moved or not.
- The rescue console is the same table without the shell around it.
- **The danger is that everything stays there.** So a command may stay only if it manages the kernel. The others are on a list, which only gets shorter.

### 4.2 Flash

Measured in release images of 7df0d04ed. The kernel's part is an estimate by file: strings are merged in the image and shared out in proportion.

| | Plus 2 W | Pico 2 W |
|---|---|---|
| Image | 2,493 KB | 2,211 KB |
| **Kernel, estimated** | **about 1,460 KB** | **about 1,410 KB** |
| of it the Wi-Fi chip's driver and firmware | 235 | 235 |
| crypto and TLS | 469 | 468 |
| other drivers, ext4, lwIP, SDK, C library | 226 | 222 |
| SOS's own, management commands included | 378 | 346 |
| strings | 152 | 141 |

**Space is not the reason to do this.** The programs come back into the same image (§5), with a C library of their own, so the image
gets larger at first. What shrinks is the code that can reach everything.

## 5. Programs in the firmware

- **Why:** a board without a card needs a shell, and so does one whose card is being checked. The Pico 2 W has no PSRAM to load programs into.
- **How:** they are linked apart from the kernel and packed behind it in the same image, under the same signature, with a table of
  name, code, data and memory needed. They show as files in `/bin`. Built-in names win over the card's, as now.
- **The code runs where it lies in flash.** Only data, heap and stack are in RAM.
- **Larger programs stay on the card:** compiler, `make`, games, packages.

**The code can't know where its data will be,** since that differs at each start. GCC can make such code: it finds data
through register `r9`. Tried on the PC with GCC 16.2 (`-fPIC -msingle-pic-base -mpic-register=r9 -mno-pic-data-is-text-relative`): a
small program of two files, with tables of strings and a function pointer, linked with its code at a flash address. The code holds
no address of data, and all that needs fixing at the start is in the data. It hasn't been run. Programs from the card do the same already, with TinyCC.

**One program for many commands.** `ls`, `cp`, `rm` and the like become one program with several names. Else each brings its own
copy of the C library.

## 6. Logins, the shell and rights

**The rule: a process never names the user it wants.** It shows the kernel something, and the kernel decides.

**SSH.** A process for each connection, with no files and no rights. It has the connection, and later a terminal.

1. The kernel signs for the board, since the host key never leaves it. It **works out the hash of the key exchange itself**, from the parts and with its own
   host key, and remembers the first as this connection's session. If it signed any hash it was given, someone who took over an SSH process could pass on a
   login that a user made to another server.
2. The client's key and signature go to the kernel, which checks them against that session and the user's keys.
3. The kernel starts the shell as that user, joined to the SSH process by a terminal. For SFTP it starts a file server instead.

A taken-over SSH process then has that one connection, and no host key or other user's files. The limits before a login (slots, waiting time, penalties) are in the TCP
part of `pico-sshd` and stay with the kernel.

**The shell** is a program that reads one handle and writes another:

| Started by | Input and output | User |
|---|---|---|
| SSH | a terminal, whose other end the SSH process has | who logged in |
| the console | a terminal, whose other end is USB | who logged in |
| cron: "run entry 3" | none; a pipe to the log | the entry's, from the table |
| a program | what it is given | the same as the program's |

A pipeline is then processes joined by pipes, and jobs are processes of the shell's. The kernel's terminal does what a job does to
it today: who has it in front, holding back output from behind, Ctrl-C and Ctrl-Z.

## 7. The two cores and the two boards

**Core 1** gets a scheduler: each process its registers, its memory table and its turn. SysTick ends a turn, which SOS and the SDK don't use.

- **Ending one process without a reset.** The reset was there for floating point registers that are saved late. `core1_box.c` turns that off
  already. What else can be left behind has to be found by tests: this is the riskiest part of the plan.
- **From the experiment** (branch `boxcall-qemu`), each a hole that a test showed: a supervisor call left pending is cleared, or it runs in the
  next process; `FPCCR.CLRONRET` keeps an interrupt's values from the process, and `core1_box.c` doesn't set it; the coprocessors for pins,
  doubles and redundancy stay closed.
- **Card jobs** can take hours, and the shell will be on that core. So they take turns too, but not while they hold a lock, or core 0 could wait
  for a lock whose holder isn't running.
- **Scripts:** one at a time until Lua is a program with its own statics. Native programs run beside it.

**Core 0** serves calls first. How long each kind of call holds the loop is measured, and the long ones are split (multitasking.md §3). At the end it runs
processes too when it has nothing to do: the same switch, and an event ends the turn. A process belongs to no core.

**The Pico 2 W is the open question.** It has 378 KB of heap and no PSRAM, and a process's memory has to be in one piece.

| | An idle SSH login |
|---|---|
| Today, measured (system.md) | about 27 KB |
| As two processes, estimated | about 40 KB: a stack of 8 KB and one of 4 KB more, and two process records |

So three logins would take about 40 KB more than today, before any command runs. **Step 0 is a prototype** that measures it. Lua there
runs with privilege, in the common heap, since the user decided against a block for it (2026-12-19). It would stay so: a process in `ps`, but not in a box.

**Stacks, estimated:** small commands 2 to 4 KB, shell and web server 4, SSH 6 to 8, mail and interpreters 8 to 32. A program's file says what it needs.

## 8. Steps

| # | What | Boards | Judged by |
|---|---|---|---|
| 0 | A throwaway prototype: the memory of an SSH login as two processes | Pico 2 W | Three logins, each with a command, beside a TLS connection. What is free, and in what pieces |
| 1 | The process table: all seven things of §2 have a number, parent, user, state and exit code. `ps`, `kill`. Nothing runs differently | both | `ps` shows all that runs. The host tests of jobs, scripts and cron |
| 2 | Handles: one table for files, pipes, connections and the terminal, and calls without a buffer (§3.1) | both | A native program in the middle of a pipeline. Its speed against today's |
| 3a | Ending a process without a reset | Plus 2 W | `sdk/tests/hostile`: nothing is left for the next one |
| 3b | Several processes on core 1: turns, limits, `spawn`, `wait` | Plus 2 W | An IRC client beside a program that copies files and one that only computes. One ends, the others go on |
| 4 | Programs in the firmware; the archive tools are the first | both | `tar`'s speed, memory and flash against today's |
| 5 | The others: web server, file commands, shell, SSH last | both | Each against the version it replaces |
| 6 | Core 0 runs processes when idle | both | Typing over SSH while both cores compute |

- **Beside steps 1 to 3:** the time of each kind of call on core 0.
- **Step 4 is the checkpoint.** If the archive tools are clearly worse as programs, the work stops there, and steps 1 to 3 stay useful.
- **When a program moves, its old version goes** in the same pull request or the next.
- **SSH moves last,** and only when the rescue console works.
- Steps 3 to 6 get a design note each. The switch is tested in QEMU first, as in the experiment.

## 9. What it costs

- **A call costs more than a function.** A process waits for a pass of core 0's loop, where a command today is already there. `tar` with many small
  files will show it most.
- **Two worlds for a long time.** Until step 5 ends there are step functions and programs, and both have to work.
- **More that must stay the same.** Every new call is a promise to programs on the card.

## 10. Questions

1. **Scripts are processes (§3)?** *Recommended.* Otherwise there are two lists of what runs again.
2. **Kernel jobs have a number (§3)?** *Recommended.* `ps` and `kill` then cover everything.
3. **Programs may start programs, from step 3b on?** *Recommended.* The shell needs it. It was left out in multitasking.md §2.
4. **Management commands stay in the kernel, behind one call (§4.1)?** *Recommended.* The other way is a permanent call for each thing they do.
5. **Cron stays in the kernel (§4)?** *Recommended.*
6. **How many processes?** *Recommended:* room for 16 on the Plus 2 W and 8 on the Pico 2 W; memory will be the limit before that. The 4 of
   multitasking.md §7 were for programs beside a shell that is none itself.
7. **If the Pico 2 W has too little memory (step 0):** decided when the figures are there. It could keep fewer logins, or its shell and SSH in the
   kernel, which means two versions of both.

## 11. Not verified

- That a process can be ended without a reset of core 1 (step 3a). If not, §7 has to be thought over.
- The memory of a login as two processes, and the kernel's size. Both are estimates.
- That code made with `r9` runs from flash, and what it costs in speed and size.
- The order in which wolfSSH can hand the kernel the parts of the key exchange (§6). It may need a change to the library.
- That a card job can be paused between its locks (§7).
