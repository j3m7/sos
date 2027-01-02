# Places for services, and decompression as the first one

> **Since 2027-01-01** `man install`, `tools/man-install.sh` and `src/man/man.c` are gone, and the
> firmware has no `man`. Where this note speaks of them it describes the time before.

Status (2026-12-29): **approved by the user** (§9 has their decisions). Built: the first three pull requests of §7. The service unpacks for `gunzip` and `zcat`; the other callers follow (PR 4). Step 1 of
[services.md](services.md). Pico Plus 2 W only; the Pico 2 W decodes as today. Figures are marked *board*, *emulator*, *worked out* or *estimated*.

## 1. What it gives

- **Whatever goes wrong while a compressed file is read ends that one command,** with a message. The board and everybody else go on.
- **Core 0 is free of the decoding:** about a quarter of what an unpack costs it (0.28 of 1.05 to 1.27 s, *board*).
- **The mechanism for TLS and SSH,** tried on the case where a mistake costs least, and the figures the next decision needs (§8).

**What users see:** the same commands with the same results and messages. `time` shows the decoding under core 1, and `ps` has a row for it. A file that breaks the decoder gives `damaged` as before.

**What it costs:** about 17 KB more SRAM while a file is unpacked, core 1's own stack if nothing else runs there, a few KB of flash, and time if the two cores slow each other much (§6).

**Not in it:** the priority for services and card jobs that give way (step 2), the parsers for tar and zip (§9, 1), compression (`gzip`, `tar c`), which reads the user's own files.

## 2. The decoder as a service

`gz.c` and zlib stay as they are but for their allocator. On core 0 a small new module, `files/unz.c`, stands in front of them, with `gz.h`'s functions under new names:

| | On core 0 | In the service |
|---|---|---|
| `unz_init()` | takes the memory, starts the service | sets up zlib in its own block |
| `unz_feed()` | gives input, takes output | `gz_feed()` |
| `unz_finish()` | looks at the last answer | says in each answer whether the data may end there, and if not, why |
| `unz_reset()` | says no: each input gets a new service | `gz_reset()` |
| `unz_end()` | ends the service, at any moment | - |

**The one new thing for callers: "not yet".** `unz_feed()` may take nothing and make nothing, and says so (`UNZ_WAIT`). The caller comes back in a later pass. Meanwhile:

- **`unz_pending()` is true** as long as an answer is owed, input is given but not used up, output is there that the caller hasn't had, or zlib holds more. So nobody takes the input's end for the data's end.
- **The caller's input counts as taken** when core 0 has copied it into the block.
- **An end or an error shows last.** `unz_t`'s state and reason change, and `unz_feed()` fails, only once the caller has had all output from before it, as with `gz.c`.
- **`unz_finish()`** is asked only once `unz_pending()` is false, so it has no "not yet". If no input came since the start, there is no answer to look at, and core 0 says "empty file" itself, as today.
- **One service for one input.** A file may have taken the decoder over, and nothing core 0 can look at would show it. So the next file of the same command gets a new service with cleared memory, and `unz_reset()` says no. (The first design kept one for all files of a command.)
- **What callers read** from `gz_t` today they read from `unz_t`: totals, state, reason, "zeros at the end". Core 0 keeps all of these.

**On the Pico 2 W** the same functions call `gz.c` directly and never say "not yet". The callers are the same for both. `unz_init_raw()`, for zip, is there in both forms too.

### 2.1 One exchange

**Two output buffers of 4 KB, each with an answer of its own beside it, and one buffer for input.** So the service decodes the next piece while core 0 writes the last one.

1. Core 0 copies up to 4 KB of input into a part of the service's memory that the service can only read, writes how much it is, and gives a *word*: core 0 counts its words, and a word is new input, or a buffer given back.
2. The service decodes until the input is used up or an output buffer is full. It writes what it took, what it made, whether zlib holds more, how it stands, and the answer's number. Then it wakes core 0.
3. It goes on with the other buffer if that is free, and there is input left or zlib holds more. Otherwise it waits for core 0's next word.
4. Core 0 takes the answers in order in `unz_feed()`: it checks each (§4) and copies the output to the caller, in several calls if the caller takes less. Then it gives the buffer back. New input goes in when the last is used up and the caller has some, at once or much later.

So an answer carries up to 4 KB of output even for `man` and `http`, which take 1 KB at a time.

The service calls nothing but "my answer is there" and "wait for word n". It has no files, no network, no clock and no random numbers. **Whether there is an answer** core 0 learns from the runner's count, not from a word the service writes.

**Waiting is right** when there is nothing to do: no input and nothing held by zlib, or no free buffer. That may last, if a download is slow. **It is a fault** when core 0 has given all its words, no answer lies unread, and input is still not used up or zlib still holds more: then each side would wait for the other for ever.
Waiting for any word but the next is a fault too. Such a service is ended. Core 0 looks at the wait first and then, after a barrier, at the count of answers. The other way round, an honest service that answers and waits between the two looks would seem at fault.

**It runs on while core 0 reads its answer,** unlike a service that waits for its call (services.md §2). So core 0 copies an answer's few words once and checks the copy, and copies the output once. If the service changes the output meanwhile, it only changes its own wrong output.

### 2.2 The callers

| Caller | Today | Change |
|---|---|---|
| `gunzip`, `zcat` (`gzip.c`) | one piece in a pass; ends the decoder after each file | waits for core 1's wake; a new service for each file |
| `tar` (`tarread.c`) | one piece in a pass; knows `TARREAD_WAIT`, for a pipe | an answer of its own, `TARREAD_DECODING`: wait for core 1's wake |
| `pkg` (over `tarread.c`) | takes what it doesn't know for "go on" | waits as `tar` does |
| `unzip.c` | one piece in a pass; "its data ends early" if there is no input left | waits, and asks `unz_pending()` first |
| `http.c`, for scripts that ask for gzip | up to 16 pieces in a call; input left with no output is "damaged" | "not yet" is "no data yet"; the body isn't over while `unz_pending()`. The limit for silence waits while an answer is owed; the least speed of 4 KB a minute goes on, as it stops padding without end |
| `man install` (`man.c`) | one piece in a step | waits |
| time zones (`tzzone.c`) | a loop over the whole bundle, for a download and for `--from` | both become jobs in steps |

**Each waits for core 1's wake and for what it waited for before** (the network, the terminal), with a time limit, or core 0 would sleep through the answer or never sleep.

When all six are done, a check after the link makes sure that on the Plus 2 W nothing but the service calls `gz.c` for decoding.

**When there is no decoder to be had:** `http` then asks for an answer that isn't compressed, as it does today when memory is short. The others say `not enough memory`, or whose core 1 is.

### 2.3 How many

**Four at once.** Two web requests can have one each. Archive commands run one line at a time on the whole board (`bigjob.h`), and a line such as `zcat a.gz | tar xz` needs two. A fifth is refused with `core 1 has no turn for another service ('ps')`: a longer
chain of decoders, or `timectl zone install` beside all of these.

## 3. A place for it

**From "Scripts beside programs", unchanged:** the function that lays out a task's memory; the calls `ASK` and `WAKE`; the helper for the image's regions; name, `ps` row, kind of fault and patience of a place.

**New here:**

- **Slots.** The turns go over a short table of pointers: the four shared places (two in main today, four with the pull request in review), then four for services, empty most of the time. Core 0 fills the record first and then the slot, and only an empty one. Core 1's loop alone empties one, and reads a slot once for each look. So neither changes it under the other's eyes. An unused one costs 4 bytes.
- **A service brings its place along.** Its record (registers, protection table, what core 0 knows of it) and the runner's 2 KB stack lie in the same piece of SRAM as its block, but in no region of its table.
- **The end is said by the loop.** Today a place says itself that it is over, while it still stands on its own stack. For memory that is freed afterwards that is too early. So the place only marks it. The loop, back on its own stack, books the time, takes the
  table out of the protection unit, forgets the place, and as the last thing it does empties the slot. Only then may core 0 free the memory. Programs and scripts end the same way, so that there is one way.
- **Ending at any moment.** `unz_end()` is called whenever a command ends, Ctrl-C included. It marks the place, rings, and waits a moment, 1 ms at most, which is nearly always enough. Otherwise core 0's loop frees the memory later, when the slot is empty; until then it belongs to nobody else. Core 0 finds it through a list of its own, not through the slot.
- **The fault handler** keeps the bounds of the last program that ran. The loop takes them back at the end as well, so that they never name freed memory.
- **If core 1 is reset,** its loop can't empty the slots, so core 0 does, after the reset. Each decoder's caller is told, and the memory is freed.
- **"Is core 1 in use?"** and the end of core 1's task count services as they count programs. `sd unmount`, `poweroff --halt` and card jobs see them.
- **Turns:** as a program. Decoding is a user's work and has no priority (the user, 2026-12-29).

### 3.1 Memory

| | KB | Where |
|---|---|---|
| zlib's state | 7 | SRAM, as today |
| input 4 (the service can only read it), output twice 4 | 12 | SRAM |
| the service's stack | 1.5 | SRAM; 0.3 used (*emulator*) |
| the runner's stack, record, answers, request | 3 | SRAM |
| **together** | **about 24** (*estimated*) | |
| zlib's window | 32 | PSRAM; in SRAM if PSRAM is full, as today |

*Measured* (dev-4): the service takes 26,116 bytes of SRAM and 40,964 of PSRAM, `gunzip` as a whole 36 KB of heap.

Before this it was 7 and 32. Core 1's own 12 KB (36 before "Scripts beside programs", PR 3) come on top while nothing else runs there. The start check asks for all of it and leaves `heap_reserve()` free, as for a program. Memory of a service that is just ending
counts as not there yet.

**Regions, 7 of 8:** image, code in RAM, shared read-only variables, core 0's words with the input, stack, block, window.

**No fixed variables,** so nothing is swapped, and it could run on either core one day (services.md §7). zlib's memory comes from the block: two pieces, both known before the start.

## 4. What core 0 checks

The service's answer is a stranger's word. Core 0 copies it once and looks at the copy:

- it took no more than it was given, and made no more than was asked for;
- it got on: it took something, made something, or says that it failed or is at the end. One empty answer is allowed after a full one, since zlib can't know that nothing is left when input and room run out together;
- it went as far as it could: an answer that isn't the last one filled the buffer or used all input, or it is the one after a full buffer. So a piece of input has an end of answers, about 1,000 at most;
- for gzip, `unz_finish()` says "whole" only if core 0 has sent all input the caller gave and the service has used it; that the data is at its end only a decoder for zip's data may say. For zip's data the end comes before the input's, as today, and `unzip` compares size and CRC;
- in all, not more than 1,032 times the input came out, which is as much as the format can give;
- **a reason is a number,** and core 0 has the text for it. An unknown one is "corrupt data".

Core 0 counts input and output itself. The limits (1 MB for man pages, the size in a zip's directory), the CRC of a zip's entry, and every hash of a package or a download stay with the callers, on core 0, as they are.

**What it can read beyond its own:** the firmware's code and constants, and the few variables that every task on core 1 may read. One of these is the check value of the stack protector, so a wrong decoder can write it into its output. That is accepted, as for scripts ([script-box.md](script-box.md)): alone it opens nothing, and it is another one after each start.

**It may make two calls only,** "my answer is there" and "wait for word n". Any other ends it: one that sleeps would look to core 0 like one that others keep from its turn.

**What a wrong service can still do:** give wrong output for the file it was given, too little of it, or too much within that limit, and call it whole. `gunzip` then deletes that input as it does after any good file. The author of the file could have written such
content into it anyway. Nothing else is within its reach.

## 5. When it goes wrong

| | What happens |
|---|---|
| a fault | the service ends. The command says `<file>: damaged (the decoder was stopped)` and the log has the address. It is the firmware's mistake, so `health` counts it |
| it computes without end | after 1 s *of its own time on core 1* for one piece it is ended, with the same message. 4 KB of output take 1 to 2 ms (*board*), so a busy core 1 doesn't end a good one |
| Ctrl-C, the end of the session, `user del` | the command ends as today, and the service with it |
| core 1 has to be reset | all on it end. The command says so |
| it waits although it has work and room (§2.1) | ended at once, the same message |
| a card job wants core 1 | it is refused and named, as with programs, until step 2 |
| the card is taken out | the command ends as today, and the service with it |

`ps` shows it as `unpacking`, with the user and the command it works for. `kill` takes the service off core 1, and that file fails with `stopped ('kill')`.

## 6. Time

With two buffers both cores work at once, so the slower side sets the time. For 208 KB that become 567 there are about 139 pieces of output, and 51 times the service waits for new input, 0.46 ms each on an idle board (*board*). *Worked out* for the best case, in which their work
overlaps fully. How well it does isn't known, nor how much the two cores slow each other:

| | Today (*board*, dev-4, main c4d9f77bd) | Neither slows the other | Both 1.5 times slower | Both 2 times | Both 3 times | 10 % over today at |
|---|---|---|---|---|---|---|
| `gunzip -c` into `wc` | 0.54 s | 0.31 s | 0.45 s | 0.59 s | 0.87 s | 2.0 times |
| `gunzip` to a file | 1.10 s | 0.85 s | 0.99 s | 1.13 s | 1.41 s | 2.3 times |
| `tar xf`, 30 files | 1.40 s | 1.15 s | 1.29 s | 1.43 s | 1.71 s | 2.4 times |

"Slower" holds only while the service runs. Full overlap is least likely in the first row, where both sides have about the same to do: without any it would be 0.63 s before the cores slow each other. **Expected: 1.5 times,** so all three somewhat faster than today. That is a guess. A hash on core 0 took 3.4 times as long beside a computing script (*board*, 2026-12-08, in the slower flash mode), so it can also come out worse
than the limit. PR 3 measures it before anything else.

**With one buffer** `gunzip -c` into `wc` would be 16 % slower even if nobody slowed the other. So the second one is there from the start.

**Not in these figures:** the copies, a busy main loop (each exchange then waits longer), and the launch of core 1. Main has a faster flash mode since, so today's column is measured again first. Web answers and `man
install` have no estimate; both are measured.

### 6.1 Measured after PR 3

dev-4, 2026-12-31, main 1b24daec5 against 0a26af9a6. Unpacking: functions at equal places, three link orders with two rounds each; the ranges are over the orders.

| | Main | With the service | Change |
|---|---|---|---|
| `gunzip` to a file | 598 to 606 KB/s | 682 to 702 KB/s | 15 % faster |
| `gunzip -c` into `wc` | 1,405 to 1,476 KB/s | 2,017 to 2,131 KB/s | 44 % faster |
| `tar xzf`, 30 files (still on core 0) | 409 to 423 KB/s | 412 to 416 KB/s | none seen |
| 30 tiny files in one `gunzip`, each a new file (one sample a series) | 9.4 to 10.5 ms | 13.2 to 13.9 ms | over a third slower: the start |
| the same, each replacing a file | 140 to 144 ms | 147 to 151 ms | 5 % slower |
| `gunzip -c` of 5 bytes into `wc` | 5.2 to 5.9 ms | 7.9 to 10.3 ms | about 50 % slower: the start |
| core 0's longest pass, into `wc` / to a file | 43 / 130 ms | 29 / 130 ms | one run each |
| flash, fixed SRAM | | 4,768 and 44 bytes more | |

**Each file pays for a start,** 3 to 4 ms in this table, since each gets a new decoder. Most of it was the clearing of the 32 KB window in PSRAM: 2.6 ms, *measured*.

**With the faster clearing** (`src/core/core1_clear.c`) and several scripts at once, dev-4, 2026-12-31, one build, so not at equal places with the table's: 704 KB/s to a file, 2,013 KB/s into `wc`, 12.6 ms for a tiny new file
(main 9.8 then), 7.4 ms for five bytes into `wc`. About 27 % more for each tiny new file is what remains, and the user accepted it.

**Beside two scripts that compute,** each with 2 MB: 22.9 MB into `wc` in 26.5 s, a tiny new file in 25.6 ms, and both scripts kept what they had. 110 KB of SRAM were free in one piece, so the service had its room. With 89 KB free `gunzip` says what it needs and
that 64 KB stay free.

**What other programs lose.** A program that computes gets its even share of core 1 beside the unpacking. One that uses only registers and takes 3.0 s alone takes 6.7 s beside `gunzip -c` into `wc` (2.25 times) and 5.25 s beside `gunzip` to a file (1.75 times). On main it is 1.32 times in both cases, though the program has core 1 to itself there: core 0's work slows it, by the cache or the bus.

**A start** clears 24 KB of SRAM and 32 of PSRAM: about 3 ms (*worked out*). Launching core 1 when it is parked comes on top and isn't measured. On dev-4 a `zcat` of five bytes takes 5 ms in all, 7 when core 1 was parked. A command with many small files pays the start for each.

## 7. Pull requests

| | What | Tests | Board |
|---|---|---|---|
| 1 | `unz.h` over `gz.c` as today, and "not yet" in all callers but the time zones, each with its wait. One decoder for all files of a `gunzip`. No other change in behaviour | the callers' tests, with "not yet" given at random and for a long time; input and room that run out together; `fuzz_gz`, `fuzz_http` | both kinds: the smoke tests for archives |
| 2 | Slots, and the end said by the loop. Programs and scripts only | QEMU: a ring and an end at each instruction, record and stack overwritten as soon as the slot is empty; 200 ends beside one that runs | dev-4: the programs' and scripts' tests, 1,000 starts and ends |
| 3 | The service, for `gunzip` and `zcat`. `unz_init()` is told which way to take; the others say "direct" until PR 4 | §7.1 | dev-4: §7.1 and the figures of §8 |
| 4 | `tar`, `pkg`, `unzip`, `http`, `man install`; the time zones in steps; the check after the link; manual, services.md, and in the security design what holds for which board | the callers' tests in both forms | both kinds: archives, a package, a page over gzip |

After PR 3 the figures go to the user. PR 2 changes files of the session that works on the turns, and is agreed with it first.

### 7.1 Tests of the service

| Where | What |
|---|---|
| PC | `test_gz` through the exchange, every size of piece; the same output and the same error as `gz.c` for each damaged file in the corpus. A fuzzer that plays the service and answers anything at any time: core 0 never reads or writes outside, and never waits for ever |
| QEMU | the real switch: a service that reads and writes a neighbour, core 0, its own record; one that waits although it has work; one ended at every instruction; a reset with one at work |
| dev-4 | the same hostile services in a test build, beside a program that watches its own memory; four decoders beside four programs; Ctrl-C at random moments, 1,000 times; an empty file; an answer and a wait between core 0's two looks (PC and QEMU); a pipe that stays silent for a minute; core 1 reset with a decoder at work; the card taken out; a `gunzip` of 200 files; no PSRAM left; `gunzip` alone and beside four programs that compute |

**Each protection is taken out once** to see its test fail.

## 8. When we stop and ask

| Measured on dev-4 | Expected | Stop and ask at |
|---|---|---|
| `gunzip` to a file, `gunzip -c` into `wc`, `tar xf`, each alone | not slower | more than 10 % slower, any of them |
| A script's web answer over gzip; `man install` | not known | more than 10 % |
| The start of a service, core 1 parked | under 5 ms | more than 10 ms |
| SRAM for one | 24 KB | more than 28 KB |
| Flash for all of it | 6 KB (*estimated*) | more than 12 KB |
| A program alone against main, after PR 2 | the same | more than 2 % slower, beyond the spread between runs |

**At once, whatever the figure:** the watcher finds a wrong value, core 1 has to be reset, or the board restarts.

**Measured for the decision on TLS,** without a limit of its own: how long an exchange takes with a busy main loop, and how much core 0 is slowed while a service runs beside it.

## 9. Decisions (the user, 2026-12-29)

1. **The parsers for tar and zip stay on core 0 for now** and move in a later step of their own ([services.md](services.md) §5). They are small, our own, without a heap, and fuzzed. Moving them means a second kind of exchange for every file in an archive.
2. **Up to 10 % slower is acceptable,** for every kind of unpacking. Above that the work stops and the user gets the figures.
3. **The design is approved for building,** in the four pull requests of §7, once a script runs beside programs. After PR 3 the measured figures go to the user before PR 4 starts.

## 10. Not verified

- How much of the runner's own 2 KB stack a service uses at most. A script's runner, which is the same code, used 1,140 bytes.
- How much of the service's 1.5 KB stack it uses on a board; 0.3 KB in the emulator.
- On a board: a reset of core 1 while a decoder works, the card taken out while it works, PSRAM full, and a pipe that says nothing for a minute. The PC tests cover the reset and full PSRAM, not the other two.
- The fuzzer of §7.1 that plays the service. Its place is taken for now by hostile decoders (on the PC and in test builds on the board) and by tests with every size of piece.
- What the start costs with `tar`, `unzip` and web answers, which don't use the service yet.

## 11. The review

2026-12-29, by an agent that hadn't seen the reasoning; its main points were checked against the code. **It changed:** what "not yet" means for each caller (§2), since several would have taken it for the end or for damage; good data that the first checks would have refused;
what a wrong service can still do; a reset of core 1; a service that waits for ever; `gunzip` with many files; three decoders, which weren't enough. A second look at the corrected note changed when an end and an error show, and which of `http`'s limits wait. The second
output buffer came after a question about the first figures, which broke this note's own limit.
