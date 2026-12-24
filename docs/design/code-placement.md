# Hot code in fixed places in flash (Plus 2 W): design note

Status (2026-12-24): **decided and built** for the Plus 2 W. The Pico 2 W's link stays as it was, and
no code moves to RAM for this (§5). The figures are from relinked test builds of 2026-12-24 on
dev-1 (Pico 2 W, 150 MHz) and dev-3 (Pico Plus 2 W, 218 MHz, encrypted card).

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
- **files**: the card, its cipher, ext4, `ls`.

Being first, the groups have the same addresses in every build whose hot functions are the same.
They cost no RAM. The functions of a group are the ones with 0.3 % or more of the samples of a
profile (§3), and a few that the profile's scripts didn't reach (the rest of `gmatch`, the
arena's allocator).

A first version of the list (130 lines, the same idea), over four orders of all other code:

| Test | Apart, without the groups | With them |
|---|---|---|
| Table script | 21 % | 3 %, and 20 % faster on average |
| `sha256sum` of a file | 25 % | 4 % |
| `ls` / `ls -l` | 26 % / 19 % | 10 % / 10 % |
| Float loop | 4 % | 2 % |
| String script | 30 % | 34 % |

The string script still varies. SSH, SFTP and the network aren't covered: core 0's time per KB of an
SFTP download was 1.60, 1.62 and 1.70 ms in three orders of one commit, one run each.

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

What moves the groups: a change to a listed function, a new compiler, a new Lua. The speeds may
then change once. Look at them then, and before a
release:

    tools/board/bench.py run --who NAME --board dev-3 --only lua,hash,dir --no-reboot --out /tmp/new
    tools/board/bench.py compare OLD.json /tmp/new.json

To make the list anew: a timer interrupt that notes the interrupted address in a buffer, about
every 100 us with a period that isn't a multiple of anything the code does, while the commands of
interest run; then the addresses counted by function with `nm -n -S`. Core 1 can't be sampled that
way on the Plus 2 W, where a script runs unprivileged; Lua's share is from the Pico 2 W. The
interrupt isn't in SOS.

## 4. Comparing two versions

Link each version in several orders and compare the ranges. An order: lines such as
`*lwext4/src/*(.text .text.*)` and `. = . + 5264;` before the last line of the list, which move whole
libraries against each other. Only the link is repeated.

## 5. Not done

- **The Pico 2 W.** The same groups made the table script 12 % faster there, but the string script
  about 10 % slower. (`ls -l` was about 4 % slower too, against builds from before #1610.)
- **Code in RAM.** The 30 hottest functions of file work, 5.1 KB: on the Plus 2 W nothing beyond the
  difference between layouts, on the Pico 2 W 5 to 8 % for file work, measured in one layout.
- **A figure at build time.** An estimate of the misses from the profile ranked the layouts
  wrongly for the table script.
