# `&&`, `||`, `;` and `2>`: design note

Status (2026-12-30): **approved; steps 1 to 3 are built**: `;`, `&&` and `||` work everywhere a line does. A line
with `2>` is still refused and nothing of it runs (`words_unsupported()`, [shell-quoting.md](shell-quoting.md)). §7 has the decisions.

## 1. What a line does

"Same" means that SOS does what the Linux column says. The Linux column was tried with bash on a PC.

| Line | Linux | SOS as proposed |
|---|---|---|
| `a && b` | `b` runs if `a` succeeded | same |
| `a \|\| b` | `b` runs if `a` failed | same |
| `a; b` and `a;` | `b` runs either way; a last `;` is fine | same |
| `a && b \|\| c`, `a \|\| b && c` | from left to right, both of equal rank: `true \|\| echo a && echo b` prints `b` | same |
| `a \| b && c` | the pipe is one part; its status is that of `b` | same (decision 1) |
| `a && b &` | the whole of it goes to the background, as one job | same |
| `a; b &` | `a` runs in front, only `b` in the background | same: `&` takes the last `&&`/`\|\|` chain before it |
| `a & b` | `a` in the background, `b` in front | refused, as today: `&` stays the line's last word |
| `nosuch && b` | "not found", `b` doesn't run | same |
| `nosuch \|\| b`, `nosuch; b` | "not found", and `b` runs | `b` doesn't run (decision 7) |
| `a &&`, `&& a`, `; a`, `a ;; b` | a syntax error, and nothing runs. (At a prompt, `a &&` asks for more.) | refused, and nothing runs; `a &&` too, as a line can't go on in a second one |
| `mkdir q && cd q && pwd` | each part sees what the one before did | same |
| `touch z1 && echo z*` | prints `z1`: names are looked up as each part starts | same, `~` too |
| Ctrl-C during `a; b` | at a prompt, the whole line ends | same |
| Ctrl-Z during `a && b` | `a` is stopped and `b` never runs | same |
| Ctrl-Z during `a; b` or `a \|\| b` | `a` is stopped and `b` runs at once | `b` never runs (decision 5) |
| `a && b &`, then `fg` and Ctrl-Z | the list is stopped as a whole, and goes on with `b` later | same |
| `exit; b` | the shell ends, `b` doesn't run | same, `logout` too |
| `a # b; c` | a `#` that starts a word begins a comment: only `a` runs | same (today `#` is an ordinary character at the prompt) |
| `a 2> f`, `2>> f` | the messages of `a` go to `f` | same |
| `a 2>/dev/null`, `a >/dev/null` | nothing is shown or kept | same |
| `a > f 2>&1`, `a 2>&1 \| b` | both go to `f`, or to `b` | same |
| `a 2>&1 > f` | messages to the screen, output to `f`: from left to right | same |
| `echo 2 > f`, `echo a2>f` | the `2` is text, as it isn't right before the `>` or isn't a word of its own | same |
| `echo a 2> /nosuch/f && b` | says why, `a` doesn't run, `b` doesn't either | same |
| `a > /full/f && b` | the file is opened first: `a` doesn't run if that fails | same |
| `a \| head -1 && b` | `b` runs: `head` had enough, and `a` was ended for it | same |
| `echo $?` | the last status | the same: 0, 1, 2 or 127 (decision 4) |
| `(a; b)`, `{ a; b; }`, `! a`, `a \|& b`, `<`, `if`, `for`, `$(a)`, `[ -f x ]` | work | left out: a line that has one is refused whole |
| `$x`, backquotes | replaced | left out: ordinary characters, as today |

**Why some lines are refused.** Cut at its `;`, `a || { echo no; rm f; }` would be the parts `a`,
`{ echo no`, `rm f` and `}`, and `rm f` would run even when `a` went well. `! grep x f || rm f` would always run
`rm f`, as `!` is an unknown command. So a part that starts with `(`, `{`, `}`, `!` or a word such as `if`,
`for`, `while`, `test` or `[` refuses the whole line, and so does a `(` or `)` outside quotes. This changes lines without
an operator too: `echo done (ok)` works today, and will need quotes as it does on Linux.

## 2. When has a command failed?

Commands already tell the shell: `shell_job_failed()`. It is what `time` prints, what stops a script, and
what makes a background job's notice say "failed". There is no number, only yes or no. With `&&` this
becomes something people rely on, so the commands that don't tell have to be repaired first:

- `ping` when nobody answered: succeeds today, fails on Linux.
- `grep` when no line matched: succeeds today, fails on Linux. `grep x f && ...` is the usual reason to
  write `&&` at all. In a script this will newly stop a line such as `dmesg | grep x` (decision 2).
- **A `>`, `>>` or `tee` file that can't be written to its end** (a full card): SOS says so, but the command
  counts as successful. `cat a b > all && rm a b` would delete both and leave half a copy. This one comes first.
- `grep` takes any word for the text to look for, an option it doesn't have too: `grep -q x f || rm f` would look
  for `-q`, find nothing and delete `f`. It gets `-q`, and refuses options it doesn't know.
- A line that couldn't start (an unknown command, a pattern that has to match exactly one file and doesn't)
  counts as failed in a script but not at the prompt.
- `tar`, `sha256sum` and `scp` were being repaired on 2026-12-30.
- Each of the others needs a look, command by command. A first search for errors printed without
  marking the command as failed finds candidates in `cron`, `cp`-like jobs' summaries, `man`, `httpd`, `wg` and `kill`. Most of them
  will turn out to be right. This list is a step of its own (§6), with a host test that goes over the command tables
  and checks each usage error.

Some things only start, and finish later: `wifi connect` succeeds when it has begun. `wifi connect && fetch ...`
would run `fetch` too early. That is said in the page, not changed here.

A command that is told to stop (Ctrl-C, `kill`) and one that loses its input have failed. One that is ended
because the reader behind it has enough (`tar cf - d | head -c 100`) hasn't, whatever it says while it ends.

**A question answered "no" is a failure**: `sd format && cp ...` stops there. That goes for every question a
command asks before it acts, and for an empty password at `sudo`. Ctrl-C at any question ends the whole line, which
the shell sees to and not each command. A program or script that is
killed while it waits for a line has failed, as one killed while it runs: `python check.py && rm -r data` stops there.

**A refusal for want of rights is a failure** and not wrong usage: after `||` the next part runs.

**A status for each command.** Today the shell only knows that something in the line failed. Decisions 1 and 2 need more: the last
command's own result, and a status for the filters (`grep`, `head`, `wc`, `tee`). Step 2 added both (`job.status`: 0, 1, 2 for a line typed wrong, 127 for an unknown command).

## 3. How it runs

**The split.** `words_split()` gets the new operators as kinds of their own. The whole line is checked first
(an operator with nothing beside it, a bad `>`), and nothing runs if it is wrong. The text of each part is
split, looked up and checked for rights **when the part starts**, as sh does it.

**At the prompt** the parts run one after another as lines typed in a row do, without a prompt between them.
They count as lines for what one pass of the main loop may run, a part waits for a slow client's output as a typed line does,
and Ctrl-C is read between two parts. So a question (`pkg update && pkg install x`) and a full-screen program (`make && edit log`) work in any
part. The history has the line as typed; `jobs`, `ps` and the notice of
a stopped job name the part that runs, as the rest never goes with it. `fg` works only as a line's last part, as it takes the
place of the line that runs.

What is typed while the line runs is kept for after it. When a later part asks a question, what was typed
before the question is dropped, as `sudo` does today: a `y` typed during `a` never answers the question of `b`.

**Elsewhere** the list is one job, built in three places: scripts, cron, `make` and `pkg build` share the code
that runs a script's line, and the background and `watch` run the list as one job on top of it (`list_job_step()`). In a script, cron,
`watch` and `make` a question or a full-screen program ends the line, as today. Each part starts with no failure noted, so
`false || true &` ends as done and not as failed.

**A question in a background list** waits for `fg`, as that of a command alone does, and the list goes on after the answer. The
job keeps the part, its words and the rest of the line, and puts a question of its own in the part's place (`list_answer()`),
so that for everything else it is a job that asked as it ended. The answer goes to the part in the
part's context, with the rights the question was asked with, and the next part starts with its own: after
`sudo a && b &` the answer to a's question acts as root, however late it comes, and b is the user's. Ctrl-C, `kill`, a
logout and another shell's take-over end the whole line. When the connection goes, a question of root's ends with
its line (sudo.md §5.3), and the user's own waits. If the program that asked is killed, its part has failed: `|| c` runs. A full-screen
program still ends such a list.

- A script stops at the first failure (decision 3). That holds inside a list too: a part that fails before a `;`
  stops it. If not, `cd /nosuch; rm *` would delete in the wrong directory. `||` allows a failure,
  and so does a `-` in front of the line, for all its parts.
- A script is checked before its first line runs. After a `cd` in a list, as after one in an earlier line, a relative
  path can only be checked when its part starts.
- `make`: a recipe line may have `&&`, `||`, `;` and `2>` (its reader refuses them all today), and
  `cd dir && cc x.c` works. Such a line goes by the list's result, as `make` on Linux runs it with `sh -c`:
  a part that fails before a `;` doesn't stop it.
- An entry of cron's goes on after a `;` too, as under the `sh` of cron on Linux, and ends as its last part did.
- `cron add`: the check goes over every part. The operators must be quoted, as `|` must: `cron add ... -- rm a && rm b`
  runs `rm b` at once, as it would on Linux. Today that line is refused.

**`sudo a && b`**: only `a` is root's, as on Linux, because `sudo` ends at the operator. The password's check
happens when that part starts, so `a && sudo b` works. A wrong or empty password is a failure of that
part: `|| b` and `; b` run, as on Linux; Ctrl-C at the question ends the whole line. For a list that is all root's: `sudo sh <file>`.
One difference stays as it is today: the `|`, `>` and `2>` of a `sudo` part are root's too, so `sudo a > f` can
overwrite a file that Linux would refuse to. A `~` is the home of whoever typed the line in
every part, also with `&` and under `watch`.

**The file of a `>`** is opened just before the command starts, once the whole line is known to be right. An unknown
command or a wrong pipe still leaves the file as it was. A command that then refuses to run
leaves it empty, as on Linux; one that the shell refuses before it starts (no rights, settings that can't be saved,
`sudo cd`) leaves it as it was.

**The locked console** goes on seeing the raw line and refuses it whole.

**`time a && b`** times `a` only. On Linux, bash does the same.

## 4. `2>`

Messages and output are already apart: about 1,080 calls print messages (`shell_eprintf()`) and about
1,160 print output. That is why an error shows on the screen in `ls /x > f` today. `2>` gives the messages a
destination of their own: a file, the output, or nothing.

What it takes: what a command says about itself, its errors, its usage, "path too long". (A progress line isn't
drawn then.) What it doesn't take, as on Linux: what the shell says about the whole line (a syntax error,
a file of the line that can't be written), `^C`, notices of jobs, questions, and messages from other users. "Unknown command"
stays on the terminal too, unlike on Linux: it ends the whole line here (§7.7), so `nosuch 2>/dev/null || b` would end without a word.

The messages that were printed as output have moved: the usage lines of `grep`, `head`, `tail`, `wc` and `tee`,
those of `sd` and `edit`, "unknown command" under `watch`, and what a cancelled question says. `tools/lint-messages.py`
keeps it so. A check's result ("not served", "differ") is output, bad news or not.
What a program writes to its error output is a message too: `io.stderr` in Lua, `sys.stderr` in Python, file 2 in a native
program. It shares one buffer with the output, which holds only one of the two at a time, so the order is kept.

`/dev/null` isn't a file on the card. The name is understood after `>`, `>>`, `2>` and `2>>`, and nowhere
else: `cat /dev/null` says "no such file".

When the file can't be opened, the command doesn't start. When it can't be written later, that is said on the terminal,
with every message from then on, and the command goes on; the line has failed.

A command that the shell refuses before it starts leaves this file as it was too, and the refusal is on the terminal. Messages
in the output's place (`2>&1`) don't count as output: a command that failed with nothing else to show has cut nothing,
also where the command after a `|` then reads the message in place of the output, as under sh.
`a 2> f | b > f` isn't noticed: two commands that write one file, as with `tee f | b > f`.

Each command of a line has its own: it is kept in the pipeline that takes the command's output (`pipeline_t.err`), and
`shell_ewrite()` asks there first. `2>&1` writes as output is written; before a `>`, as it would be without that.
`grep x <file> 2>&1` puts its messages behind its own filter.
A filter has no messages but its usage, which is said before anything runs: `| grep x 2>/dev/null` is taken and changes nothing,
a file there is refused. `grep x <file> 2> f` is a command's.

A command that asks a question loses its filters (it isn't one to pipe), but not this: `python game.py 2> log` asks many times. The
line's end closes the file (`line_over()`). A program that takes the screen loses it.

A file for `2>` is written as one for `>` is, by the same code. A name may be a pattern under the same rule: it must match one file.

## 5. Memory

A line without these operators costs nothing more. A list at the prompt keeps the rest of its text, at most
256 bytes, in a heap block until it is done. In a script, cron or a background job it is the same block.
`2> f` takes what `> f` takes: an open file and its buffer. Each job has one more pointer, for
the rest of its line, and each session one byte for `$?`. Without memory the line is refused before its first part starts.

## 6. Steps, one PR each

1. **Status:** files of `>` and `tee` that can't be written, `ping`, `grep` with `-q`, lines that can't start, wrong usage (decision 7), and the search through the other commands. Useful without the rest,
   as scripts and `time` go by it already.
2. **`;`, `&&` and `||` at the prompt**, with `sudo`, questions, `logout`, `#`, `true` and `false`, the refused words, Ctrl-C and Ctrl-Z.
   Everywhere else they are still refused.
3. **The same in the background, scripts, cron, `watch` and `make`**, in two or three PRs.
4. **Messages on the right side** (§4), without any new operator.
5. **`2>`, `2>>`, `2>&1` and `/dev/null`.** Done.
6. **`$?`.** Done.

The result of a list is the exit status of `ssh board <command>` ([ssh-exec.md](ssh-exec.md)).

## 7. Decisions (2026-12-30)

1. **The status of a pipe** is its last command's for `&&`, `||` and `$?`, as on Linux. A script still stops when
   any command of a pipe fails that no `&&` or `||` follows, so that no script gets quieter.
2. **`grep` fails when nothing matched**, as on Linux. A script line that ends in `| grep x` then stops the script;
   `-` in front of the line, or `|| echo none`, allows it.
3. **A script stops at the first failure** (the user's decision), also at a `;` inside a line. On Linux it goes on
   unless it says `set -e`, and even then goes on after `a && b` whose `a` failed. `|| true` allows a failure;
   `true` and `false` become commands.
4. **`$?` is the last status**, by the numbers `ssh board <command>` gives (the user's decision): 0 worked, 1 failed, 2 a
   wrong option or word, 127 no such command. There is no other variable. It is that of the last command that ran, of a pipe
   its last one's; an empty line or a comment changes nothing. A command stopped by
   Ctrl-C or Ctrl-Z gives 1, and `sh x.sh` the exit code of the command that stopped it. `echo '$?'` and `echo \$?` print the characters, `echo "$?"` the
   number. The number is put in as a part starts, before anything reads its words. A script, a line of cron's, each
   line of a recipe and each run of `watch` start with 0.
5. **Ctrl-Z during `a; b` or `a || b`:** on Linux `b` starts at once. Here the rest of the line ends with it (the user's
   decision), as `b` may delete what `a` was still writing. The notice says what was left out:
   `[1] stopped: tar cf big.tar x; not run: rm -r x`.
6. **`a &&` at the end of a line** is refused. A line is always one line.
7. **A command, option or word that SOS doesn't have ends the whole line**, with a message (the user's decision). What comes after
   `||` or `;` doesn't run: SOS has fewer commands and options than Linux, so `cmp -s a b || rm b` copied from there
   would delete `b`. `||` is for a command that ran and failed. The commands say it with one call, `shell_job_misused()`.
