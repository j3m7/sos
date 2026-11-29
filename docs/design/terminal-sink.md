# Filtering what reaches the terminal: design note

Decision (the user's, 2026-11-28; #267): **everything a command prints passes through
`termtext_filter()` on its way to the terminal, in `term_out()`, the one place where the shell's
output becomes the channel's.** A pipe or a `>` file still gets the exact bytes. The few writers
that send control bytes on purpose (the `fetch` progress line, the bell, backspace in the line
editor) use a separate call, `shell_term_ctl()`. The full-screen programs and the session
messages already write to the channel directly and don't change.

Status (2026-11-28): Reviewer's review of #319 passed, and its points are folded in (§4.1 reset
and order, §7 tests). §8 is decided (the user, 2026-11-28): filter everything, Lua `print()` is
filtered (`sos.term` later if needed), the command line refuses hidden code points.
Phase 1 (the implementation) built: it found a fifth deliberate writer, the case fix of tab
completion (§3). `line_add()` keeps a character only if the filter shows it as itself, which also
covers invalid UTF-8 that the old continuation-byte check let through (overlong forms,
surrogates).

## 1. The problem

`cat <file>` sends the file's bytes to the terminal unchanged: `cat_step()`
([src/files/files.c](../../src/files/files.c)) → `shell_write()` → `write_out()` → `term_out()`
([src/shell/shell_core.c](../../src/shell/shell_core.c)), which only turns `\n` into `\r\n`. So
a file with ESC sequences, C1 controls or bidi controls reaches the terminal emulator as it is. It
can retitle the window, move the cursor, rewrite or hide earlier lines and change colours, and
on some terminals do more (OSC 52 clipboard writes, OSC 8 links). The screen can lie about what
the card holds and about what earlier commands printed.

Files on the card come from elsewhere: SFTP uploads, `fetch`, `tar xf` (#265, merged), Lua
scripts' output. `cat` is the obvious path, but not the only one:

| Path to the screen | What it filters today |
|---|---|
| `cat`, and `grep`/`head`/`tail`/`tee` after it | nothing |
| `ls` names (`printable()` in files.c) | C0 and DEL become `?`; C1 bytes, UTF-8 C1 (`C2 9B`), bidi controls pass |
| `tar t`/`tar x -v` names, `sha256sum -c` lines, `gzip` messages | nothing |
| error messages that quote a name or argument (`cat: <name>: no such file`) | nothing |
| Lua `print()` (`drain()` in [lua_host.c](../../src/lua/lua_host.c)) | nothing |
| `http`, `fetch` body text, `chat`, `man` descriptions, tab-completion notes | `termtext_filter()`, each on its own |
| the editor, the pager | their own drawing; text cells checked with `termtext_hidden()` |

The commands that filter each call `termtext_filter()` themselves, and a new command that
forgets to gets no protection. One rule at the sink covers every command, including future
ones.

## 2. The rule

What a command prints to the terminal shows as text. Printable ASCII, `\n`, `\t` and valid
UTF-8 that isn't hidden pass. Everything else becomes `.`, exactly as `termtext_filter()`
already does for `http` (see [termtext.h](../../src/shell/termtext.h)). `\r` is dropped.

Where the bytes go decides whether the filter applies, not which command printed them:

| Destination | Filtered? |
|---|---|
| the terminal, from a command alone (`cat f`) | yes |
| the terminal, at the end of a pipeline (`cat f \| grep x`, `tee`'s pass-through) | yes |
| the next stage of a pipeline (`cat f \| grep x`, before `grep`) | no: `grep` sees the real bytes |
| a file (`cat f > g`, `tee g`) | no: `cat a > b` still copies exactly |
| the pager's capture (`cat f \| more`) | no: the pager shows text cells itself and stays as it is |

So `cat x > y` stays a byte-exact copy, and `cat f | grep pat` matches the bytes in the file.

## 3. The sink today

```
shell_write / shell_printf ─► write_out ─┬─ to_pipe ─► pipe_write ─► stages ─► p->out
                                         │                                     ├─ term_out   (terminal sink)
                                         │                                     ├─ file       (`>`; tee's copy)
                                         │                                     └─ pipe_append (`| more`)
                                         └─ else ─► term_out ─► io->write
```

`term_out()` is the only route from `write_out()` and from the pipeline's terminal sink to the
channel. The other paths to `io->write` are the shell drawing on purpose:

- **Full-screen programs**: `fsterm.c` (editor, pager) writes frames with `io->write`, in raw
  mode, and filters each cell's text with `termtext_hidden()`. Unchanged.
- **The line editor**: `shell_hide_input()` (`\r\x1b[K`) and `shell_show_input()` (prompt and
  line redraw) write directly. Unchanged.
- **Session messages**: the SSH banner, "taken over", `attach`'s header and its replay of the
  detach ring ([detach.c](../../src/ssh/detach.c)), login prompts. Fixed text, or text already
  filtered when it first went through `term_out()` (the ring stores the channel's bytes), so
  unchanged.

Writers that put control bytes through `write_out()` on purpose (the full list, from a grep for
`\x1b`, `\r`, `\a`, `\b` in calls to `shell_write`/`shell_printf`/`write_out`):

| Where | What | Why |
|---|---|---|
| `fetch.c` `draw_progress()`, `clear_progress()` | `\r\x1b[K` | redraws the progress line in place |
| `shell_core.c` tab completion (3 places) | `\a` | bell when completion can't go further |
| `shell_core.c` `line_backspace()` | `\b \b` | erases the last character |
| `shell_core.c` tab completion's case fix | `\b` (a run of them) | backs up to retype a name in the card's case (found in phase 1: a `write_out()` call the survey's grep didn't cover) |
| `shell_core.c` `line_add()` | each typed byte | echo (§5) |

## 4. Changes

### 4.1 `term_out()` filters

`shell_t` gains a `termtext_t tt`. `term_out()` passes its input through
`termtext_filter(&sh->tt, …)` in chunks small enough that the filtered chunk (up to len + 3
bytes) still fits the CRLF buffer after `\n` → `\r\n`, then writes as it does now. The chunk
size changes (≤ 84 input bytes → ≤ 87 filtered → ≤ 174 after CRLF, under the 256-byte buffer).
The writes the channel sees stay large: the buffer is sent when full, not once per chunk.

The filter runs before the `\n` → `\r\n` step, so the CRs that `term_out()` adds aren't
removed by the filter's "drop `\r`" rule.

The filter keeps an unfinished UTF-8 sequence between calls, so a character split across two
`shell_write()`s comes out whole. It is flushed (`termtext_flush()`: a cut sequence shows as one
`.`) when the shell draws for itself: before `prompt()`, `shell_term_ctl()`, `shell_hide_input()`
and when a full-screen program takes the screen (`fsterm` start). That way a command that ends
on half a character can't leave a lead byte waiting to swallow the next output.

`tt` is reset (dropped, not flushed) in `shell_init()`, `shell_bind()` and `shell_rebind()`: a
lead byte held from an old connection doesn't come out as a `.` on the terminal that attaches,
and a reused shell starts clean.

`pipe_release()` (a command that turns out not to be pipeable) writes the capture through
`term_out()`, so it is filtered too, like any other terminal output.

The filter's output is safe text by construction, and filtering it again changes nothing, so
`http`, `fetch`, `chat`, `man` and tab-completion notes keep their own calls. Those calls still
matter when those commands write into a pipe or a file, and removing them isn't part of this
work.

### 4.2 `shell_term_ctl()` for deliberate control bytes

```c
// Control bytes the shell or a command sends on purpose (a progress line's "\r\x1b[K", the
// bell): straight to the terminal, unfiltered. Nothing when the output goes into a pipeline or
// a file: a control sequence has no place there. Callers pass constants, never outside text.
void shell_term_ctl(shell_t *sh, const char *seq);
```

The callers in §3 move to it: `fetch`'s progress line (the numbers that follow stay on
`shell_printf()`, since they are plain text), the three bells, and `\b \b`. With output piped,
`fetch` already draws no progress line (`j->progress` is off), so dropping the call when piped
changes nothing there. The bell when piped is only possible in theory: completion runs at the
prompt, with no pipeline.

`shell_term_ctl()` takes a NUL-terminated constant, not a buffer and a length, which makes it
awkward to pass outside text by mistake. Review checks that every argument is a literal.

### 4.3 The line editor's echo

`line_add()` echoes typed bytes one at a time through `write_out()`. Through the filter alone,
this would work for ordinary text (the filter holds a UTF-8 lead byte until its continuation
bytes arrive), but it would break the editor's accounting in two cases:

- A **hidden code point** typed or pasted (U+202E, a zero-width space, a C1 control) would echo
  as `.`, one column, while `line_backspace()` erases `charwidth(cp)` columns, which is 0 for
  the zero-width and bidi ones. Backspace would leave the `.` on screen.
- A **broken sequence** (a new lead byte before the last character ended) makes `line_add()`
  drop the partial character from the line, but the filter prints a `.` for it: again a column
  on screen that the line doesn't have.

So the line itself refuses those: `line_add()` holds a character's echo until its last byte has
arrived, then refuses the character if `termtext_hidden(cp)` is true (removes it from the line
and echoes nothing), else echoes the whole character. A broken sequence is dropped silently, as
now. What reaches the screen is then exactly what is in the line, and that is already text, so
the echo can stay on `write_out()` (the filter passes it unchanged). This matches tab
completion, which already refuses names holding hidden code points (`complete.c`).

Typing a hidden code point into the command line was never useful: what the line showed
wasn't what it held. The cost: a file whose name holds one can't be named by typing it. Tab
completion doesn't offer such names either, so `rm`/`mv` of such a file needs SFTP. That is a
small loss, stated here so the review can object.

The rule applies to secret answers too, since they arrive through the same `line_add()`: a
password holding such a character can't be typed. Today that affects nothing: console passwords
are printable ASCII (`passwd`), and WPA2 passphrases are printable ASCII by the standard. Only a
WPA3 password holding an invisible or bidi character would be refused.

### 4.4 What doesn't change

- Pipes, `>` and `tee`'s file: byte-exact, as in §2.
- The pager and the editor: they filter their own cells and write raw frames.
- `ls`'s `printable()`: it stays. It turns C0 into `?` also when `ls` writes into a file or a
  pipe. On the terminal, the sink now also catches what it misses (C1, bidi).
- `sshd.c`'s `printable_name()`, `certstore.c`'s `describe()`, `certcheck.c`'s
  `copy_printable()`: unchanged (sos-c8 confirmed the TLS ones are ASCII-only already).

## 5. What a user sees differently

- `cat` of a file with escape sequences shows `.` where the ESC and other controls were. The
  printable rest of each sequence shows as written (`.[31mred.[0m`), as `http get` already does.
- `cat` of a binary file shows text with many `.` instead of garbage, and can't upset the
  terminal any more. Byte-exact output is still available through `>` or a pipe.
- `cat` of a CRLF file looks the same (CR was invisible before and is dropped now). A file that
  uses a lone CR to overwrite a line (a captured progress bar) shows its pieces run together
  instead of overwritten.
- Lua scripts that print ANSI colours lose them (§8, question 2). No script in the repo does.
- File names with C1 or bidi characters show with `.` in `ls` and `tar t`.
- Typing or pasting a hidden code point into the command line does nothing (§4.3).

## 6. Cost

The filter is one pass over the bytes, a few compares each, and `term_out()` already loops over
every byte for CRLF. Over SSH, encryption costs far more per byte, and on the console, the UART
is the limit. Phase 1 measures `cat` of a 1 MB file over SSH before and after and states the
difference in the PR. The plan assumes it is in the noise; if it isn't, the chunking in §4.1 is
the place to look.

Memory: `termtext_t` is 6 bytes per shell (console, each SSH session, each detached session).
The filtered chunk lives on `term_out()`'s stack (~90 bytes added to its 256), well under the
1536-byte `-Wstack-usage` limit.

## 7. Plan

One implementation PR, after this note is agreed.

**Phase 1: the sink.**
- `term_out()` filters (§4.1), with flushes at the shell's own drawing points.
- `shell_term_ctl()` (§4.2); `fetch`, the bells and backspace move to it.
- `line_add()` echoes whole characters and refuses hidden ones (§4.3).
- Docs: `man/cat.txt` (and the regenerated bundle and `docs/commands.md`) and `docs/files.md` say that terminal output shows controls as `.` and that
  `>` and pipes keep the bytes; `docs/feature-review.md` gets the board check below.
- Tests in `tests/test_shell_line.c` (it already runs the real `shell_core.c` with a captured
  channel):
  - to the terminal: ESC (`\x1b]0;x\x07`), a raw C1 byte (`\x9b`), UTF-8 C1 (`\xc2\x9b`), U+202E
    and invalid UTF-8 (`\xff`, a lone `\xe2\x82`) each show as `.`; `\t`, `\n`, accented and CJK
    text and an emoji pass unchanged;
  - a UTF-8 character split across two `shell_write()`s arrives whole; a command ending on half
    a character shows one `.` before the next prompt;
  - the same bytes through `>` are unchanged in the file (`tests/test_files.c`, which already
    covers `>` and `tee`), and through `| grep`, `grep` matches on the raw bytes;
  - `tee`: the file gets the raw bytes, the screen the filtered ones;
  - on a crlf channel, a filtered `a\nb` arrives as `a\r\nb` (the filter comes before CRLF);
  - a lead byte held when `shell_rebind()` runs doesn't reach the new channel;
  - `shell_term_ctl()` reaches the channel unchanged, and nothing when piped;
  - the line editor: typing U+202E leaves the line and the screen unchanged; backspace after
    a wide character still erases two columns.
- Board test (dev-1 slot, SSH and console): upload a crafted file over SFTP
  (title change, colour, cursor-up-and-erase, OSC 52, U+202E, C1 `9B`); `cat` it in a pty
  driven by `pyte` (the #297 recipe), and check that the title, colours and earlier lines stay
  as they were and the text shows the `.`s; `cat f > g` and `sha256sum f g` agree; `fetch` still
  draws and clears its progress line; a Lua script run over SSH that does
  `print("\x1b]0;pwned\x07")` leaves the title alone (the Lua drain path on a real channel); tab completion's bell still rings; `ls` on a name holding
  U+202E shows a `.`.

## 8. Decisions for the user

1. **Decided (the user, 2026-11-28): filter everything at the sink.** The user's long-term
   goal of binary data through pipes (#320) argues for it: the filter touches only the terminal
   end, so bytes between stages and into files stay exact, and every binary producer added
   later is covered without a per-command flag. This is the POSIX `cat -v` / `ls -q` behaviour
   applied automatically on the terminal; `shell_output_piped()` plays the role of `!isatty()`,
   so a binary producer can still refuse terminal output, as `gzip` does.

   The question as asked: **Filter everything at the sink, or only commands that pass others' bytes through?** The
   issue left this open. Recommendation: everything (§2), for three reasons. File names and
   quoted arguments reach the screen through many commands (`ls`, `tar`, error messages), and a
   per-command flag would miss some; the deliberate control writers are few and listed (§3);
   and a new command is safe without remembering anything. The alternative, a flag set by `cat`,
   the pipeline's terminal sink, `tar`, `ls` and Lua, leaves every other command as it is today
   and needs the same care in each new one.
2. **Decided (the user, 2026-11-28): accepted; `sos.term` later if a script needs it.**
   **Lua output.** Under the recommendation, `print()` from a script is filtered, so scripts
   can't colour their output or move the cursor. Recommendation: accept that for now. Scripts
   are files from elsewhere too, and no script in the repo uses escapes. If a script needs it
   later, a `sos.term` call with a fixed set of effects (colour, clear line) can be added
   without opening raw output.
3. **Decided (the user, 2026-11-28): yes, refuse them.**
   **The command line refuses hidden code points** (§4.3). Recommendation: yes; the
   alternative is to keep accepting them and teach backspace about the `.`, which keeps an odd
   case alive for no use.
