# The firmware's own services as processes: roadmap

Status (2026-12-29): **the direction and the order are the user's decisions (§9); nothing of it is built.** Each step gets a design note that the user approves before any code. Pico Plus 2 W only: the Pico 2 W keeps today's
way (§6). Figures are marked: *board* (measured), *emulator*, *worked out* (from measured figures), *estimated*. Two independent reviews are worked in.

## 1. The idea

Some of the firmware's code reads bytes that come from outside: archives, TLS, SSH, the web server. It runs on core 0, with core 0's rights ([multitasking.md](multitasking.md) §1). It is to run as **services**: code that stays in the
firmware's flash but runs on core 1 without privilege, each with memory of its own.

- **Core 0 keeps** the card, the network, the Wi-Fi driver, keys, users and rights, and decides what a service may have.
- **A mistake in a service stays there.** It reaches what passes through that service (for the web server, all of its pages' traffic), and not the board.
- **The main loop does less.** That is welcome, but not the reason.

**One mechanism for everything.** Programs, scripts and services are places on core 1. Services build on [scripts-beside-programs.md](scripts-beside-programs.md), which does the same for the interpreters. Unprivileged calls on core 0
itself were looked at a second time and turned down by the user on 2026-12-29: a second mechanism beside this one isn't wanted.

## 2. A service

**The same as for a script:** code from flash, run without privilege; its private part, its answers and its own memory apart from each other; a table of at most eight regions; calls that wait; stop, fault and end for one place alone; core 0
knows who asks from the place, never from the request.

**What is different:**

| | Script | Service |
|---|---|---|
| Started by | a user | core 0, when a connection comes or a file is to be unpacked |
| Fixed variables | swapped between scripts | none of its own: all it has is in its memory |
| Requests | a mailbox | core 0 reads and writes the service's own block, whose bounds it knows |
| Rights | its user's | a short, fixed list of calls for each kind |
| Coprocessor for doubles | open | closed |
| Memory of the runner for it | with core 1, all the time | with the service, only while it runs |

**The libraries need little for it.** wolfSSL, wolfSSH and zlib have almost no fixed variables that change (166 bytes in wolfSSL, nearly all set once; none in the others). A TLS connection and an SSH login ran without privilege in the
*emulator*, with the firmware's own compiled libraries. The C library's `time()` and `gmtime()` had to be replaced, and the allocator has to know whose memory it hands out.

**Rules for core 0:**

- What a service says is input to be checked, or is trusted for that one connection only.
- The service stands still while its call is served; the decoder may go on, since nothing it can change meanwhile is relied on (service-places.md §2.1). Core 0 copies what it checks, and checks the copy.
- An address in a call lies in the service's own block, or it is refused.
- A check that vouches for something (a signature, a hash, a login) stays on core 0.
- A service's memory is cleared before it starts and when it ends.

## 3. The four services

| | In the process | Core 0 keeps | Lives |
|---|---|---|---|
| **Decompression** | zlib; later the parsers for tar and zip | files, paths, rights, limits, every hash of what is installed | for one file |
| **TLS** | one whole connection | TCP, who is asked for, the approved roots, stored passwords, what a time sync may change | for one connection |
| **SSH** | one whole connection: packets, key exchange, channels, file transfer's requests | the host key, the check of the login, the shell, file rights, limits, the log | for one connection |
| **Web server** | requests, headers, directory pages | the port, the rules, whether a page is public | while it is on |

- **Decompression:** `gunzip`, `tar`, `unzip`, `pkg`, `man`, `http` and the time zones all call one decoder, which answers at once today. They have to be able to wait for it, and more than one can want it at a time.
- **TLS:** `tls.c` keeps its functions, which can answer "not yet" already. Its users don't notice.
- **SSH** is planned after [processes.md](processes.md) §6.1, with the limits named there: core 0 signs and core 0 checks the login. wolfSSH needs a patch for it. Its design note settles it (question 8 in §10 there is still open).
- **Web server:** one process for all of its connections, since it handles public pages only.

## 4. Places, turns, memory

**Services have places of their own,** beside the four that programs and scripts share. An unused one costs no memory: a service's record and the runner's stack for it come with its own memory and go with it.

**Services go first on core 1, but take at most half of it** while programs or scripts want it too. Alone they may have all of it. Decompression is a user's work and counts as such: it has no priority. *Worked out*, beside four programs that compute:

| Work of core 1 | Alone | Turns like all others | With this rule |
|---|---|---|---|
| An SSH login | 50 ms | 250 ms | 100 ms |
| An HTTPS request, at most | 350 ms | 1,750 ms | 700 ms |

**Card jobs** ([card-jobs.md](card-jobs.md)) have core 1 alone today. Before TLS or SSH can move, they have to give way to others: between two blocks, and while they wait for room in their output.
If they can't be made to, SSH doesn't move.

**SRAM sets the limit.** Keys never lie in PSRAM ([psram.md](psram.md) §3.3), and a process can't give memory back, so its block has the size of its worst moment.

| | Today | As a process |
|---|---|---|
| SSH session with its shell | 30 KB (*board*) | about 54 KB (*estimated*) |
| TLS connection | up to 47 KB while it opens (*board*) | about 59 KB while it is open (*estimated*) |
| Decompression | 7 KB, and 32 in PSRAM | about 24 KB, and 32 in PSRAM (*estimated*) |
| Web server | small | about 20 KB (*estimated*) |

About 312 KB are there when core 1 is up (*worked out*), of which the firmware keeps 64 free for logins and TLS. Six SSH sessions, as today, don't fit then. How many do is open (§9).

**A request to core 0 and back takes 0.46 ms** on an idle board (*board*), as it waits for a pass of the main loop; longer when that is busy. *Worked out* for the idle board, if nothing overlaps: 6 to 8 % of an unpack to files with one buffer, 5 to 12 ms of a TLS handshake, 1 ms for a typed key, 6 to 9 % of a transfer. As both cores
work at once, some of it may come back.

## 5. The steps

Each leaves main working, and the work can stop after any of them. One at a time.

| | What | Starts when |
|---|---|---|
| 1 | Places for services, and decompression as the first one: [service-places.md](service-places.md) | a script runs beside programs (its PR 4), and the user has approved the design |
| 2 | Services first, with their share; card jobs give way | after 1 |
| 3 | TLS | the user decides with step 1's figures |
| 4 | SSH: first the login's check on core 0, then shell sessions, then file transfer | after 3, and the open questions of §9 |
| 5 | The web server | after 4 |
| Follow-up | **The parsers for tar and zip,** beside the decoder in its process | at any time after 1; its place in the order isn't decided |

**What step 1 has to show:** the cost of a request in real use, how much the two cores slow each other (they share the flash's cache, and a busy script slows a hash on core 0 to a third, *board*), and what a service costs in memory and flash.

## 6. The Pico 2 W

**It keeps today's way, and with it today's exposure.** The Plus 2 W's code that reads bytes from outside will be shut in; the Pico 2 W's won't, and a mistake in it stays a mistake with all of the firmware's rights. The manual and
[the security design](../security/design.md) will say so from the first service on.

- **Why:** it has no switch into unprivileged code and no places, its scripts run with privilege and can't be interrupted, and it has no PSRAM.
- **One source for both.** What a service asks of core 0 is a list of functions: plain calls on the Pico 2 W, calls to the runner on the Plus 2 W. The protocols are written once.
- **What it costs:** every step is tested on both kinds of board, and the PC's tests run in both forms.

## 7. Later: core 0's idle time

Core 0 is about 1 % busy at rest (*board*). Later it could run processes in that time. It isn't built now, but the mechanism must not stand in the way:

1. **No fixed variables in a service.** Two processes can't use the same address on two cores. Scripts swap theirs, so they stay on core 1.
2. **A place belongs to no core.** What the runner keeps for a core (whose turn, whose table, the alarm, the stack it goes back to) is one structure for each core.
3. **All of a stopped process is in its place:** registers, floating point, table, the fault handler's bounds.
4. **Floating point settings are the same** on both cores.
5. **A service waits only through the runner,** and never assumes that core 0 works beside it.
6. **A turn can end at any instruction,** as the bell does it today.

Missing for it, and left for a note of its own: core 0's own protection table back in place before the loop goes on, and for its interrupts meanwhile; an interrupt that ends the turn; a fault that ends the process and not the board; what it costs in power.

**A rule for new code** (2026-12-31): code for programs and services doesn't assume that it runs on core 1, unless there is a good reason, which a comment gives. What to look at is whose turn it is, the floating-point unit and its settings, since core 0's firmware computes with it too, the fault handlers and the interrupts of a core.

## 8. What comes from processes.md

[processes.md](processes.md) is on hold. **Taken from it:** how core 0 reaches a process's memory (§3.1), the web server's rights (§4), SSH (§6.1), card jobs that give way themselves (§7.1), what core 0 needs to run a process (§7.2).

**Not taken:** a shell and commands outside core 0, terminals, pipes, a process table for everything. The shell stays where it is, so a login is one process and not two.

**What changed since:** programs end without a reset of core 1 and take turns, and the interpreters get places while they stay in flash. So services need no C library of their own and no second image.

## 9. Decisions

The user, 2026-12-29:

1. **These services become processes on core 1,** no unprivileged calls on core 0. Core 0's idle time perhaps later.
2. **Places of their own,** beside the four shared ones.
3. **Services first, at most half of core 1** while programs or scripts want it too. Decompression counts as a user's work (§4).
4. **The Pico 2 W keeps today's way,** from the same source, and the documentation says plainly what that means.
5. **The order of §5.** TLS is decided on with step 1's figures.
6. **The parsers for tar and zip stay on core 0 in step 1** and move in a later step. In the end all of this is to run in processes.

**Open, until there are figures. Nothing is built on either:**

- How many SSH sessions there are at once when SSH has moved. Today six.
- Whether SSH may depend on core 1: a reset of core 1 would then end all sessions. If not, SSH doesn't move. The console over USB doesn't depend on it in any case.

## 10. Not verified

- Nothing of this has run as a process. TLS and SSH ran without privilege in the emulator only.
- Every memory figure for a process, and how far both cores slow each other.
- That wolfSSL can be given a root certificate when it asks for it, so that not all have to be loaded.
- How large the patch to wolfSSH is.
