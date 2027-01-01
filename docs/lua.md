# Lua scripts (prototype)

> **Not in the images by default.** Lua is to become a program of its own on the Pico Plus 2 W, and the Pico 2 W's
> image doesn't keep it. In an image without Lua, `lua`, apps in Lua, `lua` entries of `cron` and the boot script don't
> start, and each says that the image has no Lua. Scripts and entries stay as they are. To build with it:
> `cmake --preset release -DSOS_FEATURE_LUA=ON` (a Pico Plus 2 W: `--preset plus2w-release`)
> ([building.md](building.md#build-features)). This page is about an image with Lua.

Lua 5.5 runs on the second core (core 1), so a script can compute flat out without slowing the
console, SSH or the watchdog on core 0. Core 1 is launched for the first script on 32 KB of heap
(its stack, shown by `mem` under `lua`) and parked again 30 s after the last script ends, so an
idle board doesn't pay for it (#657). On a Pico Plus 2 W that stack is 12 KB, and each script has
one of its own beside it, 32 KB, given back as it ends. A Pico 2 W
runs one script at a time, a Pico Plus 2 W up to four at once, together with compiled programs
(`man native`); with the default 2 MB each, three scripts fit. Scripts live on the SD card:

```sh
lua -e 'print(1 + 1)'            # a one-liner
lua /scripts/report.lua          # a file (relative paths start at the working directory)
lua report.lua /var/log/a.csv 10 # a file and two arguments for it
lua                              # an interactive prompt
lua -m 512K big.lua              # 512 KB for this run instead of the default (Limits and internals)
```

Quote the code after `-e` with `'...'`: the shell splits a line into words and takes quotes,
`|` and `>` for itself and refuses `;`, `<` and `&` (QUOTING in `man intro`), so `lua -e print("hi")` would lose its quotes
and `lua -e print(2 > 1)` would write a file named `1)`. `lua -e 'print("hi")'` passes the
code as typed.

The words after a script's file name are the script's arguments. It gets them as Lua gives them
anywhere: as the script's `...`, and in the global table `arg`, where `arg[1]`, `arg[2]`, ... are
the words and `arg[0]` is the script itself, as an absolute path:

```lua
-- report.lua, started as: lua report.lua /var/log/a.csv 10
local file, n = ...                      -- or arg[1], arg[2]
n = tonumber(n) or 5                     -- always strings: a number is the script's to make
print(arg[0], #arg)                      -- /scripts/report.lua  2
```

A quoted word arrives whole (`lua report.lua 'my file.csv'` gives one argument), and a pattern
arrives as the names it matches (`lua count.lua *.csv`), or as typed when it matches none. `lua -b <file>` takes arguments too, and `ps` shows them, up to 60
characters. A script started without any has an `arg` with only `arg[0]`: so do
`/var/lua/autorun.lua` and cron's scripts, which can't be given any. `lua -e` and the prompt
have no `arg`.

At the prompt (`>`), each line runs as you enter it, in one Lua state for the whole session, so
variables and loaded modules stay. An expression's value is printed (`> 2^10` prints `1024.0`),
and a statement that isn't finished continues on the next line (`>>`). Ctrl-C interrupts the
running line, or drops an unfinished statement; Ctrl-D on an empty line, or `exit`, leaves. Lines
typed or piped in while one runs wait their turn, so `printf 'lua\nprint(1)\n' | ssh -T sos`
works too: the end of the input leaves the prompt, as Ctrl-D does. When the session's memory is full (128 KB on a Pico 2 W, see
[Limits and internals](#limits-and-internals)), a line that can't get room even for its own text
prints "not enough memory" and the prompt goes on; while a variable keeps that memory, every line
does, and leaving the prompt gives it all back.

With a terminal, a line at the prompt is edited as at `alice@sos>`: the cursor keys and the shell's
editing keys work, and Tab completes Lua names. Up/Down and Ctrl-R recall the prompt's own
earlier lines (each `>>` line is its own entry), never the shell's commands, and the shell's
history never offers a Lua line. The prompt's history holds about 1 KB of recent lines. It lasts
as long as the prompt does, a detach and attach included, and is wiped when the prompt ends.

The script's output goes to the shell that started it; Ctrl-C stops it, as does ending the SSH
session. How many run at once: one on a Pico 2 W, up to four scripts and compiled programs together
on a Pico Plus 2 W.

## Who may start Lua

`lua` may be refused by its gate: the file `/sys/bin/lua`, which `sd format` makes (and a mount
makes again if it is missing), root's and 0755. Whoever may execute it may start Lua, by the file's
owner, group and mode as for any file, and the user's groups count (`man group`). It is open as
made, so every user starts Lua as before; root narrows it:

```text
alice@sos> chown root:dev /sys/bin/lua
alice@sos> chmod 0750 /sys/bin/lua
alice@sos> group join dev alice
```

and anyone else is refused (`lua: not allowed (ls -l /sys/bin/lua)`). Every way of starting Lua
asks, the same: `lua <file>`, `-e`, `-b` and the prompt, a script run by its name (its first
line names this very file), a scheduled entry (tested as the entry's user, at each run) and the
boot script. The test uses the credential of whoever starts the script; root passes as long as the gate has an
execute bit set (`chmod 0600 /sys/bin/lua` keeps root out too). A change of membership counts
at the next start; a script that is running goes on until it ends or `kill`. Where there is no
gate to read (no card, a card that isn't adopted, no such file, a read error, something that isn't
a file) Lua is closed to everyone but root, and the refusal says why: on a board without a card,
only root can use `lua -e` and the prompt. `sd adopt` puts the gate back to root:root 0755, since the group number it names may belong to
another group after `config reset`; root's `chmod` and `chown` of it are recorded in the log of
changes. The design is in `docs/design/groups.md` §5.

## Running by name

A script can be started by its name, as a command, instead of `lua /path/to/app.lua`. A first
word that is no built-in command is looked for in `/home/<you>/bin`, then in `/var/bin` (root's
shell, and one with no user, look in `/var/bin` only), never in the working directory. The first
regular file of that name is the one run, even if it may not run: it says why, and the search
stops. A built-in command always comes first, so an app can't take the name `ls` or `sd`. A name
is ASCII letters, digits, `-`, `_` and `.`, not starting with `-` or `.`, at most 32 bytes. A
word with a `/` names a file, relative to the working directory (`./plot`, `/var/bin/plot`).

What the file is, its first line says. A Lua app starts with `#!/sys/bin/lua`, and the shell runs
the line as `lua <file> <words>`:

```lua
#!/sys/bin/lua
-- /home/alice/bin/plot
local file, n = ...
print(arg[0], file, n)
```

```sh
mkdir bin
edit bin/plot                    # the lines above
chmod +x bin/plot                # a new file isn't marked to run
plot data.csv 10                 # runs: lua /home/alice/bin/plot data.csv 10
plot data.csv 10 > out.txt       # as `lua` does: '>', '&', 'time' and 'watch' work
```

- **The first line** is `#!`, spaces or tabs, `/sys/bin/lua`, `lua`'s `-p` or `-s`, `-m <size>` and `-f` if the
  app needs them, spaces or tabs, an optional CR, and the end of the line. `#!/sys/bin/lua -m 4M`
  runs the app as `lua -m 4M <file> <words>`: with 4 MB, in PSRAM on a Pico Plus 2 W
  ([Limits and internals](#limits-and-internals)). With `-p` on the line the app is refused on a
  board without PSRAM (`lua: -p needs PSRAM, and this board has none`). The options count when the app is started by
  its name; `lua <file>` takes its own. Another option, a wrong size and `#!/usr/bin/env lua` are refused
  (`plot: unknown interpreter '/usr/bin/env lua' (#!/sys/bin/lua [-p | -s] [-m <size>] [-f] runs Lua)`), as is a line over
  64 bytes. A file with no `#!` is a shell script, run as `sh <file>`: it takes no words
  (`backup: a shell script takes no words`). So a Lua file without the line stops at its first
  line as a shell script does; the line, not `.lua` in the name, makes it Lua. Call the app
  `plot`, not `plot.lua`.
- **The file** must be readable and marked to run for whoever runs it (`chmod +x`), as `lua
  <file>` needs (`man lua`; a new file is 0644). It runs as `lua <file>` does, with everything
  that means: `arg`, Ctrl-C, how many run at once, the script's own directory first in
  `package.path`.
- **Lua skips the line.** A file whose first line starts with `#!` is loaded with that line as
  a comment, so error messages keep the file's line numbers. This holds for `lua <file>` too.
  Only `#!`: a first line such as `#[[` is no comment to Lua.
- **A name works at the start of a line**, also after `time` or `watch` and with `&` or `>`. After
  a `|` a Lua app reads the pipe as `lua` does (`dmesg | plot`), and a shell script is refused as
  `sh` is (`backup: doesn't read a pipe`). A line of an `sh` script may name one as well, looked up
  as the shell that runs the script when the script is checked, before it runs: a Lua app may take
  words and follow a `|`, a shell script takes no words and can't follow a `|`. `cron add` takes no
  name: give it the long form (`lua <file>`, `sh <file>`), as a schedule shouldn't change meaning
  when a file is added to a `bin`.
- **`/var/bin`** is root's: `sd format` makes it, and only root puts files there. `/home/<name>/bin`
  is made by its user. An app of several files goes in a directory ([below](#apps-of-several-files)).

### Apps of several files

An app that is more than one file lives in a directory, with a short launcher in a `bin`. For root's
apps, `sd format` makes `/var/apps` (root's, 0755); a user's own go in `~/apps`, which nothing makes:
`mkdir apps` first.

```text
/var/apps/plot/main.lua      the app
/var/apps/plot/axis.lua      its modules
/var/bin/plot                the launcher:

#!/sys/bin/lua
package.path = "/var/apps/plot/?.lua;" .. package.path
local main = assert(load(io.lines("/var/apps/plot/main.lua", 4096), "@/var/apps/plot/main.lua", "t"))
return main(...)
```

- The launcher puts the app's directory on `package.path`, so `require "axis"` in `main.lua`
  finds `axis.lua` beside it. `dofile` and `loadfile` don't exist in SOS: `load` with
  `io.lines(path, 4096)` is how a file is run. `load` keeps `...` as the launcher's arguments, and `io.lines` gives
  it the whole file in pieces, or raises why it can't be opened. `main.lua` needs to be readable, not
  executable.
- **For an app that everybody may run,** everything it reads must be readable by others: the launcher 0755,
  `/var/apps/<name>` 0755, its files 0644. The default mask of 022 gives that.
- **Root shouldn't start another user's app by its path.** The warning that root gets is about the launcher
  only. `load` reads `main.lua` as any text, so it runs with root's rights without a word, until its first
  `require` of a module that isn't root's alone is refused.
- **The launcher needs `chmod +x`**: a new file is 0644, and without it the first run says
  `lua: /var/bin/plot: not marked to run: chmod +x` (or `sh:`).
- **[`pkg`](files.md#packages) does all this** for an app made into a package.
- To install by hand: `tar xf` the archive into `/var/apps`, write the launcher, `chmod +x` it.

### A user's own modules

A script a user starts also searches the user's `~/lib`, so modules shared by their apps need no
root: put them in `/home/<name>/lib` (`mkdir lib`) and `require` them by name. See
[Modules](#modules) for the order.

### Finding what is there

```sh
which plot ls nox y
# plot: /var/bin/plot (lua)
# ls: built-in
# nox: /home/alice/bin/nox (not marked to run)
# y: not found
```

- **`which <name>...`** says what each name runs, for whoever types it, with the lookup the
  command line makes: `ls: built-in`, `plot: /var/bin/plot (lua)`, `x: /home/alice/bin/x (sh)`,
  `y: not found`. A file that is found but may not run says why: `(not marked to run)` (`chmod
  +x`), `(unknown interpreter '/usr/bin/env lua')`, `(can't be read: permission denied)`, and
  `(lua, not allowed: ls -l /sys/bin/lua)` when Lua's gate refuses the caller (`man sd`). It
  never mounts a card; with none, a name that isn't a built-in is `not found`. The status is
  failed if any name is not found.
- **Tab** on the first word completes the built-ins and the names in the caller's `bin`
  directories that the caller may run: marked to run for them, and for a Lua app, passing Lua's
  gate. After a Lua app's name, Tab completes file names, as after `lua`; after a `|`, it offers
  the Lua apps. It reads at most 64 matching names out of the first 256 entries of each directory (Tab: 16
  names in all, then it says there are more), only those that start with what is typed, and
  never mounts a card.
- **`help`** ends with `apps:` and the same names, sorted, a built-in's name left out. With no
  card or no app, there is no such line.

## Background scripts and autorun

`lua -b <file>` runs a script with no shell: its output goes to
the log, a line at a time (`dmesg`; INFO, so not on the console), and its end is logged
(finished, stopped, or failed with the error). `ps` shows the running script (its name to everybody, its path and arguments only to whoever started it, and to root), and `kill`
stops it, wherever it runs. What the script had printed has a second to reach its shell; if that
shell's client has stopped reading, it is lost, and another script can start. At most 10 lines a second of a script's log lines (a background
script's output and `sos.log`, together) reach the log; the rest are counted ("... N lines
dropped"), so a chatty script can't push everything else out of the log history. If the card has `/var/lua/autorun.lua`, it starts in the background a few seconds
after boot. After a crash or watchdog reset it's skipped (and that's logged), so a script that
brings the device down can't do it at every boot. It stays off until the next normal boot
(`reboot`, or power), even if the reset had nothing to do with it: on an unattended board, check
the log, or start it by hand with `lua -b /var/lua/autorun.lua`. Remove or rename the file to turn
autorun off. It must be marked to run
(`chmod +x`), which a file saved with `edit` or copied over SFTP isn't; without the mark it doesn't start, and the log and
root's `cron` say so. Timers (`sos.every`, `sos.after`) are how a background script does periodic work:

```lua
-- /var/lua/autorun.lua: log how many entries the card's top directory has, every 10 minutes
local lfs = require "lfs"
sos.every(600, function()
  local n = -2                              -- "." and ".." come too
  for name in lfs.dir("/") do n = n + 1 end
  sos.log("autorun: " .. n .. " entries in /")
end)
```

Background scripts can write files like any other script (not under `/sys` or `/var/conf`).

## The language

Scripts are Lua 5.5 (`_VERSION` is `"Lua 5.5"`). A script written for Lua 5.4 runs as it did,
except:

- **A `for` loop's control variable can't be assigned.** `for i = 1, 3 do i = i + 1 end` doesn't
  compile ("attempt to assign to const variable 'i'"). Copy it into a local of the loop's body.
- **A float prints with the digits it takes to read the same float back:** 15, or 17 when 15
  aren't enough. `0.1` is still `0.1`, but `0.1 + 0.2` prints `0.30000000000000004` and `1 / 3`
  prints `0.33333333333333331` (Lua 5.4 wrote 14 digits: `0.3` and `0.33333333333333`). For
  output a person reads, say how many: `string.format("%.3f", x)`. `sos.json.encode` writes the
  same text.
- **`error(nil)`** reaches `pcall` as the message `<no error object>`, not as `nil`.
- **`collectgarbage`'s tuning** is `collectgarbage("param", name [, value])`; `"setpause"` and
  `"setstepmul"` are gone.
- **`utf8.offset` returns two values,** where the character starts and where it ends, so
  `table.insert(t, utf8.offset(s, n))` now inserts at a position. Take the first:
  `(utf8.offset(s, n))`.
- **`pairs` returns four values** (a to-be-closed value after the three), which shows only in
  code that counts or forwards them.
- **A chain of `__call` metamethods** (a callable whose `__call` is a callable, and so on) stops
  at 15 with "'__call' chain too long".

New in 5.5:

- **An array of numbers takes 9 bytes an item** (16 in Lua 5.4), so about 40 KB of a script's
  memory holds a 64 by 64 matrix as rows, and the largest square one that fits a 128 KB limit
  is 104 by 104 with each row made by `table.create(n)`, about 85 by 85 with rows filled by
  appending (64 by 64 before).
- **`table.create(n [, m])`** makes a table with room for `n` array items (and `m` other keys)
  from the start. A table filled by appending grows by doubling, and each doubling is counted at
  its whole new size (see [Limits and internals](#limits-and-internals)); one made with
  `table.create` never grows.
- **`global` declarations:** `global x, y` at the top of a chunk makes every other global name in
  it a compile error, which catches a mistyped name. In a script that declares none, `global` is
  still an ordinary name.

## What a script can use

The base, string, table, math, utf8 and
coroutine libraries, `require` (see [Modules](#modules)), and `sos`.

A script works on the card's files as the user who started it: `lua <file>`, `lua -b`, `lua -e`,
the `lua` prompt and a `lua` line in a shell script are their shell's user's. The user is kept for as long as the script runs, after its shell has gone too
(`lua -b`); when `user del` removes that user, the script is stopped. What a script writes is its user's
(`ls -l`).

**A script that root starts has root's rights,** as on Linux: in a root shell, with `sudo`, in root's schedule and as
the boot script `/var/lua/autorun.lua`. Root's files are the whole board: such a script can write root's schedule,
`/var/bin` or the settings files, and then has commands run as root. So:

- Start scripts you don't know as an ordinary user.
- Don't give a root script data from the network or another user's files to work on.
- `sudo lua` opens a prompt that stays root's until Ctrl-D or the end of the session. It shows `# ` instead of `> `.
- What a root script loads with `require` must be root's alone ([Modules](#modules)).
- Root's schedule and the boot refuse a script that someone else can change (`man cron`). Typed by root, it gets one
  warning line and runs.
- The log says when a root script changes something in `/sys` or `/var/conf`.

| Function | |
|---|---|
| `sos.copy(from, to)` | copy a file (4 KB per request each way); `to` is created or replaced; returns the size. Copying a file onto itself (however it's spelled) is refused. A failure after part of it was written removes the copy |
| `sos.sd.info()` | what `sd info` shows: `{mounted=, card=, card_bytes=, encrypted=, fs=, total=, free=, cluster=}` (bytes; `mounted` false and nothing else without a card). Once a card has started since boot, also `errors = {failed_reads=, failed_writes=, crc=, cmd=, write=, timeouts=}` since its last start (what the `sd-bus` health check judges) and `spi_khz`. |
| `sos.time()`, `sos.uptime()` | seconds since 1970 (UTC), or `nil` and why while the clock isn't set; seconds since boot |
| `sos.time(table)`, `sos.zone()` | the time of a date in UTC, where `os.time` takes local time; the board's time zone (`timectl zone`), its name and rule (see [Dates and the clock](#dates-and-the-clock)) |
| `sos.clock()` | the clock's state: set or not, the last sync, the RTC (the same section) |
| `sos.clock_sync()` | start an NTS sync, as `timectl sync` does: `true`, or `nil` and why (one is already running, or a script or a user other than root started one less than 5 minutes ago). `sos.clock()` shows the result |
| `sos.who()` | who is logged in, as `who` lists them: `{ {slot=, name=, from=, seconds=, chat=}, ... }`. Only in images built with CHAT |
| `sos.ssh.status()` | what `ssh` shows (`detached` is the number of detached shells, see `attach`): `{running=, key_type=, fingerprint=, max_sessions=, logins=, refused_busy=, refused_penalty=, dropped_stale=, detached=, sessions = { {slot=, login=, address=, state=, sftp=, seconds=}, ... }}` |
| `sos.tls.roots()` | the roots TLS trusts, as `tls roots` shows them: `{file = {path=, state=, used=, count=, why=}}` (a build without a card has `{builtin = {names...}}` instead) |
| `sos.wall(msg)` | send `msg` to every shell, with the script's path as the sender; returns how many (0 if nobody is logged in), or `nil` and why: other shells haven't read the last 16 messages yet (try again shortly), not enough free memory for the messages (about 6 KB, taken while chat is in use), or more than 10 a second (the limit `sos.log` shares). Only in images built with CHAT |
| `sos.stdin.read([n])` | after a `\|` (`<command> \| lua <file>`): up to `n` bytes (1 to 4096, 4096 by default) of what the command before wrote, as soon as there are any; `nil` at the end, and at once when nothing is piped in or the script runs in the background; `nil, "input failed"` when the command before failed or was stopped (#336) |
| `sos.stdin.lines()` | an iterator over the lines piped in, each without its `"\n"` (a `"\r"` before it is kept); a last line without `"\n"` counts. A failed input raises `input failed` as an error, so a loop never ends as if the data were complete |
| `sos.input([prompt])` | a line typed by the person at the shell that started the script, without its newline (see [Asking a question](#asking-a-question)): `nil` at Ctrl-D on an empty line; `nil` and why when there is nobody to ask (a background script, a script in a pipe or a shell script, the `lua` prompt). `prompt` is at most 80 bytes, on one line |
| `sos.screen.open()` | the whole terminal for the script, drawn by rows, with keys by name (see [A full screen](#a-full-screen)): the screen, or `nil` and why (another is open, nobody's terminal: a background script, a pipe, a shell script, the schedule, `ssh <board> <command>`, the `lua` prompt) |
| `sos.random(n)` | `n` random bytes (up to 128 KB) from the chip's random number generator, through wolfCrypt's DRBG on core 0 |
| `sos.sleep(ms)`, `sos.log(msg [, level])` | wait `ms` milliseconds, any length (0 or less: none; Ctrl-C still works), write a line to the system log: facility `user`, tagged with the script's path (`lua -e` for code given with `-e`, `lua prompt` at the prompt), at `"notice"` unless a level (`"err"`, `"warning"`, `"notice"`, `"info"`, `"debug"`) is given. Shares the background output's limit of 10 lines a second |
| `sos.every(s, fn)`, `sos.after(s, fn)` | call `fn(id)` every `s` seconds (at least 0.01) / once after `s`; returns the timer's id. Timers run once the script's main code has returned: the script then keeps going until no timers are left, it's stopped, or a callback fails. Not at the prompt |
| `sos.cancel(id)` | stop a timer; true if it existed |
| `sos.wifi.scan()` | the Wi-Fi networks around, strongest first: `{ {ssid=, rssi=}, ... }` (a scan takes about half a second; the names a question's Tab offers come from the same scan). A name is the 1 to 32 bytes the network sent, whatever they are, without a NUL byte: the shell replaces control characters when they are printed to a terminal, a file gets them as they are |
| `sos.net.resolve(host)` | the host's IPv4 address as text (a DNS lookup, up to 20 s), or `nil` and why |
| `sos.ping(host [, count])` | `count` echo requests (4 by default, at most 100), one a second, as `ping` sends them; then `{address=, sent=, received=, errors=, not_sent=, min_ms=, avg_ms=, max_ms=}` (the times only if something answered), or `nil` and why (Wi-Fi down, the lookup failed). The script waits meanwhile; Ctrl-C stops it |
| `sos.http.get(url [, opts])` | HTTPS GET: `{status=, reason=, headers=, headers_left_out=, body=, url=, redirects=, headers_ms=, elapsed_ms=, tls=}` (see [HTTPS](#https)) |
| `sos.http.post(url, body [, opts])` | HTTPS POST of the string `body` |
| `sos.http.head(url [, opts])` | HTTPS HEAD: the status and headers |
| `sos.http.download(url, path [, opts])` | HTTPS GET into a file on the card (see [HTTPS](#https)) |
| `sos.http.request(opts)` | any method: `opts.url` and `opts.method` (default `GET`, or `POST` with a body). Options are read from the table itself: a metatable's `__index` isn't asked |
| `sos.sensors()`, `sos.mem()`, `sos.version()` | tables about the board (see [Board health](#board-health)) |
| `sos.reset_reason()`, `sos.glitch()`, `sos.wifi.status()`, `sos.health()` | the same |
| `sos.reboot([why])` | restart the board, logging `why` and the script's name. Refused (`nil` and a message) until the board has been up 10 minutes: a normal restart runs `/var/lua/autorun.lua` again, so a script that reboots at once would loop. Only a script of root's may call it; any other gets an error |
| `sos.hash(alg, data [, raw])`, `sos.hmac(alg, key, data [, raw])` | SHA digests and HMACs, in hex (see [Hashes and base64](#hashes-and-base64)) |
| `sos.hashfile(path [, alg [, raw]])` | the digest of a file on the card (`"sha256"` unless `alg` is given), read on core 0, so the file can be any size (the same section) |
| `sos.base64.encode(s [, "url"])`, `sos.base64.decode(s [, "url"])` | base64, standard or URL-safe |
| `sos.json.decode(s)`, `sos.json.encode(v)`, `sos.json.null` | JSON to Lua values and back (see [JSON](#json)) |
| `sos.la.lu`, `.solve`, `.sub`, `.comb`, `.gather`, `.gdot`, `.mv`, `.getcol`, `.setcol`, `.floats` | dense linear algebra on tables of numbers or single-precision vectors, in C (see [Linear algebra](#linear-algebra)) |
| `sos.dmesg([cursor])` | the system log's entries, and a cursor to read only newer ones next time (see [The log](#the-log)); allowed only to a script of root's, as `sos.reboot` |

Failures return `nil` and a message. There's no `debug`, `os` is [below](#os), and `io` has no `popen` and no `tmpfile` (see
[Open files](#open-files) and [Input and output](#input-and-output)): scripts reach the system only through `sos` and those. `__gc`
metamethods aren't supported (`setmetatable` refuses them; use a `<close>` variable). Code loads as Lua source only, never as precompiled bytecode (Lua doesn't
check bytecode, so a crafted chunk could reach memory outside the script): `load` takes text
only (a mode other than `"t"` gets `nil` and a message, and so does a binary chunk), and
`string.dump` isn't there. `dofile` and `loadfile` aren't either: use `load(io.lines(path, 4096), "@" .. path)` (with the name: `io.lines` gives
more than one value, and `load` alone would take the others for its own).

## Open files

`io.open(path [, mode])` opens a file and keeps it open, as Lua's own does. The modes are `r`, `w`, `a`, `r+`,
`w+` and `a+`, with or without a `b`. A failure returns `nil`, a message and an error number (2: no such file,
13: no permission, 16: in use, 24: too many open files, 28: card full).

```lua
local f <close> = assert(io.open("/home/ann/log.txt", "a"))
for i = 1, 1000 do f:write(os.date("%F %T"), " ", i, "\n") end
```

| Method | What it does |
|---|---|
| `f:read(...)` | `"l"` a line (the default), `"L"` with its newline, `"a"` the rest, `"n"` a number, or a number of bytes |
| `f:lines(...)` | an iterator with the same formats |
| `f:write(...)` | strings and numbers; returns `f` |
| `f:seek([whence [, offset]])` | `"set"`, `"cur"` or `"end"`; returns the place |
| `f:flush()` | what is in the buffer goes to the file |
| `f:close()` | the same, and closes it; `nil` and why if that fails |

- **Small writes belong in one open file:** 500 short lines appended take 0.2 s that way, and far
  longer with the file opened for each. 10,000 short lines are read in 0.65 s on a Pico 2 W.
- **A file is somebody's while it is open.** Others may read what you read, but nobody else can open a file you
  are writing, not even your own script a second time, and `os.remove` on an open file says it is in use.
  `os.rename` works on a file that is only being read, which reads on, and not on one being written.
  Six can be open at once.
- **Close it, or use `<close>`.** A file whose variable is gone stays open until the collector finds it and the
  script calls `io.open()` again, or until the script ends. What it held is written then; if that fails, the script
  fails. An `io.open()` refused as in use or for too many files makes the collector look first.
- **Each open file takes 1 KB of the script's memory** for its buffer, and 4 KB more once the script goes on
  through it, if there is room. Small writes gather there: after Ctrl-C,
  what wasn't flushed is lost. `f:flush()` gives it to the file; it doesn't wait until it is on
  the card, which takes about a second more, so a power cut may lose the last of it.
- `"w"` empties the file at once. To replace a file others read, write a new one and `os.rename()` it over.

## Input and output

The rest of Lua's `io`:

| Function | What it does |
|---|---|
| `io.write(...)` | prints strings and numbers as they are: no newline, no tabs |
| `io.read(...)` | reads the script's input, with `f:read()`'s formats |
| `io.lines([path, ...])` | an iterator over a file's lines, closed when the loop ends, or over the input |
| `io.stdin`, `io.stdout`, `io.stderr` | the input and output as files. `io.stderr` is for messages: they go to the terminal, never into a pipe or a `>` file; none can be closed or moved in |
| `io.input([file])`, `io.output([file])` | the file `io.read` and `io.write` use, or another one in its place (a file, or a path to open) |
| `io.flush()` | the output's `f:flush()` |
| `io.close([file])` | closes a file, without one the output's |
| `io.type(x)` | `"file"`, `"closed file"`, or `nil` for anything else |

- **The input** is what is piped into the script (`cat f | lua count.lua`). With nothing piped in, the person at the
  shell is asked for a line, behind what the script printed last:

  ```lua
  io.write("name? ")
  local name = io.read()
  ```

  Ctrl-D ends the input, and it stays ended. [Asking a question](#asking-a-question) says how such a line is edited
  and stopped. Where there is nobody to ask (a background script, cron, a pipe on the output side, the `lua` prompt)
  the input is simply at its end: `nil`. The same goes for a script whose screen is open, until it closes it.
- `io.read` and `sos.stdin` take from the same pipe: use one of them, since `io.read` reads ahead.

## os

`os` is Lua's own, so that scripts written for Lua elsewhere run here:

| Function | What it does in SOS |
|---|---|
| `os.rename(from, to)` | renames or moves; a file at `to` is replaced in one step, so there is always the old one or the new one. `from` may be open to read, not to write; a file at `to` may not be open |
| `os.remove(path)` | deletes a file or an empty directory; not a file that is open |
| `os.tmpname()` | the name of a new empty file in your home, or in the script's directory without one; remove it when done |
| `os.time([table])`, `os.date([format [, t]])` | in the board's time zone; `"!"` before the format means UTC. Without a time they fail while the clock isn't set (see [Dates and the clock](#dates-and-the-clock)) |
| `os.difftime(b, a)`, `os.clock()` | seconds from `a` to `b`; seconds since the script started (waiting counts) |
| `os.exit([code])` | ends the script, whatever `pcall` it is in: `true`, 0 or nothing is success, anything else a failed command. What open files hold is written. At the prompt it leaves `lua` |
| `os.getenv(name)` | `HOME` and `USER` for a script with a home; anything else is `nil` |
| `os.setlocale([name])` | `"C"`, the only one; `nil` for others |
| `os.execute([command])` | no command can be run: `false` without one, else `nil, "exit", 127` |

A failed `rename` or `remove` returns `nil`, why, and a number (2: no such file, 13: not allowed, 16: in use).

## lfs

Directories, as LuaFileSystem has them. It isn't a global: `local lfs = require "lfs"`.

| Function | What it does in SOS |
|---|---|
| `lfs.dir(path)` | for a loop over the names in a directory, in no order, `.` and `..` too; raises if it can't be read. Its second value has `next()` and `close()` |
| `lfs.attributes(path [, name])` | a table, or the one named: `mode` (`"file"`, `"directory"`, `"link"`), `size`, `modification` (seconds since 1970), `permissions` (`"rw-r--r--"`), `uid`, `gid`, `ino` and more. A table given in place of a name is filled |
| `lfs.mkdir(path)`, `lfs.rmdir(path)` | make a directory; remove an empty one |
| `lfs.currentdir()` | the directory relative paths start from |
| `lfs.symlinkattributes(path [, name])` | as `lfs.attributes`, which follows no link either; where a link leads (`target`) isn't told |

```lua
local lfs = require "lfs"
local function walk(dir)
  for name in lfs.dir(dir) do
    if name ~= "." and name ~= ".." then
      local path = dir .. "/" .. name
      if lfs.attributes(path, "mode") == "directory" then walk(path) else print(path) end
    end
  end
end
walk(lfs.currentdir())
```

- A failure is `nil`, why, and a number, as `os.remove`'s; `lfs.dir` raises instead.
- A directory of any size goes through in at most about 4 KB, and a loop within a loop takes that again; the loop may
  remove what it is given. Where LuaFileSystem's loop just ends when the card fails, this one raises.
- The card keeps one time, so `access` and `change` are `modification`. `nlink` is always 1, `dev` and `rdev` 0;
  `blocks` and `blksize` aren't there, as on Windows.
- `..` is taken off a path as text, as everywhere in SOS: `none/..` is there even where `none` isn't.
- There is no `chdir`, `touch`, `link`, `lock`, `unlock`, `lock_dir` or `setmode`.

## Scripts written for the old file functions

`sos` had file functions of its own before `io`, `os` and `lfs` did all of it. They are gone, and a script that calls
one stops with `attempt to call a nil value (field 'read')`. What to write instead, with
`local lfs = require "lfs"` where it is used:

| Was | Is now |
|---|---|
| `sos.read(path)` | `local f = assert(io.open(path))`, `local s = f:read("a")`, `f:close()` |
| `sos.read(path, offset, n)` | the same with `f:seek("set", offset)` and `f:read(n)` (`f:read(32768)` where there was no `n`), which at the end is `nil` where the old one gave `""` |
| `sos.lines(path)` | `io.lines(path)` |
| `sos.write(path, s)` | `local f = assert(io.open(path, "w"))`, `f:write(s)`, `assert(f:close())` |
| `sos.append(path, s)` | the same with `"a"` |
| `sos.exists(path)` | `lfs.attributes(path, "mode") ~= nil` |
| `sos.stat(path)` | `lfs.attributes(path)`: `mode == "directory"` for `dir`, `modification` for `time` |
| `sos.dir(path)`, `sos.list(path)` | `for name in lfs.dir(path) do`, skipping `.` and `..`; `lfs.attributes(path .. "/" .. name)` for the size and the kind |
| `sos.mkdir(path)` | `lfs.mkdir(path)` |
| `sos.remove(path)` | `os.remove(path)` |
| `sos.rename(from, to, true)` | `os.rename(from, to)` |
| `sos.rename(from, to)` | look first: `assert(not lfs.attributes(to, "mode"), "already there")`, then `os.rename` |

- **A write is only sure once `f:close()` said so.** What is written waits in a buffer, so a full card may show only
  there. The old functions gave one answer for all of it.
- **`os.rename` replaces what is at `to`.** Nothing renames only if the name is free any more. Looking first is not
  the same: a file that someone else puts there in between is replaced.
- **Close a file after reading it.** The old functions left nothing open. Six files can be open at once, and nobody
  can write to one, or remove it, while a script has it open. To follow a file that grows, close it after each look:
  what adds to it in that moment is still told it is in use, and has to try again.
- **A listing with sizes takes longer,** since each `lfs.attributes` asks the card again: 400 files take 3.7 s on a
  Pico 2 W, where `sos.dir` took 0.9 s, and about 1.1 s on a Pico Plus 2 W, where it took 0.08 s. Ask only for the
  names that matter. The names alone are as quick as before.
- **Many small files take longer:** 100 of them read whole take 0.6 s, where `sos.read` took 0.4 s.

## Asking a question

`sos.input([prompt])` shows `prompt` and waits for a line typed in the shell that started the
script. The line is edited as any shell line is (the cursor keys, Backspace), comes back without
its newline, and is always a string:

```lua
-- /scripts/rmlogs.lua
local name = sos.input("which log? ")
if not name then return end                  -- Ctrl-D: nothing to do
local answer = sos.input("remove " .. name .. "? (y/n) ")
if answer == "y" then print(os.remove("/var/log/" .. name)) end
```

- **Ctrl-D** on an empty line returns `nil`, so `while true do local l = sos.input("> ") if not
  l then break end ... end` is a prompt of the script's own. An empty line returns `""`.
- **Ctrl-C** at the question stops the script, as it does while the script runs. So does `lua
  stop` from another shell ("the script was stopped"): what was typed of an answer goes with
  the question.
- **An SSH connection that drops or closes** while the script waits doesn't stop it: the shell
  is kept detached with its question open, as with any open question. [`attach`](../man/attach.txt)
  shows the question again, `kill` from another shell stops the script, and a detached
  shell nobody attaches to is ended after 30 minutes, the script with it. Until then no other
  script can start.
- **Piped input that runs out** before the script's questions do (`echo 'lua ask.lua' | ssh -T
  sos`) returns `nil`, as Ctrl-D does, and the script goes on to its end. If it asks again it is
  stopped. A last answer without a newline is not used.
- **An answer** is at most 256 bytes. A longer one is refused (`answer over 256 bytes; not
  used`) and the script stops.
- **Nobody to ask** returns `nil` and why at once, and the script goes on: a background script
  (`lua -b`, autorun, cron), a script with a pipe on either side (`cat f | lua ask.lua`,
  `lua ask.lua | grep x`) or run by a shell script (`sh`), and the `lua` prompt, which reads the
  keyboard itself.
- **The prompt** is one line of at most 80 bytes; control characters in it (a newline, an
  escape sequence) show as `.`, since the shell redraws it in place. Print anything longer
  first: what the script printed before the question is on the screen before it. A line the
  script left unfinished (`io.write("name: ")`) stays in front of an `io.read()`, but not of a
  `sos.input()`, whose text belongs in its prompt.
- **Typed ahead:** lines typed (or piped into `ssh -T`) while the script runs wait their turn
  and answer its questions in order. The shell keeps 256 bytes of them while the script works
  between two questions: with more it says `input over 256 bytes while a job ran; some lost`,
  and the answer that lost a part is refused as one over 256 bytes is, which stops the script.
  A long list of piped answers suits a script that asks again at once, not one that sleeps or
  fetches in between.
- What is typed at a question never goes into the shell's history, and there is no way to ask
  without echo: a script can't collect a password unseen.
- While it waits, `ps` says `asks`, and nothing else is held up: the
  script's timers don't run until the answer comes, like during any other call.


## A full screen

`sos.screen.open()` gives the script the whole terminal, for menus and forms: the script says
what each row shows, and reads keys by name. The board keeps the rows and sends only the ones that
changed, as `edit` and `more` do; the script never writes escape sequences itself.

```lua
-- /scripts/pick.lua: choose a log with the arrow keys
local s <close> = assert(sos.screen.open())
local names, at = {"messages", "mail", "cron"}, 1
while true do
  local rows, cols = s:size()
  s:row(1, {{" pick a log ", "reverse bold"}, "  Enter opens, q quits"})
  for i, n in ipairs(names) do
    s:row(i + 2, i == at and {{"> " .. n, "reverse"}} or "  " .. n)
  end
  local k = s:key()                          -- draws what changed, then waits
  if k == "q" then return end
  if k == "up" and at > 1 then at = at - 1 end
  if k == "down" and at < #names then at = at + 1 end
  if k == "enter" then s:close() print(names[at]) return end
end
```

| Call | What it does |
| --- | --- |
| `s:size()` | the rows and columns, the terminal's (up to 200 x 400) |
| `s:row(r, spans)` | row `r` (from 1) shows `spans`: a string, or a list of strings and `{text, attributes}`. Attributes are words: `bold`, `dim`, `underline`, `reverse`, a colour (`black`, `red`, `green`, `yellow`, `blue`, `magenta`, `cyan`, `white`) and `on_<colour>` for the background, as in `{"0.500", "bold yellow on_blue"}`. A row past the bottom is ignored; a row is cut at the right edge |
| `s:cursor(r, c)`, `s:cursor()` | show the cursor there (from 1), or hide it (hidden at first) |
| `s:flush()` | send the rows set since the last flush: `true`, or `nil` and why |
| `s:key([seconds])` | flush, then the next key's name; `nil` once `seconds` have passed (none: wait as long as it takes; 0: only a key already typed); `nil` and why if it can't wait (the script is being stopped) |
| `s:close()` | the shell's screen again; also when a `<close>` variable goes and when the script ends |

- **Keys:** a character as itself (`"a"`, `"A"`, `"é"`), `"enter"` (also Ctrl-J and Ctrl-M),
  `"tab"` (Ctrl-I), `"backspace"` (Ctrl-H), `"esc"`, the other `"C-a"` to `"C-z"` but Ctrl-C and
  Ctrl-L (below), `"up"`, `"down"`, `"left"`, `"right"`, `"home"`, `"end"`,
  `"insert"`, `"delete"`, `"pgup"`, `"pgdn"`, `"C-left"`, `"C-right"`, `"C-home"`, `"C-end"`,
  `"S-"` before the arrows, `home`, `end` and the page keys (Shift held), `"S-C-left"` and the
  like, `"M-d"` and `"M-backspace"`. `"resize"` means the terminal's size changed: `s:size()` has
  the new one, and every row should be drawn again. Esc can't be told from the start of a key's
  sequence, so it waits for the next key; don't make it the only way out. Keys SOS has no name
  for (function keys) aren't given; while they are all that was typed, a `s:key(seconds)` may
  return `nil` a little early.
- **Ctrl-C** stops the script, as anywhere else, and gives the screen back. **Ctrl-L** draws the
  screen again and asks the terminal its size (a `"resize"` follows if it changed).
- **What the script prints** while the screen is open is dropped, and counted once it closes
  (`lua: 16 bytes printed while the screen was open were dropped`). An error ends the script
  as always: the screen closes first, so the message is readable.
- **Text** is laid out as `edit` lays it out: wide characters take two columns, and control
  characters and escapes show as `?`, so a row can't move the cursor or change the terminal.
- **`sos.input`** while the screen is open returns `nil` and why: its question would be under
  the screen.
- **A screen object collected while open** (not closed, not a `<close>` variable) stays on the
  terminal until the next `sos.screen.open()` or the script's end.
- **One screen at a time**, only for a script in the foreground of a shell with a terminal.
  `nil` and why for a background script (`lua -b`, autorun, cron), one in a pipe or run by a
  shell script, and at the `lua` prompt.
- **Memory:** about 7 KB of the board's while the screen is open (more for a terminal wider
  than 80 columns), plus the rows' text; in the script, about 4.5 KB for the screen object.

## Modules

`require "name"` loads a Lua module from the card, searching `package.path`. The
default is `/var/lua/lib/?.lua;/var/lua/lib/?/init.lua;./?.lua;./?/init.lua`, where `./` is the working
directory and dots in the name become directories (`require "net.util"` tries
`/var/lua/lib/net/util.lua`, ...). A script started from a file has its own directory in front
of those: `lua /apps/plot/main.lua` searches `/apps/plot/?.lua;/apps/plot/?/init.lua` first,
wherever it is started from, so a program's modules can live beside it, and its own module wins
over one of the same name in `/var/lua/lib`. (A directory with a `?` or a `;` in its name isn't
added: a template can't name it. A template that gives a path over 255 bytes counts as no
file there, and the search goes on.) A script that a user starts has the user's modules next,
`/home/<name>/lib/?.lua;/home/<name>/lib/?/init.lua`, after its own directory and before the
default, so a user keeps modules without root's help. That holds for any way the user starts Lua
(their shell, `lua -b`, their scheduled entry, a script run by its name, a `lua` line in their
`sh` script), and for `lua -e` and the prompt, which then have only these and the default. It
holds only when `/home/<name>` is the user's own (as for `cd` and `~/bin`: a home left to someone
else is root's to settle). Root's are in `/root/lib`. A
root-installed app's modules go in its own directory or `/var/lua/lib`. Each module name tried in `~/lib` that isn't there is one more failed lookup on
the card before `/var/lua/lib`. A script may change `package.path` before calling `require`.
Modules are loaded once per script (`package.loaded`), and `package.preload` works as usual.
Only Lua source is accepted: no precompiled chunks and no C modules.

**A root script loads only what is root's alone.** `require` refuses a module that isn't root's, that group or others
can write, or that has such a directory anywhere above it, wherever it lies:

```
cannot read './panel.lua': it isn't root's, or group or others can write it: root's scripts don't load it
```

Put it right with `chown root` and `chmod go-w`, or start the script as the module's user. A module that isn't there is
just not found. But `./?.lua`, the directory where you stand, is on the path too, last. So if somebody has put a file there
with the name of a module that the script looks for and doesn't have elsewhere, the script stops with this error, also where it
asks under `pcall` whether an optional module is there. Start it from another directory, as `/root`.

```lua
-- /var/lua/lib/greet.lua
local M = {}
function M.hello(who) return "hello, " .. who end
return M

-- a script
local greet = require "greet"
print(greet.hello("pico"))
```

## HTTPS

`sos.http` makes one request at a time with the HTTPS client (`src/net/README.md`),
from scripts started on the console or over SSH. The server certificate is checked as for every
TLS connection. Redirects are followed only with the `redirects` option; without it the script
sees the 3xx and `headers.location`.
Any status is a response; `nil` and a message mean there was none (DNS, TLS, timeout, a bad
option, a body over `max_body`). Options, all optional except `url` for `request`:

| Option | |
|---|---|
| `headers` | extra request headers, `{["X-Name"] = "value"}`. `Content-Type` here is the same as `content_type`; `Host`, `Content-Length`, `Connection` and the like are set by the client and refused |
| `body`, `content_type` | request body (up to 16 KB) and its type (no `Content-Type` header if not given) |
| `timeout` | milliseconds until the headers arrive, then between pieces of the body (default 30000). Whatever it is, a body that brings under 4 KB in a minute ends the request (`the server is too slow: under 4 KB in 60 s`), so a live feed that sends a line now and then can't be followed |
| `max_body` | the most response body to accept, in bytes (default 32 KB; the script's memory limit covers it) |
| `redirects` | follow up to this many redirects (0 to 5; default 0, none): a 301, 302, 303, 307 or 308 with a `Location`, each hop a new connection with its own certificate check and `timeout`. Only for `GET` and `HEAD` without `body`, `content_type` or `headers` (a header such as `Authorization` mustn't go to whatever host a server names): otherwise the call returns `nil` and `redirects are followed only for GET and HEAD without extra headers`. Every hop stays https: a redirect to `http://` fails the request, as does one past the limit (`too many redirects (more than <n>)`). The response is the last hop's, and its `url` says where that was |
| `gzip` | `true`: the answer may come gzip-compressed, which makes a page some five times smaller on the way (default `false`). The body, `size`, `max_body` and what `download` writes are the data either way, and `decoded` is `true` in the response when it came compressed. The headers stay as the server sent them, so `content-length` then counts the compressed bytes. The client asks for gzip only when it has the memory to decode it (7 KB of heap on a Pico Plus 2 W, 40 KB on a Pico 2 W, beside the usual reserve and with 80 KB still free in one piece for the connection), and the answer comes plain otherwise: on a Pico 2 W that is often so, and always in a build without the card's commands, which has no decoder. A compressed answer that turns out damaged fails the request (`the compressed answer is damaged: ...`). Not for fetching a file that is itself compressed: a server may then unpack it on the way |

`sos.http.download(url, path [, opts])` writes the body to the file at `path` (as the
script's user, so not under `/sys` or `/var/conf`), 4 KB at a time, so it can be far larger than a script's memory. Only a
200 or 203 response (the whole file) is written: the response then has `size` (the bytes written) instead of `body`. Any
other status leaves the file alone and comes back with its `body` as `get` would (an error page,
say). With no `max_body`, a download has no size limit (the error page still stops at 32 KB). If
the transfer fails (the connection, the card, a body over `max_body`), the call returns `nil` and
the message. The body is written to `<path>.part` and renamed over `path` only once it's all
there, so a failed download never touches a file already at `path`: refreshing a file is safe.
A failure removes the `.part` file once anything was written to it; Ctrl-C leaves it. A
`<path>.part` already there is someone's file: the call returns `nil` and `exists (move or
remove it)`, and leaves it as it was. The rename replaces the old file in one step: if it
fails, that file stays and the `.part` goes.

```lua
local r, err = sos.http.download("https://example.org/firmware-notes.txt", "/notes.txt")
if not r then print("failed: " .. err)
elseif r.status ~= 200 then print(r.status, r.body)
else print("saved " .. r.size .. " bytes in " .. r.elapsed_ms .. " ms") end
```

The response's `headers` table has lower-case names; a repeated header's values are joined with
`, `. It holds the 4 KB of headers the client keeps: a header line that didn't fit (a
`Content-Security-Policy` of several KB, say) isn't in it, and `headers_left_out` says how
many weren't: 0 for most responses. With a count above 0, a header missing from the table
may have been sent all the same, `content-length` included (the body is still read by it). The body is the server's bytes as they are: a script that prints it prints whatever the
server sent, escape sequences included.

The response also says how long the request took, for scripts that check a server:

| Field | |
|---|---|
| `url` | the URL of the response: the one asked for, or where its redirects led (as the client writes it: no default port) |
| `redirects` | how many redirects were followed (0 without the `redirects` option) |
| `decoded` | `true` when the body came gzip-compressed and was decoded (only with the `gzip` option); absent otherwise |
| `headers_ms` | from the start of the request (DNS, TCP and TLS included, and every hop of a redirect) until the status line and headers were in |
| `elapsed_ms` | from the start until the end of the body, as the script received it: the body comes to core 1 4 KB per main-loop pass, so a large one adds a few milliseconds per 4 KB |
| `tls.version` | `"1.3"`, or `"1.2"` when the server has no TLS 1.3 |
| `tls.handshake_ms` | the TLS handshake, from the TCP connection to the handshake done |
| `tls.longest_step_us` | the longest single wolfSSL call, in microseconds: how long the main loop was held up at most |
| `tls.heap_peak` | the most heap wolfSSL used at once, in bytes |
| `tls.dates_unchecked` | always `false` now: while the clock isn't set, `sos.http` over https is refused ("the clock isn't set...") |
| `tls.cert` | the server's own certificate, once the handshake accepted it: `{subject=, issuer=, not_before=, not_after=}`: its common name, the issuer's name as wolfSSL writes it (`/C=US/O=Let's Encrypt/CN=R11`, cut at 127 characters; an ASCII control character in either name is `?`), and when it's valid from and until, in seconds since 1970 (UTC). Missing if it couldn't be read |

A request that fails returns `nil` and a message, without timings.

```lua
-- warn two weeks before a server's certificate expires
local r = sos.http.head("https://example.org/")
local cert = r and r.tls and r.tls.cert
if cert and cert.not_after and cert.not_after - sos.time() < 14 * 86400 then
  sos.log("certificate of example.org expires " .. os.date("%F", cert.not_after), "warning")
end
```

```lua
local r, err = sos.http.get("https://letsencrypt.org/")
if r then
  print(r.status, r.headers_ms .. " ms to headers", r.elapsed_ms .. " ms in all",
        "handshake " .. r.tls.handshake_ms .. " ms")
end
```

```lua
local r, err = sos.http.post("https://ntfy.example/alerts", "disk almost full",
                             {headers = {Title = "sos"}})
if not r then print("failed: " .. err) elseif r.status ~= 200 then print(r.status, r.reason) end
```

## Dates and the clock

SOS keeps time in UTC: a time is a number of seconds since 1970, the same in every zone. `os.date`
and `os.time` turn it into a date and back in the board's time zone, the one `timectl zone` sets (see
[Time zones](time.md#time-zones)), or in UTC without one.

`os.date([format [, t]])` gives the time `t` (the time now if not given) as text, with strftime's
conversions (`%c` if no format is given: `Sun Nov 29 15:03:05 2026`), or as a table with `"*t"`:
`{year, month, day, hour, min, sec, wday, yday, isdst}`, where `wday` 1 is Sunday and `isdst` says
whether daylight saving time is in force. A `!` before the format, as in `"!*t"`, means UTC: use it for
what goes into a file or a request that is read elsewhere.
The conversions are C99's in the C locale (`%a %A %b %B %c %C %d %D %e %F %h %H %I %j %m %M %n %p
%r %R %S %t %T %u %w %x %X %y %Y %z %Z %%`), plus `%s` for the seconds since 1970; others are an error.
`%Z` is the zone's abbreviation (`CET`), `%z` its offset (`+0100`). Years 1 to 9999.

`os.time(table)` is the time of a date given as a table, in local time. `year`, `month` and `day`
are needed; `hour` is 12 if not given, `min` and `sec` 0. A field out of its range carries over
(`month = 13` is January of the next year, `day = 0` the last day of the month before), which
makes date arithmetic easy. `sos.time(table)` is the same for a date in UTC, which standard Lua has no call for.

```lua
print(os.date("%H:%M %Z"))                      -- 15:03 CET
print(os.date("!%F %T"))                        -- 2026-11-29 14:03:05
-- seconds until the next 07:00 local time
local now = os.time()
local d = os.date("*t", now)
local t = os.time{year = d.year, month = d.month, day = d.day, hour = 7}
if t <= now then t = os.time{year = d.year, month = d.month, day = d.day + 1, hour = 7} end
print(t - now)
-- the same for 03:00 UTC
d = os.date("!*t", now)
t = sos.time{year = d.year, month = d.month, day = d.day + (d.hour >= 3 and 1 or 0), hour = 3}
print(t - now)
```

On the night the clock goes back, an hour comes twice: `os.time` takes the earlier, unless the table's
`isdst` says which (`true` the first, daylight saving one; `false` the second). On the night it goes
forward, an hour never comes: a time in it is read with the offset before the change, so `02:30` on a
night that skips from `02:00` to `03:00` is `03:30`.

`sos.zone()` returns the zone's name and POSIX rule (`"Europe/Madrid"`, `"CET-1CEST,M3.5.0,M10.5.0/3"`),
or `"UTC"` and `nil` when none is set. A script uses the zone the board had when it started: changing it
with `timectl zone` while the script runs changes nothing for that script.

### Before the clock is set

After a start without a battery-backed clock, the board doesn't know the time until its first sync. Until
then `os.time()` and `os.date()` without a time stop the script with `the clock isn't set`, while
`sos.time()` returns `nil` and why. So a script that runs at boot, `/var/lua/autorun.lua` for one, asks
`sos.time()` first:

```lua
while not sos.time() do sos.sleep(1000) end
print("started at " .. os.date("%F %T"))
```

### Scripts written for the old time functions

`sos.date`, `sos.localdate` and `sos.localtime` are gone, and a script that calls one stops with `attempt to
call a nil value (field 'date')`. What to write instead:

| Was | Is now |
|---|---|
| `sos.localdate(format, t)` | `os.date(format, t)` |
| `sos.localtime(table)` | `os.time(table)`, which also puts the table's fields in order (no month 13) |
| `sos.date(format, t)` | `os.date("!" .. format, t)` |
| `sos.date()`, `sos.localdate()` | `os.date("!%F %T")`, `os.date("%F %T")`: without a format, `os.date` gives `%c` |

The old ones returned `nil` and why while the clock wasn't set; `os.date` stops the script (above).

### The clock

`sos.clock()` returns what `timectl` shows:

| Field | |
|---|---|
| `set` | whether the clock has a time |
| `source` | where it came from: `"nts"` (authenticated, the only verified one), `"sntp"`, `"rtc"` (the battery-backed clock at boot), `"console"` (`timectl set`), or `nil` |
| `time` | seconds since 1970, when set |
| `server`, `server_default` | the NTS server, and whether it's the build's default |
| `auto_hours` | how often it syncs (`timectl auto`), 0 for never |
| `syncing`, `syncing_sntp` | the server of a sync running now, and whether it's plain SNTP |
| `last_sync` | `{ago=, step_ms=, delay_ms=}`: seconds since the last sync, how far it moved the clock (`nil` if it set an unset clock) and its round trip (NTS) |
| `last_failure` | `{ago=, why=, retry_in=}` after a failed sync |
| `rtc` | `{status=, time=, battery_low=, cal=, load=}`: the RTC's state (`"ok"` or why not), its time, its battery, its calibration and its crystal load (`"12.5 pF"`; `nil` with no RTC) |

## Board health

Seven functions return a table about the board: what `temp`, `power`, `mem`, `version`, `uptime`,
`glitch`, `net` and `health` show, read as values. Nothing waits for new measurements: the
temperature and supply are the latest readings, which the main loop takes every 10 seconds. A
field the board doesn't know (no reading yet, Wi-Fi not connected) is `nil`.

**`sos.sensors()`**

| Field | |
|---|---|
| `temp`, `temp_min`, `temp_max` | the chip's temperature in degrees Celsius (a float, 0.1 steps): latest, lowest and highest since boot |
| `temp_calibrated` | whether `temp cal` has set an offset (uncalibrated readings are a few degrees off) |
| `vsys`, `vsys_min`, `vsys_max` | the supply voltage (VSYS) in volts: latest, lowest and highest since boot |
| `usb` | whether USB power is present |

**`sos.mem()`** (bytes)

| Field | |
|---|---|
| `heap.used`, `heap.top`, `heap.total`, `heap.largest` | the heap, as the first two lines of `mem`: in use, how far up it reaches now (holes included), its size, and the largest single block free (#687) |
| `tags[name].used`, `tags[name].peak` | what each feature holds: `tags["ssh/tls"]`, `tags.lua`, `tags.http`, `tags.certs`, ...; only the tags of features in this build |
| `tags[name].psram` | the part of `used` in the PSRAM pool (0 on a board without one) |
| `psram.used`, `psram.total`, `psram.largest`, `psram.fallbacks` | the PSRAM pool, on a Pico Plus 2 W only: in use, its size, the largest request it surely meets now, and how many large requests went to the heap instead |
| `lwip.used`, `lwip.peak`, `lwip.total` | lwIP's own heap |
| `lwip.failures.packets`, `.segments`, `.heap` | lwIP's packet pool, segment pool and heap failing since boot, which the `net-pools` health check judges (lwIP's counters: they wrap at 65536) |
| `stack.peak`, `stack.size` | core 0's stack |
| `core1_stack.peak`, `core1_stack.size` | core 1's stack. On a Pico 2 W the running script uses it; on a Pico Plus 2 W it is how deep the last script went into its own, beside the two parts of core 1's (`man health`, `stack`) |
| `script.used`, `script.peak`, `script.limit` | what this script has allocated, out of its limit (128 KB on a Pico 2 W; on a Pico Plus 2 W 2 MB, or 64 KB with `lua -s`; or what `lua -m` gave) |

**`sos.version()`**

| Field | |
|---|---|
| `firmware` | the firmware's commit (`"c5cecd6d7a43"`, `-dirty` if built with uncommitted changes) |
| `describe` | where that commit stands among the releases: `"v0.3.0"`, `"v0.3.0-14-gc5cecd6d7a43"`, or the commit before the first release |
| `tag`, `since_tag` | the release tag (`"v0.3.0"`) and how many commits the firmware is past it; `nil` before the first release |
| `serial` | the board's serial number |
| `chip`, `chip_revision`, `rom_version` | the chip (`"RP2350 A2 (revision 2, ROM 2), QFN60"`), and its revision and ROM version as numbers |
| `secure_boot` | `true` if only firmware signed with a boot key in OTP starts |
| `debug` | the debug port: `"enabled"`, `"secure disabled"` or `"disabled"` |
| `root_secret` | where the root secret is: `"otp"`, `"flash"` or `"none"` |
| `console_only` | `true` if settings files written over USB are refused |

**`sos.reset_reason()`**

| Field | |
|---|---|
| `cause` | why the board last started: `"fault"` (a crash, or a stack canary's reset), `"glitch"` (the glitch detector), `"watchdog"`, or `"other"` (power on, `reboot`, flashing, the reset button) |
| `reason` | the same, as `uptime` names it: `"power-on"`, `"reboot"`, `"reset pin"`, `"brownout"`, `"watchdog timeout"`, `"fault"`, `"glitch detector"`, `"debugger"`, `"stack smashing"` or `"unknown"` |
| `detail` | for a fault, what `uptime` prints after "last reset:"; `nil` otherwise |

**`sos.glitch()`**

| Field | |
|---|---|
| `mode` | `"on"` (a trigger resets the board), `"watch"` (a trigger is only logged) or `"off"` |
| `sensitivity` | 0 (lowest) to 3 (highest); `nil` when off |
| `armed` | whether it's armed now (`false` if the loop guard kept it off at this boot: `guard_tripped`) |
| `resets` | detector resets since power on |
| `caused_reset` | whether the last reset was the detector's; then `last = {detectors=, uptime=, temp=, vsys=}`: which detectors fired (bits 0-3), after how many seconds up, and the last readings before it |
| `watched` | when watching, after a trigger: `{detectors=, uptime=, temp=, vsys=}` for the first |

**`sos.wifi.status()`**

| Field | |
|---|---|
| `state` | `"connected"`, `"connecting"`, `"scanning"`, `"waiting to retry"`, `"stopped"` or `"not configured"` |
| `up` | `true` when connected |
| `ssid`, `bssid` | the network and its access point (when connected) |
| `mac` | the MAC address in use (`wifi mac`), also when it isn't connected; `nil` if the chip didn't say |
| `rssi`, `noise` | signal and the chip's noise floor, in dBm |
| `channel`, `rate_mbps`, `txpower_dbm` | the channel, the current transmit rate and the power limit |
| `ip`, `gateway` | the addresses (when connected) |
| `arp_received`, `arp_sent` | ARP counters, as `net` shows them |
| `firmware` | the Wi-Fi chip's firmware version (`"7.95.49"`), read at boot; `nil` if the chip didn't say |
| `drops` | link drops nobody asked for, since boot (`wifi connect` and the like don't count) |
| `errors` | the Wi-Fi driver's errors since boot, as `wifi stats` counts them: `{timeout=, io=, bus=, tx=, other=}` |

**`sos.health()`**: the self-checks' latest results (`health`). A script reads them and can't
run a check: running them is the console's (`health run`).

| Field | |
|---|---|
| `worst` | the worst status of any check: `"pass"`, `"warn"` or `"fail"` (a check not run yet, or skipped, counts as a pass) |
| `boot_ms` | how long the boot checks took, in milliseconds |
| `checks` | a list in `health`'s order: `{name=, status=, tier=, text=, ago_s=, runs=, fails=}` |

In each check, `status` is `"none"` (not run yet), `"skip"`, `"pass"`, `"warn"` or `"fail"`;
`tier` is `"boot"`, `"background"` or `"full"`; `text` is the reason `health` shows and `ago_s`
how many seconds ago the result was taken, both `nil` for a check that hasn't run; `runs` and
`fails` count its runs since boot and those that failed.

```lua
for _, c in ipairs(sos.health().checks) do
  if c.status == "warn" or c.status == "fail" then print(c.name, c.status, c.text) end
end
```

```lua
-- /var/lua/autorun.lua: log a warning when the chip is hot or the supply sags
sos.every(60, function()
  local s = sos.sensors()
  if (s.temp or 0) > 60 or (s.vsys or 5) < 4.2 then
    sos.log(string.format("health: %.1f C, %.2f V", s.temp or 0, s.vsys or 0), "warning")
  end
end)
```

A watchdog for the network, using the board health tables below and `sos.reboot`:

```lua
-- /var/lua/autorun.lua: restart the board after an hour without Wi-Fi
local down_since
sos.every(60, function()
  if sos.wifi.status().up then
    down_since = nil
  elseif not down_since then
    down_since = sos.uptime()
  elseif sos.uptime() - down_since > 3600 then
    sos.reboot("no Wi-Fi for an hour")
  end
end)
```

## Hashes and base64

`sos.hash(alg, data [, raw])` returns the digest of the string `data`, and `sos.hmac(alg, key,
data [, raw])` its HMAC with `key` (up to 4 KB; an empty key is allowed, as HMAC defines it), as lower-case hex, or as raw bytes when `raw` is
true. `alg` is `"sha1"`, `"sha256"`, `"sha384"` or `"sha512"`. They run in wolfCrypt on core 0, the
code TLS uses: about 8 ms for each 4 KB of data (40 KB in 81 ms with SHA-256, 95 ms with
SHA-512, measured on the board), which a long hash spends without stopping anything else. Failures (not enough memory) return `nil` and a message.

`sos.hashfile(path [, alg [, raw]])` returns the digest of the file at `path` (relative to the
script's working directory, as for `io.open`), with the same `alg` (default `"sha256"`) and `raw`.
Core 0 opens the file and reads and hashes it for up to 20 ms per request, so the bytes never
reach core 1: a file of any size takes none of the script's memory, and it's the same digest
`sha256sum` prints. The file stays open (and the card can't be formatted or unmounted) until
the hash ends. Ctrl-C stops it between requests. Errors (`no such file`, `is a directory`, a
read error) return `nil` and a message.

```lua
-- check a download against the hash published with it ("<hex>  update.bin")
local f = assert(io.open("/fw/update.bin.sha256"))
local want = f:read():match("^%x+")
f:close()
local got, err = sos.hashfile("/fw/update.bin")
print(got == want and "OK" or ("FAILED: " .. (got or err)))
```

`sos.base64.encode(s [, "url"])` and `sos.base64.decode(s [, "url"])` convert to and from base64:
the standard alphabet with `=` padding, or with `"url"` the URL-safe one (`-` and `_`) without
padding, as JWTs use it. Decoding skips spaces and line breaks and doesn't need the padding; for
anything that isn't base64 it returns `nil` and a message.

```lua
-- a webhook signed like GitHub's: X-Hub-Signature-256: sha256=<hex HMAC of the body>
local body = '{"text": "disk almost full"}'
local f = assert(io.open("/secret.txt"))
local key = f:read("a")
f:close()
local sig = "sha256=" .. sos.hmac("sha256", key, body)
sos.http.post("https://hooks.example/sos", body,
              {content_type = "application/json", headers = {["X-Hub-Signature-256"] = sig}})

print(sos.base64.encode(sos.hash("sha256", "abc", true)))   -- ungWv48Bz+pBQUDeXa4iI7ADYaOWF3qctBD/YfIAFa0=
```

## JSON

`sos.json.decode(s)` turns JSON text into Lua values: objects into tables with string keys,
arrays into tables indexed from 1, strings (escapes decoded, `\u` escapes as UTF-8), numbers
(integers when written without a fraction or exponent and within range, floats otherwise),
`true`, `false`, and `null` into `sos.json.null`, so that an array keeps its positions (`[1, null,
3]` has three entries). Text that isn't JSON returns `nil` and a message with the byte where it
went wrong (`"expected ',' or ']' at byte 9"`).

`sos.json.encode(v)` does the opposite. A table whose keys are exactly 1 to n is an array; any
other is an object, its keys (strings, or integers written as text) in sorted order, so the same
table always gives the same text, which matters when the text is signed (`sos.hmac`). An empty
table is `{}`; there's no way to write an empty array, and a table with holes (`{1, 2, nil, 4}`)
is an object (`{"1":1,"2":2,"4":4}`). A table with both the key `1` and the key `"1"` is an error,
since both would be the member `"1"`. Strings are written as their bytes: one that isn't UTF-8
gives text that isn't valid JSON (decoding doesn't check UTF-8 either). Floats are written as Lua
prints them (see [The language](#the-language)), so a float decodes to the same float. Functions, NaN, infinities, keys that are neither strings nor integers, and
tables nested more than 32 deep (which includes a table that contains itself) raise an error.
`nil` and `sos.json.null` encode as `null`. Decoding is limited to 32 levels too.

Decoded values live in the script's memory, and Lua tables are larger than their text: about
180 bytes for a small object (`{"id": 1, "name": "item1", "ok": true}`), so a script can hold
the decoded form of roughly 20 KB of JSON. Speed, measured on the board: 150 such objects (5.5 KB)
encode in 21 ms and decode in 23 ms.

```lua
local r = sos.http.get("https://api.example/status")
if r and r.status == 200 then
  local s, err = sos.json.decode(r.body)
  if not s then print("bad JSON: " .. err) return end
  print(s.version, #s.items)
end

local body = sos.json.encode{text = "disk almost full", level = 2, tags = {"sos", "disk"}}
-- {"level":2,"tags":["sos","disk"],"text":"disk almost full"}
sos.http.post("https://hooks.example/sos", body, {content_type = "application/json"})
```

## Linear algebra

`sos.la` does the loops of dense linear algebra in C, for scripts that solve large systems (a
panel method, a boundary layer, a vortex lattice). An LU factorization's inner loop costs 3.5 to
4 µs a multiply-add in Lua on the board, so a 200 by 200 LU factorization (2.7 million of them)
takes 9 s in Lua on a Pico Plus 2 W; these functions run the same loops in C ([Sizes and times](#sizes-and-times)).

Vectors and matrix rows are ordinary tables of numbers indexed from 1, and a matrix is a table
of rows (`a[i][j]`). Each function's arithmetic is the Lua expression given here, in the same
order, so it gives exactly the bits the script's own Lua would: a script can keep that Lua as
its fallback (on a computer, or an older image) and test one against the other. Results are
stored as floats; integers are read as their value. Access is raw: metatables aren't consulted.

| Function | What it does |
|---|---|
| `sos.la.lu(a, n [, indx])` | factors the n by n matrix `a` in place (partial pivoting on implicitly scaled rows, a later row winning a tie, as Numerical Recipes' `ludcmp`; rows are swapped as tables). `indx[j]` is the row swapped with row `j` at step `j`. Returns `indx` (a new table if none is given), or `nil` and `"singular matrix (row i)"` or `"(column j)"` |
| `sos.la.solve(a, n, indx, b)` | solves with `lu`'s factors: `b` (length n) is replaced by the solution |
| `sos.la.sub(r, i0, i1, t1, m1 [, t2, m2 [, t3, m3]])` | for `l = i0, i1`: `r[l] = r[l] - t1 * m1[l]`, or `r[l] - (t1 * m1[l] + t2 * m2[l] + t3 * m3[l])` with two or three pairs |
| `sos.la.comb(d, i0, i1, c1, v1 [, c2, v2 ...])` | for `l = i0, i1`: `d[l] = c1 * v1[l] + c2 * v2[l] + ...` (up to 8 pairs, added from the left). `d` may be one of the `v`: `comb(v, 1, n, s, v)` scales `v` |
| `sos.la.gather(d, c, w, src, idx, n)` | for `j = 1, n`: `d[j] = c * w[j] * src[idx[j]]` |
| `sos.la.gdot(c, w, src, idx, n, x1 [, x2])` | the sum over `j = 1, n` of `c * w[j] * src[idx[j]] * x1[j]`, added in order from 0 (and the same with `x2`): one or two numbers |
| `sos.la.mv(d, a, x, i0, i1, n [, d2, x2 ...])` | a matrix times a vector: for `i = i0, i1`: `d[i]` = the sum over `j = 1, n` of `a[i][j] * x[j]`, added in order from 0; up to 8 pairs of `d` and `x`, each row read once for all of them (rows may be tables or `floats`). No `d` may be one of the `x` |
| `sos.la.getcol(d, a, j, i0, i1)`, `sos.la.setcol(a, j, s, i0, i1)` | for `k = i0, i1`: `d[k] = a[k][j]`, and `a[k][j] = s[k]`: a column in one call (rows may be tables or `floats`) |
| `sos.la.floats(n)` | a vector of `n` single-precision numbers, all 0: `v[i]` reads one (`nil` outside 1 to `n`), `v[i] = x` stores `x` rounded to single precision (an error outside 1 to `n`: the size is fixed), `#v` is `n` |

Numbers are read straight from a table's array part, which is where `table.create(n)` and
filling a table from 1 up put them. An element anywhere else (a table filled out of order) is
read through the slower general path, so any table works, only slower. `lu` and `solve` need
each row's first `n` elements in its array part ("row 3 isn't an array of 161 numbers"
otherwise): make rows with `table.create`. A missing or non-number element is an error that
names it ("element 12 of argument #1 isn't a number", "element 3 of row 5 of argument #2 isn't a
number"). After an error, or a stop, the tables and `floats` a function changes are left
part-way: a factorization half done, with rows swapped that `indx` doesn't tell of, or `b` partly
solved.

**Single precision.** The board has no hardware for doubles: each double operation goes through the
DCP coprocessor's routines, and costs about as much in C as the memory traffic of a Lua table, so C
gains only 2.5 to 5.5 times over Lua on doubles. Single precision has a hardware unit, and a
`floats(n)` vector takes 4 bytes an element instead of a table's 9. Every function takes `floats`
for its vectors of numbers and its matrix rows (all `floats` or all tables, as the first row is),
but not for the index vectors `idx` and `indx`, which hold integers. It works in single precision
when its result goes to `floats`: for `lu` and `solve` a matrix of `floats` rows, for `gdot` a
`floats` `src`, for `mv` each pair's `d`, otherwise the destination (`r`, `d`). `solve` with a
table matrix and a `floats` `b` computes in doubles but rounds each value it stores in `b`. Then
every operand and coefficient is rounded to single precision and each operation is a
single-precision one, in the order the Lua shows, so a script can check the bits with
`string.pack("f", x)`. When the destination is a table, the arithmetic is in doubles as above,
whatever the operands. Single precision suits a matrix whose error the method forgives, such as a
Newton iteration's Jacobian; the residuals, and a system whose solution is the answer, are better
left in doubles. When every vector is `floats` and holds the range, the loops run on plain arrays
(in a 100 by 100 LU on a Pico 2 W, about 0.09 µs an element against 0.7 µs in doubles). Reading or writing
one element of a `floats` vector from Lua goes through a metamethod, about 13 µs in SRAM and 25 µs
in PSRAM against 0.7 µs for a table's: keep element access out of inner loops, and move columns
with `getcol` and `setcol`.

```lua
local n = 3
local a, b = {}, table.create(n)
for i = 1, n do
  a[i] = table.create(n)
  for j = 1, n do a[i][j] = i == j and 4.0 or 1.0 end
  b[i] = i
end
local indx = assert(sos.la.lu(a, n))
sos.la.solve(a, n, indx, b)      -- b is now x with A x = (1, 2, 3)
```

### Sizes and times

Measured on 2026-12-24 with release builds, a script of 3 KB, rows made with `table.create` or
`floats`. The largest system whose matrix, right-hand side and factorization fit the script's
memory:

| Board, memory | Doubles (tables) | Single precision (`floats`) |
|---|---|---|
| Pico 2 W, 128 KB | 100 unknowns, 0.23 s | 150 unknowns, 0.10 s |
| Pico Plus 2 W, 2 MB (PSRAM) | 473 unknowns, 50 s | 708 unknowns, 51 s |
| Pico Plus 2 W, `lua -s`, 64 KB | 49 unknowns, 0.02 s | 74 unknowns, 0.01 s |

The times are `lu`'s. `solve` with its factors takes 0.26 s and 0.15 s for the two large systems on
the Plus 2 W, and 0.01 s or less for the others.

`lu` against the same factorization written in Lua:

| Board | n | Lua | Doubles | `floats` |
|---|---|---|---|---|
| Pico 2 W | 60 | 0.28 s | 0.051 s | 0.007 s |
| Pico 2 W | 100 | 1.15 s | 0.23 s | 0.030 s |
| Pico Plus 2 W | 60 | 0.29 s | 0.084 s | 0.012 s |
| Pico Plus 2 W | 100 | 1.25 s | 0.45 s | 0.11 s |
| Pico Plus 2 W | 200 | 9.2 s | 3.7 s | 1.1 s |

The Plus 2 W's processor runs faster, yet `lu` takes longer there: its matrix is in PSRAM, behind a
16 KB cache shared with the code. For a matrix small enough, `lua -s` (SRAM) is quicker: in doubles
about 0.5 µs a multiply-add (n = 49), against 1.2 µs in PSRAM (n = 60).

## The log

`sos.dmesg([cursor])` reads the system log kept in memory, the lines `dmesg` shows. It returns
three values:

- a list of entries, oldest first, each `{time=, level=, facility=, text=}`: seconds since boot
  (a float, millisecond steps), `"err"`, `"warning"`, `"notice"`, `"info"` or `"debug"`,
  `"kern"`, `"auth"`, `"daemon"`, `"user"` or `"none"`, and the message without the time and the
  level's tag;
- a cursor: pass it to the next call to get only the entries logged since;
- `lost`: `true` if entries after the cursor you passed are gone: dropped before this call, or
  the cursor is from before a reboot. Then the list starts at the oldest entry kept.

The log keeps only the last 4 KB of messages (about 50 lines), so a script that watches it should
read it often enough; `lost` says when it didn't. Without a cursor (or with 0) it returns all that
is kept. A script's own `sos.log` lines and a background script's output are in it too.

```lua
-- /var/lua/autorun.lua: send each warning or error to a phone, once a minute at most
local _, cursor = sos.dmesg()                   -- start from now: skip what's already there
sos.every(60, function()
  local entries, next_cursor, lost = sos.dmesg(cursor)
  if not entries then return end                -- nil and an error: try again next minute
  cursor = next_cursor
  local lines = {}
  for _, e in ipairs(entries) do
    if (e.level == "err" or e.level == "warning") and e.facility ~= "user" then
      lines[#lines + 1] = string.format("[%.0f] %s", e.time, e.text)
    end
  end
  if lost then lines[#lines + 1] = "(some log lines were lost)" end
  if #lines > 0 then
    sos.http.post("https://ntfy.example/sos", table.concat(lines, "\n"))
  end
end)
```

Leaving out `user` keeps the script from sending its own `sos.log` lines and output. A post
that fails is logged as a `daemon` warning, which the next run sends: at most one line a minute.

## Limits and internals

- **Stopping:** Ctrl-C ends the script even if it catches errors with `pcall` or `xpcall`: from
  then on, any code it runs outside a `pcall` raises "interrupted" again. A pattern match that
  backtracks for minutes is stopped the same way: the matcher checks every 1024 steps (#483)
  and every 64 KB scanned, and so do a plain search, `require`, the table library's `move`,
  `insert`, `remove`, `concat` and `sort` (every 1024 elements), and `sos.la` (at each row of a factorization or
  solve, and every 8192 elements otherwise). `getmetatable` gives `false` for SOS's own objects
  (`sos.la.floats`, a screen, a directory's iterator).
  The other library calls have no check, and none is known to run long: their work is bounded by
  the script's memory limit, and every `sos` call that does work runs on core 0 with its own limits.
  Should one ever not return, core 0, SSH and the watchdog keep running. On a Pico Plus 2 W the
  script is then cut off 10 s after the stop and the next one can start: `dmesg` says so, and after
  `kill` or at the prompt so does the script's shell (`lua: stopped: it ignored the stop, so
  it was cut off`). On a Pico 2 W no other script can start until the call
  returns.

- **A crash in the C code under a script** (a bug in SOS, never the script's own mistake) resets a
  Pico 2 W. On a Pico Plus 2 W only the script ends, with a message such as `lua: x.lua stopped:
  bad memory access at 0x...`: while a script runs, core 1 can't write to core 0's
  memory. `dmesg` has the details, and `health` warns until the next boot.

- **Reading files:** `sos.copy`, `require` and `lfs.dir` read a file or directory in
  4 KB pieces, one request each. Core 0 keeps it open from one piece to the next, so a big file
  is opened once and read in order, a listing visits each entry once, and what the script gets
  is one version of the file. While a file is open so, removing or replacing it (another shell's
  `rm`, an SFTP upload over it, a download's replace) is refused (`locked`): while the script is
  reading it, and for about two seconds after the last piece. A card changed mid-read fails the read with
  "the card changed".

  A listing goes on from where its last entry sits in the directory, not from a count, so
  removing entries between pages (the loop's own, or another shell's) skips none, whether core 0
  kept the directory open or opened it again (#990). Any other request (removing
  one of its files or reading it, another loop) closes the directory, and the next page opens it again and goes back to its place (the last entry's hash). A directory
  replaced meanwhile (another inode, or the same one with a new generation) fails the loop with
  "the directory was replaced while being read".
- **How it works:** core 1 never touches the card, network or shells. Each `sos` call is a
  request that core 0's main loop answers (one per pass; an HTTPS request is answered once its
  headers or the next piece of its body are in, with the main loop going on meanwhile); output goes through a buffer that the
  shell drains as its channel takes it. Each script has a memory limit
  ("not enough memory" beyond), below. Core 1 gets a 32 KB stack from
  the heap when the first script runs, and keeps it until 30 s after the last. On a Pico Plus 2 W
  it is 12 KB, for the turns that scripts and programs take, and each script's own stack of 32 KB
  is taken when it starts and given back when it ends. It is in the heap if 64 KB above the reserve
  are left then, and else in PSRAM, where the script runs slower: `ps` says `slow stack`. Mostly that is 1 to 8 %. It is more
  for a script that makes strings all the time (`string.format()` and `rep()` in a loop: 1.2 to 1.65 times as long), for
  one that calls a C function such as `math.sin()` all the time (nothing, or up to 2.7 times, by where things happen to lie in the cache), and
  where C functions and the script call each other nested deep, as a `gsub()` whose function calls
  `gsub()` again (1.8 times; a loop with `string.find()` avoids that). With `-s`
  it is always in the heap. `-f` makes that a condition: the script starts with its stack in the heap, where it stays,
  or is refused at once (`lua: no fast stack (-f): 55 KB of SRAM needed in one piece, 21 KB free beside the reserve`, exit code 1). It leaves the 64 KB free, with `-s` too, where
  the script's whole memory has to fit beside them. In a first
  line (`#!/sys/bin/lua -f`) a program asks for it itself. On a Pico 2 W it is always so. Core 1 pauses while core 0 writes flash.
- **Where a script's memory is, and its limit** ([design/lua-arena.md](design/lua-arena.md) §5):

  | | Pico 2 W | Pico Plus 2 W |
  |---|---|---|
  | `lua <file>` | the shared heap, 128 KB | an arena in PSRAM, 2 MB |
  | `lua -s <file>` | the same | an arena in the heap (SRAM), 64 KB |
  | `lua -p <file>` | refused | an arena in PSRAM, 2 MB |

  `-m <size>` before any form that starts a script sets the limit for this run (#1137): bytes, or KB
  or MB with `K` or `M` after the number (`lua -m 512K big.lua`, `lua -m 64K` for the prompt), from
  16 KB to 8 MB ("lua: -m: the size must be from 16K to 8M" beyond). Any user may give it and it
  isn't saved. The options go in any order, each once, and `-p` with `-s` is refused. `core1` ends
  with the place and the limit (`state in PSRAM, limit 2 MB`), and `sos.mem().script.limit` gives the
  limit to the script. `/var/lua/autorun.lua` runs with the defaults; a cron task takes the options on
  its line (`lua -m 4M /var/conf/big.lua`, `man cron`).
- **The arena (Pico Plus 2 W):** the script's whole limit, taken as one piece when it starts and given
  back when it ends, with an allocator of its own over it. So a script can't grow past what it was
  given, or take memory from the rest of the system as it grows, and `mem` shows the whole arena under
  `lua`. What the allocator keeps for itself comes out of it, some 10% with many small
  objects, and so does what is free only in pieces too small to use, so a script that fits a limit
  tightly on a Pico 2 W needs a larger one here: a test script that ran in 128 KB of the shared heap, dropping 1 KB
  strings between ones it kept and then building a table of 1,000 names (24 KB in one piece), needs
  192 KB. It starts only if the piece is free, and otherwise says what would fit (`not enough free PSRAM
  for a script of 4 MB (-m 2976K would fit)`). Beside it the heap holds core 1's stack (12 KB), the script's (32 KB, or it is in PSRAM) and a
  block of about 21 KB (the allocator's state, the request and output buffers, what core 0 answers, and 8 KB for converting
  floats), above the reserve
  below. The arena is cleared before the script starts, so a start takes longer the larger the
  limit: about 0.1 s for each megabyte (0.2 s with the default 2 MB, 0.4 s with 4 MB, 0.7 s with 7 MB), and nothing that
  can be noticed with `-s`. PSRAM is slower, and a script chasing pointers there slows core 0 too: `-s` is for a small
  script that has to be fast. Where the PSRAM doesn't answer, scripts run in the heap as with `-s`
  and `-p` is refused. While the `psram-march` health check runs it leaves a free piece of the default
  limit, so that a script can start; not if one was running in PSRAM already, or once one has started:
  the next may then be refused until the check is over.
- **What a script can reach (Pico Plus 2 W)** ([design/script-box.md](design/script-box.md)): the
  interpreter runs without the processor's privilege, with only its own memory writable and no
  way to a peripheral or the rest of the system's memory; it can't write the flash, or read past the firmware in it. Everything else it does through `sos`, `io`,
  `os` and `lfs`, which ask core 0 and have its user's rights. A fault in it ends the script and
  nothing else (`lua: ... stopped: bad memory access at ...`). On a Pico 2 W the interpreter runs
  with privilege, as the rest of SOS does.
- **Memory left for the rest (#710):** a script never takes the heap's last 64 KB, the reserve
  SSH logins and TLS connections need. It starts only if what it takes of the heap fits above the
  reserve: core 1's stack (when core 1 is parked, as one free block), the request and output
  buffers (6 KB; with an arena about 53 KB, the script's stack included, or 21 KB with that in PSRAM) and, on a Pico 2 W, 30 KB for its state (what a script of a few lines needs);
  otherwise `lua` says "not enough free memory to start a script (mem shows it)". On a Pico 2 W the
  script then grows in the shared heap, and an allocation that would eat into the reserve fails like
  one past its limit: "not enough memory", and the script stops (or its `pcall` catches it). A block
  that grows counts at its whole new size, since it may move and the old and the new are both held
  for a moment: a big table doubling is refused a little earlier than its net growth alone would be.
  The heap is looked at every 4 KB the script grows, so what core 0 takes meanwhile can cost the
  reserve up to that much. While a TLS connection is opening, the reserve is 64 KB more for each
  such connection (#763), so a script may be refused for that moment.
- **Nesting:** plain Lua recursion is limited only by memory, but nesting through `pcall`,
  callbacks from C (`string.gsub`, `table.sort`), metamethods and coroutines uses core 1's C
  stack (on a Pico Plus 2 W the script's own) and stops at 20 levels with "C stack overflow". `mem`
  shows how much of it the last script used.
- **Speed** (release build, Pico 2 W, 2026-12-18): `for i = 1, 1500000 do s = s + i % 7 end`
  takes 2.7 s (1.8 µs an iteration), and two million `x = x + i` (locals) 1.2 s. Ctrl-C and `kill` cost
  nothing while a script runs: on a Pico 2 W core 1 looks for a stop every 50 ms, on a Pico Plus 2 W
  core 0 interrupts it when there is one (#1431; before, a hook
  checked every 1000 instructions and made every script about 1.7 times slower). A stop ends a
  script within about 50 ms of Lua code running.
- **Numerals:** text is converted to a float only up to 200 characters, spaces around it
  included (Lua's own limit for its second try at a numeral). `tonumber` of longer text is
  `nil`, arithmetic on it is an error, and a longer numeral in code is "malformed number".
  Numerals that fit an integer (`tonumber("123")`, `0xff`) aren't affected. The conversion's
  memory is outside the script's limit (on a Pico Plus 2 W 8 KB set aside with the script's block, on a
  Pico 2 W the heap), so this keeps it small.
- **Prototype limits:** on a Pico 2 W numbers are formatted and read with newlib's `snprintf` and
  `strtod` on state shared by both cores, which isn't safe to use from both at once; core 0 doesn't
  use it today. On a Pico Plus 2 W each script has its own (`src/lua/lua_fp.c`).
