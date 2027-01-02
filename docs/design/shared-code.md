# Sharing a program's own code

Status (2026-12-31): **built; every C program is made so without an option** (the user, 2026-12-31). §5 has "As built" and the figures; the rest is the plan as it was. Next is the shared C library
([shared-library-trial.md](shared-library-trial.md)). §9 has whose memory it is, §10 how to see what is shared. Pico Plus 2 W only.

A program that is started twice keeps its code in memory once. The figures are from `sdk/tools/shared-sums.py`, with the compiler at 01a27323 (j3m7/tinycc) and
musl as on main. **Counted** means read from the programs' object files. **Worked out** means what those counts would cost with r9: nobody has built that yet.

## 1. In short

- **It can be done before any shared library, and nothing of it is thrown away later,** if the files are FDPIC from the start: one module, without names, without a table of jumps.
- **It costs next to nothing.** With r9 a program that is one module gets *smaller*, by 1 to 4 %, because its variables are cheaper to reach.
- **It saves from the second copy on:** 289 KB for `mail`, 119 for `irc`, 52 for Tetris, 338 for `cc`.
- **But a copy is more than its code.** `mail` takes 1,435 KB, most of it heap and variables, so a second one gets only a fifth smaller. `irc` and Tetris are halved.
- **Five steps,** each with a point where we'd stop. The first, addresses by r9, is a step of #2126 anyway.

## 2. What it saves

Bytes for two copies. Each program's own variables, heap and stack are left out, as they are the same in all columns.

| Started twice | Today | Code shared, plain function pointers | **Code shared, FDPIC** | C library shared too |
|---|---|---|---|---|
| `mail` | 607,664 | 309,014 | **312,088** | 400,507 |
| `irc` | 258,104 | 135,432 | **136,318** | 209,310 |
| Tetris | 126,190 | 73,133 | **73,427** | 147,911 |
| `cc` | 682,524 | 335,654 | **336,388** | 399,581 |

What that is of a whole copy, with its variables, its heap as built today and its stack (`cc`: the 2 MB of its Makefile):

| | One copy today | The second saves | |
|---|---|---|---|
| `mail` | 1,435 KB | 289 KB | 20 % |
| `irc` | 234 KB | 119 KB | 51 % |
| Tetris | 115 KB | 52 KB | 45 % |
| `cc` | 2,724 KB | 338 KB | 12 % |

A program that doesn't say what heap it needs gets 2 MB for everything, code included. Its second copy then takes 2 MB less the code, as the default is made to be that (§9). **Since 2027-01-01** it gets a heap of 1 MB, and its variables and stack on top, as one that says its heap; its code lies beside that.

**The worth depends on use:** whether two people, or one in two sessions, run the same program. Nobody has counted that.

## 3. With or without FDPIC

Two ways to share only a program's own code:

| | r9 set once, plain function pointers | **FDPIC, one module** |
|---|---|---|
| Function pointers | an address in the code | a pair of words, made by the linker |
| Two copies of `mail` | 309,014 | 312,088: 1 % more |
| Speed | no cost | three loads more for each call through a pointer. In "sort", which does it 45,501 times, 3.3 % more instructions; in the other seven programs nothing |
| The file | needs a mark of our own: ELF as such says that code and data keep their distance | OS/ABI 65, a standard |
| GCC and GNU ld as a check | GCC yes (`-msingle-pic-base`), the file no | both |
| When the shared library comes | pointers, their relocations, tests and every file on the cards are made again | stays |

**Decided (the user, 2026-12-31): FDPIC from the start.** The 1 % is what the simpler way would save, and it would be thrown away.

**Left out until the library comes,** because one module needs none of it: names and their search, `DT_NEEDED`, the table of jumps (PLT), a second region for a library, the list of offered names.
What is needed: OS/ABI 65, `DT_PLTGOT`, relocations 114 and 115 (our own: an address that moves with the code, or with the data) and 164 (`R_ARM_FUNCDESC_VALUE`). So the routine in the box stays about as simple as it is.

## 4. The compiler: to be settled before other work

(Checked by the compiler's session, by reading.) These bind the steps "addresses of globals" and "local variables in registers" of #2126.

**1. r9 holds the start of the module's table (`DT_PLTGOT`), and nothing else, ever.** Also in static programs, in assembly, and in the runtime's helpers, where it isn't a scratch register even if it is saved: a turn may end anywhere.

**2. The order of the data:** large variables with values, the table, the small ones, sections of the program's own, and large ones without values. (Built so on 2026-12-31. What has no values must come last in the file, and large ones with values would push the small ones without out of reach. A large one is found with 32 bits, in both directions.) `movw` reaches 64 KB from r9. `mail` has 351 KB of variables, so not all of them fit, and the compiler has to know which ones do:
- **small** is a variable of at most 1 KB, by its type. It is reached with two instructions;
- **large,** or of unknown size (`extern char buf[];`), takes four, as today. That form is right for a small one as well, so taking a small one for large costs time and never correctness. The other way round is possible only in a faulty program (`extern int x;` here, `int x[5000];` there), and then the linker refuses it: a small access has the relocation that checks for overflow (89), and a large one those that don't;
- names that the compiler makes itself, for strings, constants and tables, have no type to tell their size. They go by pc, or as large;
- if the small ones pass 64 KB, the linker says so and stops. The limit is an option, as RISC-V's `-msmall-data-limit` is.

| Variables up to | `mail` | `irc` | Tetris | `cc` |
|---|---|---|---|---|
| 1 KB: their bytes, and their part of all accesses | 19,482, 54 % | 4,493, 65 % | 1,096, 60 % | 2,838, 96 % |
| 2 KB | 41,919, 61 % | 6,557, 65 % | 2,128, 60 % | 6,191, 96 % |
| 4 KB | **78,645**: too many | 15,361, 75 % | 6,224, 65 % | 6,191, 96 % |

**3. The forms:**

| | Today | With r9 |
|---|---|---|
| Load or store of a small variable | `movw`, `movt`, `add lr, pc`, `ldr`: 14 bytes | `movw lr, #offset`; `ldr rt, [r9, lr]`: 8 |
| Load or store of a small `float` or `double` | the same with `vldr`: 14 | `movw`; `add lr, r9`; `vldr`: 10, as `vldr` can't add two registers. The sums count it so |
| Load or store of a small 8-byte value in two registers | two whole ones: 28 | `movw`; `add lr, r9`; `ldr`; `ldr`: 14. The sums count 16, so a little too much |
| Address of a small variable | three, 10 bytes | `movw`; `add rd, r9`: 6 |
| Large variable | the same three | `movw`, `movt`, `add rd, r9`: 10 |
| Constant of the same file, without addresses in it | by pc | by pc, unchanged |
| `extern const` of another file | by pc | from the table, `ldr rd, [r9, #n]`: the compiler can't know on which side it lies |
| A function's address | by pc | a pair in the data: `movw`; `add rd, r9` |

Not counted: what lies in the first 4 KB behind r9 could be loaded with one instruction, `ldr.w rt, [r9, #n]`, 4 bytes. But the compiler would have to know the place, and only the linker does. A later step, if at all.

**4. r9 is loaded again only after a call that can leave the module:** through a pointer, or to a function that is declared to be outside. The earlier rule loaded it after every call to
another file, as the compiler doesn't see where that goes. It can be told: C's own headers mark the library's functions, all else is hidden, and ELF has the bit for it (`STV_HIDDEN` on an undefined
name). The compiler's own argument for this (`outside` in `call_sym()`) doesn't serve: today it means "not defined so far in this file". The linker refuses a hidden name that isn't in the module, so a mistake can't become a wrong program. In one module that leaves the calls through pointers alone. That holds with four conditions:
- **The linker checks each object file's reference by itself,** before it merges them. One file with the header and one with its own `int printf();` end in the refusal, not in "one of them says outside".
- **Calls the compiler makes itself are hidden references:** its helpers, and `memmove()` for a structure over 32 bytes. Each module has its own copy of those.
- **An object file of today's form is refused in an FDPIC link,** also as a member of an archive: its code finds data by pc, and shared that is wrong without anyone noticing. So every object says which form it is, and `libc.a` and the runtime exist in both.
- **The same holds for variables.** A program that declares `extern char **environ;` itself, as POSIX has it, or `optind` by hand, is refused with a shared library. The message names the header; or the program stays static. One module isn't touched by this.

**5. Registers for local variables, later:** r4, r5, r6 first (16-bit forms reach them), then r10, r11, and r8 last. r7 stays the frame, r9 stays ours. r8 is last because a copy of r9 in it would
make "load again" a 16-bit `mov` and no access to memory; whether that pays is measured then.

**What it brings,** counted in the emulator by how often each address runs. The most it can be, if every variable were near:

| loop | hash | sort | strings | 64-bit | double | parse | zlib |
|---|---|---|---|---|---|---|---|
| 5.6 % | 1.0 % | 1.3 % | 0.8 % | 11.4 % | 0.1 % | 10.8 % | 0.2 % |

"loop" gets nothing at the limit of 1 KB: its variables are arrays of 2 and 8 KB. So the step is worth having for size and for sharing, and as a gain in speed it is small in most programs.

**Decided (the user, 2026-12-31): "addresses of globals" is built as r9 at once,** as the first step here, not first as a better pc-relative form that is then replaced.

**GNU ld can't check our object files in this form.** The relocations are standard (`R_ARM_THM_MOVW_BREL` and its two relatives, 87 to 89), but GNU ld 2.47 doesn't subtract the base (read in its
source), and GCC's own FDPIC objects use others. So the earlier order "our generator with GNU ld first" falls away. Instead our linker is checked against `readelf` and the emulator's strict loader, and GCC's finished files check our loader. GNU ld
leaves `DT_PLTGOT` out of a file without a table of jumps, which one module never has (shared-library-trial.md §3): GCC's test files need a small linker script that puts it in, or a jump that brings the table along. To be tried first in step 2.

## 5. The loader

**In memory:**

```
shared part:  | header, relocations, code, constants |          one, made by core 0, read and run, a count of its users
copy A:       | table, variables | heap ... | stack | arguments |    its own arena, read and write
copy B:       | table, variables | heap ... | stack | arguments |
```

- **Two bases.** Each address in the file says with which of the two segments it moves (shared-library-trial.md §4). `R_ARM_RELATIVE` (23), which doesn't say it, is refused in such a file.
- **Every relocation lies in the data,** which is each copy's own. Nothing is written into the shared part once it is loaded.
- **The fix-up routine runs from the firmware's flash,** through a region that covers it and nothing else (32-byte steps, filled up). Today it is copied behind the program's code, which is no longer possible. It has no data and calls nothing, and the build checks that already. Three things beside the region:
  - its return, the `svc #0` that core 1 writes behind the copy today, is linked in, inside the same region;
  - its section begins and ends on 32 bytes, filled up with an instruction that faults, and `tools/link-orders.py` must no longer take it for code that is copied to RAM;
  - the region is in this one place's table, and only during its start: a turn of another program in between doesn't have it. It goes on every way out of the start. A fault inside it has an address in flash, and must still end only that program.
- **Regions:** two while it runs, as today, and three during the start.
- **The check of a call's addresses** gets the shared part as a range for reading only. A call that makes core 0 write must never reach it.
- **Its place in the cache** is a choice like the arenas' (`CORE1_ARENA_AT`), which was measured with the code at the arena's start: the worst places took 1.3 to 1.9 times as long. Now the part's place decides that, and it is measured again.
- **Where it lies:** arenas are cut from the end of the free PSRAM. Shared parts come from its start, or one that outlives its first user would split the pool.

**The start:**

1. Core 0 opens the file with the starter's rights and the `x` bit, **each time,** before anything is looked up.
2. May it be shared? If not, the copy gets its code for itself, by the same way, and is never in the list. The check, which any error answers with "no":
   - it is made on the open file, not on its path: a regular file, owner 0 exactly, no write bit for group or others;
   - the path is absolute, without `..` and without a link in any part, and each directory up to the top is owner 0 and has no such write bit, sticky or not;
   - it is asked with core 0's own rights, as the starter may be unable to look into a directory.

   For a library the answer "no" ends the start (shared-library-trial.md §12).
   `files_untrusted_why()`, which makes a warning today, is too lenient for this in each of these points.
3. Core 0 reads the file from start to end and hashes it, code and data. The data goes into the new arena.
   - **No part of the same length is there:** the code goes into a new part at once. One reading.
   - **There is one:** the code is only hashed. At the end the part is looked up by the hash, and the reference is taken in the same pass of the main loop. What was seen at the beginning doesn't count: it may be gone, and another may lie in its place.
   - **It wasn't the same, or it is gone:** the start begins again with a part of its own, and reads **code and data** anew. So both are always from one reading, also when the file was replaced in between.
   - **A new part that turns out to be there already,** as another start made the same one meanwhile: this start takes the other and frees its own. That is safe, as the hash covers the data too, and the addresses are put in only in step 4.
   - **Two starts at once:** one that finds a part of its length still being loaded waits, and compares then. It waits for one other start at most: if that one fails, is killed or takes longer than a limit, it compares with another that is ready, or loads a part itself. So nobody can hold up others by starting and killing programs.
   - **The file's head is read before that,** to know how much memory is needed. The same bytes come by again in this reading and are compared. If they differ, the start ends with "the file was changed while it was read". Otherwise the sizes could be from another file than the hash.
   The hash is over bytes that core 0 has read itself. So a mistake in the check of step 2 still can't put a user's byte into another program's part.
4. The routine relocates the data. The program starts with r9 set.

**The list of shared parts** (`src/core/parts.c`) has for each part its hash, the length of its file, its place, its users, and "being loaded" or "ready". The rules that matter most:
- **How many use a part isn't kept as a number.** The part has a list of references, one in each program's record, and "how many" is that list's length. So it can't differ from what `progmem` shows.
- **The reference is given back together with the program's memory** (`core1_place_give()`), never by a mechanism beside it. A second release does nothing, as that reference is in no list any more.
- **To join a part takes** the same hash, the same length of the file and the same size of its code. A path or a time is never enough. A library is never taken for a program, nor the other way round. For libraries there is a second way, without reading the file again (§11).
- **A reference is checked before it is followed:** it must name the part whose list it is in, and a list can't be longer than there are records. Else SOS stops with a message, as with a damaged heap. A record that was moved or used again would otherwise free code that others run.
- **It has eight lines.** A program or library that finds none is loaded all the same, and nobody shares its code. References there can be 20: four programs with four libraries each. The build checks that number where the records are.

**Who may share with whom.** Everybody with everybody, but only files that root alone can write:

| Who starts | Which file | Its code |
|---|---|---|
| anybody who may start it, root too | passes the check of step 2 | shared with all who run a file of the same content that passes it too |
| anybody | doesn't pass: in `/home`, in root's directory but writable by a group, by a link | its own, never in the list: nobody joins it, and it joins nobody |
| anybody | a library that doesn't pass | the start ends |
| anybody | passed once, and no longer does while programs run it | they keep the part; new starts get their own |
| anybody | asks not to be shared (below) | its own, never in the list |

The gate `/sys/bin/native` and the `x` bit are asked first, at each start, on a secured board too. Only then comes the list.

- **Can a user make root's program run their bytes?** By the list, no, for two reasons, and each is enough. Their file is never in it. And root's program only joins a part whose hash is that of the bytes core 0 has just read from root's own file.
- **Can a user get at a program they may not start?** No: the `x` bit is asked at each start, before the list is looked at. That a part is in memory gives no right.
- **Can a user change a part others run?** Every program has it for reading and running only, root's too, whatever rights root's programs get for files. Core 0 writes it only while it is being loaded, when nobody runs it.
- **The file is replaced while programs run it:** they keep the old part. The next start reads the new file, and its hash is another.
- **Two paths with the same content** share a part, if both pass, however long their names are. The bytes are the same, so it makes no difference to either program.
- **What a user can learn:** that somebody runs a program, which `ps` says anyway, and the hash of a file that they may be able to run but not read. With a shared cache line, one program could also time which code of the other has just run. That is possible in part today, as all programs share the 16 KB cache. Passwords and TLS keys are handled in the firmware, not in these programs' code. Two things would change that: copies that run at the same moment on two cores, where a counting loop is a fine clock, and a program that computes with a key of its own, as one for backups would. **Before such a program is written, its file gets a mark that keeps it out of the list,** or its code takes the same way whatever the key is.

**The directories above the file: for a program's code they don't matter, for a library they do.** The check of step 2 asks for both all the same.
- **A program's own code:** the hash is over the bytes read from the open file, and that file is root's. Who can write a directory above it can only put another of root's files under that name, by a rename or a link. The starter has named the file, runs what it holds, and would do so without sharing too. Nobody else's program is touched.
- **A library:** here the starter hasn't named the file, the program has. Who can write `/var/lib`, `/var` or `/` could put an older library of root's there, one with a mistake that is known, and root's next program would run it. The owner and the hash are right then, and only the directories speak against it.
- **Why both all the same:** it is one function, and the stricter answer costs a program only the sharing. It reads a few directories more at each start. If that shows in the 50 ms, the program's half can go without a loss of safety, but not the library's.

**What a user built in their home isn't shared,** not even two copies started by the same user. It would be safe, as the hash decides. But the rule "only what root alone can write" is one sentence, and nobody has to ask what a user might do with a part. The manual of `native` says so, and the way: root installs it for all, `sudo pkg install ./<archive>.tgz` (`--unsigned` if no key signed it), or copies the file to `/var/bin`.

**When a start or a program is cut off:**

| When | What happens |
|---|---|
| waiting for another start, or comparing | it is no user yet: nothing to give back |
| loading a part | it is the only user, so the part goes with it. Who waited for it loads one itself |
| running, others run it too | its reference goes, the part stays |
| running, as the last | the part goes, but only once nothing of the program runs and no request of it is in work, as for its memory today. If the program can't be stopped, core 1 is reset first, and both are given back after it |
| while it is told to give back its memory a second time | nothing |

**What the wiring has to see to** (from the auditor's reading, 2026-12-31):
- **Two ways give a place's memory back,** `core1_place_give()` and `core1_place_end()`, which may do it later from core 0's loop. Both give back the reference, and only once nothing of the program runs. For a place that a service brings, the record lies in the memory that goes: the reference first.
- **What a part being loaded waits for** is listed: core 1 has to clear the program's memory first, so also for the turns of other programs. The loading goes on from the main loop, as today, and never from the starter's connection, or a starter who stops reading could hold it.
- **The limit for waiting,** with a test in which the other start never ends.
- **Privileged code writes for a program only into its data:** `box_may()` and `box_frame()` stay the only ways, with the part as code. A hostile test for each call that writes, with its target in the part, and one for a call made with the stack pointer in it. With root's programs having root's rights, this is what stands between a user and root.
- **What `progmem` asks while it goes through the list** mustn't let the main loop run.

**As built** (2026-12-31: `src/native/codeload.c` loads the code, `src/native/run_host.c` starts it):
- **The code's memory is taken before the program's own,** so the code lies at the start of the free PSRAM and the message about missing memory says what is left beside it. Within each 8 KB of the cache's way it lies where an arena's start does (`CORE1_ARENA_AT`).
- **A start that finds a part to compare with takes no memory for code.** If it needs some after all, as the file was replaced, it takes it then, and may fail then: "not enough memory for its code".
- **Core 0 may read the code while core 1 still clears the program's memory.** It stops before the first block of the file that has data in it. So nothing here waits for core 1 but the data.
- **While it is loaded, the program's table has its data alone.** Where its code will be may not be known yet. Core 1 makes the full table when core 0 says that all is loaded, before the routine runs.
- **The wait for another start is 2 s at most,** from the first look. Then it loads its own. If the other one is done after all and has the same, one of the two is given back, as with two starts at once.
- **The memory goes back by one hook:** `core1_place_beside()` names a function that is called once, after a place's own memory has been given back, whichever of the two ways gave it. For a place that a service brings, what the hook gets must not lie in that place's memory.
- **No hash to be had** (the chip's block is busy and there is no memory for wolfCrypt's): the start has code of its own, not in the list.
- **The mark that keeps a program out of the list** has its bit in the file's note (`SOS_NOTE_OWN_CODE`). It is refused today, as every unknown bit there; what it does comes with the first program that needs it.

**Measured** on a Pico Plus 2 W (2026-12-31), `mail` in two parts against the same in one part:

| | One part | Two parts, shared |
|---|---|---|
| start, no other copy runs | 298 ms | 274 ms |
| start, another copy runs | 299 ms | 224 ms |
| memory of one copy | 1444 KB | 1452 KB |
| of two | 2888 KB | 2610 KB |
| of four | 5776 KB | 4924 KB |

After the last copy has ended, nothing of it is held.

`cc`, whose two copies share 333 KB, starts in 328 ms, and in 266 ms while another one runs; in one part it took 378 ms. It builds itself on the
board in 25.7 s instead of 28.2 s, with the same bytes as on a PC.

**The default** is a line in the compiler's `config.h`, which `sdk/tools/build-cc.sh` writes, so the PC's compiler, the packages and `cc` on a board have it from
one place. `-mno-fdpic` turns it off. A library of each form on a board would take its space twice, so there is only the one; on a PC `SOS_CC_FORM=one`
makes compiler and library for programs in one part, for comparisons.

**Nothing here takes core 1 for granted** (the user, 2026-12-31: core 0's idle time may be used one day; new code that needs core 1 says why in a comment). Two copies of one program may run at the same moment, one on each core:
- The routine has no data of its own, and all the loader knows is in the program's record and memory. Both cores see flash and PSRAM through one cache, so both see the same code.
- **Only core 0's main loop takes and gives references,** wherever the program runs. A program on core 0 never does it itself.
- A part goes only after the memory of its last program has been given back, so a copy that still runs on the other core keeps it.
- The allocator's state is in each program's data.
- What knows core 1 is the code for turns, not the sharing: whose table is loaded, and whose turn it is (`core1_turns.c`, `core1_place_table()` with it). For core 0 there would be one of each per core.

**The safety rules stay as they are:** only programs in root's directories, nothing a user controls in a shared part (no byte, no place, no size), and the privileged part reads no symbol and no relocation.

## 6. Steps

| | What | Tests | We stop when |
|---|---|---|---|
| **1. r9 in the compiler** | §4 behind an option; the linker orders the data, writes the pairs and OS/ABI 65. Today's form stays the default. No change to SOS | the random programs and the type tests in both forms; a test for each kind of address and pointer; the emulator's loader puts code and data at unrelated places, a different distance each run | code gets larger than today's by more than 1 % in `mail`, `irc` or `cc`; any of the eight programs over 5 % slower on the board |
| **2. Two bases in the loader** | files of OS/ABI 65 load, each copy with its own code. The routine from flash | damaged files and the fuzzer as for ELF, with our compiler's files; the hostile programs; each check taken out once | the privileged part has to read relocations, or believe a number from the box |
| **3. The list, not wired in** | a pure module, with what `progmem` shows of each part: every order of start, end, kill, failure, reset | PC, all orders of up to four users, a fuzzer | the count needs a release that isn't tied to the program's own memory |
| **4. Sharing** | §5 whole with `-m` as in §9 and `progmem` (§10), behind a build switch | emulator: one is killed in its start while another waits for the part; the last user goes while core 0 writes out one of its constants; core 1's reset with two users; `read()` into shared code; a user's copy of root's file; the file replaced between two readings, by one of the same length; a part that goes while another start hashes; a fault inside the routine; `progmem` after each of these. Freed parts are filled with an instruction that faults | any of these fails for a reason of the design |
| **5. dev-4** | `mail`, `irc`, `cc` twice, with the hostile programs beside them | memory back after the last end, and `progmem` shows nothing; the default and `-m` near the limit; start times first and second; the eight programs against today's form, with the part at several places of the cache | a second start takes over 50 ms longer than today's; memory is missing at the end |

**After step 1 there is something to keep** (smaller programs), and after step 2 the way to code in flash is open. Steps 3 to 5 are for sharing alone. The limits are decided (the user, 2026-12-31).

**Effort:** the session that wrote the compiler estimated 150 lines in the generator and 400 in the linker for all of FDPIC. Without names and jumps they guess 200 to 250 for the linker; the generator's part stays. The runtime's word on the coprocessor (#2104) is found by pc in one macro, which gets a second form. The loader's part isn't estimated.

## 7. The allocator

TLSF comes to programs before this (Worker C). So that each program has its own heap once the library is shared:

1. **All state is in the program's memory.** The control block lies at the start of the heap, made by the first `malloc()`. The library has one pointer to it, an ordinary static variable: with r9 each program has its own.
2. **No address of a variable in a constant or in initialised data,** no table of functions, no hook set from outside. TLSF's lists point into the control block and the heap only, which is right as it is.
3. **No constructor.** A program that never allocates pays nothing.
4. **No `printf()` in it.** Upstream's checks call it, and that brings 9.6 KB of `vfprintf()` into every program.
5. **Memory comes through `sbrk()`,** whose two variables are static in `sos.c` and need no change. Whether the heap is taken whole at once or in steps is a choice for speed and for programs that call `sbrk()` themselves.
6. **`malloc()`, `free()` and the others are one set.** A program with a `malloc()` of its own stays static later: memory from the library's `strdup()` would otherwise go to the wrong `free()`.

**Its size matters more than sharing does.** The firmware's settings give a control block of 2,396 bytes, 15 % of the 16 KB heap of `irc` and Tetris. With 16 classes in place of 32 it is 1,312. Today's allocator needs 4 bytes.

Nothing in it has to know whether the library is shared.

## 8. The firmware's services

**There is nothing to share for them.** `gunzip`'s service (#2114) runs code that lies in the firmware's flash once, for any number of users and for core 0 as well. It has no fixed variables, and brings its state in its own memory. TLS, SSH and
the web server are planned the same way ([services.md](services.md) §2). No program on the card carries a copy of zlib or wolfSSL: `mail` gets TLS by a call.

So this plan neither helps the services nor waits for them. It would be otherwise if a service became a file on the card, which nobody has proposed.

## 9. Whose memory it is

**Decided (the user, 2026-12-31): shared code counts toward nobody's `-m`.** (I had recommended to count it in full for each copy, as today.) There is no limit for each user, only one for each program, and all share the PSRAM.

**What `-m` covers:** variables, heap, stack and arguments. The code is a second piece of memory beside it. That holds for every program, also one whose code isn't shared, or `-m` would mean something else for a file in `/home` than for one in `/var/bin`. Both together are 8 MB at most, as today.

**What a program gets without `-m`:**

| The file | Today | Then | PSRAM taken |
|---|---|---|---|
| says its heap (`mail`, `irc`, Tetris, `cc`) | its heap, code, variables and stack | the same without the code, and the code beside it | the same for the first, less for each more |
| says nothing | 2 MB with its code | **2 MB less its code,** and the code beside it | the same for the first, less for each more |

That is for a program's own code. Two small things come on top: a part may lie up to 8 KB further on for its place in the cache, as an arena does, and its line in the list takes some SRAM. **With the C library shared it changes for the first program:** the library's 106 KB lie beside its 2 MB, where today the
functions it uses are inside them. That is once for all programs, but three that say nothing, which just fit today, then usually don't. The default has to be looked at again there: 1.9 MB would do.

So the default isn't 2 MB any more but what is left of 2 MB, and the heap stays as large as today. Without this rule each program that says nothing would take its code on top. Only a number that somebody types means more than before.

**Which starts fail then, and didn't before: only those with `-m`,** for want of the code's size. The largest `-m` that fits, with 7,995,368 bytes free in one piece (*board*, dev-4, 12-29) and today's sizes (*worked out*):

| Programs at once, the same `-m` for each | Today | Then, all copies of `mail` | Then, `mail`, `cc`, `irc`, Tetris in the order of their size |
|---|---|---|---|
| 1 | 7.62 MB | 7.34 | 7.30 |
| 2 | 3.80 | 3.66 | 3.51 |
| 3 | 2.53 | 2.44 | 2.30 |
| 4 | 1.90 | 1.83 | 1.71 |

- **The usual sizes still fit:** three with `-m 2M` as today, one with `-m 4M`. Of `-m 2560K` three fit today and two then.
- **With other things in memory it is closer.** Three of 2 MB were refused now and then on 12-31, with 1.9 MB free in one piece. A start with `-m 2M` that just fits today can fail for the 50 to 330 KB of its code.
- **Something also gets easier:** the code is a piece of its own, so the large piece needn't be as large, and from the second copy on there is only that one.

**What to do about it, within the decision:** the rule for the default above. The manual says that `-m` no longer has the code in it, so who typed `-m 2M` may type less. And programs say their heap (`-heap-size`).

**The refusals.** The place for the code is taken first, from the other end of the memory than the arenas. Two messages, so that the advice fits:

```
native: /var/bin/mail: not enough memory for its code: 120 KB is free in one piece, it needs 286 KB ('ps' shows what runs)
native: /var/bin/mail: not enough memory: 1.6 MB is free in one piece, it needs 2.0 MB beside its code (native -m <size> asks for less)
```

The first has no advice about `-m`, as less of it wouldn't help. If the code is there already, only the second can come.

**When memory is short:** (in every case the start ends, and only it)
- **No room for the code:** the start ends with the first message, and what it had is given back. No other program is touched, and it doesn't wait for memory.
- **Room for the code, none for the rest:** the second message. A part it had joined stays for the others, one it had just made goes.
- **Nothing can be thrown out to make room,** as a part without users isn't kept.
- **A start can fail though its code is in memory already.** That needs another start of the same program that was killed while it loaded, and two that then load at the same moment, or one that waited longer than the limit: for a short time both have a copy. Trying again helps. I accept that, as the other way would be to wait for a second start.
- **It can be seen:** the sizes in `progmem` and the MEMORY in `ps` add up to what programs take.

- **Nobody can hold more by it than by running programs today:** a part lives only as long as a copy runs, and today each copy has its code as well.
- **After an update** programs that run keep the old part, new ones get the new one. Both are there until the last old copy ends. The log of a fault names the part's hash, or nobody knows which version it was.
- **What it depends on for a second user:** the right to start the file (checked each time) and free PSRAM. Not on the first one going on.
- **A part whose last user ended is freed at once.** Keeping it for the next start would save the loading, but then somebody has to decide when it goes. Not now.
- **What others can see** is no concern: "Everybody can see everybody's programs" (the user, 2026-12-31).

## 10. Seeing what is shared

**Asked for by the user, 2026-12-31:** "I also need a way to see what shared libraries are loaded and who is using them." The form below is approved. The name is the user's of 2027-01-01: the command lists code in flash too, and programs as well as libraries.

**A command of its own, `progmem`,** in the form of Linux's `lsmod`: what is loaded, its size, by how many it is used and by whom. Linux has nothing that shows just this. There one asks `lsof` or `/proc/<number>/maps`, which list a line for each program and file.

With the library (sizes *worked out*, hashes and numbers invented). `mail` runs twice, `irc` and `cc` once:

```
root# progmem
  SIZE  HASH      USED  FILE
106 KB  3f9a0c21     4  /var/lib/libc.so.1
                        104 alice /var/bin/mail
                        107 alice /var/bin/irc
                        109 bob   /var/bin/mail
                        112 carol /var/bin/cc
256 KB  b81e44d7     2  /var/bin/mail
                        104 alice
                        109 bob
 73 KB  90c2fe15     1  /var/bin/irc
                        107 alice
254 KB  5d07a3be     1  /var/bin/cc
                        112 carol
4 shared, 689 KB
```

After an update of `mail` that `alice` still runs from before:

```
256 KB  b81e44d7     1  /var/bin/mail (old: the file was replaced)
                        104 alice
257 KB  0e6d92f4     1  /var/bin/mail
                        109 bob
```

- **The version is the file's hash,** its first 8 digits, the same that `sha256sum <file>` shows. So anybody can see whether what runs is what lies on the card. A program file has no version number in it. `pkg` knows the one of the installed package, but not of an old one that still runs.
- **"old"** when the path has another file now, by the file's number, size and time, and "(old: the file is gone)" when there is none. It is looked up when the command runs. That needs the card; without it nothing is said.
- **Two paths with the same bytes,** a copy or a hard link, share one part. FILE is the path it was loaded from.
- **The number is that of `ps`,** so `kill 104` works from here as well.
- **What isn't shared isn't in the list.** The code of such a program counts in its MEMORY in `ps`. For all others MEMORY is what each has for itself. So `ps` and the last line of `progmem` add up to what programs take.
- **Nothing there:** "nothing is shared". A test of a board can look for that at its end.
- **A path is shown as `ps` shows it:** cut to 95 bytes, control characters made harmless. **Everybody sees the whole path under the system's places** (`/var/bin`, `/var/lib`, `/var/apps`). Of a program that lies elsewhere, in a home or in `/root`, others see the name without the directories; who started it, and root, see the path. For the part's own line it is enough to be one of its users. The rule goes by the path alone, so no line needs the card for it.
- **A part being loaded** is in the list too, as its memory is taken: "-" for the hash, and "(being loaded)".

**Everybody sees the whole list,** with all programs' and users' names (the user, 2026-12-31). Arguments are never shown.

**Other forms, not proposed:**
- *`lsof`:* its FD column has the right words (`txt` a program's code, `mem` a library, `DEL` a replaced one). But who types it expects all open files, and each part's size would come once for each user of it.
- *An option of `ps`:* `ps` has a line for each program. A part has several programs, so it would be another table under the same name, and Linux's `ps -m` and `-L` mean threads.

**When:** the list of parts (step 3) holds what is shown. The path and the file's number, size and time lie with the part, in PSRAM that no program can write, and cost no SRAM. The text (`src/shell/progmem_text.c`) is written and tested with it. The command comes with sharing (step 4) and is used on the board in step 5. It begins with programs' code alone; libraries need nothing new, however many there are. `kill`, `ps`, `native` and `mem` get a word in their manuals.

## 11. Shared libraries

A program can have part of its code in up to four libraries, files of root's in `/var/lib`. The switch `SOS_SHARED_LIBS=OFF` leaves it out of an image.
The first library is the C library, below. What a library is for, and its limits: [shared-library-trial.md](shared-library-trial.md).

**The file** is ELF in two parts, as a program is, with a dynamic symbol table and a name of its own (`DT_SONAME`), which has to be its file's name. Its
note is a program's (program-file.md §3) and 32 bytes more: the SHA-256 of the whole file, made with zeros in that place (`sdk/tools/lib-hash.py`). It
is against damage: who can write the file can write the hash too.

**Finding them** (`src/native/run_host.c`). The program's file says `libc.so.1`; a library can need others in the same way. SOS looks in `/var/lib` only: no
search path, no variable, no name with a `/`. Everything is opened as the user who starts the program.

| | What happens |
|---|---|
| it isn't there | `it needs /var/lib/libc.so.1, which isn't there` |
| others than root can write it, or a directory above it (§5) | not used, for root neither |
| its hash, or its own name, is another | not used |
| more than four | not started |
| a function is missing in it | found in the box: `it needs 'name', which the installed libraries don't have: update them` |

**In memory.** A library's code is a part in the list, as a program's is (§5), and counts for nobody. Its data is the program's own: behind the program's data
in the arena, one library after the other, then the descriptors of functions, then the heap. So a program still has one region for writing, and one more for
reading and running for each library: seven of eight at most.

**Names and addresses** are put in by `link_fix()` (`src/native/link_fix.c`), in the box with the program's rights, as `load_fix()` does for programs without
libraries. A name is looked for in the libraries that the module itself names, in their order. What it reports is the box's word: SOS takes from it the
program's own r9, where the heap begins (checked to lie in the free memory) and a name for a message (read as the program's memory is, and shown as text).

**Not reading a library again.** A program's file is read and hashed at each start. For a library that would cost every small program the time of 100 KB. So
SOS keeps the file of each library open while its code is in memory. A later start takes the code without reading the file if that reader says that it is the same
file and that nobody has changed it since. The library's data as the file has it lies behind the code, for the same reason.

*Why that is enough.* The reader gives way to everybody (`FS_O_YIELD`): who writes to the file, renames another over it or removes it isn't held up, and
the reader then says "revoked" for good. All changes go through the file layer, so none is missed while the card is in the board. A card that was
taken out ends the reader too ("the card changed") once SOS has noticed, whatever is on it when it comes back. Until then SOS can't know it for any open
file; what it goes on using is the code it has checked, never other bytes. That second case is why the reader is asked and not
numbers that were remembered: a file changed in a PC can have the same number, length and time. In any doubt, also when no reader can be had, the file is
read and hashed as a program's is, and the code is shared if the hash is the same.
Programs keep the old rule.

**Where the code lies in the cache:** 1984 bytes into each 8 KB, not at the programs' place, or the beginnings of both would push each other out.

**The other source of code is flash** (program-file.md §8): a part has its code's address as a field of its own, two parts are compared by the size of their
code, and one function (`next()` in `codeload.c`) decides where code comes from.

**Tested** on the PC: two small libraries of which one needs the other, each of their bytes damaged in turn, kills after each step, every read and look failing in turn, short
memory, files replaced, written over and removed, a card changed in a PC; a fuzzer for the three files at once (`fuzz_native_lib.c`). On an emulated Cortex-M33
with its protection: programs that write a library's code or constants, run its data, or have SOS write there.

**The C library** is `libc.so.1`, in the package `libc` (`apps/libc`), made by `sdk/tools/libc-so.sh`. `SOS_SHARED` (`sdk/tools/shared-default.sh`) says whether
programs are made to use it; it is on.

- **What it offers** is a list, `sdk/libc/offers.txt`: each name, and the version it came with. The headers mark the same names as the library's, by which
  the compiler knows that r9 has to be loaded again behind a call. `sdk/tests/offers.py` compares the two.
- **What stays in each program** (`libc-local.a`): maths, the screen, `setjmp()`, and the small functions of `string.h`, for which the way into the library
  takes longer than their work.
- **An object file goes into either kind of program.** The other way round the linker refuses: a file compiled without the marks can't call the library.
- **`cc` asks one file:** with `lib/libc.so` in its directory, a linker script that names `/var/lib/libc.so.1`, its programs share the library. Without it
  each has the library in it.
- **`cc.static`** is the same compiler with the library in it, and so are the programs it makes. With `libc.so.1` missing or damaged, `cc` and all programs
  that share it don't start; `cc.static` and what it makes do. It is built with `cc`, from the same object files. `cc -static` makes the same program as
  `cc.static`.
- **A package says that it needs `libc`.** `apps/pack.py` refuses a program that names a library its package doesn't need.

**Compression** is `libcompress.so.1`, in the package `libcompress` (`apps/libcompress`), made by `sdk/tools/compress.sh`. It has zlib, from the commit that the
firmware has, unchanged.

- **One library for all kinds,** as a program can have only four. Others come with new versions, and none goes away.
- **What it offers** is `sdk/compress/offers.txt`, all with zlib's own names. `offers.py` compares it with `zlib.h` and with the library.
- **zlib's header can't have our marks,** as it stays unchanged. `zlib.h` in the package is ours: it puts them around the original, and makes a
  length 64 bits in every program (`z_off_t`), as it is in the library.
- **`cc -lz`** finds `/var/lib/libz.so`, a linker script that names `/var/lib/libcompress.so.1`. It comes with the package, as the header does. `cc -static`
  and `cc.static` take `libz.a`, which comes with `cc`. The compiler looks for a `.so` in every directory before it takes a `.a`.

**The full screen** is `libscreen.so.1`, in the package `libscreen` (`apps/libscreen`), made by `sdk/tools/screen-so.sh`: the list, pager and editor of
`src/edit`, with a typed line and rows of a program's own. Programs see `sdk/view/libscreen.h` alone.

- **The sources stay the firmware's,** with their names. `sdk/view/ui.c` has a small function for each that is offered, all beginning with `ui_`. Only the list
  `sdk/view/offers.txt` is visible, so a program can have a `screen_text()` of its own, or the C library's.
- **Nothing of the insides is promised.** A list, a pager and an editor are made by the library, in the program's heap; programs have only their address. A
  structure that a program fills in begins with its size: one from before a field existed is read as zeros there, and zero means what was done before. One
  with a field that the library doesn't know is refused (`ENOSYS`).
- **It needs `libc.so.1`,** so there is one heap. `apps/pack.py` refuses a program that has one of these libraries without `libc.so.1`.
- **Keys typed during a search wait for its end.** Ctrl-C and Ctrl-G stop it at once, and drop what was typed before them.
- **Its data, 15 KB, is each program's own:** the frame being sent and one row at its widest, mostly.
- **For everybody's programs:** the package brings `libscreen.h` and what `-lscreen` reads. What is offered can't be taken back once it is published.

**Headers** are in the package of their library and go to `/var/include` (since 2027-01-01; before, `cc` brought those of the C library and zlib). So they are
those of the library that is there, and a library can come without a new `cc`. `cc` looks in its own directory first, then there: on a PC all of them are in
that directory (`sdk/out/card/pc`). The compiler's own (`stdarg.h` and the like) stay with `cc`.
With `-static` the headers are `libc`'s and the library is `cc`'s: a `libc` with new names comes with a new `cc`, or a static program can't use them.

**Nothing here takes core 1 for granted,** as §5 says for programs.
