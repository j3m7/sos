# tui: full-screen widgets for Lua

Forms, lists and prompts for full-screen programs (geom's editor first), over SOS's
`sos.screen` on the board and over ANSI sequences and a raw terminal on a workstation
(`tui_ansi.lua`, the same calls). It uses only `sos.screen` and plain Lua, nothing else from
`apps/`, so it moves into SOS as a copy when an SOS tool needs it (geom/DESIGN.md §12a).

```
lua tui/demo.lua                 # the demo, a small wing editor, on a workstation
lua tui/tests/tui.lua                # the tests (a fake screen; no terminal needed)
lua apps/tui/demo.lua            # on the board: copy demo.lua to ~/apps/tui first
```

A program on a workstation puts `tui/` on `package.path` first (as `demo.lua` does); on SOS a
script finds `tui.lua` beside itself, or wherever its own path adds.

## The calls

| Call | What it does |
| --- | --- |
| `tui.run(fn)` | open the screen, call `fn(scr)`, close the screen however `fn` ends (an error is raised again once the terminal is the shell's) |
| `tui.open()` | the screen: `sos.screen.open()` on SOS, `tui_ansi.open()` elsewhere |
| `tui.width(s)`, `tui.cut(s, w)`, `tui.drop(s, n)`, `tui.fit(s, w [, "l"/"r"/"c"])` | text by columns: wide characters take two, combining marks none |
| `tui.canvas(scr)` | a frame built from pieces: `c:begin()`, `c:put(r, col, text [, attrs])` (a later piece over an earlier one), `c:fill(r, col, w [, attrs [, ch]])`, `c:cursor(r, col)` or `c:cursor()`, `c:show()` (sends only the rows that changed), `c:resize()` after `"resize"` |
| `tui.lineedit(text)` | a one-line editor: `e:key(k)` gives `"enter"`, `"cancel"` (Esc, C-g), `true` (used) or `false`; `e:text()`, `e:set(text)`, `e:draw(c, r, col, w [, attrs])`. Keys: the arrows, Home/End, C-a/C-e, Backspace, Delete, C-k, C-u, C-left/C-right |
| `tui.list{count=, item=fn(i, w) -> text, enter=fn(i)}` | a list with a selection: Up/Down, PgUp/PgDn, Home/End, Enter |
| `tui.grid{columns=, count=, cell=, edit=, clear=}` | rows of fields: the arrows move between editable cells, Enter or a digit edits, Enter/Up/Down/Tab keep the value (`edit(row, col, text)` returns `true`, or `nil` and why, shown on the message row), Esc drops it, Delete calls `clear(row, col)` (back to inheriting). `cell(row, col)` gives the text and its attributes (`"dim"` for an inherited value). `value(row, col)`, if given, is what an edit starts from when the cell shows it rounded. A column with `choices = {...}` steps through them with Enter or Space. `spill = true` leaves Up on the first row and Down on the last to the app (to move between grids) |
| `tui.app{panes=, draw=, key=}` | the loop: draws (`draw(app, canvas)` for the rest of the screen, then each pane at `place(rows, cols) -> r, col, h, w`), gives a key to the focused pane, Tab to the next pane, the rest to `key(app, k)`. `app:ask(prompt [, text])` (a line on the message row, `nil` if cancelled), `app:confirm(prompt)`, `app:message(text)`, `app:quit()` |

**Esc on SOS:** a lone Esc can't be told from the start of a key's escape sequence, so SOS's
key decoder lets it swallow the key after it (`src/shell/keys.h`). Esc works on a workstation, but
a program shouldn't depend on it: C-g cancels an edit or a question as Esc does, and a program's
own keys should have a letter.

Attributes are `sos.screen`'s words: `bold`, `dim`, `underline`, `reverse`, a colour and
`on_<colour>`. Keys are its names: `"up"`, `"enter"`, `"tab"`, `"C-s"`, `"a"`, `"é"`, `"resize"`.
Ctrl-C stops the program on both (on a workstation `tui_ansi` closes the screen and raises
`interrupted`).

## Status (2026-12-19)

- Checked on dev-1 (a Pico 2 W without PSRAM) with the demo, over `sos.screen`: drawing,
  editing a field with the figures following, a panel added, a rename through `ask`, quit
  through `confirm`. The same keys give the same screen on a workstation in a pseudo-terminal.
- `sos.screen` is in SOS's main from f7b10309 (#1439): a board needs an image at least that new.
- Missing until geom needs them: Shift-Tab (SOS doesn't decode it), menus that drop down, a
  scrolling text view.
