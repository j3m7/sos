# A kernel and processes: a study, on hold

Status (2026-12-28): **on hold, and nothing of it is built.** The user put it aside the same day for its costs in memory and speed. What is built instead is
several programs on core 1, with everything else left where it is: [multitasking.md](multitasking.md). This note stays for what it found out. Its §3.1, §3.3 and §7.1
are of use there, and its questions (§10) are open. The user took up a part of it on 2026-12-29, without a shell or commands outside core 0: [services.md](services.md). The rest is as it was written.

It came out of a conversation with the user, who chose the direction:
a traditional kernel that keeps the file system and the network, a proper process model, and everything else outside. §10 has the questions. It replaces the boxed
calls of [multitasking.md](multitasking.md) §4 and builds on its §2 and §3. Read for it: main at 7df0d04ed. Two independent reviews are folded in (§12);
they changed §3, §6, §7 and §8 most.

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
| A program's and a script's rights: its starter's, root's too | `script_rights.c` | a rule for a shell that is a program itself (§3.2) |
| What a line used: time, card, network, memory | `core/meter.c` | it belongs to a shell's line, 4 at a time |

**What stands in the way:**

- **Core 1 is reset after every program,** and after a fault the handler waits for that reset (`fault.c`). It can't be done while others run.
- **One of everything:** `run_host.c` keeps its program in about 30 statics, and Lua has one set of statics on core 1.
- **7 KB of SRAM a program,** nearly all of it a 4 KB buffer for calls and 2 KB of output. With 16 processes that would be 110 KB.
- **The long commands are step functions** (34 when jobs.md was written, more now). They can't be run as programs as they are.

## 3. A process

| It has | |
|---|---|
| A number (PID), a parent, a session and a group | numbers go up and aren't used again soon. A session is a login or a scheduled task, and a process can't leave it. A group is the processes of one line |
| A user and groups | §3.2; only the kernel changes them |
| Memory of its own, and a limit | code, and one block of data, heap and stack |
| One table of handles | files, directories, pipes, connections, a terminal: `read`, `write`, `close` and `poll` work on all that can |
| Arguments, environment, working directory | copied at the start; `chdir` is a new call |
| A state | starting, ready, running, waiting (for what), stopped, ended |
| Its figures | time on each core, core 0's work for it, card, network, memory. A parent can add up its children's, for `time` |
| An exit code | kept until the parent asks. With no parent left the kernel drops it |

**Starting:** `spawn(file, arguments, handles, group)`. The child gets the handles it is given and no others. There is no `fork`: it needs
memory that can be mapped twice, which the chip can't do. The kernel tests the file's `x` bit and the gates of native programs and interpreters
(groups.md §5) with the starter's rights. Programs from the firmware need no gate, but interpreters do.

**Interrupting and stopping are two things:**

- **Ctrl-C** goes to the group in front. A wait ends with "interrupted". A program that has said it takes interrupts, such as the shell, an editor or an
  interpreter's prompt, goes on. Any other is stopped.
- **A stop** ends the process at its next call. One that makes none is ended after 1 s, a script after 10 s, as today. That time counts its turns, not
  the clock, or a busy board would end programs that never got a turn.
- **At once,** with its whole session: when its user or the key it logged in with is removed.

**Ending:** however it ends, the kernel first gets back what core 0 is still doing for it (§3.1), closes its handles, **clears** and frees its memory, stores
the code and tells the parent. Children go on without a parent. A session's end stops all of its processes, unless it is kept (ssh-detach.md).

**Three kinds have a number:**

| Kind | What | Privilege |
|---|---|---|
| Program | native, from flash or the card | none |
| Script | an interpreter with a file | none on the Plus 2 W; the kernel's on the Pico 2 W, as today (§7.3) |
| Kernel job | work the kernel does in steps, or a card job: `sd check`, `update`, `wifi scan` | the kernel's |

So `ps` shows all that runs, and `kill` stops all that can be stopped. The `core1` command goes. Everybody sees a process's number, name, user and time. Its path and
arguments, and the right to stop it, are its user's and root's (permissions.md §8). A kernel job can refuse, as `sd format` does.

**Left out at first:** threads, shared memory, signal handlers, swapping, priorities. §3.1 relies on the first two.

### 3.1 The memory of a call

The program stands still while its call is served. So the kernel can read and write the program's own memory directly, and the 4 KB
buffer and the 2 KB of output for each program go. This changes a rule of native.md §12.2, "no pointer crosses". In its place:

- Core 1 checks the span against the process's memory, as now. A span to be read may be in its flash too.
- Core 0 checks it again, against its own record of that memory, and copies short things such as paths before it looks at them.
- **The card's DMA reads from SRAM only.** `bounce.c` does it for PSRAM; sources in flash have to be added, since a string there would
  be written straight from it (suspected to fail as PSRAM does, psram.md §8.1). Network code copies.
- **A call can wait for long:** for a key, a pipe, a connection, or while a gap in a file is filled. When its process is ended meanwhile, core 0 cancels the call
  and says so before the memory is freed. Else it would write into the next owner's.

**What a process then costs the kernel: about 1.5 to 2 KB,** estimated from today's structures: registers 112 bytes, six files and two
directories 720, a working directory of up to 512, the rest its names and figures. Today it is 6.9 KB and 2.3 KB for its files.

### 3.2 Whose rights

*Since 2026-12-31 root's native programs and its scripts have root's rights (native.md §10, permissions.md §8). What follows is from before.*

The user decided that root's scripts and native programs run as "nobody" (native.md, permissions.md §8). With "a child has its parent's
user" alone, all of them would become root's, since the shell is a program too. With "nobody" for all, root's `cp` couldn't write root's files. So the kernel decides at the start:

| Started by root | Runs as |
|---|---|
| a program from the firmware; a shell script, since its lines are the shell's | root |
| a program from the card; a script in Lua or Python | "nobody", and so do its children |

An ordinary user's processes are all that user's. Root's pager, editor and `tar` then read untrusted files as root, but no longer as the kernel.

**Rights of the calls.** "Nobody" isn't nothing: it can read public files, connect to other hosts and start programs. So a process has a list of the calls it may
make. The kernel sets it at the start and the process can only shorten it.

### 3.3 Limits

- **Memory** goes first. A native program gets a heap of 1 MB unless it asks for another (2 MB in all until 2027-01-01, so that three filled the PSRAM). Every file has to say what it
  needs, and small ones have to get little.
- **Files:** 16 for the whole board, 12 of them for ordinary users (`fs/fs.h`), and a compiler alone needs 10. The table has to grow, or be shared out.
- **A share for each user,** of processes, memory and turns, so that one can't take them all.
- **A reserve for root:** a login with its two processes, and memory for it. The kernel keeps memory for itself, TLS and the rescue console.
- **Before a login** SSH processes are few, and ended after the waiting times of today.

### 3.4 Terminals

A terminal is the kernel's: one end is a program's, the other SSH's or USB's. It keeps what the shell does for its jobs today:

- **Only the group in front reads.** Handles of others wait, and those of a process that lost the terminal for good end. Else a program left behind
  would read what root types next.
- **Output from behind is held,** 4 KB a job and 16 KB on the board (jobs.md §3.3).
- **Control characters** from programs of the card and scripts are shown as dots, as today. Full screens go through the screen calls.
- **Line editing,** history and Tab for whoever reads a line are a library of programs. The kernel's own questions have the simple editor of the rescue console.
- **Echo off** is ended by the kernel when its process ends.
- **Detached shells:** the terminal stays and its far end is moved to the new login's SSH process, if user and key are the same.

## 4. What stays and what goes

| Stays in the kernel | Goes out | Is split |
|---|---|---|
| drivers, ext4, encryption, card jobs | file commands, archive tools | **SSH:** the protocol goes; the login check and the host key stay (§6) |
| TCP/IP, Wi-Fi, firewall, routes, WireGuard, TLS | web server, mail, IRC, `http`, `fetch`, `ping` | **Update:** the download goes; the signature check and the flash write stay |
| users, rights, settings, secrets, random numbers | Lua, Python, compiler, `make` | **Shell:** it goes; a small rescue console stays |
| clock, log, health, scheduler, processes | editor, pager, manual, package manager | |
| commands that manage the board (§4.1) | shell | |

**Services have rights of their own.** The web server reads each user's `public_html` with that user's rights today, and as a process it can't name users. So it runs as
"nobody" and asks the kernel to "open what alice publishes", which makes today's tests (httpd.md §5). Only root's settings say which program may listen on a port.

**Cron stays.** The kernel has to read the table itself, so that a task's user and command come from the file and
from nobody's request (§6). All that could move is a timer. Its tasks become processes.

### 4.1 Commands that manage the board

`wifi`, `sd`, `config`, `fw`, `route`, `wg`, `user`, `key` and about 30 more are front ends of kernel code. As programs each would need calls of
its own, permanent ones. Instead there is **one call: "run this command of the kernel's"**, with its words and handles for its
input and output. It runs as a kernel job, as the caller's user, with the checks it has today.

- **The kernel fills in who asks:** user, session, terminal, whether anybody is there. Commands take these from a `shell_t` of 3.3 KB today, so each needs a small stand-in for it.
- **Questions, passwords and secrets shown once go to the session's terminal,** never to a handle that came with the call. Else a program could answer "really erase?" itself, or
  collect the card's key. Without a terminal such a command refuses, as in a script now.
- **Commands for the console only** need the console's shell itself (§6.2). What the console starts doesn't have that right.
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

The Pico 2 W's build for updates over the network is tighter: 1,925 KB of a slot's 2,016 (ota.md §3.1), so about 90 KB for everything that is added. Its
normal image has no slots, and 1,844 KB free.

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

**What it needs beyond that:** the C library and the compiler's own have to be built the same way, since code that uses `r9` for something else and calls back (`qsort`) breaks it; no atomics
in PSRAM (native.md §4); each program's parts on 32-byte edges, for two MPU regions; and nothing of the kernel's linked in. Only the program's own code is open to it.

**One program for many commands.** `ls`, `cp`, `rm` and the like become one program with several names. Else each brings its own
copy of the C library.

## 6. Logins, the shell and rights

**The rule: a process never names the user it wants.** It shows the kernel something, and the kernel decides.

### 6.1 SSH

A process for each connection. It may use its connection, its terminal, random numbers, the clock and the two calls below, and nothing else.

1. **The kernel signs for the board.** The host key never leaves it. It works out the hash of the key exchange itself, from the parts and with its own
   host key, and remembers the first as this connection's session. Later key exchanges are signed too, at a limited rate.
2. **The kernel checks the login** on the very bytes that the client signed: session, user, service, method and key are taken from them. It is
   good for one shell or file server on that connection.
3. The kernel starts the shell as that user, joined to the SSH process by a terminal. For SFTP it starts a file server instead. The session keeps the key and the
   address, for `key del`, `attach` and the log.

**What this doesn't stop.** Every part of the hash but the host key comes from the process, and the board's *public* key is no secret. So someone who has taken over an SSH
process on the board can, while they have it:

- **act as the board** towards others, by having the kernel sign for them;
- **pass on a login:** a server of theirs shows the board's public key, and a user who takes it for the board logs in there. Their signature then opens a shell here.

They don't get the host key, and it ends with the process. It takes a flaw in SSH's code *and* a user who can be led to that server, or a place in between. Today
the flaw alone gives them everything. A server whose key isn't the board's gains nothing, which is why the kernel makes the hash itself.

| | For | Against |
|---|---|---|
| **A. As above** | nothing that reads strangers' bytes is in the kernel | the two points above |
| B. Packets, key exchange and login stay in the kernel; only the shell and SFTP go out | neither point | most of SSH's code stays privileged, the part that strangers reach first |

**Recommended: A.** *(question 8)*

**What wolfSSH needs:** the client's signature can be handed on as it is (`userAuthResultCb` gets the signed bytes). The board's can't: a patch has to hand out the parts of the
hash, replace the signing, and let it work without the private key.

**More than the TCP part stays:** slots and penalties, the count of tries, the places kept for root, and the log lines (`sshd.c`, `server.c`).

### 6.2 The shell and the console

**The shell** is a program that reads one handle and writes another:

| Started by | Input and output | User |
|---|---|---|
| SSH | a terminal, whose other end the SSH process has | who logged in |
| the console | a terminal, whose other end is USB | who logged in |
| cron: "run entry 3" | none; a pipe to the log | the entry's, from the table |
| a program | what it is given | by §3.2 |

A pipeline is then processes joined by pipes, and jobs are groups of processes.

**The console's login and lock stay in the kernel.** They are in the shell today. The kernel asks for the password and then starts the shell. When it locks, the
terminal's programs can neither read nor write until the next login. "Is the console" is a right of that one shell, which it can't pass on.

## 7. The two cores and the two boards

### 7.1 Core 1

It gets a scheduler: each process its registers, its memory table and its turn. The kernel's part on core 1 has one stack of its own and is never
switched away from. Its waits, which are loops today (`run_core1.c`), become states of a process.

- **The turn's end** comes from SysTick, which SOS and the SDK don't use. It only marks it: the switch is made in PendSV, at the lowest priority.
  SysTick and supervisor calls have the highest unless set, and would cut into the pause for a flash write.
- **Ending one process without a reset** is the riskiest part of the plan. It needs:
  - a fault handler that goes back to the scheduler, also when the fault left no frame or came from the Non-secure state;
  - a stop asked by core 0, done by core 1 and confirmed, before memory is freed;
  - its own copy of what is there once now: the stop flag, the heartbeat, the tick, the time to wake, the fault's bounds.
- **From the experiment** (branch `boxcall-qemu`), each a hole that a test showed: a supervisor call left pending is cleared, or it runs in the
  next process; `FPCCR.CLRONRET` keeps an interrupt's values from the process, and `core1_box.c` doesn't set it. Late saves are off already.
- **At each switch** all registers change, the floating point ones too. The coprocessors for pins and redundancy stay closed. The one for doubles is open to scripts and
  (since #2104) to programs, and closed to services, so it changes with the process, and its contents are saved, or cleared for a new one.
- **Card jobs** can take hours, and the shell will be on that core. They are privileged and take locks, and a lock's owner is known by the core alone, so a second user on
  that core would get in or wait for ever. So they are never interrupted for a switch: they **give way themselves**, between two blocks, where they hold no lock. They
  need a stack of their own.
- **Scripts:** one at a time until Lua is a program with its own statics. Native programs run beside it.

### 7.2 Core 0

It serves calls first. How long each kind of call holds the loop is measured, and the long ones are split (multitasking.md §3). At the end it runs
processes too when it has nothing to do. That needs more than the switch: an interrupt from the other core to end the turn (today's `SEV` wakes a sleeping core only), a fault rule
that ends a process instead of resetting the board, and §3 of core0-mpu.md kept up for its interrupts. A process belongs to no core.

### 7.3 The Pico 2 W

**It isn't settled that this fits there.** Four things are against it:

- **It has none of the unprivileged switch.** `core1_box.c` and what belongs to it are built for the Plus 2 W only.
- **Scripts run with privilege,** in the common heap, as the user decided (2026-12-19). While one runs, nothing on that board is protected from it, §6 included. It also
  takes locks. Interrupted at any place it would break the heap; not interrupted, it would stop SSH and the shell, which are on core 0 today and go on.
- **Memory.** The heap is 366 KB, there is no PSRAM, and a process's memory has to be in one piece:

| | An idle SSH login |
|---|---|
| Today, measured (system.md) | about 27 KB |
| As two processes, estimated | about 40 KB: a stack of 8 KB and one of 4 KB more, and two process records |

  Not in it: a process can't give memory back, so its block has to hold the most a key exchange needs. And core 1's 32 KB stack, freed today 30 s after the last task, would stay.
- **Flash,** in its build for updates (§4.2).

| | For | Against |
|---|---|---|
| **A. The Plus 2 W alone gets steps 3 to 6.** The Pico 2 W gets the process table and handles | nothing there gets worse | the kernel's shell, SSH and commands have to be kept for it: two versions |
| B. Both, with Lua in a box and a block of its own on the Pico 2 W | one system | the decision of 2026-12-19 is reversed; a script takes 64 KB at once or more |
| C. Both, without Lua on the Pico 2 W | one system, all of it protected | the board loses its scripts |

**Recommended: begin with A, and decide before step 5** (question 7), when the prototype's figures are there. Until then nothing depends on it.

**Stacks, estimated:** small commands 2 to 4 KB, shell and web server 4, SSH 6 to 8, mail and interpreters 8 to 32. A program's file says what it needs.

## 8. Steps

| # | What | Boards | Judged by |
|---|---|---|---|
| 0 | A throwaway prototype: the memory of an SSH login as two processes | Pico 2 W | Three logins, one of them in its key exchange, SFTP, and a TLS connection. What is free, and in what pieces |
| 1 | The process table: all seven things of §2 have a number, session, user, state and exit code. `ps`, `kill`. Nothing runs differently | both | `ps` shows all that runs. The host tests of jobs, scripts and cron |
| 2 | Handles: one table for files, pipes, connections and the terminal (§3.4), and calls without a buffer (§3.1) | both; native programs on the Plus 2 W | Reading and writing files from a program, faster than today. A program ended in each kind of waiting call |
| 3a | Ending a process without a reset | Plus 2 W | `sdk/tests/hostile`: nothing is left for the next one, and what runs beside it goes on |
| 3b | Several processes on core 1: turns, limits, groups, `spawn`, `wait` | Plus 2 W | Two programs joined by a pipe, beside one that only computes. One ends, the others go on. A user who starts all they can, and root still logs in |
| 4 | Programs in the firmware; the archive tools are the first | Plus 2 W | `tar`'s speed, memory and flash against today's (question 9) |
| 5a | The call for the kernel's commands (§4.1), the rescue console, the console's login in the kernel | as decided | A board without a card or network can be set up from it |
| 5b | Web server, file commands, shell, SSH last | as decided | Each against the version it replaces |
| 6 | Core 0 runs processes when idle | as decided | Typing over SSH while both cores compute |

- **Beside steps 1 to 3:** the time of each kind of call on core 0.
- **Step 4 is the checkpoint.** If the archive tools are worse than agreed, the work stops there, and steps 1 to 3 stay useful. It needs new calls first: `tar` sets times
  and owners and makes links.
- **When a program moves, its old version goes** in the same pull request or the next, unless the Pico 2 W still needs it (§7.3).
- **If the Pico 2 W is to have step 4 or later,** the switch and steps 3a and 3b come there first, as steps of their own.
- Steps 3 to 6 get a design note each, and SSH one of its own. The switch is tested in QEMU first, as in the experiment.

## 9. What it costs

- **A call costs more than a function.** A process waits for a pass of core 0's loop, where a command today is already there. `tar` with many small
  files will show it most.
- **Starting costs time.** Memory is cleared first, 0.1 s for each MB of PSRAM.
- **Two worlds for a long time.** Until step 5 ends there are step functions and programs, and both have to work.
- **More that must stay the same.** Every new call is a promise to programs on the card.

## 10. Questions

1. **Scripts are processes (§3)?** *Recommended.* Otherwise there are two lists of what runs again.
2. **Kernel jobs have a number (§3)?** *Recommended.* `ps` and `kill` then cover everything.
3. **Programs may start programs, from step 3b on?** *Recommended.* The shell needs it. It was left out in multitasking.md §2.
4. **Management commands stay in the kernel, behind one call (§4.1)?** *Recommended.* The other way is a permanent call for each thing they do.
5. **Cron stays in the kernel (§4)?** *Recommended.*
6. **How many processes?** *Recommended:* room for 16 on the Plus 2 W and 8 on the Pico 2 W; memory and files (§3.3) will be the limit before that. The 4 of
   multitasking.md §7 were for programs beside a shell that is none itself.
7. **The Pico 2 W (§7.3):** begin with the Plus 2 W alone, and decide between A, B and C before step 5? *Recommended.*
8. **SSH (§6.1): A,** the protocol outside the kernel with the two limits named there? *Recommended.*
9. **How much slower may the archive tools be (step 4)?** *Proposed:* 10% with large files, 25% with many small ones.
10. **Root's programs (§3.2):** those of the firmware as root, those of the card and scripts as "nobody"? *Recommended:* it keeps what was decided.

## 11. Not verified

- That a process can be ended without a reset of core 1 (step 3a). If not, §7 has to be thought over.
- The memory of a login as two processes, and the kernel's size. Both are estimates.
- That code made with `r9` runs from flash, and what it costs in speed and size.
- How large the patch to wolfSSH is (§6.1).
- That a card write from flash fails (§3.1). It is suspected from what PSRAM does.
- That a late bus fault can't be charged to the next process (§7.1).
- That a card job can be paused between its locks (§7).

## 12. The reviews

2026-12-28, two agents that hadn't seen the reasoning: one for the kernel, one for rights and logins. Their main points were checked against the code before they went in.

- **Wrong in the first version:** that the kernel's own hash stops a passed-on login (§6.1); that only late floating point saves asked for the reset (§7.1); that the coprocessor for doubles
  is closed; that card jobs can be interrupted except under a lock; 378 KB of heap.
- **Missing:** root's programs as "nobody", the console's login and lock, sessions and groups, limits, terminals, the rights of services, and that the Pico 2 W has no unprivileged switch.
- **Not taken as written:** that update slots rule the Pico 2 W out. They limit only its build for updates.
