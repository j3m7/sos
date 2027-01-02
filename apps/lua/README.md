# lua: Lua as a program

Lua 5.5.1 from [lua.org](https://www.lua.org), unchanged, as a program for a Pico Plus 2 W: its own `lua`, with all its libraries. It is step 2
of [#2204](https://github.com/j3m7/sos/issues/2204), which takes Lua out of the firmware. It runs without privilege on the second core, with the
rights of whoever starts it, in memory of its own.

```
sudo pkg install --unsigned libc-<version>.tgz lua-1.0.0.tgz
lua x.lua a b
lua -e 'print(2^0.5)'
echo 'print("hello")' | lua
```

These are archives from `just packages`, as long as the package isn't published; then it is `sudo pkg install lua`. It needs the package `libc`, whose archive the line
names unless it is installed. With a firmware that has Lua built in, that one comes first, which `pkg install` says too, and the program is started
by its path, `/var/bin/lua`. In a firmware without, `lua` is the program, at the prompt, in a pipe and in an `sh` script. In `cron` the path is needed in both.

Lua's manual (https://www.lua.org/manual/5.5/) holds, but for what is below. The program's own page is [`man/lua.txt`](man/lua.txt). `man lua`
shows the firmware's as long as that is in `/sys/man`; on a board the program's is `/var/man/lua.txt`.

## What differs from Lua elsewhere

- **Calls through C nest 60 deep,** not 200: a function called by `string.gsub`, `table.sort`, `pcall`, a metamethod, a coroutine in a coroutine.
  Further in, it is Lua's own error, `C stack overflow`. The same count limits how deep a source text nests: 55 brackets, 56 tables, 28 functions,
  56 operands in a row of `..`. Calls from Lua to Lua don't count.
- **Memory is 1 MB** (below). Endless recursion ends with `not enough memory`, as Lua's own limit would be at 16 MB.
- **`os.execute()`** says that there is no shell: `false`; with a command `nil`, `Function not implemented`, 38. **`io.popen`** isn't supported.
- **No C modules:** `package.cpath` is empty.
- **Ctrl-C** ends the program. A script can't catch it.
- **The garbage collector starts sooner:** at 120 % of what was in use after the last collection, not 250 % ("Memory", below).
- **`require`** looks in the script's own directory and in `~/lib` first. What root runs, the script and its modules, has to be root's alone ("Root", below).
- **Files** are SOS's: one that is open for writing can't be opened a second time. `/dev/null` is no file here.
- **Only the C locale.** Of the environment there are `USER`, `HOME`, `PWD` and `TZ`.
- Precompiled code is loaded without a check, as everywhere. A damaged file of it can crash the program, which ends then, and nothing else.

**What differs from the Lua in the firmware:**

- `dofile`, `loadfile`, `debug`, `__gc` and precompiled code are there. `sos` and `lfs` are not.
- A script has 1 MB, not 2.
- `require` also takes precompiled modules. Where it looks, and what it refuses root, is the same: next sections.
- A script file that others can change is refused when root starts it. The firmware's Lua only warns when root types it, and refuses it in root's schedule.
- `dofile` and `loadfile`, which the firmware's doesn't have, load any file, for root too.
- The options are Lua's own (`-e`, `-i`, `-l`, `-W`, `-E`, `-`), not `-p`, `-s`, `-m`, `-f` and `-b`.

**Not there yet,** by the steps of #2204: the prompt's line editor and history, and Ctrl-C that a script can catch (3); `sos` (4); the ways a script starts (5).

**Scripts that begin with `#!/sys/bin/lua`** keep that line. It is the name of Lua on SOS, whatever runs it, and not the place of a file: the shell
reads it and is to start `/var/bin/lua <script> <words>` then. Step 5 builds that. Today a firmware without Lua answers "a Lua script, and
this image has no Lua" also with this package, and `lua <script>` starts it: Lua itself skips a first line with `#`.

## Modules

`start.c` puts two places in front of `package.path`, in the order of the firmware's Lua (`lua_script_path()` in `src/lua/lua_script.c`), before
`LUA_INIT`, `-l`, `-e` or the script run:

1. the script's own directory, made absolute, so that `chdir` or a start from elsewhere doesn't matter: `<dir>/?.lua;<dir>/?/init.lua`. `-e`, `-`, piped
   input and the prompt have none;
2. `~/lib`, with `-e`, piped input, the prompt and `-E` too: `$HOME/lib/?.lua;$HOME/lib/?/init.lua`. SOS sets `$HOME` only when that directory is the user's own. Root's is `/root/lib`;
3. then `/var/lua/lib` and, last, the working directory.

A directory with `?` or `;` in its name is left out, as no template can name it.

## Root

**What root runs has to be root's alone,** wherever it lies, by the rule of the firmware's `require` (`files_untrusted_why()`): the file and every
directory above it is root's and not writable for group or others; a sticky directory, as `/tmp`, may be. Nothing changes for any other user.

It holds for

- **the script file.** It is looked at first, so nothing on the command line has run, `-e` and `-l` neither. Status 1, and as root's `make` the message says what to do first:

  ```
  lua: cannot read 'app/main.lua': it isn't root's, or group or others can write it: root's lua doesn't run it. First 'chown root' and 'chmod go-w' it
  ```

  If a directory is the reason, or one more, it says to copy the script to `/root`: a new file there is root's, and only root can write it. What is piped in is no file and isn't looked at;
- **every module of `require`, and so of `-l`.** The script ends, or `pcall` gets:

  ```
  cannot read './panel.lua': it isn't root's, or group or others can write it: root's scripts don't load it
  ```

It doesn't hold for `dofile`, `loadfile` and `load`, of precompiled code too: they take what the script gives them, as in Lua everywhere. So a script for root
names there only files that are root's. Whether a file is marked to run (`chmod +x`) isn't looked at and isn't needed.

The program has no call that says who runs it. It goes by `$USER`, which SOS sets and nobody else can: who isn't another user by name counts as root. That
a card isn't adopted shows only in that root has no `$HOME`. Then it runs no script file and loads no module at all; also where merely `/root` is missing or isn't root's,
which is stricter than the firmware's Lua.

A file is looked at before it is opened, the script before `LUA_INIT`, `-e` and `-l` run. What is root's alone by then only root can change, with two exceptions:

- another card that is put in between. `$HOME` is set once, at the start, so the program doesn't notice whether that card is adopted;
- who opened the file for writing before root's `chmod` and still has it open. Until that is closed SOS doesn't open it for `lua`.

A file whose whole path is longer than 255 bytes can't be looked at, so root's `lua` refuses it. The script itself can undo the rule for modules, as it can
change `package.searchers`; nobody else can.

## Memory

A script has 1 MB; an empty one uses 17 KB. The rest of what a run takes is the stack (256 KB) and 14 KB of variables,
the C library's among them. The code, 238 KB, is there once for all that run, in PSRAM or in flash (`man progmem`). By these figures four fit at once, which is the most that SOS runs.

More: `native -m 4M /var/bin/lua big.lua`, 8 MB at most, stack included. That needs the right to start any program (`man native`).

Past it there is an error that `pcall` catches, `not enough memory`, or, if nothing does, the end: `lua: not enough memory`, status 1.
When a script fails that was refused memory, SOS adds a line of its own, with the size to try if so much is free (`man native`; from `libc` 1.1.2 on):

```
native: /var/bin/lua: was refused memory: it has <n> KB and asked for <n> KB (native -m <n>K gives it more, or cc -heap-size=<bytes>)
```

Who may not use `native -m` reads `(root can give it more: native -m <n>K)`. The script doesn't see that line. For more than any program can have the line ends after
`asked for more than a program can have`, without a number or advice. None comes if the script ends well. Lua collects its garbage when it is
refused memory and often goes on, so the line can also follow an error that has another reason: what `lua` itself says comes first.

**Why 1 MB.** The most heap in use, in the emulator, and whether a smaller one is enough:

| Script | Heap, KB | With 768 KB | With 512 KB |
|---|---|---|---|
| empty | 17 | yes | yes |
| step 1's seven: `int`, `float`, `fib`, `alloc` | 19 to 20 | yes | yes |
| `sort`; `str`; `tab` (10,000 pairs in tables) | 90; 225; 594 | yes | `tab` not |
| a text of 200 KB: words counted by line; read whole, changed and written | 620; 442 | yes | counting not |
| 2,000 records of 6 fields, sorted, as CSV | 949 | no | no |
| `apps/tui`'s tests | 171 | | |
| 21 of Lua's own test files | 22 to 374, `constructs` 717 | yes | |
| `nextvar`, one more of them | 1,080, needs more than 1 MB | no | |

The jobs are `tests/scripts/typical.lua`. `vlm` and `foil` need `sos`, and their need isn't measured.

**The collector.** Lua collects its garbage when an allocation fails, but not when one of its text buffers does, over 512 bytes: in `string.rep`, `gsub`, `table.concat`,
`io.read("a")`. With its usual settings garbage grows to more than the living data first, so a script that makes long strings could fail with a third of its memory
in use. `start.c` sets the collector's parameter `pause` to 120 instead of 250 and leaves the mode, generational, as `lua.c` has it. How much living data a script had when
strings of 3,000 characters first failed, and the instructions of step 1's seven scripts:

| Setting | Fails from, 2 MB | Fails from, 1 MB | Instructions |
|---|---|---|---|
| Lua's own (generational, 250) | 1,000 KB | 350 KB | |
| 150 | 1,500 KB | 700 KB | -0.2 to +0.8 % |
| **120** | 1,600 KB | 800 KB | -0.2 to +0.5 % |
| 110 | 1,700 KB | 850 KB | -0.2 to +1.0 % |
| incremental, 120 | 1,650 KB | 800 KB | -1.1 to +12.5 % |

A script can set it back: `collectgarbage("param", "pause", 250)`. Lua keeps the value in a coarser form: 120 reads back as 118.

## How it is built

`build.sh`, after `sdk/tools/build-cc.sh` and `sdk/tools/libc.sh`; `just packages` makes the package. Lua is the commit in `lib/lua`, which the firmware has too,
compiled by our own compiler, with the shared C library. No file of Lua is changed. What a stock build hasn't:

| Setting | Value | Why |
|---|---|---|
| `-stack-size` | 262,144 | room for the next line |
| `LUAI_MAXCCALLS` | 60 (200) | past the stack's end a program is ended, without an error that Lua could catch. So Lua's own limit has to come first |
| `-heap-size` | 1,048,576 | "Memory", above. A program that doesn't say gets what the image thinks right |
| `LUA_PATH_DEFAULT` | `/var/lua/lib/?.lua;/var/lua/lib/?/init.lua;./?.lua;./?/init.lua` | where SOS's modules are; `/usr/local` isn't there |
| `LUA_CPATH_DEFAULT` | empty | a program can't load C code |
| `lua_stdin_is_tty()` | `isatty(0)` | else piped input would start the prompt: ISO C can't ask |
| `l_system(cmd)` | no shell, `ENOSYS` | a program can't start a command, and the library has no `system()` |
| `luai_openlibs(L)` | [`start.c`](start.c) | the collector, the places of `require` and root's rule |
| `signal.h` | [ours](signal.h), a stand-in | the library has none. `signal()` does nothing; step 3 replaces it |

All but the first and third are in [`settings.h`](settings.h), which every file includes first.

**The limit and the stack, measured** in the emulator with `tests/stack.sh`. Each case nests until Lua stops it, and at every level also does what takes much stack
by itself: a pattern at the matcher's limit, a long number, a file, precompiled code, a traceback.

| Nested | Stack at the limit, bytes | Levels |
|---|---|---|
| `gsub` with 32 captures and a table's `__index`, in the handler of the overflow itself (Lua allows a tenth more there) | 204,476 | 57 + 5 |
| `gsub` with a function, in that handler | 197,500 | 57 + 5 |
| `gsub` with 32 captures and a table's `__index` | 188,932 | 57 |
| `gsub` with a function | 182,772 | 57 |
| `load` with a function | 179,156 | 57 |
| `__tostring` in `string.format` | 176,020 | 57 |
| `coroutine.close`, `__close` | 169,300 | 57 |
| `xpcall` with a traceback; `pcall` | 163,160; 161,684 | 57 |
| coroutine in coroutine | 158,548 | 57 |
| `sort`; an `__index` function | 151,828; 128,084 | 57 |
| the parser alone | 26,144 | 1 |

So 56 KB, 21 %, are to spare in the worst case. A level takes about 3.1 KB, of which 1.9 KB are the frame of `luaV_execute()` with our compiler
([#2243](https://github.com/j3m7/sos/issues/2243)). If that gets smaller, the limit can rise. Keep it a multiple of 10: Lua adds a tenth of it for handling the error.

## Tests

- `tests/test.sh`, part of `just test-sdk`, 4 to 6 s on an idle PC and about 40 s of processor time: what the settings above and `start.c` change, and that the jobs of "Memory" fit.
- `tests/stack.sh`, by hand, 20 s: the table above. It fails with less than a tenth of the stack to spare.
- `tests/upstream.sh`, by hand, over 2 minutes: Lua's own tests, in the emulator. Of 32 files 22 pass with the program as it is, and `nextvar` with a little more than 1 MB. `big`, `coroutine`, `cstack`, `gc`,
  `locals` and `verybig` pass with 128 MB, and `errors` and `heavy` with the limit of 200. `files` stops where it opens a file twice; the rest of it passes.
  `main` isn't run, as it starts `lua` through a shell. The script has the reason for each.

## The first board run: a plan, not run

On a Pico Plus 2 W: one flash, 20 minutes at most, the normal image without Lua (`plus2w-release`, `-DSOS_PERMANENT_COMMANDS=OFF`), built before. The minutes are estimates.

1. **Flash and install,** 5 minutes: `sudo pkg install --unsigned libc-<version>.tgz lua-1.0.0.tgz`. Then `which lua`, `lua -v`.
2. **What it does,** as a user, 6 minutes, with the files of `tests/scripts` in a directory of the user's:
   - `lua files.lua`; `echo 'print("piped")' | lua`; `lua -e 'print(os.execute())'`;
   - `lua stack.lua gsub_captures` prints `false`, `C stack overflow`, 57, and the program isn't ended;
   - a module beside the script, one in `~/lib` and one in `/var/lua/lib`, with the script started from another directory; the same name in all three comes from the script's directory;
   - **the same script started by root** (`sudo lua /home/<name>/app/main.lua`) is refused, with the message above; after `chown -R root` and `chmod -R go-w` of a copy under
     `/root` it runs and loads its module. Only a board has the real owners, and the real `$USER` and `$HOME` under `sudo`, in `cron` and at the console: `lua -e 'print(os.getenv("USER"), os.getenv("HOME"))'` in each;
   - Ctrl-C in an endless loop.
3. **Memory and start,** 5 minutes: `time lua <s>.lua` of `tab`, `str` and `typical.lua records`, whose `mem:` line has the highest use; `strings.lua 750` prints `ok`; four at once with `&`, then `ps`, `mem` and
   `progmem`: whether four fit, and where the code runs from; `time lua -e ''` twice, the first and the second start.
4. **If time is left:** step 1's seven scripts, each once, with the program alone.
5. Remove the scripts and release the board.
