# Line editing in the shell: design note

Status (2026-11-29): built and merged, #355 closed: phase 1, the edit buffer (#360); phase 2, the
renderer (#362); phase 3, wiring (#368). Open: Ctrl-L, Ctrl-T and Ctrl-R (#371), designed in
[line-editing-2.md](line-editing-2.md) (decided 2026-11-29, not scheduled).
Design: Reviewer's review of #359 is folded in (§2 one render
per input batch, §3 sessions without a terminal and the lazy console query, §4 row tracking,
§5 kill buffer wipes), and the review passed. The user decided D1-D5 on 2026-11-29, each as
recommended (§7). Where the build differs from this note, the code and src/shell/README.md are the reference. The
differences found while building:
- **The line never starts with a zero-width character:** on a terminal it joins the prompt's
  last cell, where no redraw can erase it. Insert leaves such characters out at the start.
- **The renderer erases a skipped column** (`ESC[K`) before a wide character that doesn't fit
  in a row's last column: terminals leave that column as it was.
- **The bytes stay as before where they can:** typing at the end sends the characters,
  Backspace at the end `\b \b` per column, short moves back on a row backspaces, `ESC[J` only
  when the line got shorter, and hiding a one-row line `\r ESC[K`. Scripts and the existing
  tests see what they saw.
- **A batch is one `shell_poll()` pass** (all the input read in it), not one read.
- **The console's wait for its width was counted in passes** (`WIDTH_WAIT`, 64 × ~5 ms), not
  a clock. Since #1079 a job can skip the pass's sleep, so it is a time now (`WIDTH_WAIT_US`,
  320 ms from `shell_now_us()`); the tests give the shell a fake clock.

Goal: a cursor in the shell's input line, with readline/emacs bindings (the table in #355), on
the console and over SSH alike. Today the line only grows at its end: `process_input()`
([src/shell/shell_core.c](../../src/shell/shell_core.c)) handles typing, Backspace, Up/Down,
Tab, Ctrl-C and Ctrl-D, and drops every other key.

## 1. What exists

| Piece | Where | Use here |
|---|---|---|
| Key decoder | `src/shell/keys.c`: arrows, Home/End, Delete, `KEY_WORD_LEFT/RIGHT` (Ctrl-arrows, Alt-B/F), `KEY_CURSOR_POS` | Most bindings. **Missing:** Alt-D and Alt-Backspace (ESC d, ESC DEL), which `keys_feed()` drops today with every other Alt key |
| Character widths | `src/shell/charwidth.c` (wide CJK = 2, combining = 0) | Cursor columns |
| Line rules | `line_add()`: only characters the terminal shows as themselves; `last_char_partial()` | Kept: the line and the screen never differ |
| Control output | `shell_term_ctl()` (#267: never as text) | All cursor movement |
| Redraw around messages | `shell_hide_input()` / `shell_show_input()`: erase the row, redraw prompt and line | Must learn the cursor position and several rows (§4) |
| Width | SSH: wolfSSH keeps the pty-req and window-change size (`widthChar`; `wolfSSH_SetTerminalResizeCb`), unused by SOS. Console: none; the pager asks with `ESC[999;999H ESC[6n` (`fsterm.c`) | §3 |
| History | `history_key()`, `history_edited()`, `draft` | Unchanged; Up/Down put the cursor at the end |
| Tests | `tests/test_shell_line.c` drives the shell with bytes and checks output | Extended (§6) |

## 2. Model

A new pure-C module, `src/shell/lineedit.c` (host-tested, fuzzed), owns the edit state:

```
text[SHELL_LINE_MAX], len        the line (valid UTF-8, as today)
cursor                           a byte offset on a character boundary
kill[SHELL_LINE_MAX], kill_len   one-entry kill buffer (Ctrl-W/U/K, Alt-D/Alt-Backspace; Ctrl-Y)
```

- **A line that lost bytes is refused** (#1067). `lost` is set when typed bytes don't fit
  (`lineedit_insert()`) or `lineedit_set()` cuts, and cleared with the line. Enter then runs
  nothing: `line over 256 bytes; not run`, or for an answer `answer over 256 bytes; not used`
  and the question cancelled. Input dropped from the typed-ahead buffer while a job runs marks
  the line open at the loss the same way (`shell_t.ahead_lost`, `ahead_lost_at`), and the
  replay says `input over 256 bytes while a job ran; some lost`. Before this, the part that fit
  ran: over `ssh -T` a cut `mkdir` path made a directory named after half of it.
- **Edits** are byte operations on whole characters: insert at the cursor, delete a range, move
  by one character or one word. A character still arriving byte by byte (UTF-8) is held aside
  until complete, so the cursor never lands inside one, and inserted only if `line_add()`'s
  rule accepts it.
- **Words**, as bash: Ctrl-W deletes back to whitespace (`unix-word-rubout`, so a path goes
  whole); Alt-B/F/D and Alt-Backspace use letters and digits (any non-ASCII character counts
  as one), so `fetch https://a.b/c` stops at each `/` and `.`.
- **Rendering** is separate from editing: from the state before and after, the prompt's width
  and the terminal's width, `lineedit_render()` produces the bytes to send: text, and cursor
  moves through `shell_term_ctl()`. Keeping it pure makes every redraw testable without a
  terminal.
- **One render per input batch, not per key.** `process_input()` applies all the keys of one
  call to the state, then renders once from the state before the batch to the state after.
  Rendering per key would redraw the tail of the line once per character of a paste or a
  typed-ahead burst: 200 characters pasted before a 200-character tail is ~40 KB, far past
  SSH's 2 KB per-pass budget and ~3.5 s at the console's 115200 baud. Batched, one batch costs
  at most one redraw of the line (≤ SHELL_LINE_MAX columns plus moves). Enter, Tab, Ctrl-C and
  history keys end a batch: what they print must follow an up-to-date line.
- **Moves are cheap:** a cursor move sends a cursor move, not the line; an insert or delete in
  the middle redraws from the first changed column to the end only, then moves back.

## 3. Lines longer than the terminal (D1)

Both choices need the width.

**Only an interactive terminal gets cursor editing.** An SSH session without a pty-req
(`ssh -T`, which SOS's own board scripts use) is not interactive: it keeps today's behaviour,
append and Backspace with no cursor sequences, and the shell never asks it for a width. A
console script that never types an editing key never causes a query either (below).

- **A (recommended): wrap across rows, as bash and OpenSSH users expect.** The line keeps the
  terminal's own wrapping; cursor moves become row/column moves computed from the width
  (`ESC[nA`/`ESC[nB` for rows, `\r` + `ESC[nC` for the column). The usual pitfalls are handled
  in the renderer: the cursor sitting in the "pending wrap" state at exactly the width (send
  `\r\n` to make the wrap real), and a wide character that doesn't fit in the last column (the
  terminal moves it to the next row, so the renderer counts the gap).
- **B: one row, scrolled sideways** (ksh's emacs mode, BusyBox): no row moves, simpler maths,
  but the person sees only part of a long `fetch` URL, and copy/paste from the screen is cut.

**The width:**
1. **SSH:** take it from wolfSSH: the pty-req's size, updated on window-change. wolfSSH
   stores it (`WOLFSSH_TERM`, already on in config/user_settings.h) and hands it to
   `wolfSSH_SetTerminalResizeCb()`'s callback, which wolfSSH calls for both requests; there is
   no getter, so the session keeps the width the callback gives. Exact and free.
2. **Console, lazily:** the console's width is assumed to be 80 until a line is about to reach
   that, or the cursor is about to move across a row boundary; only then, once per session (and
   again on Ctrl-L), the shell asks: `ESC 7`, `ESC[999;999H ESC[6n`, `ESC 8` (save the cursor,
   ask from the far corner, restore; a prompt can't skip the restore the way a full-screen
   program can). It waits a short time (~300 ms) for the reply: a state with a deadline that
   `shell_poll()` checks, never a busy-wait, so the main loop and other sessions keep running:
   - only a `KEY_CURSOR_POS` that arrives during that wait is the answer; after it, the same
     bytes are just keys (`fsterm.c`'s rule);
   - bytes typed meanwhile stay input, in order;
   - no reply: the session keeps 80 and doesn't ask again until Ctrl-L. So a scripted console
     session sees the query bytes at most once, and only if it edits a long line, and a late
     reply can't land in a job's stashed input.
3. **Fallback: 80 columns.** A terminal that never answers and is narrower will show a long
   line wrongly while editing; the line itself is still right. Ctrl-L asks again.
4. **Width changes mid-edit** (an SSH window-change): the renderer recomputes where every
   character sits from the new width and redraws the whole line.

Follow-up, not in #355: the SSH width from the resize callback could also serve the pager and
the editor, which ask the terminal today.

## 4. Output in the middle of editing

Log lines on the console and chat messages arrive while a line is being typed:
`shell_hide_input()` erases the input and `shell_show_input()` redraws it. With a cursor and
several rows: hide moves up to the prompt's row and erases to the end of the screen
(`ESC[J`); show redraws prompt and line, then moves the cursor back to its column. Same
renderer.

**Rows:** the renderer keeps the cursor's row offset from the prompt's row (what it last put on
screen, from the width it used then); hide moves up that many rows. When the width changes, the
old offset is still what's on screen: hide uses it, then the redraw uses the new width.

## 5. Special cases

- **Secret prompts (D2):** append and Backspace only, as today: moving or deleting in the
  middle would show the length and position on screen. Cursor keys, word keys and Ctrl-Y do
  nothing there; nothing typed at a secret prompt ever goes into the kill buffer.
- **Questions** (`shell_ask`): the same editing as the command line.
- **Tab** completes the word at the cursor: the word ends at the cursor, and the completion is
  inserted there; text after the cursor stays. A list of matches is printed below, then the
  prompt and line are redrawn with the cursor back in place.
- **History:** Up/Down replace the line and put the cursor at the end; editing a recalled
  line is `history_edited()` as today.
- **Ctrl-D** on a non-empty line deletes the character under the cursor; on an empty line it
  stays logout or end of input.
- **Enter** anywhere in the line runs the whole line.
- **Kill buffer:** wiped (`wipe()`) with the history in `shell_clear_history()`, at logout and
  at session end, and whenever Ctrl-C clears the line at a question: a command line or an
  answer can hold a secret too (a Wi-Fi passphrase typed on the console).

## 6. Tests

- `tests/test_lineedit.c` (new, pure): every binding, mid-line insert and delete with 2-, 3-
  and 4-byte characters and wide characters, word boundaries, kill and yank, and the renderer's
  output for wrapped lines (pending wrap, a wide character at the edge, the cursor crossing
  rows both ways).
- `tests/test_shell_line.c`: bindings through `process_input()`; Tab at the cursor; history
  after an edit; the secret prompt (cursor keys ignored, nothing in the kill buffer); output
  arriving mid-edit; the wipes at session end and at Ctrl-C on a question; a 500-byte paste
  into the middle of a line (output bounded by one redraw); a session without a pty (no
  control sequences, no query); the console query (sent once, only when needed, a late reply
  treated as keys).
- A fuzz target over random keys: the line stays valid UTF-8 and the cursor on a boundary.
- dev-1: SSH (OpenSSH) and the console (picocom), with a line longer than the terminal.

## 7. Decisions (the user's, 2026-11-29)

- **D1 Long lines: wrap across rows** (§3).
- **D2 Secret prompts: typing and Backspace only**; nothing typed there reaches the kill
  buffer (§5).
- **D3 Words: bash's split**: Ctrl-W back to whitespace; Alt-B/F/D and Alt-Backspace stop at
  anything but letters and digits (§2).
- **D4 Console width: lazy query** once per session when a line nears 80 columns, fallback 80
  (§3).
- **D5 Scope: the #355 table first**; Ctrl-L, Ctrl-T and Ctrl-R in a later phase (§8).

## 8. Phases

1. `lineedit.c` (state, edits, words, kill buffer) + host tests + fuzz target; Alt-D and
   Alt-Backspace in `keys.c`.
2. The renderer for one row and for wrapped lines; widths from SSH and the console query.
3. Wiring into `process_input()`, hide/show input, Tab at the cursor, questions, the secret
   prompt; `test_shell_line.c`; the man page (`man/intro.txt`) and bundle. dev-1 run.
4. (Later, if wanted) Ctrl-L, Ctrl-T, Ctrl-R: #371, designed in [line-editing-2.md](line-editing-2.md).
