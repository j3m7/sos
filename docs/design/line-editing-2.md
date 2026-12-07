# Line editing, phase 4: Ctrl-L, Ctrl-T, Ctrl-R (design note)

Status (2026-11-29): built (#371; the PR's dev-1 run in §8). The design passed review, and the
user decided D1-D8 on 2026-11-29, each as recommended (§9). Where the build differs from this
note, the code and [src/shell/README.md](../../src/shell/README.md) are the reference. The
differences found while building:
- **A search that ends, by Ctrl-C or with nothing matched, leaves no copy of the line typed
  before it in `draft`** (`history_edited()` only wipes the draft for a recalled line).
- **A query never starts with a zero-width character**: the cursor would land between a
  character and its marks.
- **The prompt is written without `shell_printf()`** during a search, so no printf buffer holds
  a copy of the query. This note builds on [line-editing.md](line-editing.md) (phases 1-3, merged), and keeps
its rules. Where they differ, the code and [src/shell/README.md](../../src/shell/README.md) are
the reference.

| Key | What it does |
|---|---|
| Ctrl-L | Clears the screen and draws the prompt and line again. On the console it also asks the terminal's width again (§2). |
| Ctrl-T | Swaps the character before the cursor with the one under it (bash's `transpose-chars`, §3). |
| Ctrl-R | Searches the command history backwards, one character at a time (`(reverse-i-search)`, §4). |

## 1. Rules carried over from phases 1-3

- **One render per input batch.** Keys change the state; `edit_flush()` brings the screen up to
  date once, at the end of a `shell_poll()` pass, or before anything prints below the line.
  The new keys keep this rule (§2.3, §4.6).
- **No control sequences without a terminal.** An SSH session without a pty-req (`ssh -T`, as
  the board scripts use) drops all three keys, as it drops them today (`editing()` is false,
  and bytes below 0x20 are never inserted).
- **Secret prompts: typing and Backspace only** (decision D2 of phase 1). Nothing typed at a
  secret prompt reaches the kill buffer, the history or the new search buffers (§5).
- **A lone Esc can't be detected.** `keys_feed()` can't tell a lone Esc from the start of a
  sequence, so Esc swallows the next key (`keys.h`). This matters for Ctrl-R's cancel key (§4.4,
  D5).
- **Full-screen programs keep their own Ctrl-L.** The editor and the pager already treat
  `CTRL('L')` as a full repaint plus a size re-ask (`editor_invalidate`, `screen_invalidate`).
  Raw-mode programs get the key as they do now. While a job runs, Ctrl-L, Ctrl-T and Ctrl-R are
  typed ahead (`stash()`) and handled at the next prompt, like any key.

## 2. Ctrl-L: redraw, and the console's width

### 2.1 What it does

All three keys work the same over SSH (with a terminal) and on the console. Only Ctrl-L's width
question (§2.2) is the console's own: an SSH session already knows its width from
window-change.

On a terminal, at the command prompt, at any question (a secret one included, §5), and during
a search (§4):

1. Clear the screen: `ESC[H ESC[2J`, sent through `shell_term_ctl()`. Not `ESC[3J`: the
   scrollback stays.
2. Draw the prompt (the search prompt during a search), then the line, with the cursor where
   it was in the line.

The line, the cursor, the history position and the kill buffer don't change. Ctrl-L isn't an
edit: `history_edited()` isn't called, so a recalled line stays recalled.

With D1's alternative (redraw in place), step 1 would be `edit_erase()` (back to the prompt's
first row, `ESC[J`) instead of the clear. §9 explains why this note recommends the clear.

### 2.2 The width

- **SSH:** the width is `io->columns()`, which already follows window-change
  (`session_columns()`, the resize callback). Ctrl-L doesn't ask the terminal (D3). The redraw
  uses the latest width, so after a missed or late window-change, Ctrl-L redraws for whatever
  wolfSSH last reported.
- **Console:** after the clear, the shell asks again whatever the line's length, with the same
  bytes as phase 3's lazy query: `ESC 7`, `ESC[999;999H ESC[6n`, `ESC 8`. The cursor is at the
  home position after the clear, so `ESC 8` returns it there. Then:
  - **The wait is non-blocking and the drawing is held.** `width_query` goes to `WQ_ASKED` with
    a new flag, `redraw_held`. `edit_flush()` draws nothing while the flag is set. Keys typed
    meanwhile still change the line, in order. `shell_poll()` waits up to `WIDTH_WAIT_US`
    (320 ms; 64 passes before #1079 let a job skip the pass's sleep). The main loop and the other sessions keep running.
  - **Answer** (`KEY_CURSOR_POS` while `WQ_ASKED`, at least 10 columns): `console_cols` takes
    it. The flag clears, and the prompt and line are drawn at the new width in the same pass.
    Over USB CDC the answer usually arrives in the next pass, so the screen is blank for
    about 5 ms.
  - **No answer within `WIDTH_WAIT` passes:** the flag clears and the drawing uses the last
    width the console reported. If it never reported one, 80 is used (D2). The shell doesn't
    ask again until the next Ctrl-L.
  - **A late answer** (after the wait) is dropped, as today: `process_input()` takes
    `KEY_CURSOR_POS` and `width_answer()` ignores it outside `WQ_ASKED`. It never becomes typed
    text.
  - **A key that prints ends the wait early:** Enter, Tab, Ctrl-C, Up/Down and Ctrl-D (logout)
    first draw the prompt and line at the width known then, so what they print follows a line
    on screen. An answer that still arrives within the wait is taken, and the next
    `edit_flush()` redraws at the new width (phase 3's width-change path).
  - **Ctrl-L again during the wait:** clears again but doesn't ask twice. The one question
    still counts.
  - **Output during the wait** (a log line, a `wall` message): `shell_hide_input()` erases
    nothing, because nothing of the prompt or line is shown yet, and `shell_show_input()` draws
    nothing while the flag is set. The prompt and line appear below the message when the wait
    ends.
- **After Ctrl-L**, phase 3's lazy rule stays satisfied (`WQ_DONE`): long lines don't cause
  another question. A scripted console session sees the query bytes only if it sends Ctrl-L.

### 2.3 Batching

Ctrl-L sets a flag, `redraw`, and the clear and draw happen in `edit_flush()` at the end of
the batch. Three Ctrl-Ls in one batch clear once, and characters typed after Ctrl-L in the
same batch are part of the one draw. Cost per batch: 7 bytes of clear, the prompt, and the
line (at most `SHELL_LINE_MAX` columns plus moves). That's within phase 1's bound of one
redraw per batch.

## 3. Ctrl-T: transpose characters

A new function in the pure module: `bool lineedit_transpose(lineedit_t *le)`. "Character"
means a visible character: a base character and the zero-width characters after it, as for
Left/Right. Behaviour, as bash's `transpose-chars`:

| Where the cursor is | Effect | Cursor after |
|---|---|---|
| At 0, or the line has fewer than 2 characters | Nothing (false) | Unchanged |
| At the end | Swaps the two characters before the cursor | At the end |
| Inside the line | Swaps the character before the cursor with the one under it | After both |

- **How:** a byte rotation of the two adjacent ranges. The length is unchanged, the text stays
  valid UTF-8, and the cursor stays on a boundary. A pair can't start with a zero-width
  character, since each range starts with its base, so the line still never starts with one.
  Wide characters move as a whole.
- **Edits:** `history_edited()` if anything changed. The kill buffer isn't touched.
- **Drawing:** `lineedit_render()` redraws from the first changed column to the end of the line,
  as for any mid-line edit.
- **Secret prompt, or no terminal:** nothing happens.

## 4. Ctrl-R: reverse incremental search

### 4.1 Where

Only on a terminal, at the command prompt. Not at any question: answers aren't commands, and
`history_key()` already refuses there. Never at a secret prompt. Elsewhere the key does nothing,
as today.

### 4.2 State, in `shell_t`

```
search.on, search.failed      bool
search.q[SEARCH_MAX], q_len   the query (valid UTF-8, typed characters only)
search.entry                  the history entry matched, counted back from the newest (-1 none)
search.before_pos             history_pos when the search started (for Ctrl-G)
search.before_cursor          the line's cursor then (the line itself goes into draft, as Up)
search.last[SEARCH_MAX], last_len   the previous query, for Ctrl-R Ctrl-R
```

`SEARCH_MAX` is 64 bytes: a query longer than that is unlikely to be needed to find one of the
~1 KB of history. A character that doesn't fit isn't added (no bell, the same as a full
line).

**The match lives in the edit buffer.** While searching, `sh->le` holds the matched entry
(`lineedit_set`), with the cursor at the match's start. The line typed before the search
waits in `draft`, exactly as before Up. So accepting the match just leaves search mode, with
no copy needed, and Up/Down afterwards work as usual.

### 4.3 What the screen shows

The search prompt takes the place of the normal prompt: `(reverse-i-search)'<q>': `, or
`(failed reverse-i-search)'<q>': ` when the query matches nothing older. The line after it is
`sh->le`, drawn by the existing renderer with `prompt_cols` set to the search prompt's width. So
wrapping, wide characters, and output arriving mid-search (hide/show) all work as for the
normal line. `prompt()` builds the search prompt in a buffer on the stack (at most
19 + 64 + 3 bytes) when `search.on` is set.

### 4.4 Keys during a search

| Key | Effect |
|---|---|
| A printable character (complete UTF-8, `line_add()`'s rules) | Added to `q`. The search runs from the current match toward older entries; the current entry counts, so a longer query can stay on it. Found: `le` shows the entry, `failed` clears. Not found: `failed` is set, and `le` keeps the last match. |
| Ctrl-R | The next older entry that matches. With an empty `q`, takes `last` first (bash). None older: `failed`. |
| Backspace | Removes the last character of `q` and searches again from the newest entry (D6). An empty `q` keeps the line shown. |
| Enter | Ends the search with the match in the line, then runs it, as bash does (D4). If nothing ever matched, the line typed before is still in `le` and runs. |
| Ctrl-G | Cancels: the line from before the search (the draft, or the entry Up had shown, from `before_pos`), with its cursor, and the normal prompt. |
| Ctrl-C | As at the prompt: `^C`, the line discarded, a new prompt. |
| Up / Down | Ends the search with `history_pos` = the matched entry, then moves from there. Down past the newest gives back the line typed before the search. |
| Ctrl-L | Clears and redraws the search display (§2). The search goes on. |
| Esc | Not bound (D5). It swallows the next key, as everywhere in the shell. |
| Any other key (Left/Right, Home/End, Ctrl-A/E/K/U/W/Y/T, Alt keys, Delete, Ctrl-D, Tab) | Ends the search with the match in the line and its cursor at the match, then acts as usual (bash). |

**Matching:** a byte substring, case-sensitive, as bash's default. The query is valid UTF-8 of
whole characters, so a byte match is a character match. The line being typed isn't searched,
only history entries.

**One stop per entry (D7):** the match shown in an entry is its last occurrence (the first one a
backwards scan meets, as bash's first stop), and Ctrl-R moves to the next older entry.
`history_add()` already drops a command that repeats the newest, so adjacent duplicates don't
cost a stop.

**Ending a search** saves `q` into `last` (for Ctrl-R Ctrl-R), wipes `q`, and clears `on`.
Then `edit_flush()` redraws with the normal prompt.

### 4.5 History position

After accepting, `history_pos` is the matched entry, and `draft` still holds the line typed
before the search. Editing the accepted line calls `history_edited()`, which wipes the draft,
the same as editing a line Up recalled. Enter runs the line, and `history_add()` makes it the
newest entry (or drops it when it repeats the newest).

### 4.6 Batching

Changing `q` or `failed` changes the prompt, so `edit_flush()` does erase, prompt and draw once
at the end of the batch, behind a new flag, `prompt_dirty`. A change only to `le` with the same
prompt goes through `lineedit_render()`. A pasted 64-character query is one redraw, not 64.
Enter, Up/Down and Ctrl-C end a batch as today.

## 5. Secret prompts, questions, and no terminal

| | Command prompt | Question | Secret prompt | No terminal (`ssh -T`) |
|---|---|---|---|---|
| Ctrl-L | Yes | Yes | Yes (D8) | Nothing |
| Ctrl-T | Yes | Yes | Nothing | Nothing |
| Ctrl-R | Yes | Nothing | Nothing | Nothing |

- **Ctrl-L at a secret prompt** clears the screen and draws only the prompt. A secret prompt
  never draws what was typed, so the redraw shows neither the secret nor its length.
- **No new data is shown.** Ctrl-R displays history entries, which Up already shows. Answers to
  questions, secret or not, never enter the history (`answer_question()` doesn't call
  `history_add()`).
- **Wipes:**
  - `q` is wiped (volatile, as `wipe()`) whenever a search ends: accept, Ctrl-G, Ctrl-C, Enter.
  - `last` is wiped with the history: `shell_clear_history()`, called by
    `shell_discard_input()`, at logout, at login, and at session end. A query is typed text and
    can hold part of a secret typed in a command line.
  - The `shown` copy of the search display is wiped as today (`shown_forget()`).
  - The search prompt buffer lives on the stack and is wiped before `prompt()` returns.
- **A session that ends mid-search** (an SSH disconnect, or `shell_bind()` for a new session)
  ends the search through the same wipes. A new session never starts in search mode.

## 6. Memory and cost

- **RAM:** `q` (64) + `last` (64) + about 16 bytes of state, about 144 bytes per shell. Plus
  2 flags (`redraw`, `redraw_held`; `prompt_dirty` shares a byte). There are four shells: the
  console's (static, `main.c`) and up to `SOS_SSH_MAX_SESSIONS` (3) SSH sessions. That's about
  600 bytes of `.bss` in all, and no heap.
- **Stack:** `prompt()` gains a buffer of about 96 bytes during a search, well inside
  `-Wstack-usage=1536`.
- **Flash:** an estimated 1.5-2 KB of code (search, transpose, the redraw states).
- **Time:** a search scans at most `SHELL_HISTORY_BYTES` (1 KB) per key, which is microseconds.
  Output per batch is bounded by one redraw (§2.3, §4.6).

## 7. Tests

**`tests/test_lineedit.c`** (pure), for `lineedit_transpose`:
- in the middle and at the end;
- at 0, and on a 1-character line (no-ops);
- 2-, 3- and 4-byte characters, and wide characters;
- a base with combining marks, which moves whole;
- the cursor afterwards, and the kill buffer untouched.

**`tests/fuzz/fuzz_lineedit.c`:** add transpose to the operations. The invariants stay: valid
UTF-8, the cursor on a boundary, no leading zero-width character.

**`tests/test_shell_line.c`** (through `process_input()`, screens checked with `vt_model.h`):
- Ctrl-L over SSH:
  - the clear, then the prompt and line, and `screen_shows_line()` at the session's width;
  - a recalled line still recalled;
  - three Ctrl-Ls in one batch give one clear;
  - at a question;
  - at a secret prompt: the prompt redrawn, and none of the typed bytes in the output;
  - no pty: no bytes at all.
- Ctrl-L on the console:
  - the query bytes follow the clear, and nothing is drawn until the answer;
  - an answer of 60 draws at 60 (vt_model at width 60);
  - no answer within `WIDTH_WAIT` passes draws at the last known width, or at 80 if none was
    known (D2);
  - a late answer is dropped and never inserted;
  - Enter during the wait draws, then runs the line;
  - a second Ctrl-L during the wait sends no second query;
  - a log line during the wait (hide/show) is followed by the prompt and line.
- Ctrl-T: through the shell, the line and screen checked; at a secret prompt nothing changes;
  no pty: nothing.
- Ctrl-R:
  - newest match first, Ctrl-R again goes older, and the failed prompt keeps the last match;
  - Backspace searches again;
  - Ctrl-R Ctrl-R reuses the last query;
  - Enter runs the match, and it becomes the newest history entry;
  - Ctrl-G restores the line and its cursor, including when Up had recalled an entry;
  - Ctrl-C discards the line;
  - Right ends the search with the cursor at the match;
  - Up after accepting goes older than the match, and Down gives back the draft;
  - a wide-character query, and a query and match that wrap at width 40;
  - a 64-byte pasted query: one redraw, output bounded;
  - Ctrl-R at a question, at a secret prompt, and without a pty does nothing;
  - `q` is all zeros after the search ends, and `last` after `shell_clear_history()` and at
    session end;
  - a log line mid-search redraws the search prompt.
- The existing tests are unchanged: the bytes of every phase 1-3 path stay the same.

## 8. Board check (dev-1)

With the pyte driver from #355's run: `term.py` on `ssh -tt`, and on the console, answering
`ESC[6n`.

1. **SSH (OpenSSH, pty):**
   - Ctrl-L at the prompt, mid-line, and on a wrapped line: the screen is cleared, and the
     line and cursor are right.
   - Resize the pty, then Ctrl-L: drawn at the new width.
   - Ctrl-T in the middle and at the end, including on a UTF-8 line.
   - Ctrl-R: find, Ctrl-R again, a failed search, Backspace, Enter runs, Ctrl-G restores,
     Right edits.
   - A `wall` message from a second session mid-search.
2. **SSH without a pty (`ssh -T`):** the smoke script passes unchanged, and Ctrl-L, Ctrl-T and
   Ctrl-R send no bytes back.
3. **Console:**
   - Narrow the terminal (pyte: answer a smaller width), type a long line, then Ctrl-L. The
     query is sent once and the line is drawn at the new width. This is the case #371 exists
     for.
   - The same with the driver not answering: drawn at the last width after about 320 ms, and
     the board otherwise responsive meanwhile (a second SSH session answers).
4. **Secret prompt** (`passwd`, or the console's `Password:` prompt after `logout`):
   - Ctrl-L redraws only the prompt.
   - Ctrl-R and Ctrl-T do nothing.
   - The wipes (§5) are checked by the host tests only: no board command shows these buffers.
5. `tools/board/smoke.py` passes, and dev-1 goes back to main.

## 9. Decisions (the user's, 2026-11-29: each as recommended)

- **D1 Ctrl-L: clear the screen as bash does, or redraw in place?** Recommended: **clear**
  (`ESC[H ESC[2J`, keeping the scrollback). The case #371 exists for is a resized console
  window. After a resize, many terminals (VTE, kitty, Windows Terminal) re-wrap the old rows,
  so the shell's record of which row the prompt is on (`shown_row`, computed at the old width)
  no longer matches the screen, and an in-place redraw leaves pieces of the old line behind.
  Starting from the home position needs no such knowledge. It's also what Ctrl-L does in
  bash, zsh, the SOS editor and the pager. Cost: the screen's other output goes, but stays in
  the scrollback.
- **D2 Console, no answer to Ctrl-L's question:** keep the **last width the console reported**
  (recommended), or fall back to 80. The last reported width is the better guess when a
  terminal stops answering, and it's what phase 3's code already does after a timeout. Falling
  back to 80 would need extra code.
- **D3 SSH: trust window-change, or ask the terminal too?** Recommended: **trust
  window-change**. It's exact, it costs nothing, and OpenSSH and PuTTY send it. wolfSSH needed `WOLFSSH_SHELL` for it, which the #355 board run found and fixed. A query over
  SSH would add a round trip and question bytes for clients that never answer.
- **D4 Ctrl-R, Enter:** **runs the line**, as bash and zsh do (recommended); or only puts the line
  in for editing (fish-like). Any editing key already puts it in without running, so both
  needs are covered with bash's rule.
- **D5 Ctrl-R, cancel keys:** **Ctrl-G restores the line from before the search, Ctrl-C
  discards it** (recommended, as bash). **Esc is left unbound:** a lone Esc can't be told from
  a sequence's start (`keys.h`), so it would swallow the next key. The alternative is to treat
  an Esc left at the end of a poll pass as a lone Esc. That works on a whole-packet terminal,
  but turns an arrow key split across two reads into Esc plus `[A` typed as text. Revisit if
  people ask.
- **D6 Ctrl-R, Backspace:** **search again from the newest entry** with the shorter query
  (recommended: no state beyond `q`); or, as bash does, go back to the match before the last
  character was typed (a stack of up to 64 positions, about 256 bytes per shell).
- **D7 Ctrl-R, stops per entry:** **one per entry** (recommended: the history is small, and a
  command found once is the command wanted); or every occurrence within an entry, as bash.
- **D8 Ctrl-L at a secret prompt:** **allowed** (recommended): it redraws only the prompt,
  which shows nothing of the secret, and a cluttered console at the password prompt is when
  people reach for it. Or do nothing there, as with Ctrl-T.

## 10. Phases

One PR, or two if review prefers smaller ones:

1. Ctrl-L (SSH redraw; console re-query and held drawing) and Ctrl-T: `lineedit_transpose()`,
   tests, fuzz.
2. Ctrl-R: search state, keys, prompt, wipes, tests.
3. The man page (`man/intro.txt`'s key table), the bundle and `docs/commands.md`
   (`tools/man-bundle.sh`), `src/shell/README.md`, `docs/feature-review.md`. Then the dev-1 run
   (§8), and this note's status line, plus line-editing.md's.
