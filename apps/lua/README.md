# lua: Lua as a program

Lua 5.5.1 from [lua.org](https://www.lua.org), unchanged, as a program for a Pico Plus 2 W: its own `lua`, with all its libraries. It is step 2
of [#2204](https://github.com/j3m7/sos/issues/2204), which takes Lua out of the firmware. It runs without privilege on the second core, with the
rights of whoever starts it, in memory of its own.

```
sudo pkg install lua
lua x.lua a b
lua -e 'print(2^0.5)'
echo 'print("hello")' | lua
```

It needs the package `libc`. With a firmware that has Lua built in, that one comes first, which `pkg install` says too, and the program is started
by its path, `/var/bin/lua`. In a firmware without, `lua` is the program, at the prompt, in a pipe and in an `sh` script. In `cron` the path is needed in both.

Lua's manual (https://www.lua.org/manual/5.5/) holds, but for what is below. The program's own page is [`man/lua.txt`](man/lua.txt). `man lua`
shows the firmware's as long as that is in `/sys/man`; on a board the program's is `/var/man/lua.txt`.

## What differs from Lua elsewhere

- **Calls through C nest 60 deep,** not 200: a function called by `string.gsub`, `table.sort`, `pcall`, a metamethod, a coroutine in a coroutine.
  Further in, it is Lua's own error, `C stack overflow`. The same count limits how deep a source text nests: 55 brackets or tables, 28 functions,
  56 operands in a row of `..`. Calls from Lua to Lua don't count.
- **Memory is 2 MB** (below). Endless recursion ends with `not enough memory`, as Lua's own limit would be at 16 MB.
- **`os.execute()`** says that there is no shell: `false`; with a command `nil`, `Function not implemented`, 38. **`io.popen`** isn't supported.
- **No C modules:** `package.cpath` is empty.
- **Ctrl-C** ends the program. A script can't catch it.
- **Files** are SOS's: one that is open for writing can't be opened a second time. `/dev/null` is no file here.
- **Only the C locale.** Of the environment there are `HOME`, `USER` and `TZ`.
- Precompiled code is loaded without a check, as everywhere. A damaged file of it can crash the program, which ends then, and nothing else.

**What differs from the Lua in the firmware:**

- `dofile`, `loadfile`, `debug`, `__gc` and precompiled code are there. `sos` and `lfs` are not.
- `require` looks in `/var/lua/lib` and in the working directory. The firmware's looks before that in the script's own directory and in `~/lib`.
  Until the program does, a script says it itself: `package.path = os.getenv("HOME") .. "/lib/?.lua;" .. package.path`.
- Root's script loads any module it finds, also one that others can write.
- The options are Lua's own (`-e`, `-i`, `-l`, `-W`, `-E`, `-`), not `-p`, `-s`, `-m`, `-f` and `-b`.

**Not there yet,** by the steps of #2204: the prompt's line editor and history, and Ctrl-C that a script can catch (3); `sos` (4); the ways a script starts (5).

**Scripts that begin with `#!/sys/bin/lua`** keep that line. It is the name of Lua on SOS, whatever runs it, and not the place of a file: the shell
reads it and is to start `/var/bin/lua <script> <words>` then. Step 5 builds that. Today a firmware without Lua answers "a Lua script, and
this image has no Lua" also with this package, and `lua <script>` starts it: Lua itself skips a first line with `#`.

## Memory

A script has 2 MB, as with the firmware's Lua; an empty one uses 18 KB. The rest of what a run takes is the stack (256 KB) and 14 KB of variables,
the C library's among them. The code, 241 KB, is there once for all that run, in PSRAM or in flash (`man progmem`). By these figures three fit at once, if nothing else large runs.

More: `native -m 4M /var/bin/lua big.lua`, 8 MB at most, stack included. That needs the right to start any program (`man native`).

Past it there is an error that `pcall` catches, `not enough memory`, or, if nothing does, the end: `lua: not enough memory`, status 1.

**It can come early.** Lua collects its garbage when an allocation fails, but not when one of its text buffers does, over 512 bytes: in
`string.rep`, `gsub`, `table.concat`, `io.read("a")`. With its usual settings Lua lets garbage grow to more than the living data, so a script that
makes long strings failed with 800 KB of living data. With these it ran with 1.6 MB:

```lua
collectgarbage("incremental") collectgarbage("param", "pause", 120)
```

## How it is built

`build.sh`, after `sdk/tools/build-cc.sh` and `sdk/tools/libc.sh`; `just packages` makes the package. Lua is the commit in `lib/lua`, which the firmware has too,
compiled by our own compiler, with the shared C library. No file of Lua is changed. What a stock build hasn't:

| Setting | Value | Why |
|---|---|---|
| `-stack-size` | 262,144 | room for the next line |
| `LUAI_MAXCCALLS` | 60 (200) | past the stack's end a program is ended, without an error that Lua could catch. So Lua's own limit has to come first |
| `-heap-size` | 2,097,152 | what the firmware's Lua gives a script. A program that doesn't say gets less, or what an image thinks right |
| `LUA_PATH_DEFAULT` | `/var/lua/lib/?.lua;/var/lua/lib/?/init.lua;./?.lua;./?/init.lua` | where SOS's modules are; `/usr/local` isn't there |
| `LUA_CPATH_DEFAULT` | empty | a program can't load C code |
| `lua_stdin_is_tty()` | `isatty(0)` | else piped input would start the prompt: ISO C can't ask |
| `l_system(cmd)` | no shell, `ENOSYS` | a program can't start a command, and the library has no `system()` |
| `signal.h` | [ours](signal.h), a stand-in | the library has none. `signal()` does nothing; step 3 replaces it |

All but the first and third are in [`settings.h`](settings.h), which every file includes first.

**The limit and the stack, measured** in the emulator with `tests/stack.sh`. Each case nests until Lua stops it, and at every level also does what takes much stack
by itself: a pattern at the matcher's limit, a long number, a file, precompiled code, a traceback.

| Nested | Stack at the limit, bytes | Levels |
|---|---|---|
| `gsub` in the handler of the overflow itself (Lua allows a tenth more there) | 197,500 | 57 + 5 |
| `gsub` with a function | 182,772 | 57 |
| `load` with a function | 179,156 | 57 |
| `__tostring` in `string.format` | 176,020 | 57 |
| `coroutine.close`, `__close` | 169,300 | 57 |
| `xpcall` with a traceback; `pcall` | 163,160; 161,684 | 57 |
| coroutine in coroutine | 158,548 | 57 |
| `sort`; an `__index` function | 151,828; 128,084 | 57 |
| the parser alone | 26,144 | 1 |

So 64 KB, 24 %, are to spare in the worst case. A level takes about 3.1 KB, of which 1.9 KB are the frame of `luaV_execute()` with our compiler
([#2243](https://github.com/j3m7/sos/issues/2243)). If that gets smaller, the limit can rise. Keep it a multiple of 10: Lua adds a tenth of it for handling the error.

## Tests

- `tests/test.sh`, part of `just test-sdk`, 4 s: what the settings above change.
- `tests/stack.sh`, by hand, 20 s: the table above. It fails with less than a tenth of the stack to spare.
- `tests/upstream.sh`, by hand, over 2 minutes: Lua's own tests, in the emulator. Of 32 files 23 pass with the program as it is. `big`, `coroutine`, `cstack`, `gc`,
  `locals` and `verybig` pass with 128 MB, and `errors` and `heavy` with the limit of 200. `files` stops where it opens a file twice; the rest of it passes.
  `main` isn't run, as it starts `lua` through a shell. The script has the reason for each.

## The first board run: a plan, not run

On a Pico Plus 2 W, in one slot of about 30 minutes with two flashes, both images built before (`plus2w-release`, `-DSOS_PERMANENT_COMMANDS=OFF`; the
second with `-DSOS_FEATURE_LUA=ON` too). The minutes are estimates.

1. **The normal image, without Lua** (flash, 3 minutes). `sudo pkg install --unsigned libc-<version>.tgz lua-1.0.0.tgz`, then as a user, 7 minutes:
   - `which lua`, `lua -v`, `lua -e 'print(os.execute())'`, `echo 'print("piped")' | lua`;
   - `lua files.lua` and `lua stack.lua gsub_captures`, from `tests/scripts`, in a directory of the user's. The second has to print `false`, `C stack overflow`, 57, and the program must not be ended;
   - a module in `/var/lua/lib`, and `require` of it from another directory;
   - `lua -e 'local t = {} for i = 1, 1e9 do t[i] = i end'` says `not enough memory`; root: `native -m 4M /var/bin/lua -e ...` goes further;
   - three at once with `&`, each with a sleeping or computing script, then `ps`, `mem`, `progmem`: whether three fit, and where the code runs from;
   - `time lua -e ''` twice, the first and the second start; Ctrl-C in an endless loop; `./x.lua` with `#!/sys/bin/lua` says that the image has no Lua.
2. **The image with Lua** (flash, 3 minutes). The seven scripts of step 1 (its kit has them), 3 passes in turns, 15 minutes: `lua <s>.lua`, `lua -s <s>.lua`,
   `/var/bin/lua <s>.lua` and the kit's `lua-gcc-O2 <s>.lua`. `progmem` has to say before the figures are read which ran from flash. Each script's first line has to
   be the kit's. `pkg install` has to say, if it is installed again, that the built-in `lua` comes first.
3. Remove the scripts and release the board.
