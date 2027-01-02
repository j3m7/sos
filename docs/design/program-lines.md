# A program that runs command lines: design note

Status (2027-01-01): **the call is built** (`src/native/progrun.c`, `shell_program_line_start()` in `src/shell/shell_core.c`). Its first user
is `watch` as a program. `make` comes later, with what §5 says.

## 1. What it is

A native program ([native.md](native.md)) gives the shell a command line and gets its output back. Until now no call let a program do
what its user can do at the prompt. With this one it can, so the rules (§3) come first.

The shell does the work with what it had for the built-in `watch` (gone since), `shell_capture_start()`: one place knows which lines can be kept
from the screen.

## 2. The calls

| Number | Call | Words | Answer |
|---|---|---|---|
| 50 | `RUN` | `sos_run_t`, its bytes | the handle, at once; the line goes on, or was refused |
| 51 | `RUN_INFO` | handle, to, bytes | how many bytes of `sos_run_info_t` |

`READ` of the handle gives `-EAGAIN` while the line runs, then its output, then 0. `POLL` waits for its end, together with keys. `CLOSE`
ends a line that still runs. The structures are in `src/native/abi.h`.

- **A line that is refused gives a handle too.** `RUN_INFO` says why: the shell's refusal, or the first line of what it said about the
  line's stages, which may quote a word of the line. In `a; b` or a script only the part is refused: the line counts as failed, and its output says why.
- **It starts in the step of the shell's job that the program's screen is,** not when the request is read: only there does the
  shell say whose line it is. This is core 0's, as everything of a shell is. The program may be on either core.

## 3. The rules

Rules 2 to 5 protect. The screen (6) limits where such a line can come from at all.

1. **Only a marked program:** `SOS_NOTE_RUNS_LINES` in the note of its file ([program-file.md](program-file.md) §3), read at each start. It is
   meant against a program that hostile bytes take over, so **a program of ours whose work is reading files or the network never
   gets it:** `less`, `http`, `tar`, mail, irc. It doesn't stop a program written to do harm, which can carry it. Older firmware
   doesn't load a marked file.
2. **The rights of who started the program,** and never more. The line runs in that program's job. If the shell's user at that moment isn't
   who started it, the answer is `-EACCES`.
3. **`sudo` is refused** in every part of the line, in a script that it names and behind a pattern, also within the minute that the
   password is remembered. The line never comes to `run_line()`, the only reader of that minute.
4. **Never the serial console's rights,** also for root there. `shell_is_console()` says no while the shell is in such a line
   (`shell_t.program_line`). Everything that a line does on its shell happens inside two functions, which set that and take it
   back, so no context that a script or a part of `a; b` makes for itself can miss it.
5. **No question and no full screen.** The line ends and the program hears why. So nothing permanent can be confirmed.
6. **Only while the program's own full screen is open,** asked anew for each line. That leaves out cron, `ssh <board> <command>`, scripts,
   the background, and a program inside such a line: a second level can't be reached. A program that reads a pipe may have a screen, but its
   shell's line is taken: `-EBUSY`.
7. **One line at a time,** 256 bytes at most, without control characters, its output 16 KB at most. A line that gives more is ended there.
8. **What root's programs run is in the log:** of each part of `a; b` the first two words, as `sudo` has it, so not what stands behind a `|` or a
   `>`. A line that is one of the last four isn't said again. A program has about 100 entries, and then one every four minutes with the
   number left out, so that it can't drive older ones out of the log.

What a marked program can do: everything its user can do at the prompt, but for the above. Started by root it can change users and settings.
It can use its user's SSH key by `ssh <host> <command>` (the user's decision, 2027-01-01).

## 4. The end

The line ends before the program does, by one function (`progrun_end()`): at the program's exit or fault, `kill`, Ctrl-\, the end
of the session, its `CLOSE`, the end of its screen. `kill` of its own program, by the line, ends it in the next step. A program in
the line is ended with it.

- **A detached session** and **the console's lock** change nothing: the line goes on, as it did under the built-in `watch`.
- **Keys** are the outer program's.

**Memory:** the kept output and about 1.8 KB for the line are in PSRAM. SRAM is used when that is full, never the heap's reserve. A program in the
line needs a place and about 10 KB of SRAM of its own.

## 5. For `make`

It needs the line's output where its own goes, without a screen: a flag in `sos_run_t`, with `shell_sub_start()` behind it, and a counted
depth in place of rule 6. Until then any flag is refused.
