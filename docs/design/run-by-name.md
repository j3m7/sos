# Running a script by its name: design note

Status (2026-12-22): **built, all four steps of §12** (the lookup, the first line and the
rewrite at the four "unknown command" places, `/var/bin` in the layout, Lua's line blanking:
`src/shell/byname.c`, `src/files/byname_fs.c`, `byname_run()` in `shell_core.c`,
`lua_script_load()`; the pipe, the script check and `cron add`'s refusal: `stage_script()` in
`pipe.c`, `sub_check_name()` and `shell_line_unknown_word()` in `shell_core.c`, `add_check` in
`cron.c`; `which`, Tab and `help`: `byname_which()` and `byname_names()` in `byname.c`, the card's
side in `byname_fs.c`, `complete.c`; step 4: `/var/apps` in the layout, `~/lib` in `lua_script_path()`
and `job_home()` in `script_host.c`). It lets a Lua app or a shell script be started by
its name, as a command, instead of `lua /path/to/app.lua`. It builds on
[permissions.md](permissions.md) (owners, modes and the execute flag, all built) and meshes with
[groups.md](groups.md) (the runtime gates, built): the first line that names Lua names Lua's
gate. The user took three decisions on 2026-12-21 (§2); the rest are recommendations. One
independent review of the text against the code is folded in.

**Not the `user-commands` branch.** An earlier design (`docs/design/user-commands.md` on the
unmerged local branch `user-commands`, 2026-12-08) ran scripts by name before there were users:
one area for the console (`/var/conf/bin`) and one for SSH (`/var/bin`, writable by anyone), the
kind told by `.lua` and `.sh`. The user chose a fresh start (decision A): this note replaces that
design, and the branch is a reference only. Where its findings still hold they are named here
(its D3, D4 and D6: the name filter, the rewrite in its own frame, the pipe and script hooks).

## 1. The problem

- **The shell runs its own commands only.** A first word that isn't in the command tables is
  "unknown command", said in four places in [src/shell/shell_core.c](../../src/shell/shell_core.c)
  (a capture or `watch`, a chain stage, a line with no stages, a line with stages), all after
  `shell_execute()` ([src/shell/shell.c](../../src/shell/shell.c)) found nothing; a fifth refuses
  it earlier, in a script's check (`sub_check_cmd()`). A script runs only as `sh <file>` or
  `lua <file>`.
- **There are no variables** (`man intro`: "no variables, ~, ..."), so Unix's `PATH` has nowhere
  to live.
- **A script's first line means nothing.** `sh` takes `#!...` as a comment; `lua` doesn't look.
- **There are no symbolic links** (ext4.md: SFTP's symlink requests get none), so an app can't
  be linked into a directory of commands from where its files live.

Someone writing Lua apps wants `plot data.csv 10`, with Tab completing `plot`, as on any Unix.

## 2. Decisions

| # | Question | Answer |
|---|---|---|
| A | The `user-commands` branch | **Taken:** a fresh design; the branch is a reference only |
| B | How the kind is told | **Taken:** by the first line: `#!/sys/bin/lua` is Lua, no `#!` is a shell script (§4) |
| C | Names in scripts and schedules | **Taken:** a line of an `sh` script may use a name; a cron entry may not (§5) |
| 1 | Where names are looked for | *Recommended:* a fixed list, no variable: a user's `/home/<name>/bin`, then `/var/bin`; root's `/var/bin` alone (§3) |
| 2 | What a name can't be | *Recommended:* a built-in's: built-ins always come first (§3) |
| 3 | Apps of several files | *Recommended:* a directory under `/var/apps` (or `~/apps`) and a short launcher in a `bin` (§7) |
| 4 | A user's own modules | *Recommended:* `/home/<name>/lib` in `package.path` before `/var/lua/lib`, for that user's scripts (§7) |
| 5 | Finding what's there | *Recommended:* Tab completes the names a user may run, `help` lists them, a new `which` says what a name runs (§8) |

## 3. Finding the file

- **Built-ins first, always.** The shell asks its tables as today; only a first word they don't
  know is looked for as a file. An app can't take the name `ls`, `rm` or `sd`, so root typing
  `ls` gets `ls` whatever is on the card, and a fixed list is safe without a variable to set.
  The cost, as in `user-commands` D3: a built-in added later (`which` itself, say) silently
  shadows an app of the same name. `pkg` installs such a package and says which of its programs are shadowed; names that only SOS
  may have it refuses ([packages.md](packages.md) §5).
  The other way round, a build with `SOS_FEATURE_PROGRAMS_ONLY` has no built-in `tar`, `unzip`, `gzip`, `gunzip`, `zcat`, `less`, `edit`, `watch` and `http`, and of
  `man` only `man install`, so these names are looked for too ([building.md](../building.md)). `ported_commands` in
  `src/shell/byname.h` is the list, and what it says when none is found names the package.
- **Only a word that looks like a name is looked for**: ASCII letters, digits, `-`, `_` and `.`,
  not starting with `-` or `.`, at most 32 bytes. Anything else (an option or a path typed by
  mistake, `.`, `..`) is "unknown command" without touching the card (`user-commands` D3).
- **A word with a `/`** (`./plot`, `bin/plot`, `/var/bin/plot`) names the file: relative to the
  working directory, as every path is.
- **A name** is looked for, in order, in:

  | Whose shell | Directories |
  |---|---|
  | A user's | `/home/<name>/bin`, then `/var/bin` |
  | Root's | `/var/bin` |
  | One with no user (not bound, or detached before `shell_set_user()`) | `/var/bin` |

  The first **regular file** of that name wins, whether or not it may run: one that is there but
  not marked to run says so (`lua: /var/bin/plot: not marked to run: chmod +x`) rather than the search going
  on to a file further down that the user didn't mean. A directory or anything else of that
  name is passed over, so `~/bin/plot/` doesn't hide `/var/bin/plot`.
- **Never the working directory**, and **never a home for root**: root doesn't run what a user
  can put in their own `bin` (Unix's advice against `.` and others' directories in root's
  `PATH`). Root runs a user's script by its path, on purpose, and is warned.
- **`/var/bin`** joins the layout (permissions.md §5) as root 0755: what's there, root put there.
  `/home/<name>/bin` isn't made: a user makes it, and a missing one is passed over.
  A user's `bin` is searched only while `/home/<name>` is a directory of that user's uid (what `cd`
  with no argument asks): a user removed and added again has a new uid, and the old home's `bin`
  isn't theirs to run by name.
- **No card, or a card that isn't adopted** (permissions.md §6): there is nothing to look in, and
  the word is "unknown command" as today. The lookup never mounts a card (a mistyped word must not
  start the driver or the mount): a card not mounted now is no card, until `sd mount` or its own
  detection mounts it.
- **The gate files aren't apps.** `/sys/bin` isn't searched, and `/sys/bin/lua` typed by its path
  is an empty file with no `#!` line: an empty shell script, which does nothing.
- **Rights:** a channel's rights (console, SSH) apply to the `lua` or `sh` the line becomes (§4),
  which neither restricts; running by name adds no rule of its own.

## 4. The first line chooses

The shell reads the file's first line, at most 64 bytes (65 are read, to see its end), as the
shell's user (a file it may not
read fails here, with the file system's reason):

| First line | Runs as |
|---|---|
| `#!/sys/bin/lua`, with `-p` and `-m <size>` or without | `lua [-p] [-m <size>] <file> <words...>` |
| no line: the file starts with the bytes of ELF, `7f 45 4c 46`, or with `YAFF`, the format before, which is refused when it starts | `native <file> <words...>` (native.md §8), tested first, in every build. One without native programs says so and never takes the file for a shell script |
| no `#!` | `sh <file>`; words after the name are refused: `backup: a shell script takes no words` (`sh` has no arguments, `man sh`) |
| any other `#!` | refused: `plot: unknown interpreter '/usr/bin/env lua' (#!/sys/bin/lua [-p] [-m <size>] runs Lua)` |

- **The grammar:** `#!`, any spaces or tabs, `/sys/bin/lua`, `-p` and `-m <size>` or neither (below),
  any spaces or tabs, an optional CR, then LF or the end of the file. A file that is only `#!/sys/bin/lua` is an empty Lua script. A
  first line longer than 64 bytes is an unknown interpreter (the message shows the first 40).
  The read takes 65 bytes, so as to see the end of a line of exactly 64: that one is accepted,
  and only a longer one refused.
  Between the path and the end may come `-p` and `-m <size>`, read by the `lua` command's own
  parser (`script_opts_take()`; added 2026-12-22): an app that needs PSRAM or more than 128 KB couldn't
  otherwise be started by its name, since `sos.input` and `sos.screen` don't work under an `sh`
  script. They give nothing a user couldn't type. Any other option or a wrong size makes the line an
  unknown interpreter. There is no `env`.
- **Only known interpreters.** `#!` names an interpreter of the firmware's by the path of its gate
  (groups.md §5); `#!/home/alice/mylua` is refused like any other.
- **A Lua file without the line runs as a shell script** and stops at its first line ("unknown
  command"): the line is what makes it Lua. `.lua` in the name doesn't; an app is called `plot`,
  and a file named `plot.lua` is found as `plot.lua`.
- **It turns into the long form**, and the long form does everything else: the line becomes
  `lua <resolved path> <words...>` (or `sh <path>`) and goes through `shell_execute()` again,
  so every rule of those commands holds as it does today, with no second copy: the execute flag
  and read (`may_run()` in `script_host.c`; `script_fs.c` for `sh`), `arg[0]` and `...`, Ctrl-C,
  `>`, `time`, `&`, jobs, the script's own directory in front of `package.path`, `lua ps`.
  Patterns after the name arrive as typed, as they do for `lua` (`man lua`).
- **The rewritten words live in a function of their own** (`SHELL_WORDS_MAX + 5` pointers and
  the path), entered only for an unknown word, so no command's start carries them (#918;
  `user-commands` D4): room for a full line of `SHELL_WORDS_MAX` words, the words the long
  form adds (one, and three for the options), and the closing NULL.
- **Lua skips the line.** `load_script()` loads with `luaL_loadbufferx()` (`lua_core1.c`), which,
  unlike `luaL_loadfilex()`, doesn't skip a first line starting with `#`. The text is a Lua
  string, not to be changed in place, and copying it costs up to the file's size in the
  script's memory; so a file starting with `#!` is loaded through `lua_load(..., "t")` (text
  only, as today) with a reader that gives `--` first and then the text from its second byte:
  the line becomes a comment, nothing is copied, and error messages keep their line numbers.
  Only `#!`: a first line such as `#[[` would become `--[[`, a long comment that swallows the
  code, where `luaL_loadfilex()` skips just the line. That holds for `lua <file>` too. `sh`
  already takes the line as a comment.
- **Read once, opened again.** The first line is read by the lookup and the file opened again by
  `lua` or `sh`. A file swapped in between is one the same user, or root, could have written
  anyway (`~/bin` is the user's, `/var/bin` root's), so the gap gains nobody anything.

## 5. Where a name works

The lookup is one function, called where the shell meets a word it doesn't know:

| Where | What happens |
|---|---|
| A command line (the four "unknown command" places, so after `&`, `time`, `watch`, in a chain) | The lookup and the rewrite (§4) |
| After a `\|` (`pipe_find_commands()`, [src/shell/pipe.c](../../src/shell/pipe.c)) | A Lua app reads the pipe, as `lua` does (`SHELL_STDIN`): `dmesg \| plot` works. A shell script after a `\|` is refused, as `sh` is (`user-commands` D6) |
| A line of an `sh` script, in its check before it runs (`shell_sub_check()`, `shell_core.c`, called from `script.c`) | The lookup, as the shell running the script; the check then applies the kind's rules (a Lua app may take words and follow a `\|`, a shell script neither) |
| `cron add` and the table's load (`put_paths()` and `add_check()` in `cron.c`, `shell_sub_check_as()`) | **Only a program in `/var/bin`**, and `cron add` writes its whole path into the entry. A schedule doesn't change meaning when a file is added to a `bin`, or when a command of that name comes or goes (decision C). A name that the user's own `bin` has first, a script, and every other word with a `/` are refused: `cron: give the path (lua <file>, sh <file>, native <file>, or /var/bin/<program>)`, also after a `\|`. The table's load lets `/var/bin/<name>` pass and looks at no file; the run does. Cron's Lua tasks stay `lua [-p] [-m] <file>` |

- **A word with a `/`** is treated as a name is in each row: looked up and rewritten on a command
  line, after a `|` and in a script's check; refused in cron, `/var/bin/<name>` aside.
- **The plumbing:** the lookup needs the shell (its user, home and card). Both entry points call
  one static helper: `shell_sub_check()` with its shell, `shell_sub_check_as()` (a rights mask
  only, cron's) with none, so no lookup happens there for cron, which looks at
  the card itself (`cron_port_installed()`, with the credential of the entry's user).

- **A script's check now reads the card** for each line whose first word is a name. The check
  runs twice (the pass before the script starts, and again as each line starts, `script.c`), and
  the line then runs, so a by-name line is looked up three times: each time two lookups and a
  64-byte read at most, within the check's `SCRIPT_CHECK_STEP` lines per pass. A file removed or
  changed between the first check and the line starting gives the existing "the script changed
  while running"; one changed after that, before the line runs, gives the ordinary "unknown
  command" or "not marked to run". Both are right.
- **Nesting counts.** A by-name shell script that runs another by name is `sh` inside `sh`, and
  `SCRIPT_DEPTH_MAX` (4, `script.h`) bounds it as today.

## 6. With groups: who may run a Lua app

The by-name form ends in `lua <file>`, so it goes through `start_job()`
([src/script/script_host.c](../../src/script/script_host.c)), where groups.md §5.1 tests the gate, with the
starter's credential. Once the gates are built:

- **A user who may not execute `/sys/bin/lua` runs no Lua at all**, by any route: `plot`,
  `./plot`, `lua plot`, `lua -e`, the prompt, `lua -b`, a by-name app or a `lua` line inside an
  `sh` script (which stops there, as a failed line does), and their scheduled entries. The
  message is `start_job()`'s, as for `lua`: `lua: not allowed (ls -l /sys/bin/lua)`.
- **Root by name is tested as root**, and the script runs as root, as `lua <file>` from root does.
- **They can still read, copy and edit** the app (its own mode decides that); only running is
  gated.
- **Tab and `help` don't offer** a Lua app to a user its gate refuses (§8).
- **Shell scripts aren't gated**: `sh` has no gate in groups.md.
- **The gate is per runtime, not per app.** Root can't let a user run one Lua app without
  letting them run Lua: there is no set-gid (groups.md §8). An app can be narrower than Lua by
  its own file mode (`chmod 0750`, group `plotters`).
- **The gates are built** (groups.md §10, step 3): `BYNAME_LUA_PATH` is `CARD_GATE_LUA`, and the
  refusal comes from `start_job()` for a by-name start as for any other. Before them,
  `#!/sys/bin/lua` was just the name that means Lua; nothing read the file.

## 7. Apps of more than one file

With no links, an app that is more than one file lives in a directory, with a launcher in a
`bin`:

```text
/var/apps/plot/main.lua      the app
/var/apps/plot/axis.lua      its modules
/var/bin/plot                the launcher:

#!/sys/bin/lua
package.path = "/var/apps/plot/?.lua;" .. package.path
local main = assert(load(io.lines("/var/apps/plot/main.lua", 4096), "@/var/apps/plot/main.lua", "t"))
return main(...)
```

- `dofile` and `loadfile` don't exist in SOS (`lua_core1.c`, lua.md: "use `load(io.lines(path, 4096), "@" .. path)`");
  `load` keeps `...` as the launcher's arguments. `io.lines` gives the whole file in 4 KB
  pieces, or raises the reason; `main.lua` needs
  read, not execute. The example is run once on a board before
  it goes in docs/lua.md.
- `/var/apps` joins the layout as root 0755; a user's are in `~/apps`, which nothing makes.
- **What a root-installed Lua app reads** must be readable by others, if they are to run it: the launcher 0755,
  `/var/apps/<name>` 0755, its files 0644. The mask of 022 gives that by default.
- **A user's own modules:** a script a user starts searches `/home/<name>/lib/?.lua` and
  `/home/<name>/lib/?/init.lua` after its own directory and before `/var/lua/lib`, so a user can
  keep modules shared by their apps without root. Root's are in `/root/lib` (since 2026-12-31). The Lua job
  carries the user's home for this (it has the working directory, not the home, today), and
  `lua_script_path()` takes it. The cost: a `require` of a module in `/var/lua/lib` makes two
  more failed lookups first.
- An `app install` command (unpack an archive into `/var/apps/<name>` and write the launcher) is
  left for later; `tar xf`, a four-line file and `chmod +x` on it do it by hand. A new file is
  0644 (permissions.md §3), so the launcher needs the `chmod +x`; without it the first run says
  "lua: /var/bin/plot: not marked to run: chmod +x" (or `sh:`).

## 8. Finding what's there

- **Tab** on the first word completes from the built-ins (as today) and the names in the
  caller's directories (§3) that the caller may run: the execute flag, and for a Lua app its
  gate, which needs its first line. So Tab reads each matching entry's attributes and first
  line: on core 0, in the console's input path, at most 64 entries per directory, and only
  entries that match what was typed. It offers nothing when there is no card. `complete.c`'s
  completer gains a callback for this, with the caller's credential. After a name, the words
  complete as file names (as after `lua`). After a `|`, Tab offers only the pipe-stage table
  today (`complete.c`), not even `lua`; offering Lua apps there is new code, and comes last.
- **`help`** lists the commands as today, then `apps:` and the names found: new code beside
  `cmd_help()`'s fixed list. Built: a line `apps:`, then the names sorted, two spaces before each,
  in rows of 76 columns at most; `...` ends them when a directory was cut short.
- **`which <name>...`** says what each name runs: `ls: built-in`, `plot: /var/bin/plot (lua)`,
  `x: /home/alice/bin/x (sh)`, `y: not found`. Open to everyone; it answers for the caller. A file
  that is found but may not run says why, in the short forms of the lookup's refusals: `(not marked
  to run)`, `(unknown interpreter '/usr/bin/env lua')`, `(can't be read: <reason>)`, `(lua, not
  allowed: ls -l /sys/bin/lua)`. The status is failed when a name is not found.
  Reasons come in a run's order (the gate, then the execute mark), and both are tested for the
  caller, as Tab and `help` do. Tab looks at 16 names
  in all (`BYNAME_TAB_LIMIT`) and says "more" past them; `help`, an explicit command, looks at 64 a
  directory.

## 9. What this doesn't do

- **No `PATH` variable, no `.` in the search, no `env`.** §3's list is fixed.
- **No hash table of names.** Each run looks again, so a new app is found at once and a removed
  one is gone at once.
- **No arguments for shell scripts** until `sh` has them.
- **No set-uid or set-gid on scripts** (permissions.md §3).
- **No WebAssembly.** It would be one more row in §4's table (`#!/sys/bin/wasm`, or a binary's own
  header) when such a runtime exists. Native programs have theirs (native.md §8).

## 10. Cost

- An unknown first word now costs up to two lookups on the card before "unknown command", and a
  64-byte read when a file is found, on core 0 in the shell's job. A script's check pays the same
  per by-name line.
- Code: the lookup and first-line reader (pure C, host tested, with the card behind a callback),
  the rewrite in its own frame, the hooks of §5, `which`, Tab and `help`, and the loader's line
  blanking. The `user-commands` branch did a smaller version in about 900 lines with its tests.
- RAM: nothing kept. The rewrite's frame (`SHELL_WORDS_MAX + 5` pointers and a path) exists only
  while a by-name line starts.

## 11. Tests

- **Host:** the name filter; the search for a user's, root's and an unbound shell; built-ins
  first; a word with `/`; the first regular file stopping the search even when it may not run;
  a directory passed over; each row of §4's table and its grammar (CR LF, spaces, no newline,
  over 64 bytes); a shell script given words; the rewrite (arguments, quoting, `>`, `&`,
  `time`, the words limit); each row of §5 (a pipe, a script's check, `cron add` refused);
  Lua's line blanking keeping line numbers; no card; Tab, `help` and `which` for each caller;
  `~/lib` in a user's `package.path`; and §6's refusals by
  every route.
- **Board, once:** a Lua app by name over SSH, from `~/bin` and `/var/bin`, after a `|`, from an
  `sh` script, and §7's launcher.

## 12. Build plan

1. **The lookup, the first line and the rewrite** (§3, §4) at the four "unknown command" places,
   with `/var/bin` in the layout and Lua's line blanking. **Built.**
2. **The pipe and the script check** (§5), and `cron add`'s refusal. **Built.**
3. **`which`, Tab and `help`** (§8). **Built.** `byname_which()` and `byname_names()`
   (`byname.c`, pure over the card's callbacks) and the card's side (`byname_fs.c`:
   `shell_which()`, `shell_byname_names()`, `shell_byname_lua_app()`, `shell_apps_help()`); Tab's
   completer gets two callbacks (`complete_src_t.list_apps`, `.lua_app`); `help` ends with `apps:`.
   After a `|` Tab offers Lua apps, which fell out of the same code.
4. **Multi-file apps and users' modules** (§7): `/var/apps` in the layout, `~/lib` in a user's
   `package.path`. **Built.** `CARD_APPS` in `stage.c`'s layout (root 0755; the repair makes it on
   a card without it). `script_job.home` is `/home/<name>` of the user the script runs as when
   that home is theirs (`files_home_dir()`, the rule `cd` and the search of `bin` use), else
   empty; `job_home()` sets it at the start, `lua_script_path(L, path, home)` puts
   `<home>/lib/?.lua;<home>/lib/?/init.lua` after the script's directory. Every route has it: a
   shell (and its `lua -b`, and an `sh` script's `lua` line), a task and a start by name, root's with `/root`;
   a start with no channel has none. `lua -e` and the prompt of a user get it too (with no directory of their
   own, only `~/lib`, then the default).

None depended on groups.md; its gates are built (§6).

## 13. What this changes in other notes

- **permissions.md §3 and §4:** "SOS has no running by name, so the flag is asked where the file
  is named to `sh` and `lua`": the flag is also asked of a file found by name (§3). The bullet on
  where scripts belong gains the `bin` directories.
- **permissions.md §5:** `/var/bin` and `/var/apps` in the layout table.
- **groups.md §5:** the by-name form is one more route through `start_job()`.
- **docs/lua.md:** Running by name, the `#!/sys/bin/lua` line, the launcher and its `chmod +x`,
  and `~/lib` in Modules.
- **man/sh.txt, man/intro.txt, man/cron.txt:** a first word may name a script; cron wants a path.
- **users.md decision 13** ("matters only if the `user-commands` branch merges first"): that
  branch won't merge (decision A), so the decision lapses; `/var/bin` is root's, not SSH's.
