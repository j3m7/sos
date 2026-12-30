# Feature review: runbook

A walk through every feature SOS has on main, for a person to try by hand on a board. Each
step gives what to type and what you should see. Sections run from harmless to disruptive; the
last ones change or erase things and are marked.

- **This is a review, not a test gate.** If what you see differs from "You should see", write
  it in the [notes](#notes) at the end (section and step number, what you saw) and go on. Stop
  only where a step says **Stop**.
- Board: dev-1 (serial `F94525FD61D9A1CC`), on a main image that contains its `min-image`
  (`tools/board/boards.sh list` shows it), with an SD card in. Another board works too: change
  the serial below.
- What each feature does in detail is in its manual page (`man <command>` on the board, or
  [man/](../man/)) and the guides listed in the [README](../README.md#documentation). Where a
  step says "as `man x` says", that page is the reference.
- Expect about three hours for sections 1 to 18, and another hour for section 20 (it reflashes
  the board). Sections 19 and 21 are optional.

## Before you start

- [ ] Take dev-1's slot for about three hours:
  `tools/board/lock.sh take --who "<your name>" --expect 3h --note "feature review" --wait`. It waits for the sessions
  ahead of you; when it returns, the board is yours. **Stop** if it fails:
  `tools/board/lock.sh status` shows who holds the board.
- [ ] The board runs current main: `version` on its console names a commit that contains
  dev-1's `min-image`. If not, flash main in your slot first, with
  `SOS_BOARD_WHO="<your name>"` set (`tools/flash.sh` refuses an older image or a slot that
  isn't yours).
- [ ] You know the console password, and your SSH key is one the board trusts.
- [ ] You have `sftp`, `ssh` and `picocom` on this machine, and a terminal at least 80x24.

Open the console in a terminal of its own:

```sh
picocom -b 115200 /dev/serial/by-id/usb-Raspberry_Pi_Pico_F94525FD61D9A1CC-if00
```

Open a second terminal for SSH, and set the board's address there once (`net` on the console
shows it):

```sh
export B=<board address>
```

Below, **[console]** means type it in the picocom terminal, **[ssh]** in an SSH session as
an ordinary user (`ssh $B`: your own login, not root; its prompt is `alice@sos> `), **[root]** in an
SSH session as root (`ssh root@$B`, a key listed for root; its prompt is `root@sos# `, like the
console's), **[host]** in a shell on this machine. All test files go in `/review` on the card;
section 16 removes it.

## 1. Console login and lock

1. **[console]** Press Enter.
   You should see: a password question and nothing else: no greeting, no log lines.
2. Type a wrong password.
   You should see: `wrong password` after about 0.5 s, then `next try in 1 s`, and `Password:`
   only a second later; the next answer is checked at once. Anything typed before `Password:`
   shows nothing and is thrown away.
3. Type the right password.
   You should see: the greeting naming the firmware commit (`SOS <commit>`), any log lines held
   while locked, then the `alice@sos>` prompt.
4. Quit picocom (Ctrl-A Ctrl-X), start it again, press Enter.
   You should see: the password question again (closing the terminal locks the console).
   Log in.
5. `logout`
   You should see: the console locks. Log in again. (Ctrl-D on an empty line does the same.)
6. `dmesg | grep console`
   You should see: lines for the logins, the wrong password and the locks.

Not covered here: the 10-minute idle lock (leave the console untouched for 10 minutes if you
want to see it).

## 2. Typing a line

1. **[console]** Type `version`, Enter, then `uptime`, Enter. Press Up twice, then Down once.
   You should see: Up recalls `uptime`, then `version`; Down goes back to `uptime`.
2. Type `abc` and press Ctrl-C.
   You should see: the line is discarded and a fresh prompt.
3. Type `wi` and press Tab.
   You should see: `wifi ` completed.
4. Type `timectl s`, press Tab twice.
   You should see: a beep, then `sync` and `server` listed.
5. Type `man ` and press Tab twice (manual pages must be on the card; section 9 installs them).
   You should see: the page names.
6. `help`
   You should see: the commands this channel may use. Compare with `help` over SSH in section 5.
7. Type `echo one two three` (no Enter), press Ctrl-A, Alt-F twice, then type `X`.
   You should see: the cursor goes to the start, then to the end of `echo`, then of `one`, and
   the line reads `echo oneX two three`.
8. Press Ctrl-K, then Ctrl-Y, then Enter.
   You should see: ` two three` deleted, put back, and `oneX two three` printed.
9. Type `cat /review/a/b.txt`, press Ctrl-W, then Ctrl-U.
   You should see: Ctrl-W deletes the whole path (it stops only at spaces), leaving `cat `;
   Ctrl-U clears the rest.
10. Type `echo ` and then about 100 more characters (or paste them), so the line runs past the
   terminal's width. Press Left until the cursor crosses back onto the first row, then Home,
   then End, then Enter.
   You should see: the line wraps onto a second row; the cursor moves up and down across the
   row boundary; Enter prints the whole text. On the console the first long line makes the shell
   ask the terminal its width once; nothing of that shows. (After resizing the console's window,
   long lines can show wrongly until you press Ctrl-L; the line itself stays right.)
11. Type `ehco hi`, press Ctrl-A, Right twice, then Ctrl-T.
   You should see: the line reads `echo hi`, with the cursor after `ech`.
12. Resize the terminal window, type a line longer than the new width, and press Ctrl-L.
   You should see: the screen clears and the prompt and line are drawn again, wrapped at the new
   width, with the cursor where it was. Do it over SSH too.
13. Press Ctrl-C, run `version` and `uptime`, then press Ctrl-R and type `ver`.
   You should see: `(reverse-i-search)'ver': version`. Press Ctrl-R again until `failed`
   appears: step 1's `version` first, then nothing older holds `ver`, and the line keeps the
   last match. Press Ctrl-G: the empty line and the normal prompt come back.
   Press Ctrl-R, type `up`, then Enter: `uptime` runs.
14. **[host]** `printf 'version\033[D\n' | ssh -T $B` (`\033[D` is the Left key).
   You should see: `version`'s output: without a terminal the editing keys do nothing (the
   line takes only typing, Backspace and Tab; Ctrl-L, Ctrl-T and Ctrl-R neither), so Left didn't
   move into the word. The session ends by itself.
15. Run `dmesg` so the screen and the scrollback fill, then `clear` (#671). Scroll the terminal
   back. Do it over SSH (`ssh $B`) too.
   You should see: an empty screen with the prompt at the top, and nothing to scroll back to (a
   terminal that doesn't know ESC[3J keeps its scrollback). `clear now` says `usage: clear`.
16. **[host]** `printf 'clear\nversion\n' | ssh -T $B | od -c | grep -c 033`
   You should see: `0`: without a terminal `clear` sends nothing, so no escape byte comes back.

Background jobs (#716, #717, docs/design/jobs.md; `tools/board/smoke.py --only jobs` runs 17-19,
21's refusals, and Ctrl-Z, `bg` and a stopped question over SSH):

17. **[ssh]** `echo hi &`
   You should see: `[1] echo hi`, the prompt, and at once `[1] done: echo hi` and `hi`.
18. **[ssh]** `lua -e 'for i = 1, 300 do print("tick " .. i) sos.sleep(100) end' &`, then
   `version`, then `jobs`.
   You should see: the prompt back at once; no `tick` line on the screen while you type;
   `jobs` lists `[1] running  <n> s  lua -e ...` and how many bytes of output it holds.
19. **[ssh]** `jobs -o %1`, then `kill %1`.
   You should see: the ticks so far; then `[1] killed: lua -e ...` and the ticks printed since.
   `jobs` says `no background jobs`.
20. **[ssh]** `lua -e 'for i = 1, 2000 do print(string.rep("x", 60)) end' &`, wait 5 s, then
   `jobs`.
   You should see: `(paused: 'jobs -o' shows its output)` with `4096 bytes of output held`: a
   job that fills its 4 KB waits instead of losing output. `jobs -o %1` until it ends shows
   all 2000 lines, without a `not shown` note.
21. **[ssh]** `more /x &`, `edit /x &`, `kill %3`; then `ping <router> 60 &` four times (the
   router's address is in `net`), and `kill` the three that started.
   You should see: `&: more runs only in the foreground`, the same for edit,
   `kill: no job %3 in this shell ('jobs')`, and the fourth ping refused:
   `&: this shell has 3 background jobs already`.
22. **[console]** `sd test 16384`, and while it runs press Ctrl-Z; then `jobs`, `bg`, wait
   10 s, `fg`, and let it finish.
   You should see: `^Z` and `[1] stopped: sd test 16384`, the prompt back; `jobs` lists it as
   `stopped`; `bg` prints `[1] sd test 16384 &`; `fg` prints the line, what it printed in the
   background, then its progress live until its result.
23. **[ssh]** `lua &`, then `bg`, then `fg`; at the Lua prompt `1+1`, then `exit`.
   You should see: `[1] stopped: lua (asks a question; 'fg %1')`; `bg` refuses (`asks a
   question: 'fg %1' answers it`); `fg` prints `lua` and the Lua prompt, `2`, and the prompt
   back after `exit`. (#717's board text: the same with a `mail sync` that asks for a password.)
24. **[ssh]** `edit /review/jobs.txt`, press Ctrl-Z, then leave the editor (Ctrl-Q).
   You should see: nothing stops: in a full-screen program Ctrl-Z is a key (the editor's undo:
   "nothing to undo").
25. **[ssh]** `dmesg -w | gzip > /review/w.gz &`, then `dmesg | gzip > /review/w2.gz`; `fg`,
   Ctrl-Z, `bg`, and `dmesg | gzip > /review/w2.gz` again; then `kill %1` and once more.
   You should see (#719): `busy: gzip is running in job 1` both times (the job holds the
   board's one big-job slot, wherever it runs); after `kill %1` the third one works.

## 3. System information

All in **[console]**; each also works over SSH as an ordinary user, except `pin` (rows 11-14:
root only, so also **[root]**).

| # | Type | You should see |
|---|---|---|
| 1 | `version` | commit, board serial `F94525FD61D9A1CC`, chip revision A2, and how it is secured: secure boot, debug port, root secret, console-only setup (the key hash is `bootkey`'s, section 19) |
| 2 | `uptime` | time since boot and the last reset's cause, then `load: core 0 N % N % N %, core 1 N % N % N % (1, 5, 15 min)` (#655) |
| 2a | `load` | three lines (#655): `core 0:` and `core 1:` with each core's busy share over the last 1, 5 and 15 minutes (`(idle)` or the task running, `(lua running)`, after core 1; an idle dev-1 shows core 0 under about 10 % and core 1 near 0), then `pass:` with the main loop's average and longest pass of the last complete minute and of the current one (`no complete minute yet` in the first minute after boot) |
| 3 | `uptime history` | the recent resets, each with its cause and how long the board had been up, and RTC events such as `rtc set (no cal, 12.5 pF)` |
| 4 | `temp` | chip temperature, lowest and highest since boot, then either `Calibrated ...` or `Uncalibrated:` |
| 5 | `power` | supply voltage, and USB power present |
| 6 | `mem` | heap and stack use, by feature; core 0 stack high-water mark |
| 6a | `mem` (its first two lines) | `heap:  N in use, N top, N total`, then `largest free block N (N above the top)` (#687). The largest block is at most the free total (total - in use); on an idle board it's close to "above the top", and lower than the free total when there are holes below the top |
| 6b | **[ssh]** the stack under nested scripts (#783): `echo "sh /review/s2.sh \| grep ." > /review/s1.sh`, the same from s2 to s3 and from s3 to s4, then `echo "ls /sys/man \| grep ." > /review/s4.sh`; `mem` on the console; `sh /review/s1.sh \| grep . > /review/f &`; when `[1] done` shows, `mem` again | `[1] done: sh /review/s1.sh \| grep . > /review/f`, and `mem`'s `stack: N peak of 8192 bytes` at about 3.3 KB in the debug build after the job (2.3 KB before it, 2026-12-03; 4.8 KB after it before #819). Stop if it is over about 6 KB: write down the figure and the build |
| 7 | `net` | Wi-Fi link state, address, the resolvers (`dns:`, with their source) and DNS lookups (hits, misses, refused), ARP counters |
| 8 | `health` | one line per check (resets, clocks, flash, trng, crypto, crypto-ssh, glitch, stack, heap, chip-temp, supply, rtc-drift, load ...), each PASS, WARN, FAIL or SKIP with a reason, and the boot checks' time |
| 9 | `health run heap` | that check run now, with its result |
| 10 | `health full` | every check run now; a healthy board shows no FAIL |
| 11 | `pin` | every pin GP0-GP29 with function, direction, pull, level and owner: GP16-19 `SD card (SPI ...)`, GP4-5 `RTC (I2C ...)`, GP23-25 and GP29 `board (Wi-Fi ...)`, GP0-1 `console (UART ...)` |
| 12 | `pin 4 out 1` | `pin: GP4 belongs to RTC (I2C SDA): not changed` |
| 13 | `pin 15 in up`, then `pin 15` with the card in, then out | GP15 (the card-detect pin) `set by pin`, level 0 with the card in, 1 without |
| 14 | **[ssh]** `pin` | `pin: needs root: log in as root (ssh root@<host>) or use the serial console` |
| 14b | **[root]** `pin`, then `pin 15` | the same table as row 11 over SSH; `pin 15 in up` works |

Write down any WARN or FAIL with its reason.

## 4. The system log

1. **[console]** `dmesg`
   You should see: the last 4 KB of log messages.
2. `dmesg -f auth`
   You should see: only logins and configuration changes.
3. `logger review step 4.3`, then `dmesg -f user`
   You should see: `logger (console): review step 4.3` (no level shown: dmesg tags only
   warnings and errors). Its level, `notice`, is in `/sys/log/user.log` (next steps).
4. `log`
   You should see: the console, history and file levels, the log files on the card and the
   rotation schedule (every 7 days at 00:00 UTC unless changed).
5. `ls /sys/log`
   You should see: `kern.log`, `auth.log`, `daemon.log`, `user.log` (and maybe `syslog`,
   `.1` files from an earlier rotation).
6. `tail 3 /sys/log/user.log`
   You should see: your `logger` line among the last three, with a UTC timestamp. `cat
   /sys/log/user.log | tail 3` shows the same; `grep review /sys/log/user.log` and `wc
   /sys/log/user.log` take the file too (#715).
7. **[ssh]** `rm /sys/log/user.log`
   You should see: `rm: /sys/log/user.log: permission denied` (`/sys/log` is root's, 0700).
8. **[console]** `dmesg -w -f user`; then, **[ssh]**, `logger review step 4.8`
   You should see: on the console, the last user messages, then the new `logger` line appears
   on its own within a second (#715). Ctrl-C on the console ends it and the prompt comes back.
9. **[console]** `tail -f /sys/log/user.log`; then, **[ssh]**, `logger review step 4.9` (the
   line reaches the file at the next log flush, within a few seconds)
   You should see: the new line on the console. `dmesg` shows no `FR_LOCKED` or "log file"
   warning: tail -f doesn't keep the file open. Ctrl-C ends it.
10. **[console]** Scheduled tasks (#673): `cron add every 1m -- uptime`
    You should see: `cron: entry N added: next run` and the next minute, in local time. After
    that minute, `dmesg -f daemon | tail 3` shows `cron: entry N 'uptime' started`, `cron N: up
    ...` and `cron: entry N 'uptime' ended: ok after 0 s`.
11. **[ssh]** `cron add every 1m -- config reset`, then `cron status`
    You should see: a refusal `cron add: needs root: log in as root (ssh root@<host>) or use the
    serial console` for the add; **[root]** the same line is refused with `cron: config reset:
    only on the serial console`; then `cron: on`,
    `running: nothing` and the next runs.
12. **[console]** `echo "ping 1.1.1.1 100" > /var/conf/p.sh`, `cron add every 1d limit=1 -- sh
    /var/conf/p.sh` (entry M), `cron run M`; **[ssh]** `cron status`
    You should see: the reply `cron: entry M queued: it starts in a moment ...`, then
    `running: entry M 'sh /var/conf/p.sh'` with the time left. A minute after
    the run, `dmesg -f daemon` shows ping's lines tagged `cron M:`, then `sh: /var/conf/p.sh:1:
    stopped (the time limit (1 min))` and `ended: stopped (the time limit (1 min)) after 60 s`.
    `cron run M` again, then **[ssh]** `cron stop` ends it with `(cron stop from ssh ...)`.
13. **[console]** `cron off`, then `cron status`; `cron on`
    You should see: `cron: off (cron on turns it on)`; while off, the uptime entry's skip is
    logged once, `skipped: cron is off (said once until cron is on again)`, not each minute.
    Then `cron: on`.
14. **[console]** A Lua task: `echo "print('hi from lua')" > /var/conf/hi.lua`, `cron add every
    1d -- lua /var/conf/hi.lua` (entry L), `cron run L`, then `dmesg | tail 4`
    You should see: `cron L: hi from lua` and `cron: entry L 'lua /var/conf/hi.lua' ended: ok`.
    `cron add every 1d -- lua -e 'print(1)'` and `cron add every 1d -- 'say x | lua
    /var/conf/hi.lua'` both say `a Lua task is 'lua <file>', nothing else`.
15. Clean up: `cron del N`, `cron del M`, `cron del L`, `rm /var/conf/p.sh`, `rm
    /var/conf/hi.lua`, `cron`
    You should see: `cron: no entries` (unless the board had its own before).

## 5. SSH

1. **[console]** `ssh`
   You should see: the host key fingerprint (`ssh-ed25519 SHA256:...`), the sessions (none yet)
   and counts of refused connections.
2. **[host]** `ssh-keygen -lf <(ssh-keyscan -t ed25519 $B 2>/dev/null)`
   You should see: the same fingerprint.
3. **[host]** `ssh $B`
   You should see: the greeting and a prompt, without a password.
4. **[ssh]** `ssh`, then `who`
   You should see: `ssh` lists your session as `<login>@<ip>:<port>`, marked `*`; `who` lists
   it, named after your user (`root`, or the name you logged in as; `console` for the console).
5. **[ssh]** `help`
   You should see: fewer commands than on the console (those that need root or the console are
   missing). **[root]** `help`: the same list as the console's, less the console-only ones
   (`setup`, `passwd`, `config reset`, `rootsecret forget`/`burn`, `poweroff --halt`).
6. **[ssh]** `passwd`, then `hostname newname`
   You should see: `passwd` refused as console only, `hostname newname` refused with `needs root`.
   `hostname` alone shows the name. **[root]** `passwd` is still refused as console only, and
   `hostname newname` works and ends `dmesg -f auth | tail 2` with `config: hostname set to
   newname, by root (SHA256:... <key comment>) from <ip>`; set it back.
7. **[host]** With this session open, open three more in other terminals (`ssh $B` each).
   You should see: the first two log in (3 sessions in all); the third gets "Too many
   connections: all 3 SSH sessions are in use, try again later". Close the extra ones. On a Pico
   Plus 2 W open four more: as root the first three log in and the next is told "all shell sessions
   are in use"; as another user the first two, and the next "the last shell session is kept for
   root". `sftp $B` still connects, twice.
8. **[ssh]** Ctrl-D.
   You should see: the session ends.

### Detached sessions

Needs the SSH session from step 3 (start a new one if you closed it). Steps 16 and 17 need a
second trusted key (`ssh -i <other key> $B`); skip them if you have only one.

9. **[ssh]** `ping 1.1.1.1 120`, then close the terminal window (or, in a second terminal,
   `pkill -f "ssh $B"` for that session).
   You should see: nothing on the board's side yet; the shell is detached, not ended.
10. **[console]** `ssh`, then `who`
    You should see: `ssh` lists `d1` as `detached`, with its age and `running  ping 1.1.1.1 120`;
    `who` lists `d1 <name>  (detached ...)`.
11. **[host]** `ssh $B`
    You should see: the greeting adds `detached: d1  ping 1.1.1.1 120 ...  running` and
    `attach with 'attach d<n>'`.
12. **[ssh]** `attach`, then `attach d1`
    You should see: `attach` only lists `d1` (one shell, still a list). `attach d1` prints
    `attached to d1 (detached ...)`, then the ping lines kept while you were away (and
    `[... <n> bytes not shown ...]` first if more than 4 KB came), then new ping lines as they
    arrive. The session you typed `attach` in is gone; `ssh` on the console shows only the
    attached one.
13. **[ssh]** `lua`, type `x = 42`, then press Enter, `~` and `.` (ssh's own disconnect). Log in
    again and type `attach d1`, then `x`.
    You should see: the greeting listed `d1  lua ... question open`. After attaching, the `lua`
    prompt is back and `x` prints `42`. Then `exit` and `logout`.
14. **[ssh]** `ping 1.1.1.1 120`, press Ctrl-C, then close the terminal window.
    You should see: nothing is detached afterwards (`ssh` on the console lists no `d` entries):
    an idle prompt isn't kept.
15. **[ssh]** `edit /review/a.txt`, type a few characters without saving, then close the
    terminal window. Log in again from a window of another size and `attach d1`.
    You should see: `ssh` on the console lists `d1` as `running  edit /review/a.txt` before you
    attach. After `attach d1` the editor is back, filling the new window, with your unsaved
    characters; Ctrl-Q asks to be pressed twice (unsaved changes).
16. With the second key, **[host]** `ssh -i <other key> $B`.
    You should see: no `detached:` lines in the greeting while `d1` of the first key exists
    (start one again as in step 9), and `attach` lists nothing.
17. **[console]** `key del <n>` for the first key's number (`key list`), only if you can still
    log in with the other key; add the first key back with `key add root <line>` afterwards.
    You should see: `ssh` no longer lists its `d1`, and the log says why it was freed.
18. **[host]** Start `ping 1.1.1.1 120` in one session and close it without logging out. Do the
    same in a second login, so `d1` and `d2` both run. Log in a third time, run
    `ping 1.1.1.1 120` and close that terminal too.
    You should see: the third shell is ended, not kept: `ssh` on the console still lists only
    `d1` and `d2`, and `dmesg` has a line saying there was no room to detach.
19. **[host]** `ssh $B`, then `attach d1`, then `mem`
    You should see: `attach d1` works as in step 12, and `attach` alone also lists `d2`. `mem`
    has a `shell` line: about 3.5 KB for each login plus 4 KB for each detached shell. Ctrl-C,
    then `attach d2`, Ctrl-C, and `logout`: `mem` on the console then shows the `shell` line at 0.
20. **[ssh]** `lua -e 'print(sos.ssh.status().detached)'`
    You should see: the number of detached shells (0 or more).
20a. **[ssh]** `ping <router> 60 &` and `ping 1.1.1.1 60 &` (the router's address is in
    `net`), then `ping 9.9.9.9 30`, and close the terminal window. Log in again after about
    15 s and `attach d1`.
    You should see (#719): `attached to d1 ...`, the `9.9.9.9` lines kept while away, then at
    the prompt (once that ping ends) `[1] running: ping <router> 60` with its lines so far, then
    `[2] running: ping 1.1.1.1 60` with its lines, each once; `jobs` shows both running.
    `kill %1`, `kill %2`.
21. **[console]** `attach`
    You should see: `attach: SSH sessions only`.

### Connecting to other machines

`$H` is this machine's address as the board sees it, with an SSH server you can log in to; a
second SOS board does as well for everything but the commands (it refuses them).

1. **[ssh]** `ssh-keygen`, then `ssh-keygen` again, then `ls -l /home/<you>/.ssh` (root: `/var/conf/ssh`)
   You should see: a public line `ssh-ed25519 AAAA... <you>@<board>`; the second refused, there
   being a key already; `id_ed25519.sos` with `-rw-------`.
2. **[host]** Add that line to `~/.ssh/authorized_keys`, and show the host's own fingerprint:
   `ssh-keygen -lf /etc/ssh/ssh_host_ed25519_key.pub`
3. **[ssh]** `ssh <login>@$H uname -a`
   You should see: the same fingerprint, and the question. Answer `no`: `Not trusted`. Again with
   `yes`: the command's output, with no password asked. Again: the output at once, no question.
4. **[ssh]** `ssh <login>@$H 'echo out; echo err >&2; exit 3' > /tmp.txt`, then `cat /tmp.txt`
   You should see: `err` and `ssh: the command's status is 3` on the screen, `out` in the file.
   `rm /tmp.txt`.
5. **[ssh]** `ssh nobody@$H true`
   You should see: `nobody@$H's password: `, nothing shown as you type, `Wrong password.` and
   three tries. Ctrl-C at the question ends it.
6. **[ssh]** `ssh-keygen -F $H`, then `edit /home/<you>/.ssh/known_hosts` and change a letter in the middle of the
   key; `ssh <login>@$H true`
   You should see: the line; then `THE KEY OF ... HAS CHANGED` and a refusal, with no question.
   `ssh-keygen -R $H` takes the line out, and the next `ssh` asks again.
7. **[ssh]** `ssh <login>@$H 'head -c 3000000 /dev/urandom' | sha256sum`, and `mem` in another session meanwhile
   You should see: a hash, the board usable meanwhile, and the heap back where it was afterwards.
8. **[ssh]** `scp <login>@$H:sos-review/r.bin /review/s.bin` (section 11 makes the file), then
   `sha256sum /review/s.bin`; `scp /review/s.bin <login>@$H:sos-review/s.bin`
   You should see: a progress line, `saved ...` with the rate, the file's hash; and
   **[host]** `sha256sum s.bin` the same. `scp` it down again: `exists (-f replaces it)`.
9. **[ssh]** `sftp <login>@$H`, then `ls -l`, `cd sos-review`, `pwd`, `get r.bin`, `put s.bin`, `help`, `bye`
   You should see: the listing, the directory, `exists` or `saved`, `sent`, and the shell's
   prompt back.
10. **[ssh]** Start `scp` of a large file, and Ctrl-C it.
   You should see: `scp: stopped: Ctrl-C`, no `.part` left on the card, and `mem` as before.
11. **[ssh]** `ssh <login>@$H`, then `stty size`, `ls --color`, `vi` (`:q`), `top` (`q`); change the window's
   size and `stty size` again; Ctrl-C a `sleep 100`; `exit`
   You should see: the window's size, both times; colours; full-screen programs drawn right; the
   session still there after Ctrl-C; `ssh: the session has ended` and a normal prompt after `exit`.
12. **[console]** `ssh <login>@$H`, then `stty size; echo $TERM`, then Enter and `~.`
   You should see: the terminal's size, `vt100`, and the board's prompt back.
13. **[ssh]** `ssh <login>@$H`, `vi`, then close the terminal's window; log in again and `attach`
   You should see: `vi` drawn again whole.
14. **[root]** `dmesg -f auth | tail 5`
   You should see: `ssh: to <login>@...: logged in (key), by ...` for each login.

## 6. Messages between sessions

Keep one SSH session open beside the console.

1. **[console]** `wall hello from the console`
   You should see: the message in the SSH session, and the line being typed there redrawn after it.
2. **[ssh]** `chat`, then **[console]** `chat`
   You should see: a `chat> ` prompt in each.
3. Type a line in each.
   You should see: it in the other one.
4. **[ssh]** `/who`
   You should see: both members.
5. **[ssh]** `/quit`; **[console]** Ctrl-C.
   You should see: both back at the shell prompt.

`irc` is the same with the rest of the world. These steps use an IRC server of yours on the
network (any small one; `-p` when it has no certificate the board trusts) and a second client on
it, in the channel `#review`.

6. **[ssh]** `irc -p -n review1 <server>`
   You should see: a full screen with `connecting`, then `-!- logged in: /join #channel, /help`.
7. `/join #review`, then a line of text
   You should see: `#review` at the bottom, who is there, and your line in the other client.
8. In the other client: a line with a colour, one over 200 characters, and a message to `review1`
   alone.
   You should see: the first in plain text, the second wrapped, the third as `*<nick>* ...`.
9. Ctrl-O, Enter on the other person; type a line; PgUp, PgDn; `/me waves`
   You should see: the list of conversations; your line reaches only that person; the lines
   scroll; `* review1 waves` in the other client.
10. `mem` in another session, then `/quit bye`, then `mem` again
    You should see: `irc` among the heap's users while it runs and at 0 after; the shell's screen as
    it was; `bye` in the other client.
11. `irc -p -n review1 <server>`, `/join #review`, then close the SSH client's window.
    You should see: `review1` leaves in the other client within a few seconds.
12. As a user with a home on the card: `irc setup`, answer with that server, `no` for TLS and the
    nickname `review2`; then `irc show`, `irc`, `/quit`, `irc forget`, `irc`
    You should see: the settings; a connection without another word; `settings removed`; then
    `not set up`.

## 7. Wi-Fi

1. **[console]** `wifi`
   You should see: the saved networks (passwords not shown), the link state, power saving and
   country. (Signal is in `wifi stats` and `net`.)
2. `wifi stats`
   You should see: signal, noise and packet counters. `wifi stats chip` adds the raw counters.
3. `ping 1.1.1.1`
   You should see: four replies, one a second, with round-trip times and the loss.
4. `ping one.one.one.one 2`
   You should see: the name resolved (`one.one.one.one (1.1.1.1)` or `1.0.0.1`), two replies.
   Not every host answers pings: `ping letsencrypt.org` resolves but times out.
4a. `net`
   You should see: `dns:   <address> (dhcp)` and, under it, the lookup counts. **[console]**
   `net dns 9.9.9.9`, then `net` within a second or two: `9.9.9.9 (static)`, and `ping
   dns9.quad9.net 2` resolves. `net dns auto`, then `wifi connect`: `(dhcp)` again.
   A static address (only one nobody answers at: `ping <address>` gets no reply) takes effect
   at the next `wifi connect`: `net ip <address>/24 <gateway>`, `wifi connect`, then `net`:
   `ip:    <address> (static)`. `net ip auto`, `wifi connect`: the DHCP address again.
5. `wifi add`, then at the network name question press Tab twice, then Ctrl-C.
   You should see: the networks around, strongest first, with their signal; Ctrl-C cancels
   without saving anything.

## 8. Files

1. **[console]** `mkdir /review`, `cd /review`, `pwd`
   You should see: `/review`.
2. `echo one > a.txt`, `echo two >> a.txt`, `cat a.txt`
   You should see: `one` and `two`.
3. `cp a.txt b.txt`, `mv b.txt "my file.txt"`, `ls -l`
   You should see: `a.txt` and `my file.txt` with sizes and UTC dates.
4. `cat my\ file.txt` and `cat 'my file.txt'`
   You should see: the same two lines both times.
5. `cat my` and Tab.
   You should see: `cat my\ file.txt ` completed with the space escaped.
6. `rm "my file.txt"`, `ls`
   You should see: only `a.txt`.
7. `cd ..`, `rm /review`
   You should see: `rm: /review: directory not empty (rm -r deletes it and what's in it)`.
8. `cd /review`, `echo keep > big.txt`, then `cp /sys/log/daemon.log big.txt` and press Ctrl-C
   while it copies (if it finishes first, run it again and press Ctrl-C quicker; a small log
   finishes in a blink: then `cp /sys/log/auth.log big.txt`).
   You should see: `cp: stopped after <n> of <m> bytes; partial copy removed`, `cat big.txt` is
   still `keep` (the copy went to `big.txt.part` and replaces the destination only when whole,
   #556), and `ls` shows no `big.txt.part`. `rm big.txt`.
8a. `echo x > c.part`, then `cp a.txt c`.
   You should see: `cp: c.part: exists (move or remove it)`: a `.part` already there is someone's
   file, never written over (`fetch` and `gzip` say the same; `tar xf` skips the entry with
   `c.part exists (move or remove it)`). `rm c.part`.
9. A file with escape sequences: `cd /review`, then
   `lua -e "io.open('/review/esc.txt', 'w'):write('\27]0;pwned\7 \27[31mred\27[0m \226\128\174 x\n')"`,
   then `cat esc.txt`.
   You should see: `.]0;pwned. .[31mred.[0m . x`. The terminal's title and colours stay as they
   were.
10. `cat esc.txt > copy.txt`, then `sha256sum esc.txt copy.txt`.
    You should see: the same hash twice (a `>` file gets the exact bytes). `rm esc.txt copy.txt`
    afterwards.
11. `ls /sys`
    You should see: `log`, and `man` and `tz` once the manual pages and the time zone bundle
    are installed (`tmp` too after an `sd test`).
12. **[ssh]** `mkdir /sys/x`
    You should see: `mkdir: /sys/x: permission denied` (`/sys` is root's, 0755).
13. **[ssh]** `mkdir /var/conf/x`
    You should see: `mkdir: /var/conf/x: permission denied` (`/var/conf` is root's, 0755).
    **[root]** `mkdir /var/conf/x`, then `rm /var/conf/x`: both work, and
    `dmesg -f auth | tail 2` shows `files: mkdir: changing /var/conf/x, by root (SHA256:...
    <comment>) from <ip>` for the first and `files: rm: changing /var/conf/x, ...` for the second
    (once per command line; a root change over SFTP in `/sys` or `/var/conf`, and a setting, are
    recorded too).
14. **[ssh]** `echo x > /var/inbox/t.txt`, `cat /var/inbox/t.txt`, then `rm /var/inbox/t.txt`.
    If the first says `no such directory` (a card formatted before the layout's skeleton), make
    it on the console first: `mkdir /var` (if missing), then `mkdir /var/inbox`.
    You should see: `x`, and no error: `/var/inbox` is writable from any shell.
15. **[console]** `cd /`, then make a small tree: `mkdir /review/rmt`, `mkdir /review/rmt/sub`,
    `echo a > /review/rmt/a`, `echo b > /review/rmt/sub/b`, then `rm /review/rmt`.
    You should see: `rm: /review/rmt: directory not empty (rm -r deletes it and what's in it)`.
16. `du /review/rmt`, then `du -s -b /review/rmt`
    You should see: a line for `/review/rmt/sub`, then `/review/rmt (2 files, 2 directories)`;
    each line has the bytes in the files (`4 bytes` here: `a` and `b`, two bytes each) and the
    space they take on the card, much more: a block for each file and directory (`sd` names the
    block size). With `-b` one line, in bytes.
17. `rm -rv /review/rmt`
    You should see: each entry as it goes (`deleted /review/rmt/sub/b`, `deleted
    /review/rmt/sub/`, ...), then `rm: /review/rmt: 2 directories, 2 files deleted`, and `ls
    /review` without `rmt`.
18. **[ssh]** `rm -r /sys`, then `rm -r /` (not `/var` as an ordinary user: that would delete
    your own mail and your files in `/var/inbox`, which are yours to delete).
    You should see: `permission denied` for what `/sys` holds, and `rm: /: is the current
    directory or above it`; nothing deleted (`ls /sys` as before).
19. **[console]** A script (#685): `echo "# a test script" > /review/s.sh`, then append
    `echo "echo one" >> /review/s.sh`, `echo "-rm /review/nosuch" >> /review/s.sh`,
    `echo "ls /review" >> /review/s.sh`, `echo "cat /review/nosuch" >> /review/s.sh` and
    `echo "echo never" >> /review/s.sh`; then `sh /review/s.sh`.
    You should see: `one`, rm's `no such file` (its line starts with `-`, so the script goes on),
    the listing, cat's error, then `sh: /review/s.sh:5: cat failed; stopped`, and no `never`.
20. `echo "echo 'open" >> /review/s.sh`, then `sh /review/s.sh`.
    You should see: `sh: /review/s.sh:7: unmatched quote; nothing ran`, and nothing else: not
    even `one` (the whole file is checked first).
21. **[ssh]** `echo "config reset" > /review/a.sh`, then `sh /review/a.sh`.
    You should see: `sh: /review/a.sh:1: config reset: only on the serial console; nothing ran`.
22. **[console]** `echo "ping 1.1.1.1 30" > /review/p.sh`, `echo "echo after" >> /review/p.sh`,
    then `sh /review/p.sh` and Ctrl-C after a few replies.
    You should see: ping's lines and its stop, then `sh: /review/p.sh:1: stopped (Ctrl-C)`, and
    no `after`. Then `sh /review/p.sh &`, `jobs`, `kill %1`.
    You should see: `[1] sh /review/p.sh`, the job in the list, then at the prompt `[1] killed:
    sh /review/p.sh` and the held ping lines, ending in `sh: /review/p.sh:1: stopped (killed)`.
    Afterwards remove the three scripts: `rm /review/s.sh`, `rm /review/a.sh`, `rm /review/p.sh`.

## 9. Pipes, pager and manual pages

1. **[console]** `man`
   You should see: the list of pages. If it says there are none, `man install` and check it
   downloads them (needs GitHub's root trusted; if it fails at the TLS handshake, note it and use
   `tools/man-install.sh root@$B` from **[host]**: it copies the archive to `/var/conf/man.tgz`
   over SFTP as root, runs `man install --from /var/conf/man.tgz` and `rm /var/conf/man.tgz`
   in one SSH session, and exits non-zero unless the board says the pages were installed;
   with a login that isn't root's it says root is needed and stops).
   You should see, for `man install`: `downloading <url>`, `downloaded 71 KB; checking`,
   `74 pages checked; installing`, then `74 pages installed in /sys/man`.
2. `man intro`
   You should see: the page in the pager. Space and b page, j and k scroll, g and G go to the
   ends.
3. Still in the pager: `/quoting`, Enter.
   You should see: every match on screen in reverse video (the match's line brought to the
   top, unless it is in the last screenful), and `found on line <n>` on the bottom row. Lower-case text ignores case, so
   it finds QUOTING.
4. Press `n` a few times.
   You should see: each press goes on past the previous match; after the last (the page has
   two) the bottom row says `search wrapped around: found on line <n>`.
5. `/Quoting`, Enter.
   You should see: `not found` on the bottom row: with a capital letter the text must match
   exactly, and the page has only QUOTING. q quits.
6. `dmesg | grep wifi`
   You should see: only lines holding `wifi`. Try `-i`, `-v`, `-n` too.
7. `help | wc`
   You should see: line, word and byte counts.
8. `dmesg | head 3`, then `dmesg | tail 3`
   You should see: the first three, then the last three lines.
9. `dmesg | grep sd | tee /review/sd.txt | wc`, then `cat /review/sd.txt | wc`
   You should see: the same counts twice.
9a. `ping 1.1.1.1 30 > /review/ping.txt` over SSH, and in a second session `ls -l /review` once
   or twice in the first few seconds.
   You should see: `ping.txt` with a size and a date within about a second of its first line,
   though ping writes only once a second.
10. `dmesg | more`
   You should see: the log in the pager, the first frame showing the key hint. q quits.
11. `ping 1.1.1.1 20 | more`
   You should see: lines added while you read; q stops the ping.
12. `more /sys/log/daemon.log`
   You should see: the file a screen at a time, whatever its size.
13. `ls /review/nosuch | sha256sum`, then `ls /review/nosuch | wc`
   You should see: `ls: /review/nosuch: no such file` on the terminal and nothing else (`ls`
   refused at its start, so `sha256sum` is stopped quietly: no hash, no message); then the
   same `ls` line and counts of `0 0 0`: the error never goes down the pipe. (A command that
   fails partway is different: section 12 step 27.)

## 10. Editor

1. **[console]** `edit /review/notes.txt`
   You should see: a full-screen editor, an empty file, a status bar.
2. Type a few lines, including a non-ASCII character (é) if your keyboard allows. Ctrl-F, find
   a word. Ctrl-S.
   You should see: the find moves to the word; the status bar says it saved.
3. Type more, then Ctrl-Q.
   You should see: a warning about unsaved changes; Ctrl-Q again quits. The shell's earlier
   output is back.
4. `cat /review/notes.txt`
   You should see: what you saved, not what you typed after.
5. **[ssh]** `wall during edit`, while **[console]** `edit /review/notes.txt` is open.
   You should see: nothing in the editor; the message appears when you quit.
6. **[ssh]** `edit /review/notes.txt` works the same over SSH. Resize the SSH window (drag its
   edge, then make it narrower), without pressing anything.
   You should see: the editor redraws at the new size once you stop dragging, with the status
   bar as wide as the window. Quit it.
7. **[ssh]** `edit /review/notes.txt` again. Shift+Down twice (or Ctrl-^, then Down twice), then
   Ctrl-K; Ctrl-End, Ctrl-U; then Ctrl-Z, Ctrl-Z. Then Shift+Right over a word, Ctrl-C, End,
   Ctrl-U. Quit without saving (Ctrl-Q twice).
   You should see (#748, #749): the two lines in reverse video while selected, the status bar
   counting the selected bytes; Ctrl-K takes them out ("cut ... bytes"), Ctrl-U puts them at the
   end; the first Ctrl-Z takes the paste out again ("undid the paste"), the second puts it back
   ("pasted again"). The copied word appears at the end of its line. Nothing stops on Ctrl-Z.
8. **[ssh]** `edit /review/notes.txt` again. Ctrl-Home, then Ctrl-R, type a word that appears
   at least three times, Enter, type another word, Enter. Press Y, then N, then A, then N, then
   Ctrl-C. Ctrl-Z, Ctrl-Z. Then Ctrl-R, Enter (the same word), Enter, A, Y. Quit without saving.
   You should see (#959): `Replace: ` and then `With: ` on the bottom line; the first match in
   reverse video with "replace? Y yes, N no, A all, Ctrl-C stop". Y replaces it and highlights
   the next; N leaves that one; A asks "replace all N? It can't be undone. Y/N" and N goes back
   to the question; Ctrl-C ends with "replaced 1, skipped 1". The first Ctrl-Z puts the word
   back ("undid the replacement"), the second replaces it again. The second run's A, Y
   replaces every match left and says how many; Ctrl-Z then says "nothing to undo".

## 11. File transfer (SFTP, scp)

1. **[host]** Make a test file: `mkdir -p ~/sos-review && cd ~/sos-review && head -c 2000000 /dev/urandom > r.bin && sha256sum r.bin`
2. **[host]** `sftp $B`, then `cd /review`, `put r.bin`, `ls -l`, `get r.bin r2.bin`,
   `bye`
   You should see: upload and download complete (a couple of hundred KB/s each way).
3. **[host]** `sha256sum r2.bin`
   You should see: the same hash as step 1.
4. **[console]** `sha256sum /review/r.bin`
   You should see: the same hash again. (`sha256sum` uses the chip's SHA-256 hardware, #281,
   so this also checks that path. While something else holds it, such as a running `fetch`, it
   falls back to software: slower, same result. `sha1sum` and `sha512sum` stay in software.)
5. **[host]** `sftp $B`, then `put r.bin /var/conf/x.bin` and `put r.bin /sys/x.bin`, `bye`
   You should see: both refused: only the console changes `/var/conf` and `/sys`.
6. **[host]** `scp r.bin $B:/review/r.bin`, then `scp $B:/review/r.bin r3.bin && sha256sum r3.bin`
   You should see: both copies complete with nothing else printed, and the hash from step 1.
   (`scp -O`, the old protocol, fails with `exec request failed on channel 0`: SOS refuses exec
   requests.)
7. **[host]** `touch -d '2020-02-03 04:05:06 UTC' r.bin && scp -p r.bin $B:/review/r.bin`, then
   **[console]** `ls -l /review`
   You should see: `r.bin` dated `Feb  3  2020 UTC`, or the same moment in the board's zone
   if one is set (`timectl zone`; `Feb  2  2020 PST` in Los Angeles): `scp -p` kept the file's
   time (#676).

## 12. Checksums, gzip and tar

1. **[host]** In `~/sos-review`: `sha256sum r.bin > SUMS && printf '%064d  missing.bin\n' 0 >> SUMS`,
   then `sftp $B` and `put SUMS /review/SUMS`.
2. **[console]** `sha256sum -c /review/SUMS`
   You should see: `r.bin: OK`, `missing.bin: missing`, then the counts.
3. `sha256sum -c --ignore-missing /review/SUMS`
   You should see: only `r.bin: OK` and the counts.
4. `sha1sum /review/a.txt`, `sha512sum /review/a.txt`
   You should see: GNU-format lines (`<hex>  <name>`); compare with the same commands on a
   copy on **[host]** if you like.
5. `cp /sys/log/daemon.log /review/d.log`, `gzip /review/d.log`, `ls -l /review`
   You should see: `d.log.gz` in place of `d.log`, smaller.
6. `zcat /review/d.log.gz | head 3`
   You should see: the first three lines of the log.
6a. `cat /review/d.log.gz | gunzip | wc`, then `zcat /review/d.log.gz | wc`
   You should see: the same counts twice.
6b. `dmesg | gzip > /review/dm.gz`, then `zcat /review/dm.gz | head 3`; and `dmesg | gzip`
   You should see: the start of the log back; the last refused (`compressed data not written to
   the terminal`).
7. `gunzip -k /review/d.log.gz`, `ls /review`
   You should see: `d.log` back, `d.log.gz` kept.
8. `gzip /review/d.log`
   You should see: refused because `d.log.gz` exists; `gzip -f` replaces it.
9. **[host]** In `~/sos-review`: `sftp $B`, `get /review/d.log.gz`, `bye`, then `gunzip -t d.log.gz`
   You should see: no error (the board's gzip is standard).
10. **[host]** Make two archives in `~/sos-review`: a normal one, with a symlink and two names
    that differ only in case, and one with a `..` name:
    ```sh
    mkdir -p pkg/docs && echo hi > pkg/README && echo x > pkg/readme && echo hello > pkg/docs/a.txt
    ln -sf README pkg/link
    tar -czf pkg.tgz pkg && tar -cf bad.tar -P ../sos-review/pkg/docs/a.txt
    cp pkg.tgz dmg.tgz && printf 'x' | dd of=dmg.tgz bs=1 seek=$(( $(stat -c%s dmg.tgz) - 6 )) conv=notrunc 2>/dev/null
    ```
    (`dmg.tgz` is `pkg.tgz` with one byte of its gzip trailer changed: the data inflates, the
    CRC doesn't match.) Then `sftp $B`, `put pkg.tgz /review/pkg.tgz`, `put bad.tar
    /review/bad.tar`, `put dmg.tgz /review/dmg.tgz`, `bye`.
11. **[console]** `tar tf /review/pkg.tgz`
    You should see: one line per entry with its type (`d`, `-`, `l`), size, UTC date and name;
    the link reads `pkg/link -> README  (link skipped (SOS makes no links))`. The gzip is
    recognised without `z`.
12. `tar tf /review/pkg.tgz | grep docs/`
    You should see: only the `pkg/docs/` and `pkg/docs/a.txt` lines.
13. `mkdir /review/out`, then `tar xvf /review/pkg.tgz -C /review/out`
    You should see: each name as it is extracted, `README` and `readme` both (two files: a name
    is its bytes); skips as `tar: <name>: <why>`: the link; then
    `<n> files, <n> directories, <n> skipped: <size> from <size> in <time> (<n> KB/s, <n>
    files/s)` (#679). `dmesg | tail 1` shows the same counts as one log line, with the archive and
    the directory.
14. `cat /review/out/pkg/docs/a.txt`
    You should see: `hello`.
14a. `ls -l /review/out/pkg/docs`
    You should see: `a.txt` with the date it has on your computer (the archive's time,
    set as each file is closed, #557 and #681), not the time of the extraction.
15. The same `tar xvf` again.
    You should see: each file, `README` and `readme` both, skipped with `exists (-f replaces
    it)`. With `-f` added after the archive they are replaced (on this board `-f` means
    overwrite; the archive is always the word after the mode).
16. `tar xf /review/bad.tar -C /review/out`
    You should see: the entry skipped as `unsafe path`, then `0 files, 0 directories, 1 skipped:
    0 bytes in ...` with its time and rate.
16a. `mkdir /review/dmg`, then `tar xvf /review/dmg.tgz -C /review/dmg`
    You should see: every entry extracted (the damage is in the trailer, after the data), then
    `stopped: CRC error: the data is corrupt`: a gzipped archive is read to its trailer and the
    CRC checked even after tar's end marker (#557). What was extracted stays (`ls /review/dmg/pkg`).
17. `tar czvf /review/back.tgz -C /review/out pkg`
    You should see: each name as it is added, one per line, stored as `pkg/...` (relative to
    `-C`; directories end in `/`), then `/review/back.tgz: <n> files, <n> directories, 0 skipped:
    <size> read in <time> (<n> KB/s, <n> files/s), <bytes> bytes made`.
18. `tar tf /review/back.tgz`
    You should see: the same tree, `pkg/` first.
19. The same `tar czf` again.
    You should see: `tar: /review/back.tgz: already exists (-f replaces it)`; with `-f` it is
    replaced.
20. `cd /review`, then `tar cf bad2.tar ../review` and `tar cf none.tar nothing-here`
    You should see: `tar: ../review: unsafe path`, then `tar: nothing to archive; bad2.tar not
    made`; and `tar: nothing-here: no such file or directory`, then `tar: nothing to archive;
    none.tar not made`. Neither leaves a `.tar` or `.part` behind (`ls`). (A `..` or missing
    path beside good ones is only skipped: the archive is made from the rest.)
21. **[host]** In `~/sos-review`: `sftp $B`, `get /review/back.tgz`, `bye`, then
    `tar tzvf back.tgz`
    You should see: the tree read by your computer's tar: files `-rw-r--r--`, directories
    `drwxr-xr-x`, owned by the uid of the user who made the archive (1000 and up; 0 for root),
    the card's dates.
22. `cat /review/back.tgz | tar t | head 3`, then `mkdir /review/p` and
   `cat /review/back.tgz | tar x -C /review/p`
   You should see: the first three entries; then the same summary as `tar xf` gives, and the
   files under `/review/p`.
23. `cat /review/back.tgz | tee /review/copy.tgz | tar t | head 1`, then
   `sha256sum /review/back.tgz /review/copy.tgz`
   You should see: one entry, then two equal hashes (the tee got the whole stream).
24. `tar c /review/p | gzip > /review/p.tgz`, `tar tf /review/p.tgz | wc`, and `tar c /review/p`
   You should see: a listing as long as the tree; the last refused (`an archive is not written
   to the terminal`).
25. `tar cv /review/p | gzip > /review/v.tgz`, then `tar tf /review/v.tgz | wc`
   You should see: each name on the terminal as it is added (with the archive going down the
   pipe, `v` sends the names to the terminal, not into the archive); then as many lines as
   there were names.
26. `cd /review`, then `cat SUMS | sha256sum -c --ignore-missing`
   You should see: `r.bin: OK` and the counts, as step 3 gave: the list came from the pipe, and
   its names are taken relative to the working directory.
27. `fetch https://nosuch.invalid/SUMS - | sha256sum -c`
   You should see: fetch's error, then `sha256sum: -: input failed: the list is incomplete`: a
   list cut short never reads as verified. (With a list on a server the board trusts,
   `fetch <url> - | sha256sum -c` checks the files it names in the working directory.)
28. `cat /review/r.bin | tee /review/t.bin | more`, then `q` at once.
   You should see: the pager closes, `writing the rest into the file; Ctrl-C stops`, and the
   prompt once the copy is done (a few seconds). `sha256sum /review/r.bin /review/t.bin` gives
   two equal hashes: `q` stopped the reading, not the file.
29. The same line again, `q`, then Ctrl-C while it is still writing.
   You should see: `/review/t.bin: incomplete, <n> bytes written (the line was stopped)`, and
   `ls -l /review` shows `t.bin` shorter than `r.bin`. (If the copy finished before your
   Ctrl-C, there is no note: try again quicker, or with a bigger file.)

## 13. Time

1. **[console]** `timectl`
   You should see: the UTC time and where it came from (RTC, NTS or SNTP), the RTC reading and
   battery state, the calibration, the drift line, the last sync, the server and periodic
   settings, and a local time line if a zone is set. The RTC line ends with the crystal load
   (#284), and the drift line names the calibration and load, for example:
   ```
   rtc:    2026-11-28 15:55:18 UTC; crystal load 12.5 pF
   drift:  rtc measured at the next sync (no cal, 12.5 pF)
   ```
   or a measured rate (`rtc +103+-35 ppm in 8 h ...`) once two syncs have run.
2. `health run rtc-drift`
   You should see: the check's result. Between syncs it is `SKIP  RTC set <n> min ago (or
   <n> h ago) (no cal, 12.5 pF): drift at the next sync`; after a sync that measured it, the
   measured rate (`RTC <rate>+-<error> ppm in <n> h`, PASS within the calibration's range, WARN
   with `try timectl cal ...` past it; dev-1 measured about -19 ppm). It only reads (so do
   `health`, `timectl` and `uptime history`).
3. `timectl sync`
   You should see: a sync over NTS within a few seconds; `timectl` then shows its correction and
   round trip. (A manual sync restarts the drift measurement from this sync; dev-1's readings
   are done, #275, so that costs nothing.)
4. `nts`
   You should see: cookies, the last key exchange and query.
5. `nts ke`, then `nts query`
   You should see: each step succeeds; neither sets the clock.
6. `timectl zone`
   You should see: the zone and its rule, or UTC, and the bundle's tzdata release.
7. `timectl zone list europe/ | more`
   You should see: the zones with their POSIX rules, paged. q quits.
8. `timectl zone madrid`
   You should see: refused, with `Europe/Madrid` offered.
9. `timectl zone Europe/Ma` and Tab twice.
   You should see: `Europe/Madrid`, `Europe/Malta`, `Europe/Mariehamn`.
10. If you change the zone here, note the old one and set it back after (`timectl zone <old>` or
   `timectl zone utc`).
11. `timectl auto`, `timectl server`, `timectl cal`
   You should see: each setting shown, unchanged (`timectl cal` is off on dev-1: at 12.5 pF its
   RTC runs within about 20 ppm, #275, and the user decided that needs no calibration). Don't
   change them here.

12. **Local time on screen (#672).** Note the zone first (`timectl zone`). On the console
   `timectl zone Europe/Madrid`, then: `ls -l /`, `tar tf` of any archive on the card, `wall hi` (seen
   in an SSH session), `uptime history`, `mail list <account>` if an account is set up, and
   `http get https://letsencrypt.org/ | head 1` (the `--- certificate: ... valid until` line
   comes after the body).
   You should see: every time in Madrid time and naming its zone (`14:03 CET`, or `CEST` in
   summer), in columns that line up; `timectl` still has its UTC line with `local:` under it, and
   its `rtc:` line and `log`'s rotation line still say `UTC`; the log files' lines still start
   with a UTC time ending in `Z` (`cat /sys/log/daemon.log | tail 2`). Over SFTP from a computer (`ls -l` in `sftp`) file
   times are unchanged. Then `timectl zone utc` (or the old zone back): the same commands at once
   say `UTC`.
13. **Trusting the clock (#488).** `timectl` after a boot that took the time from the RTC.
   You should see: `(from rtc, not verified since boot)`; after an NTS sync, `(from nts,
   authenticated)`. `uptime history` lists `nts verified (floor)` lines for NTS syncs.
14. **[console]** `timectl set 25x`, `timectl set 2101-01-01`, then `timectl set` over SSH.
   You should see: the first two refused (`not set: give the time as ...`, `not set: the time
   must be from this firmware's build to 2099-12-31`), the third refused with `needs root`. Don't
   set a real time here: `timectl set` makes the clock unverified until the next sync, and a
   value before the last verified time gives a warning. (With a time set, `timectl sync` puts it
   right.)
15. Boot check and relaxed retry: there is nothing to do on a healthy board (its RTC is
   right). After a boot whose RTC is before the last verified time, or long after it, the log
   has `time: the RTC's ... checking it with NTS` and `nts: getting the time from ... (checking
   the RTC)`; if the certificate dates are refused by such a clock, `nts: certificate dates
   refused with the clock unverified (...); retrying with dates unchecked`. Test builds can
   force it with `timectl rtc-set` (docs/time.md).

## 14. TLS, HTTPS and mail accounts

The steps need an approved roots file that holds ISRG Root X1 (letsencrypt.org) but not the roots of
example.com, github.com and www.python.org: on a board without one, `tls roots add letsencrypt.org`
first ([docs/tls.md](tls.md#a-new-board-has-no-roots)).

The steps with `mail` need a Pico Plus 2 W, or a Pico 2 W image built with `-DSOS_FEATURE_MAIL=ON`.

What TLS deliberately doesn't do (no revocation checking, any destination for AIA downloads and
redirects) and the minimum key sizes are recorded in
[docs/tls.md](tls.md#what-tls-checks-and-what-it-doesnt).

1. **[console]** `tls roots`
   You should see: a `roots:` line with the state of `/var/conf/tls/roots.pem`. What follows
   depends on whether the file is there:
   - no file: `roots:    /var/conf/tls/roots.pem none approved (no such file)`, then `nothing to
     approve: put a PEM bundle of root certificates there first (see 'man tls')`
   - file there, not approved: `'tls roots approve' on the console trusts the file`
   - approved: `approved, <n> certificate(s)`, then `pinned:` and the start of its hash
   - approved, then removed or edited: `missing: not used (no such file)` or `changed since
     approval: not used (SHA-256 differs; re-approve it on the console)`, then `pinned:`. TLS then trusts no server.
2. Only if step 1 said `nothing to approve`: `tls roots approve`
   You should see: `/var/conf/tls/roots.pem: no such file`, then the same `put a PEM bundle ...` line.
   Nothing is saved. Skip this step if the file is there: approving it changes the saved
   configuration.
3. `http head https://letsencrypt.org/`
   You should see: a 200 status and the headers.
4. `http get https://letsencrypt.org/ | head 5`
   You should see: the status line, then the first lines of the page.
5. `http get http://letsencrypt.org/`
   You should see: refused: `http` takes only https.
6. `fetch https://letsencrypt.org/ /review/le.html`
   You should see: `200 OK: ... bytes (... KB), text/html; charset=utf-8` (the status line,
   #677), then `saved /review/le.html: ... bytes`, the rate, and its `sha256:`. The page is too
   small for a progress line; step 6a has one.
6a. **[host]** Over SSH with a pty (`ssh $B`): `fetch https://ftp.gnu.org/gnu/bash/bash-5.2.tar.gz
   /review/b.tgz`. Then the same over `ssh -T $B` (type the line, then `exit`).
   You should see: with the pty, `200 OK: 10950833 bytes (10.4 MB), application/x-gzip`, then a
   progress line redrawn in place: `... of 10.4 MB (N%), N KB/s, N elapsed, about N left`,
   then the summary. With `-T`: the status line and the summary only, no progress line. During
   the pty run, type ssh's `~.` to drop the connection, log in again and run `attach d1`.
   You should see: the saved output has no progress text in it, and the progress line comes
   back after `attach` until the download ends.
   `rm /review/b.tgz` afterwards.
7. `fetch https://letsencrypt.org/ /review/le.html` again.
   You should see: refused because the file exists; `-f` replaces it.
7a. `fetch https://letsencrypt.org/ - | sha256sum`, then `sha256sum /review/le.html`
   You should see: `fetched ... bytes` and its `sha256:` (messages), then `<hex>  -`: the same
   hex three times (if the page didn't change between the two downloads).
7b. `cat /review/le.html | sha256sum`, and `fetch https://letsencrypt.org/ - | tee
   /review/le3.html | sha256sum`
   You should see: the same hex again, and `le3.html` the same size as `le.html`.
7c. `fetch https://nosuch.invalid/ - | sha256sum`
   You should see: fetch's error, then `sha256sum: -: input failed`; no hash.
7d. `fetch http://httpbin.org/status/204 /review/none.html`
   You should see: `http: not encrypted; check its hash`, the status line `fetch: HTTP/1.1 204
   No Content`, then `fetch: nothing saved`: only a `200` or `203` is a download (#514). `ls /review` shows
   neither `none.html` nor a `.part`.
7e. `echo x > /review/x.part`, then `fetch https://letsencrypt.org/ /review/x`.
   You should see: `fetch: /review/x.part: exists (move or remove it)`, and `cat /review/x.part`
   is still `x` (#556). `rm /review/x.part`.
8. `fetch http://letsencrypt.org/ /review/le2.html`
   You should see: `http: not encrypted; check its hash` and a redirect to https followed
   (`-> https://...`).
9. `fetch https://example.com/ /review/ex.html`
   You should see: fails at the handshake and names the issuer it couldn't verify (not one of
   the approved roots), then `fetch: to trust its root, run 'tls roots add example.com' on the
   console (man tls)`, unless dev-1 has an approved `/var/conf/tls/roots.pem` that covers
   it.
10. **[console]** `tls roots add letsencrypt.org`
   You should see: `connecting to letsencrypt.org:443`, then `letsencrypt.org already verifies
   with the roots this board trusts`. Nothing is added.
11. **[console]** `tls roots add github.com`
   You should see: the certificates github.com sent, then that the highest one is issued by
   `USERTrust ECC Certification Authority` but names no URL, and `nothing added`.
12. **[console]** `tls roots add www.python.org`
   You should see: the two certificates sent, `fetching GlobalSign from http://...`, `got
   GlobalSign`, `checking that www.python.org verifies with GlobalSign`, then the root's key,
   expiry and SHA-256 and the question. Type `no` (or press Enter).
   You should see: `not added`. `tls roots` shows the file as before.
13. **[console]** `tls roots add example.com:99999`
   You should see: refused: not a host name with an optional :port. Then `tls roots add
   www.python.org`, and Ctrl-C while it's connecting: `stopped; nothing added`.
14. **[console]** `tls roots add imap.gmail.com:993`
   You should see one of two things:
   - `imap.gmail.com already verifies with the roots this board trusts` (a session working on
     mail has added GTS Root R4): nothing added; skip to step 15.
   - the certificates sent, the proof, and GlobalSign Root CA offered, then `Also: GTS Root R4,
     the highest certificate imap.gmail.com sent, is a root of its own (SHA-256 ...), sent as
     issued by GlobalSign Root CA. To trust GTS Root R4 instead, answer no and run`, with the
     command `tls roots add imap.gmail.com:993 http://...` on the next line. Answer `no`.
     You should see: `not added`.
15. Only if step 14 offered the command: run `tls roots add imap.gmail.com:993
   http://i.pki.goog/r4.crt`.
   You should see: `fetching the certificate at http://i.pki.goog/r4.crt`, then `got GTS Root
   R4, a root: it issues WE2 (certificate 2 sent); the certificate(s) above that are left out`,
   the check that imap.gmail.com verifies with it, and the question. Answer `no`: `not added`.

16. `mail accounts`
   You should see: the mail accounts on the card, one per line (name, `server:port`, `user ...`,
   `from ...`, `keep 500`), and never a password; or `no accounts (mail add <name> on the console)`.
17. **[ssh]** `mail add review`
   You should see: `mail add: needs root: log in as root (ssh root@<host>) or use the serial
   console`.
18. **[console]** `mail add review`, then answer `IMAP server:` with `imap.gmail.com`, `Port
   [993]:`, `SMTP server [smtp.gmail.com]:`, `SMTP port [465]:` and `SMTP security, tls or starttls
   [tls]:` with Enter, `User name:` with `nobody@example.com`, and `From address [...]` and
   `Messages to keep per folder [500]:` with Enter.
   You should see: `The app password is sealed for this board and kept on the card.` and
   `App password:`. Press Ctrl-C.
   You should see: `mail add: cancelled`, and `mail accounts` as in step 16.
19. Only if step 16 listed an account: `mail check <name>`, then `mail folders <name>`.
   You should see: `mail: logging in to <server>:993 as <user>...`, then `mail: <name>: logged in
   to <server> as <user> and out again (<n> ms)`. A `login refused: ...` means the server turned
   the app password down (revoked, or IMAP off for the account). For `mail folders`: a line
   `<name> (<server>): <n> folder(s)`, then one line per folder with its messages and unseen
   counts (INBOX first on most servers), special folders marked `(sent)`, `(trash)` and so on,
   and `(holds only folders)` for a folder like Gmail's `[Gmail]`.
20. `mail frob` (a subcommand there isn't: `mail` alone opens the reader).
   You should see: the whole usage, 13 lines from `usage: mail | mail open ...` to the `mail send
   ... | mail sent ...` line, and the prompt on a line of its own (#650: it was cut after three
   lines, with the prompt on the cut line).

Steps 21-31 need an account (step 16) and talk to its servers. `<name>` is the account's name
and `<me>` its From address, both from `mail accounts`. Step 27 sends one message from the
account to itself; steps 30-31 delete it again. Only delete the message you sent.

21. `mail sync <name>`
   You should see: `mail: logging in to <server>:993 as <user>...`, then one line per folder,
   INBOX and the folder the server marks as sent mail: `<folder>: <n> new, <n> removed; <n>
   kept of <m> on the server`, with notes when they apply (`(<n> as header only: over 1 MB)`,
   `, <n> flag change(s) sent`, `, <n> moved to Trash`). The timing per message is a log line
   (`dmesg`), not printed. A first sync of a full folder takes minutes (500 messages per folder
   by default, up to 2000 as `mail add` was told); Ctrl-C stops it and the next sync goes on
   from there.
22. `mail list <name>`, then `mail list <name> | head 3`
   You should see: the messages on the card, newest first, numbered from 1: `N` for new, `F`
   flagged, `A` answered, the date in the board's zone, the sender, the subject (encoded words
   decoded). The second shows three lines: the list reads the card only, and pipes work on it.
23. `mail read <name> 1`
   You should see: the pager with Date, From, To, Cc and Subject decoded, then the text; an
   HTML-only message is marked `(HTML, shown as text)`; other parts (attachments) are listed at
   the end with part numbers, names, types and sizes. `q` leaves. The message loses its `N`
   in `mail list` (marked read at the next sync).
24. `mail read <name> 1 | head 5`, the same again, then `mail read -r <name> 1 | head 5`
   You should see: the first five decoded lines twice (the view's slot is given back each time,
   #530), then the stored header, undecoded.
25. Only if step 23 listed a part: `mail save <name> 1 <part>`
   You should see: `mail save: part <part>, <size>, written to /var/mail/<uid>/_saved/<name>/<file>`, the
   file named after the attachment made safe (no directories, none of the characters Windows and
   FAT names refuse, no hidden characters, #529). The same again numbers the new file (`-2`) rather
   than replacing it; `-f` replaces.
26. `mail flag <name> 1 flagged`, `mail list <name> | head 1`, `mail flag <name> 1 unflagged`,
   then `mail sync <name>`
   You should see: `F` on the line after the first flag, gone after the second; the INBOX line
   of the sync ends with `, <n> flag change(s) sent` (the read mark of step 23 and these two).
27. `mail compose <name>`
   You should see: the editor on a new draft (`/var/mail/<uid>/_drafts/<name>/draft-1`) with `To:`,
   `Cc:`, `Bcc:`, `Subject:` lines and an empty line. Fill `To: <me>` and `Subject: review
   <today>`, type a line of text below the empty line, Ctrl-S, Ctrl-Q. Then `mail drafts <name>`.
   You should see: the draft with its size, first recipient and subject.
28. `mail send <name> draft-1`
   You should see: `mail send: connecting to <smtp>:465...`, then everything that goes out
   (From, To, Subject, the size, the server, the text's first lines) and a `yes` question; type
   `yes`. Then `mail send: sent to 1 recipient (<n> ms); the server says: ...`, and `mail drafts
   <name>` lists nothing. (Anything but `yes`: `mail send: not sent`, draft kept.) A send needs
   the clock set (section 13).
29. `mail sync <name>`, then `mail list <name> | head 2`
   You should see: your message in INBOX (Gmail delivers to self within seconds) as the newest
   line, from `<me>` with the subject of step 27.
30. `mail reply <name> 1`
   You should see: the editor on a draft answering it: `To: <me>`, `Subject: Re: review ...`, the
   text quoted with `> ` under an `On <date>, <name> wrote:` line. Ctrl-Q without saving sends
   nothing; the draft stays: `mail drafts <name>` lists `draft-2`, and `rm
   /var/mail/<uid>/_drafts/<name>/draft-2` removes it.
31. Clean up: `mail delete <name> 1` (your own message, step 29), then `mail sync <name>`; then
   `mail list <name> "<sent folder>"` (as `mail folders` names it; `"[Gmail]/Sent Mail"` on
   Gmail, quoted for the space), `mail delete <name> <its number> "<sent folder>"`, `mail sync
   <name>`.
   You should see: each message gone from its list at once, and the folder's line of each sync
   ending with `, 1 moved to Trash`: on the server they go to the Trash folder.
32. `mail accounts`
   You should see: the account's line ends with who keeps the copy of sent mail: the server for
   a Gmail account, the board (append) for others. `mail sent <name> server|append` changes it,
   as root only. Don't.

Not covered: answering `yes` to `tls roots add`, and approving a bundle with `tls roots
approve`. Both change the saved configuration; follow [docs/tls.md](tls.md#trusted-root-certificates)
if you want to review them, and `tls roots forget` afterwards if you don't want to keep them.

## 15. Lua

1. **[console]** `lua -e 'print(1 + 1)'`
   You should see: `2`.
2. `lua`, then type `2^10`, `x = 5`, `x * 2`, `string.fo` and Tab, then `exit`.
   You should see: `1024.0`, `10`, Tab completing `string.format`, and the shell prompt.
   Then `lua` again, `y = 7`, `y + 1`, then Up twice and Enter; then Ctrl-R, type `+ 1`, Enter;
   then `exit` and Up.
   You should see: Up recalls `y + 1` and then `y = 7` (Enter prints nothing new); Ctrl-R finds
   `y + 1` and prints `8`; after `exit`, Up at `alice@sos>` offers `lua`, never a Lua line.
3. Make a module and a script:
   ```
   mkdir /var
   mkdir /var/lua
   mkdir /var/lua/lib
   echo 'return { hello = function(w) return "hello, " .. w end }' > /var/lua/lib/greet.lua
   echo 'print(require("greet").hello("pico"))' > /review/g.lua
   lua /review/g.lua
   ```
   You should see: `hello, pico`. (Skip each `mkdir` whose directory exists; remove
   `/var/lua/lib/greet.lua` at the end.)
4. `lua -e 'print(sos.hash("sha256", "abc"))'`
   You should see: `ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad`.
5. `lua -e 'print(sos.json.encode({a=1, b={true, false}}))'`
   You should see: JSON for that table (key order may differ).
6. `lua -e 'local r = sos.http.get("https://letsencrypt.org/") print(r.status, #r.body)'`
   You should see: `200` and the body's size.
7. `lua -e 'local r = sos.http.get("https://letsencrypt.org/docs") print(r.status, r.redirects)'`
   You should see: `301` and `0`, tab-separated: without the `redirects` option a script gets
   the redirect itself.
8. `lua -e 'local r = sos.http.get("https://letsencrypt.org/docs", {redirects = 5}) print(r.status, r.redirects, r.url)'`
   You should see, tab-separated: `200`, the number of hops (1 or 2: that depends on how the
   site redirects that day, not on SOS) and `https://letsencrypt.org/docs/`, where they led.
9. `lua -e 'print(sos.http.get("https://github.com/"))'`
   You should see, tab-separated: `nil` and `TLS handshake: the server's certificate isn't
   signed by a root this firmware trusts (-188)`, whole, not cut short (#288). (The issuer's
   name is `fetch`'s addition, section 14, not `sos.http`'s.)
10. `lua -e 'print(sos.hashfile("/review/r.bin"))'`
   You should see: the same SHA-256 as section 11 gave for `r.bin`, after a few seconds
   (`sos.hashfile` always hashes in software, about 20 s for 10 MB; the SHA-256 hardware isn't
   given to Lua).
   `lua -e 'print(sos.hashfile("/review/r.bin", "sha512"))'` gives the file's SHA-512.
11. `lua -e 'print(os.date("!%Y-%m-%d %H:%M:%S"), os.date("%H:%M %Z"))'`
   You should see: UTC now, and local time in the board's zone.
12. `echo 'sos.every(2, function() sos.log("tick") end)' > /review/tick.lua`, then
   `lua -b /review/tick.lua`, then `core1`.
   You should see: the script listed as running in the background.
13. Wait 5 s, then `dmesg -f user | tail 3`.
   You should see: `tick` lines tagged with the script's path.
14. **[ssh]** `core1 stop`; then **[console]** `core1`.
   You should see: stopped from another shell; nothing running, and its end in the log.
15. `lua -e 'while true do end'`, then Ctrl-C.
   You should see: the script stops; the console stayed responsive meanwhile.
15a. **[console]** `echo 'while true do end' > /review/busy.lua`, `lua -b /review/busy.lua`,
   wait a minute, then `load` and `health run load`; then `core1 stop` and, after another minute,
   `load`.
   You should see: `core 1:` climbing to about 60 % in the first column after a minute (the
   1-minute average answers a step in about 60 s; dev-1 showed 66 % at 65 s) with `(lua running)`,
   core 0 unchanged; the health row `load  PASS  <when>  core 0 N %, core 1 N %, pass max N ms`
   (a WARN only over 80 % on core 0; `health run` is root only, `health` over SSH shows the
   row updated within a minute); after the stop, core 1 falling back toward 0 (#655).
15b. Right after 15a's `core1 stop`: `mem`; then wait 35 s and `mem` again.
   You should see: first `lua` at about 32 KB (32772: the stack plus the allocator's tag) with the line `lua:   N peak of 32768 bytes of core 1
   stack (last script)`; after the wait `lua` at 0 and the same line ending `(last script, parked:
   the stack is given back)`: core 1 is parked 30 s after the last script and its stack returns
   to the heap (#657). `lua -e 'print(1)'` then runs as before (the core is launched again).
16. `echo 'local n = 0 for l in sos.stdin.lines() do n = n + 1 end print(n)' > /review/n.lua`,
   then `dmesg | lua /review/n.lua` and `dmesg | wc`
   You should see: the script prints the same number of lines as `wc` counts (give or take a
   log line written between the two).
17. `lua -e 'print(sos.stdin.read())'`, then `dmesg | lua`
   You should see: `nil` (no pipe, nothing to read); then `lua: the prompt doesn't read a
   pipe; use lua <file> or lua -e <code>`.
18. `fetch https://nosuch.invalid/ - | lua -e 'print(sos.stdin.read())'`
   You should see: fetch's error, then `nil` and `input failed`, tab-separated (the command
   before failed partway).
19. `ls /var/lua/autorun.lua`
   You should see: whether dev-1 has an autorun script. Don't add one: it runs at every boot,
   for every session that uses dev-1.
20. `lua -e 'print(load("\27Lua", nil, "b")) print(load("\27Lua")) print(load("return 1")(), string.dump)'`
   You should see, tab-separated on three lines: `nil` and `only text chunks can be loaded (mode
   is 'b')`; `nil` and `attempt to load a binary chunk (mode is 't')`; `1` and `nil`. Scripts
   load source only, never bytecode (#476).
21. `echo 'print(arg[0], #arg, ...) if arg[1] == "wait" then sos.sleep(60000) end' > /review/a.lua`,
   then `lua /review/a.lua one 'two words' 3`.
   You should see, tab-separated: `/review/a.lua`, `3`, `one`, `two words`, `3`: the words after
   the file are the script's (#1135).
   Then `lua -b /review/a.lua wait 'two words' 0123456789 0123456789 0123456789 0123456789 0123456789`,
   `core1`, `core1 stop`, and `lua -x /review/a.lua`.
   You should see: `core1` lists `/review/a.lua wait two words 0123456789 ...` with the words
   cut after 60 characters and `...`; the last command prints the usage (an unknown option
   isn't run as a file).
22. `echo 'return { where = "beside" }' > /review/side.lua`, then
   `echo 'print(require("side").where)' > /review/main.lua`, then `cd /` and
   `lua /review/main.lua`.
   You should see: `beside`: a script finds the modules in its own directory wherever it is
   started from (#1141).
23. `echo 'local n = sos.input("name? ") print("hello", n, sos.input("more? "))' > /review/ask.lua`,
   then `lua /review/ask.lua`, answer `pico`, then Ctrl-D at the second question.
   You should see: `name? ` as the prompt, then `more? `, then `hello`, `pico` and `nil`,
   tab-separated, and Up at `alice@sos>` afterwards offers the `lua` line, not `pico` (#1138).
   Then `lua /review/ask.lua` and Ctrl-C at the first question: the shell prompt comes back and
   `core1` says nothing is running on core 1. Then `lua /review/ask.lua` on the **[console]** and,
   type `ls` without Enter; while it waits, **[ssh]** `core1` and `core1 stop`.
   You should see: `waiting for an answer`; then on the console `lua: the script was stopped
   ('core1 stop')` and an empty shell prompt: the half-typed `ls` went with the question.
24. `lua -b /review/ask.lua`, then `dmesg -f user | tail 3`; then `lua /review/ask.lua | grep hello`.
   You should see: both run to the end without waiting: `hello`, `nil`, `nil` and `nobody to
   ask: ...` with the reason (in the log for the first): a script with nobody to ask gets
   `nil` and why at once.
25. **[ssh]** `lua /review/ask.lua` and, at `name? `, drop the connection (Enter, then `~.`).
   Log in again, then `core1`, `attach`, and `attach d1`; answer `pico`, then Ctrl-D.
   You should see: the greeting lists the detached shell; `core1` says `waiting for an
   answer`; `attach` lists `d1` with `lua /review/ask.lua` and `question open`; `attach d1`
   shows `name? ` again, and the answers end the script as in step 23. (An SSH connection that
   drops doesn't stop a script that waits for an answer; `core1 stop` does, and so does the
   detached shell's release after 30 minutes.)
26. `lua -e 'local a = {{4, 1, 1}, {1, 4, 1}, {1, 1, 4}} local b = {1, 2, 3} sos.la.solve(a, 3, sos.la.lu(a, 3), b) local f = sos.la.floats(2) f[1] = 0.1 print(string.format("%.6f %.6f %.6f", b[1], b[2], b[3]), #f, f[1] == 0.1, f[1] - 0.1 < 1e-8, f[3])'`
   You should see: `0.000000 0.333333 0.666667` (the solution of the 3 by 3 system), then `2`,
   `false` (0.1 rounded to single precision isn't the double 0.1), `true` and `nil`.
27. `lua -e 'local d = {} sos.la.mv(d, {{1, 2}, {3, 4}}, {5, 6}, 1, 2, 2) print(d[1], d[2])'`
   You should see: `17.0` and `39.0`, the matrix times the vector (1·5 + 2·6, 3·5 + 4·6).
28. **[ssh]** `echo 'local s <close> = sos.screen.open() local n = 0 while true do local r, c = s:size() s:row(1, {{" keys ", "reverse"}, " " .. r .. "x" .. c}) s:row(3, {"n = ", {tostring(n), "bold red"}}) local k = s:key() if k == "q" then break end s:row(5, "last: " .. k) n = n + 1 end' > /review/scr.lua`,
   then `lua /review/scr.lua`; type `a`, Up, `é`, resize the window, then `q`.
   You should see: the whole terminal taken, ` keys ` in reverse video with the size beside it,
   `n = ` counting in bold red, `last: up` for Up and `last: é` for `é`; a resize shows
   `last: resize` and the new size. `q` gives back the shell's screen as it was, with the prompt.
   Then `lua /review/scr.lua` and Ctrl-C: `^C` and the prompt, and `core1` says nothing is
   running on core 1. Then `lua /review/scr.lua | grep x`: `lua: /review/scr.lua:1: attempt to index a nil
   value (local 's')` (no screen in a pipe: `open` returned nil and why).
29. **[host]** `echo "lua -e 'print(sos.input(\"name? \"))'" | ssh -T $B`, then
   `echo "lua -e 'while true do sos.input(\"again? \") end'" | ssh -T $B`, then
   `printf 'lua\nprint(1)\n' | ssh -T $B`, and after each `echo 'core1' | ssh -T $B`.
   You should see: `nil`; then `lua: the script was stopped (it asked again after the input
   ended)`; then `1`. `core1` says nothing is running on core 1 each time, and `attach` lists no
   detached shell: the end of piped input answers an open question (#1155).

## 16. SD card

1. **[console]** `sd` (`sd info` is the same)
   You should see: card size, file system, encrypted or not, SPI clock.
2. `clocks`
   You should see: every clock, the card's in the `sd` line, none over its limit. Don't change it.
3. `sd test 1024`
   You should see: write and read rates (about 1 MB/s on an encrypted card); everything else
   waits meanwhile. The test file is removed.
4. `sd`, then `du -s -b /review`, timed; meanwhile, in an **[ssh]** shell, `load`.
   You should see: one line, `/review (<m> files, <n> directories)`, with the files' bytes and
   the space used on the card; the space used is far more than the bytes when the files are
   small (a block each). `load`'s longest pass well under the watchdog's 8 s. Note `sd`'s free
   space and du's second figure for the next step.
5. Clean up: `rm -r /review` (§8 step 17), timed; meanwhile, in an **[ssh]** shell, `load` and
   a few typed lines.
   You should see: `rm: /review: <n> directories, <m> files deleted` (a few thousand files take
   a while), `load`'s longest
   pass well under the watchdog's 8 s, and the SSH shell echoing throughout. Ctrl-C stops it
   with the count so far; run it again to finish. Then `sd`: the free space has grown by du's
   second figure from step 4 (to within a block or two of /review's own entry).
6. `sd unmount`, then `sd check`
   You should see: `checking the card's file system; nothing is written`, a progress line, then
   `light check: no damage found; <n> inodes in use checked, ...` and `the card stays unmounted:
   'sd mount' mounts it again`.
7. `ls /`, then `sd`
   You should see: `ls` refused with `the card was unmounted by 'sd unmount': 'sd mount' as
   root mounts it again`, and `sd` saying `card:   unmounted by hand ('sd mount'
   mounts it again)`. Nothing in `dmesg` says `sd: mounted`.
8. `sd mount`, then `sd check`, then `ls /`
   You should see: the card's information (as `sd` shows it), then `sd check: ext4, mounted
   clean` and `sd check: writable`, then the listing.

## 17. Setup on a configured board

`setup` is how a new board gets its console password, Wi-Fi network and SSH key. On a board
that already has them it asks only for the network and a key, and Enter keeps what's saved.
Finishing it still writes a new configuration record, even when nothing changed, so on dev-1
(whose configuration sectors the slot rules keep untouched) stop at step 5. The full first-time setup, from an empty configuration, is in
[section 21](#21-disruptive-steps-optional).

1. **[ssh]** `setup`, then **[root]** `setup`
   You should see: both refused as console only (`setup: only on the serial console (not over
   SSH, root or not)`).
2. **[console]** `setup`
   You should see: `SOS setup. Press Enter to keep the value in brackets, Ctrl-C to cancel.`
   It doesn't ask for a console password (one is set), and asks
   `Wi-Fi network (SSID) [<saved network>]: `.
3. Press Tab twice.
   You should see: the networks around, strongest first, with their signal. Clear what Tab
   typed, if anything, so the line is empty.
4. Press Enter on the empty line.
   You should see: no password question (the saved network is kept), then `Trusted keys: <n>.`
   and a `Public key: ` question.
5. Press Ctrl-C.
   You should see: `setup cancelled; nothing changed`.
6. **Spare board only, not dev-1** (it writes the configuration sectors): `setup` again,
   Enter at the network, Enter at the key.
   You should see: `saved:` and the configuration, as `config` shows it. Wi-Fi doesn't
   reconnect (the network didn't change) and your SSH session stays up. Then
   `dmesg -f auth | tail 3` shows `config: setup completed`.

## 18. Provisioning from a file (build only)

The other way to set a board up is a provisioning file written on this machine and loaded over
USB ([docs/configuration.md](configuration.md#provisioning)). Loading one replaces the board's
whole configuration, so here you only build and check the image.

1. **[host]** In the repository, on current main: `cp provision.conf.example ~/sos-review/p.conf`,
   and fill in `wifi_ssid`, `hostname`, `ssh_key` (`root` and your public key's line, as
   `ssh_key = root ssh-ed25519 AAAA...`) and a `console_password`.
   Add `tz = Europe/Madrid`.
2. **[host]** `tools/provision.sh -n ~/sos-review/p.conf`
   You should see: the record built and checked, and nothing written to a board. A
   5-character `console_password` is refused.
3. **[host]** `rm ~/sos-review/p.conf` (it holds a password in the clear).

## 19. Security state (read only)

Each command here only reads.

| # | Type | You should see |
|---|---|---|
| 1 | `config` | the saved configuration: hostname, networks (no passwords), the number of trusted keys, time and log settings (the glitch setting is `glitch`'s, row 5) |
| 2 | `key list` | the trusted SSH keys, numbered, with their comments |
| 3 | `rootsecret` | `in OTP`, with whether its page is locked for this boot |
| 4 | `bootkey` | the firmware's key hash, the boot key slots, secure boot on, and `MATCH` |
| 5 | `glitch` | armed at sensitivity 3, the number of detector resets since power-on, and the last one's details if any |
| 6 | `health \| grep config` | `config` `PASS`, with `rev <n> sealed, in use (A)` (or `(B)`), then `B rev <m> sealed` or `B empty` for the other slot. A `WARN` or `FAIL` names what the other slot holds |
| 7 | `health state-dump \| grep config` (images built with `SOS_TEST_COMMANDS` only; skip otherwise) | one `config slot A:` and one `config slot B:` line, each with its kind (`sealed`, `empty`, ...), then `format 3 sealed`, `length`, `seq`, `schema <s>/<min>` (the schema it follows and the oldest one that may read it: `12/11` on main at the time of writing), the `writer` (the commit that saved it) and `saved` (UTC seconds); then `config in use: slot A` or `slot B`, the one with the higher `seq` |
| 8 | `verify <a sos.bin on the card>` | its version and board, `hash: verified`, whose signature it has, and what `update install` would do (left out in a build without it) |

If `glitch` shows a detector reset you didn't cause, note it: issue #100 tracks them.

## 20. Build features

Three parts of SOS can be left out of the image at build time: Lua, mail and the directory
tables, each a plain CMake option `SOS_FEATURE_<NAME>`, `ON` (the default) or `OFF`
([docs/building.md](building.md#build-features)). Everything else is always built. This section
builds images on this machine, then flashes a reduced one to the board and puts main back.
Flashing leaves the configuration alone, so Wi-Fi, keys and the password are the same
afterwards.

Run the **[host]** steps from the repository root, on current main, in the terminal where
`SOS_FLASH_SERIAL` is set:

```sh
export SOS_FLASH_SERIAL=F94525FD61D9A1CC
```

1. **[host]** `just features`
   You should see: `cache ok: unknown boards and carriers, and MAIL or HTTPD with none, are
   refused`, 21 combinations built into `build-features/<name>`, no warnings, and their sizes
   (2026-12-23): about 2.08 MB of code for the full image, 1.86 MB without Lua. It takes a while.
2. **[host]** The reduced image, everything off that can be:
   `tools/build-dir.sh build-reduced && cmake --preset debug -B build-reduced
   -DSOS_FEATURE_LUA=OFF -DSOS_FEATURE_MAIL=OFF -DSOS_FEATURE_HTTPD=OFF
   -DSOS_FEATURE_WIREGUARD=OFF -DSOS_FEATURE_IRC=OFF &&
   cmake --build build-reduced`, then
   `just flash-check build-reduced`
   You should see: the image built and signed with the dev key (`e2f7...0d51`). If it says
   not signed, **stop**: dev-1 boots only dev-key-signed images, and `local.cmake` is missing.
3. **[host]** Check nobody else holds the board's port:
   `fuser /dev/serial/by-id/*F94525FD61D9A1CC*` should print nothing besides your own picocom
   (quit picocom first to be sure). If another session is mid-slot, wait for its release
   (`tools/board/lock.sh status`).
   Then `just flash build-reduced $SOS_FLASH_SERIAL`, answer `y`.
   You should see: the board flashed and restarted. Reopen picocom and log in.
4. **[console]** `version`
   You should see: `features: none (off: LUA MAIL HTTPD WIREGUARD IRC NATIVE PYTHON AP)`.
5. `lua`, `mail`, `httpd`, `wg`, `irc`
   You should see: each answers `<command>: unknown command (try 'help')`.
6. `ls /`, `dmesg | more` (then `q`), `sd unmount`, `sd mount`, `sd check`, `net`
   You should see: the card's files, the pager, the card mounted again, `sd check`'s report of
   the mount (`sd check: ext4, mounted clean`, `sd check: writable`), and Wi-Fi connected: the
   file commands, the pager, `sd check` and the network are in every image.
7. **[host]** Put main back: `cmake --preset debug && cmake --build --preset debug`, then
   `just flash debug $SOS_FLASH_SERIAL`, and `rm -rf build-reduced`.
   You should see: after login, `version` shows
   `features: LUA HTTPD WIREGUARD IRC (off: MAIL NATIVE PYTHON AP)` (on a Pico 2 W, MAIL, NATIVE and PYTHON are off by default); `ssh $B` logs in.

## 21. Disruptive steps (optional)

These restart the board, erase data or change its identity. Do only the ones you mean to, one
at a time, and on dev-1 only while you hold its slot.

- **Restart and reset reporting** (safe on dev-1):
  1. `reboot`. You should see: the console drops; picocom back, log in; `uptime` shows a
     requested restart.
  2. `crash fault`. You should see: the board resets at once; after login, the boot log and
     `uptime` show `hard fault on core 0 at 0x...` with the addresses, and `health` shows the
     `resets` check as WARN.
  3. `crash hang`. You should see: nothing for about 8 s, then a watchdog reset; `uptime`
     shows `(last reset: watchdog timeout)`.
  4. Don't run three crashes in a row within three minutes of each other: that counts as a
     boot loop (and `/var/lua/autorun.lua` is skipped after each).
- **Glitch detector:** `glitch trig` resets the board through the detector (it is armed).
  You should see: after login, `glitch` counts one more reset and names the detector. Note on
  issue #100 that this one was forced.
- **Format the card: Stop and ask first.** `sd format` erases everything on dev-1's card
  (log files, man pages, the time zone bundle) and shows a new recovery key once.
- **First-time setup: on a spare board, not dev-1.** It starts from an empty configuration,
  and getting there (`config reset`, provisioning, or erasing the configuration over USB) makes
  the board a new owner: a new SSH host key, the console password and Wi-Fi gone, and the
  cards it encrypted locked for good (readable only with the key shown when each was
  formatted). On dev-1 that means its card and its current setup; do it there only with a
  way back planned (its card copied off and its setup noted). On a spare board flashed with
  main:
  1. **[console]** `config reset` (skip on a board that has never been set up).
     You should see: a warning that the encrypted cards will be locked, and a `yes` question.
  2. Press Enter on the console.
     You should see: no password question; the board goes straight into `setup`, starting with
     `This board has no console password yet.` and `New console password`.
  3. Type a 7-character password, then an 8-character one twice.
     You should see: the short one refused; the second accepted (not echoed).
  4. At the network question, Tab twice, pick your network, then its password.
  5. At `Public key:`, paste one line of your `~/.ssh/id_ed25519.pub`.
     You should see: `saved:` and the configuration. Shortly after, the log shows
     `wifi: connected, ip ...` and `sshd: listening on port 22 ... host key ssh-ed25519
     SHA256:...`.
  6. **[host]** `ssh <its address>`.
     You should see: if you logged in to this board before, your client warns that the host key
     changed (it is a new owner). Check the fingerprint against the log line, then
     `ssh-keygen -R <its address>` and log in.
  7. **[console]** `sd`
     You should see: a card it encrypted before is refused as locked; `sd format` makes it
     usable again (and erases it).
  8. `logout`, then press Enter.
     You should see: the console asks for the new password.
  9. To provision the same board from a file instead, make the file again as in section 18,
     then `tools/provision.sh -s <serial> ~/sos-review/p.conf`, and remove the file after. You should see: the board reboots into BOOTSEL
     and back, `provision.sh` warns the encrypted cards are locked, and after login `config`
     shows the file's settings, including the time zone.
- **Never** run `rootsecret forget` or any `picotool otp` command during this review.

## When you finish

- [ ] `/review` removed (section 16), `~/sos-review` on this machine removed, the time zone back as it was, `/var/lua/lib/greet.lua` removed
  if you made it.
- [ ] The board is on the full main image (section 20 step 11 if you did section 20) and logged
  out (`logout` on the console).
- [ ] Release the slot: `tools/board/lock.sh release --who "<your name>"`.

## Notes

| Section.step | What you saw | Issue? |
|---|---|---|
| | | |
