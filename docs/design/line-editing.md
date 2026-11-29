# Line editing in the shell: design note

Status (2026-11-29): proposal for #355. Decisions D1-D5 (§7) are the user's; the
recommendations are marked. Nothing is built.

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

- **Edits** are byte operations on whole characters: insert at the cursor, delete a range, move
  by one character or one word. A character still arriving byte by byte (UTF-8) is held aside
  until complete, so the cursor never lands inside one, and inserted only if `line_add()`'s
  rule accepts it.
- **Words**, as bash: Ctrl-W deletes back to whitespace (`unix-word-rubout`, so a path goes
  whole); Alt-B/F/D and Alt-Backspace use letters and digits (any non-ASCII character counts
  as one), so `fetch https://a.b/c` stops at each `/` and `.`.
- **Rendering** is separate from editing: from the state before and after a key, the prompt's
  width and the terminal's width, `lineedit_render()` produces the bytes to send: text, and
  cursor moves through `shell_term_ctl()`. Keeping it pure makes every redraw testable without
  a terminal.
- **Bytes per key are small:** moving sends a cursor move, not the line; an insert or delete
  in the middle redraws from the cursor to the end only, then moves back. SSH's 2 KB per-pass
  budget is never near: the worst case is one full line (≤ SHELL_LINE_MAX columns) plus moves.

## 3. Lines longer than the terminal (D1)

Both choices need the width.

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
2. **Console:** ask the terminal at each prompt only when the width isn't known, with the
   pager's sequence, and update on a reply. Answers come back through `keys_feed()` as
   `KEY_CURSOR_POS` (accepted only after asking, as `fsterm.c` does).
3. **Fallback: 80 columns.** A terminal that never answers and is narrower will show a long
   line wrongly while editing; the line itself is still right. Ctrl-L (redraw, optional in
   #355) asks again.

## 4. Output in the middle of editing

Log lines on the console and chat messages arrive while a line is being typed:
`shell_hide_input()` erases the input and `shell_show_input()` redraws it. With a cursor and
several rows: hide moves up to the prompt's row and erases to the end of the screen
(`ESC[J`); show redraws prompt and line, then moves the cursor back to its column. Same
renderer.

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
  at session end.

## 6. Tests

- `tests/test_lineedit.c` (new, pure): every binding, mid-line insert and delete with 2-, 3-
  and 4-byte characters and wide characters, word boundaries, kill and yank, and the renderer's
  output for wrapped lines (pending wrap, a wide character at the edge, the cursor crossing
  rows both ways).
- `tests/test_shell_line.c`: bindings through `process_input()`; Tab at the cursor; history
  after an edit; the secret prompt (cursor keys ignored, nothing in the kill buffer); output
  arriving mid-edit; the wipe at session end.
- A fuzz target over random keys: the line stays valid UTF-8 and the cursor on a boundary.
- dev-1: SSH (OpenSSH) and the console (picocom), with a line longer than the terminal.

## 7. Decisions (the user's)

- **D1 Long lines:** A, wrap across rows (recommended), or B, one row scrolled sideways.
- **D2 Secret prompts:** append/Backspace only (recommended, as #355 suggests), or full
  editing.
- **D3 Words:** bash's split (recommended): Ctrl-W to whitespace, Alt keys at
  letters/digits; or one rule for all.
- **D4 Console width:** ask the terminal when unknown, fallback 80 (recommended); or always 80.
- **D5 Scope:** the #355 table first; Ctrl-L, Ctrl-T and Ctrl-R as a later phase
  (recommended).

## 8. Phases

1. `lineedit.c` (state, edits, words, kill buffer) + host tests + fuzz target; Alt-D and
   Alt-Backspace in `keys.c`.
2. The renderer for one row and for wrapped lines; widths from SSH and the console query.
3. Wiring into `process_input()`, hide/show input, Tab at the cursor, questions, the secret
   prompt; `test_shell_line.c`; the man page (`man/intro.txt`) and bundle. dev-1 run.
4. (Later, if wanted) Ctrl-L, Ctrl-T, Ctrl-R.
