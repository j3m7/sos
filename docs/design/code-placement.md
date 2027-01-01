# Hot code in fixed places in flash (Plus 2 W): design note

Status (2026-12-24): **decided and built** for the Plus 2 W. The Pico 2 W's link stays as it was, and
no code moves to RAM for this, with two exceptions since 2026-12-30: core 1's runner (§5) and AES (§2). The figures are from relinked test builds of 2026-12-24 on
dev-1 (Pico 2 W, 150 MHz) and dev-3 (Pico Plus 2 W, 218 MHz, encrypted card).

The times are from before the Plus 2 W read its flash faster (2026-12-29, [clocks.md](clocks.md) §10): a miss
costs about half as much since, so don't compare new times with these.

## 1. The problem

Code runs from flash through a 16 KB cache with 8-byte lines, two places for each address modulo
8 KB, shared by both cores and the PSRAM. Two pieces of code 8 KB (or a multiple) apart compete for
the same two places. Every change to a source moves the code linked after it, so each build has
other functions in each other's way. The same objects of one commit, linked in six orders, on the
Plus 2 W:

| Test | Fastest | Slowest | Apart |
|---|---|---|---|
| Lua, a table script | 0.62 s | 1.11 s | 78 % |
| Lua, a string script | 1.21 s | 1.61 s | 33 % |
| `ls` of 1,000 files | 0.78 s | 0.89 s | 14 % |
| `sha256sum` of a file | 1.54 s | 1.76 s | 14 % |

The times follow the cache's miss counter (correlation 0.87 to 1.00). Turning integers into text
without `snprintf` (#1610) took away part of it: 21 % and 30 % for the two scripts, over four orders.

**So one build against one build says little about speed.** Compare over a few layouts (§4).

## 2. What is built

`config/ld/plus2w/default_text_excludes.incl` takes the place of the SDK's file of that name, which
the linker script includes at the start of `.text`. It names the hot functions, one a line, in two
groups; the rest of the code follows as before:

- **lua**: the interpreter, strings, tables, the allocator, and the C library's and the SDK's
  functions it leans on;
- **files**: the card, ext4, `ls`. (AES was in it until 2026-12-30.)

Being first, the groups have the same addresses in every build whose hot functions are the same.
They cost no RAM. The functions of a group are the ones with 0.3 % or more of the samples of a
profile (§3), and a few that the profile's scripts didn't reach (the rest of `gmatch`, the
arena's allocator).

Main (fa8f7aad) and this list on top of it, each linked in three orders of all other code, on
dev-3; medians of five:

| Test | Main | With the groups |
|---|---|---|
| Table script | 0.44, 0.45, 0.66 s | 0.43, 0.43, 0.44 s |
| String script | 1.04, 1.07, 1.42 s | 0.94, 1.01, 1.05 s |
| Text search (`gmatch`) | 0.22, 0.27, 0.40 s | 0.21, 0.25, 0.25 s |
| Float loop | 0.45, 0.46, 0.46 s | 0.46, 0.46, 0.47 s |
| `ls` of 1,000 files | 0.84, 0.85, 0.85 s | 0.80, 0.81, 0.85 s |
| `ls -l` | 1.06, 1.06, 1.06 s | 0.97, 0.98, 1.04 s |
| `sha256sum` of a file | 1.67, 1.71, 1.73 s | 1.59, 1.63, 1.66 s |

So Lua's slow orders are gone. File work is 4 to 6 % faster on average. It varied little on main in
these three orders; in the study before it, over four orders of an older main, `sha256sum` was 25 %
apart without groups and 4 % with a first version of these. The float loop is 2 % slower.

The groups narrow the spread but don't end it: in two later images with the same groups at the same
addresses, `gmatch` took 0.21 and 0.24 s, the string script 1.00 and 0.92 s. Small file requests from
a script (`sos.exists`) weren't measured for the list, and code they use lies outside the groups.
So they still depend on the order of the rest: moving core 1's shared code to `script_core1.c`
(micropython.md §3.1) moved ext4 outside the groups by 1,952 bytes and made them 3 to 4 % slower, and with ext4 put back in its old places in the cache, by padding,
the same change cost nothing. Medians on one file of one byte: `sos.exists` 1.66 ms before, 1.71 ms
after, 1.64 ms with the padding; `sos.read` 4.54, 4.73 and 4.52 ms.

**Writing** was in none of the profiles the list came from. In one build of 2026-12-29 the AES block, the loop around it and its
table lay in each other's places in the cache, three for two places, and encrypting took several times what it should: a `write` of 4 KB by a program took 13.3 ms on average, an `fsync` 189 ms, against 6.1 and
67 ms in another link order of the same code (150 MHz, the card's own time included). The three are at the end of the files group since, where they can't meet: at the end, so that everything
else in the groups kept its place. Put into the middle, next to the AES block, they were as fast, but in one of two orders Lua's float loop took twice as long, for a reason that wasn't looked into.

With it, against main, each in two link orders, at 218 MHz: a program that makes every call about files kept core 0 busy for 11.3 and 11.2 s, and 11.3 s in main's order without the clash. `bench.py`'s
Lua, hash and directory figures are as main's, but for a script's request to core 0 (`lua.request`): 434 and 441 us against 408 and 416.

After an `update install` the first start runs at 150 MHz, whatever `clocks sys` says: restart once
before timing anything.

SSH, SFTP and the network aren't covered: core 0's time per KB of an
SFTP download was 1.60, 1.62 and 1.70 ms in three orders of one commit, one run each.

**Python comes last**, its code and its constants (since 2027-01-01, when it joined the Plus 2 W's normal image). So the
rest lies where it does in an image without it, but for the few places where another file has a part for Python: in the
Release image all but 2 KB of the other code moved by 1,064 bytes at most, in large blocks that kept their order. Linked where it fell,
Python moved half of it by 25,528 bytes. `tools/link-orders.py` leaves it last in every order. With it stand the C maths
library's files that only Python uses, which would go to RAM otherwise (micropython.md §4).

**AES runs from RAM on the Plus 2 W** (since 2026-12-30): what it does for every block, and its tables, 8.9 KB. On a
Pico 2 W all of it is in flash. The key and GHASH's own table are in SRAM with each key, on both.

| For | Code | Tables |
|---|---|---|
| GCM (TLS, and SSH with GCM), both ways | 3.2 KB: `GCM_gmult_len` 2,036 bytes, `AES_encrypt_block` 790, `AES_GCM_encrypt` 440 | 1.1 KB: the encryption table 1,024, GHASH's reduction 64 |
| XTS, reading the card | 2.1 KB: `wc_AesXtsDecrypt` 990, `AES_decrypt_block` 776, `AES_ECB_decrypt` 328, `wc_AesXtsDecryptSector` 84 | 1.3 KB: the decryption tables, 1,024 and 256 |
| XTS, writing the card | 1.3 KB: `wc_AesXtsEncrypt` 902, `AES_ECB_encrypt` 312, `wc_AesXtsEncryptSector` 84 | none of its own |

Both ways of XTS also use `AES_encrypt_block` and the encryption table, and reading `AES_ECB_encrypt`, for the tweak.
CTR, CBC, setting a key and what runs once for each call stay in flash. The heap is 9,152 bytes smaller for it.

From flash AES waits for the bus while core 1 is busy in PSRAM (psram.md, section 8.1, M4). Measured on dev-4 (2026-12-30),
both places in one image, each figure for 16 KB on core 0. GCM is decryption; encryption has the same code for a
block and wasn't timed, nor were short records, where what runs once for each call, still in flash, counts for more:

| Core 1 | | AES-128-GCM | AES-256-GCM | XTS, writing | XTS, reading |
|---|---|---|---|---|---|
| Idle | flash | 6.3 ms | 7.5 ms | 4.2 ms | 4.3 ms |
| | RAM | 6.1 ms | 7.2 ms | 4.1 ms | 4.1 ms |
| Streaming 1 MB of PSRAM | flash | 72 ms | 86 ms | 47 ms | 49 ms |
| | RAM | 6.2 ms | 7.4 ms | 4.2 ms | 4.2 ms |
| Chasing pointers over 1 MB | flash | 74 ms | 88 ms | 48 ms | 49 ms |
| | RAM | 6.2 ms | 7.3 ms | 4.1 ms | 4.1 ms |

An SFTP download of 4 MB from the encrypted card, SSH with AES-128-GCM:

| Beside it | AES in flash | AES in RAM |
|---|---|---|
| Nothing | 14.0 s | 14.1 s |
| A Lua script that builds text, counts its words and sorts them | 28.8, 25.9 s | 16.8, 17.9 s |
| Core 1 streaming PSRAM | 51.9 s | 19.1 s |

The script did 180 and 181 rounds in its 60 seconds with AES in flash, 214 and 215 with it in RAM: both cores share the
flash and its cache. With GCM alone in RAM the download beside the streaming took 40 s: the card's cipher is the larger part.

How: the two lists in `config/ld/plus2w/` keep these functions and tables out of flash, and
`config/ld/section_default_data.incl` puts them at the start of the code in RAM, which is write-protected (core0-mpu.md §4) and
in front of what a script's task may read. `cmake/aes-place.cmake` checks every link, on both boards.
The two files are built with `-O2` in every build for the Plus 2 W: with `-Og` or `-Os` the compiler leaves XTS's work for
a block in functions of its own, in flash.
In the files group gaps of the same size are left where AES was, 5.2 KB of flash: so in a Release
build every other function of both groups has the address it had, and the times above still hold for them.

## 3. Keeping the list

`cmake/hot-code.cmake` runs after every link for the Plus 2 W. **It fails the build when a listed
function has a copy outside its group**, and names it; the outputs are deleted. A function that isn't
in the image at all is only named: a build without Lua or without a card has fewer, and the compiler
may have put one into its callers. `tests/hot_code_test.cmake` tests the check.

When it fails:

- the file was renamed, or the function moved to another file: correct the line;
- the function runs from RAM now: take the line out. **Never name a function that has to run from
  RAM**: the list would pull it into flash, and it would crash while flash is written;
- another file has a new function of the same name: rename that one, or mark the line `/* shared */`.
  The check can't tell the two apart, so it then accepts copies elsewhere: for the few that need it;
- the compiler put a part of the function (`.part.0`) with the code it thinks unlikely
  (`.text.unlikely`): take the line out; its group can't hold it.

When a line is named as missing in a full build (Lua and a card), the function was renamed or
inlined: correct the line or take it out.

**`tools/hot-code.py`** says what the check doesn't:

- `sizes <sos.elf>`: which functions of the groups have grown, shrunk, come or gone since their sizes were recorded in
  `config/ld/plus2w/hot-code.sizes`, and from which one on they lie elsewhere. After a new list or a new measurement:
  `sizes <sos.elf> --record`.
- `profile <sos.elf> <samples>...`: from a profile of that image, the functions that are hot and in no group, and those that
  want the same places in the cache, three lines of code or more for two places. That is where to look, not what it
  costs (§5): `tools/link-orders.py` measures.

What moves the groups: a change to a listed function, a new compiler, a new Lua. The speeds may
then change once. Look at them then, and before a
release:

    tools/board/bench.py run --who NAME --board dev-3 --only lua,hash,dir --no-reboot --out /tmp/new
    tools/board/bench.py compare OLD.json /tmp/new.json

To make the list anew, take a profile with a test build that has `sample` (core/pcsample.h; root's):

    cmake --preset plus2w-release -B build-sampler -DSOS_TEST_COMMANDS=ON -DSOS_SAMPLER=ON
    sample 97 8000        # on the board: about every 97 us, up to 8,000 samples of each core
    <the command of interest>
    sample dump           # the interrupted addresses, core 0's (A) and core 1's (B)

A timer interrupt on each core notes the address it interrupted; the time between two varies, so that it keeps step with
nothing. It sees programs and scripts on core 1 too, which run without privilege on the Plus 2 W. It doesn't see code that runs
with interrupts off. A core that waits is woken by it, so an idle core looks busier than it is. `tools/hot-code.py profile` reads the
dump against the same image's ELF file, without the samples in which the core only waits.

## 4. Comparing two versions

`tools/link-orders.py` does it, for a commit alone or for two:

    just new-worktree older <commit>             # a checkout of the other version
    tools/link-orders.py build /tmp/a --tree ../older
    tools/link-orders.py build /tmp/b --places /tmp/a
    tools/link-orders.py time /tmp/a /tmp/b --who NAME --board dev-4

**Orders.** `build` compiles once and links four times: as the build does, and in the orders `r1` to `r3`, which move
whole libraries and SOS's directories against each other, with gaps between. Lines before the list's line for all other code do it,
such as `*/lwext4/src/*(... .text*)` and `. = . + 5264;`; the linker finds the changed list first, so the tree stays as it is
and an older commit can be linked too. The hot groups stay in their places. An order's name says what it is: `r1` is the same
order every time, as long as the tool's list of directories is. Inside a library or directory the order stays, so what a change
moves there can still look like the change's own speed.

**Is it the change or its place?** Orders give a range; equal places give an answer. `--places` takes the other version's
map and gives every function and table of constants, those of the hot groups too, the place in the cache (its address modulo
8 KB, 0x2000) that it has there, in each order. One that has grown into the next goes to the end of its part, at its old place
in the cache. What only one version has can't be placed; strings, the linker's veneers,
the SDK's program information and its tables of functions to call at the start aren't, nor `.native_fix`, which is
copied to RAM. The tool and its table name what
isn't at its place. Two versions of 2026-12-30 with 308 changed files between them had all 8,796 functions and constants they
share at equal places; a count with `nm` found only the kinds named here elsewhere, and one of the compiler's numbered tables in another file. The two must be built with the same
options; the tool compares the build's own switches.

**Timing.** The images take turns on one board, two rounds of them, timed by `bench.py`. For small differences look at the
figures the board times itself (`lua.request`, `lua.loop_inner`, `lua.string_inner`, `lua.float`, `lua.sin`, `lua.table`, `lua.call`): what the PC
times over Wi-Fi comes in steps of about 100 ms. A difference counts when it is there in every order, of three at least,
and is larger than between two series of one image; the table says "better" or "worse" then, and nothing otherwise.

## 5. Not done

- **The Pico 2 W.** The same groups made the table script 12 % faster there, but the string script
  about 10 % slower. (`ls -l` was about 4 % slower too, against builds from before #1610.)
- **Code in RAM.** The 30 hottest functions of file work, 5.1 KB: on the Plus 2 W nothing beyond the
  difference between layouts, on the Pico 2 W 5 to 8 % for file work, measured in one layout.
  **The exception: core 1's runner** (`CORE1_FAST`, core1_statics.h; Plus 2 W, 1.3 KB, 2026-12-30): the switch, the
  runner's loop and the frame's check. Both cores share the flash and its cache, so **what core 1 runs from flash slows
  core 0**, and code that runs once in a pass of core 0's is out of the cache each time. Stamps on core 0 showed it: with
  the runner in a script's every request, its pass took 513 µs and not 462, all but 4 of it right after the answers. In
  RAM a request took 225 µs and not 241 (main: 208 to 214). Whatever else gets a call on core 1 for each request has the
  same cost to look at. A task may read and run that RAM, and never write it.
- **A figure at build time.** An estimate of the misses from the profile ranked the layouts
  wrongly for the table script.
