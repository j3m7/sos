# edit: the full-screen programs

`edit <file>` (the editor) and `more <file>` (the pager) run full screen on the console or over
SSH; the keys are in the manual pages [man/edit.txt](../../man/edit.txt) and
[man/more.txt](../../man/more.txt). The editor edits a file
of up to 128 KB (less while the heap has less to spare); the pager reads a file of any size, or a
text in RAM (`edit_view()`).

## `screen.c`: what they share of the screen (pure C, host tested)

- **Layout:** each character takes the columns `charwidth()` gives (two for CJK and most emoji,
  none for combining marks), a tab up to the next multiple of 8; a letter and its combining marks
  (up to `SCREEN_MAX_MARKS`, 2) are one unit, and a mark beyond that or with no letter to go on
  shows as `?`. A wide character cut by either edge of the screen shows as spaces. All of this is
  one function, `screen_unit()`, so layout, cursor and drawing agree; and since each column holds
  one unit of at most 12 bytes, with at most one attribute switch (4 bytes: the pager's
  reverse-video search matches) before it, a row's output is bounded by its width
  (`SCREEN_ROW_BYTES_FOR(cols)`: 16 bytes a column and 20 for the row, 1300 bytes at 80 columns,
  6420 at the 400-column limit) whatever the text holds. Controls, invalid UTF-8 and the code points
  `termtext_hidden()` names show as `?`, so nothing in a file can send the terminal a sequence or
  hide what its bytes are. Lines don't wrap; the view scrolls sideways.
- **Frames** (`screen_draw()`): the program gives three callbacks (start of a frame, render row
  r, where the cursor goes); the driver sends only rows that changed (a hash of what each row
  shows), a row at a time, as many as the caller has room for, in pieces when the caller has less
  room than a row (SSH takes 2048 bytes a pass, a 400-column row of emoji can be more), and
  restarts the frame if something changes in between (a row cut short goes out to its end first,
  so the terminal never sees a cut sequence). Typing a character in the editor sends one text
  row, the status bar and the cursor.
- **The row scratch** a row is rendered into and sent from is the caller's, with room for a
  number of columns (`screen_set_row()`, `SCREEN_ROW_BYTES_FOR(cols)` bytes), and the screen is
  never wider than that: `screen_resize()` cuts a wider terminal to it. The full-screen host
  gives every view's screen its one buffer, as only the top view draws, sized to the terminal's
  width. `screen_finish_row()` hands over the rest of a row cut short, to send before another
  screen draws with the same buffer, or before the buffer is replaced. Every renderer has a host
  test that draws its worst rows (12-byte characters, every attribute switch it makes) into a
  buffer of exactly the bytes of each of several widths (`tests/rowscratch.h`), under the
  sanitizer: a renderer that needs more than its width's bound fails there.

## `prompt.c`: a view's bottom line (pure C, host tested, #964)

One `prompt_t` a view embeds, so no view handles UTF-8 Backspace, the length cap, the cancel
keys or the line's drawing by itself. The editor's "Search: ", "Replace: " and "With: ", its
replace questions, and the pager's "Search: " all go through it.

- **A text prompt** (`prompt_ask()`): a label, a text to start from (the last search, for
  "Replace: "), a cap of at most 64 bytes, and the key that opened it. Enter answers; Ctrl-C,
  Ctrl-G, Ctrl-Q and the opening key cancel. Backspace takes a whole character, and only whole
  characters go in: one that doesn't fit at the cap is refused, so an answer never ends in half
  a character.
- **A choice** (`prompt_choose()`): a question and the letters that answer it ("yna"), in either
  case. The same three keys cancel; any other key leaves the question open.
- **A message** (`prompt_message()`): until the next key, cut to 127 bytes on a character's
  boundary. `prompt_progress()` stays over keys until it is replaced or cleared (for a line
  that follows something, such as a sync). A message that arrives under an open text prompt or
  choice shows when it closes, so a sync's words don't hide a question.
- **Keys:** the view gives `prompt_key()` each key first, and acts on what it returns: not the
  prompt's (nothing was asked; a message is gone with the key), still typing, entered, chosen,
  or cancelled. The view keeps only which question is open (`finding`, `replacing`).
- **Drawing:** `prompt_row()` renders the line and `prompt_cursor()` places the cursor after a
  text prompt's text, both laid out as `screen_put_text()` does, so the rules are screen.c's. On
  a narrow terminal (#1343) a text prompt shows the end of its text, where the typing is, and a
  choice its question up to the '?' and then its keys: "replace? (y/n/a)". A view whose bottom
  line is also its status row (the pager) asks `prompt_shown()` first.
- **The host** puts what it has to say (an open refused, what a view above said as it closed)
  straight into the view's `prompt_t`, which the view hands over when it starts.

## `editor.c`: the editor's text and keys (pure C, host tested)

- **Text** is bytes in a gap buffer, allocated whole at the editor's limit: what edit.c found the
  heap could spare when the file was opened, at most `EDITOR_MAX_TEXT` (or `mem limit edit` in a
  test build). The cursor moves a UTF-8
  character at a time (a letter and its marks as one). A file with CRLF line ends is edited with
  LF and saved with CRLF again (`editor_export()`).
- **Keys** come from `keys.h`; `editor_key()` returns what the caller must do: save, quit, or ask
  the terminal for its size. Ctrl/Alt+arrows and Alt+B/F move by word, Ctrl+Home/End to the ends.

## `pager.c`: the pager's window and keys (pure C, host tested)

- **Source:** a `pager_source_t` is a size and a `read(off, buf, n)`; a window of it
  (`PAGER_WINDOW`, 16 KB, or the whole text if smaller) is held in RAM, loaded around whatever is
  needed (forward from an offset, or ending at it for a scan backwards), so a file larger than
  memory reads the same as a small one. Finding line starts and ends, searching and counting all
  go through the window.
- **Lines** are separated by `\n`; a text ending in one has no empty line after it. Line numbers
  are counted as the view moves from the start; the total (and so the number of the last
  screenful) is counted in one pass over the text the first time it is needed: the end key, or a
  search that lands in the last screenful. The end of the text is found by walking back from it,
  so paging forward never reads the whole file.
- **Keys** (less-like): Space/b, j/k, d/u, g/G, Left/Right, `/` and `n`, q; Ctrl-F, Ctrl-Q, Ctrl-C
  and the arrows as in the editor. One status row: name, `lines a-b[/total]` and a percentage or
  `END`; it shows the search prompt or a message instead. A program that opens the pager on top
  of its own view (`view.c`, below) can take any of these keys for itself before the pager
  sees them.

## `list.c`: a list of rows (pure C, host tested, #966)

Rows of text with a cursor row, scrolled and searched: the mail reader's messages and folders,
and whatever else a program has many of. The list never holds its rows. It asks a **source**
(`list_source_t`) for the ones on screen, a row at a time, so a list of 20,000 rows costs what a
screenful does: its state is about 2 KB, all in `list_t`, with nothing allocated.

- **The source:** `count()`, asked when the list starts and at `list_changed()` only; `row(i)`,
  the row as plain text into the list's one buffer (`LIST_TEXT_MAX`, 512 bytes); `attr(i)`, bold,
  dim or underline (unread, deleted); and `window(first, n)`: the rows asked for next, told
  before every frame (the rows on screen) and before every step of a search (up to 64 rows). No
  row is asked for outside the last window told (a search step waits while a frame is part
  out), so a source that reads fixed-size records from the card (the mail index, #961) reads
  each window in one go and keeps it. It should: every frame asks for every row on screen (the
  frame driver then sends only the rows whose content changed).
- **Rows are text, not terminal output.** The list lays a row out with `screen_put_text()`, as
  the editor and the pager do: what a terminal could act on shows as `?`, and the row ends
  before a wide character the edge would cut. So a sender's name or a subject can't reach the
  terminal, and one function decides it for every list. `list_cell()` builds columns that line
  up by the same measure (a name with CJK or combining characters takes the columns it shows
  in). The list cuts the row to the width; a source that leaves its last column (a subject)
  uncut lets the search find what is past the screen's edge.
- **The screen:** the list's rows, the cursor's in reverse video across the whole width (the
  terminal's own cursor is hidden), and one bottom row. That row is the status (the title, the
  program's own words, the console's held log count, the position `12/480`; on a narrow screen
  the position is kept whole, then the words, then the title), or the prompt of a search or a
  row number (`prompt.c`), or the program's question, or a message until the next key.
- **Keys** (mutt's and `more`'s): `j` `k` and the arrows, PgDn or Space, PgUp or `b`, `g` or
  Home, `G` or End, a number then Enter (that row), `/` (also Ctrl-F and Ctrl-W) to search and `n`
  to search again, Ctrl-L to redraw, `q` (also Ctrl-Q and Ctrl-X) to leave. Enter and the keys
  the program names are the program's: `list_key()` answers `LIST_OPEN` or `LIST_KEY`, and the
  program reads the cursor's row. It names printable characters at `list_init()`, and other key
  codes with `list_bind()` (#1364): Tab, the left and right arrows (mutt's back and open),
  Delete, Backspace, control keys. The list's own keys stay the list's whatever is bound, and
  while a search runs every key is the search's (Ctrl-C stops it); Esc is no use (a lone Esc
  swallows the next key). The one exception is `g` and `G`: a program that names them in
  `list_init()` gets them (the mail reader's reply to all is `g`), and the list's go to the
  first and last row are then on Home and End (and Ctrl-Home and Ctrl-End) only. A list that
  doesn't name them keeps both.
- **The program's questions** (#1364): `list_ask()` opens a text prompt ("Save to folder: ")
  and `list_choose()` a choice ("purge 3 messages? (y/n)") in the bottom row, each with an id
  the program picks. Every key goes to it until it is answered or cancelled (Ctrl-C, Ctrl-G,
  Ctrl-Q); then `list_key()` answers `LIST_ANSWER` and `list_answer()` has the id, the text or
  the choice, or that it was cancelled. The question's words leave with the answer. Asking is
  refused (false) while the user has the row: a search running, the search or row-number prompt
  open, another question open. Rows may change while it is open; the cursor can't move.
- **Tags** are the program's to keep, by whatever names its rows (a message's UID), since the
  list only knows indexes and those move. What the list does for them: `;` before one of the
  program's keys hands that key over as "for the tagged rows" (`list_for_tagged()`), as in mutt.
  A program shows a tag in the row's text or its attributes.
- **Search** looks in the rows' text, from the row after the cursor on, wrapping once
  ("search wrapped around"); without a capital letter in what is searched for, ASCII case is
  ignored. It reads `LIST_SCAN_ROWS` (64) rows per step, the first step with the key and the
  rest one per pass (`list_step()` while `list_busy()`), so a long list on the card doesn't hold
  the main loop. Meanwhile the status row counts the rows, once a second; Ctrl-C stops it, `q`
  leaves, and other keys are dropped.
- **Rows changing underneath** (a sync, a delete): the program calls `list_changed(l, cursor)`.
  The count is asked again and everything drawn again. `cursor` is where the cursor's item is
  now, if the program can say (it noted `list_cursor()`'s item before the change); `LIST_KEEP`
  keeps the index. Either way the cursor is clamped to the rows there are and stays on the same
  row of the screen where it can, so new mail coming in above doesn't move what the user is
  looking at. It follows that `cursor` is not a way to move: "delete, then on to the next row"
  is `list_changed()` and then `list_goto()`, which moves the bar. A search under way is
  stopped, with a message.
- **Rows changing at known places** (#1364): a program that knows where rows came and went
  (new mail at the top, a message expunged) says so instead: `list_spliced()` takes splices,
  "at row `at`, `removed` rows went and `added` came in their place", applied in order. The
  list moves the cursor with its item (to the row now at its place if the item went), keeps it
  on its screen row where it can, and a search under way goes on: every row it hadn't looked
  at is still looked at once, and new rows among those are too; rows that come in where it has
  already been are not. Splices that don't fit, or a count that doesn't match them, fall back
  to `list_changed(l, LIST_KEEP)`.
- **Rows that only show something else** (a tag, a flag): `list_redraw()`. The count isn't
  asked and a search goes on.
- **The setters** (`list_set_status()`, `list_message()`, `list_set_empty()`,
  `list_set_log_waiting()`) start a frame only when what is shown changes, so a program can set
  its words at every step without the screen's rows being read again. `list_set_status()`, and a
  search's progress, draw the status row alone (`screen_row_changed()`): a program whose rows
  changed as well calls `list_redraw()`.

## `fshost.c`: the full-screen host (#963)

One raw-mode shell job (`shell_run_raw()`) that holds a stack of up to 4 views, so one
full-screen program can open another (the pager on a message, the editor on a draft) and get
back to where it was. `edit`, `more`, `man`, the pipe pager and `watch` are one-view users of it;
the mail reader (#967) will be the first command to stack them.

- **A view** is the program's own state, its screen, its bottom line (`prompt_t`, where the
  host's messages go), and callbacks (`fsview_ops_t`): a key; a step once a pass while on top,
  which returns when it next has work without a key (now, a time, or none); a resize; the held
  log count for its status row; the result of the view above it; stop (end what it runs: the
  pager's command, `watch`'s run, while its screen is still shown); free.
- **Keys** go to the top view, after the host has taken the terminal's own: a new terminal
  (`KEY_ATTACHED`, the top view redrawn whole), a window change and the size answer. A new size
  goes to every view, so one uncovered later is already laid out for it. Ctrl-L stays a view's
  key: it asks the host for the size (`fshost_ask_size()`). A program may hold its views to
  fewer rows than the terminal has (`fshost_max_rows()`: the mail reader's 65 on a board without
  PSRAM, where each row of its list costs memory); the terminal below them stays blank.
- **Each pass** the host steps the top view, counts the console's held log messages for it, and
  sends as much of its frame as the channel takes. With the frame out and no work now, it makes
  the job's one wait (wake-on-event.md §3.4): the earliest of the view's own time, the terminal's
  (`fsterm_due()`) and 1 s. Views below the top aren't stepped. The editor has no time of its
  own, so between keys it waits too (it was stepped every pass before the host).
- **Closing** (`fshost_close()`, from a view's key or step) happens in the next step: the view is
  stopped, a row of its cut short goes out to its end, and it is freed. The view under it gets
  the result and is redrawn whole. If it was the last, the terminal is given back first, and
  what the view said as it closed (`fshost_say()`, such as `watch`'s refused run) is printed to
  the shell after it; on a view above another, it goes to the next one's message line. The
  session's end (the job's cancel) stops every view from the top down, gives the screen back
  once, and frees them, silently.
- **Opening** a view on top (`fshost_open()`) first sends a row the current view has cut short
  to its end. A full stack refuses with a message on the current view. A view that can't get
  its own memory is the opener's to refuse; the view under it stays.
- **Memory:** about 4 KB while it runs on an 80-column terminal, in two blocks: the host (the
  terminal buffer, 2 KB, and a closing view's message) and the row scratch (1.3 KB at 80
  columns, 16 bytes a column: 6.4 KB on the widest screen, 400 columns). Both are zeroed when
  they are given back (they held what the views showed, and the editor's saves go through the
  terminal buffer). A view's own screen keeps only its row hashes and frame state (about 1 KB).
- **The row scratch follows the terminal's width** (#1332). The host starts with one for 80
  columns, the width of a screen before the terminal has said its own. When a size answer is
  wider than the scratch, the host takes a bigger block, sends a row cut short to its end from
  the old one, gives the old one back and hands the new one to every view on the stack. The
  bigger block comes after the views have sized their own memory from the heap's free space
  (the editor's text), so it is taken only from above the heap's reserve
  (`heap_alloc_or_reclaim_in()`). If there is none, the old
  one stays: the views get the new height at the width the scratch has room for, and the next
  size answer (a resize, Ctrl-L) asks again. The top view says "not enough free memory to draw
  N columns: using M" on its bottom line once that shows nothing else: under a question or a
  text prompt it would wait unseen, and a message just shown or progress would be lost, so the
  host waits for those to go. A view without a bottom line (`watch`) draws
  narrower without a word. A narrower terminal keeps the block it has (a window made narrower
  is often made wider again), so the scratch only grows while the job runs, to exactly the
  widest size seen.

## `taskscreen.c`: the screen of what runs on core 1

A view of the host for a script's `sos.screen` and a native program's screen calls (docs/design/native.md §13): rows
the task sends, keys that wait until it asks. The kind of task gives a table (`taskscreen_ops_t`): is it still
there, its other requests, its output (dropped meanwhile), its request for the screen and the answer, and the job
to go on with. `serve` only answers: it must not end or free the task, since the view looks at it after.
`taskscreen_abi.h` has the calls, the draw's format and the keys' numbers, which are a promise to native programs:
`keys.h`'s own codes change with every new key, so `lsv_key_code()` turns them into those.

## `fsterm.c`: the terminal side of a full-screen job

Held by the host, one per job: the alternate screen with autowrap off (so a wide character
can't push a row onto the next one; rows are erased before they're drawn, so a full row keeps its
last character); the size query on start and Ctrl-L (the cursor is moved to row and column 999
and asked where it is, `ESC [ 6 n`; the answer is the size, and the first frame waits up to 0.5 s
for it); sending each frame as the channel's free space allows (`shell_write_space()`); on the
console, counting the log messages held while the job runs (`shell_raw_mode()`, `log_pending()`),
once a second, for the status bar; and giving the screen back at the end.

## `fsedit.c`: the editor as a view (#965)

The editor (`editor.c`) as a view of the host, for any program: the view's callbacks (a key, a
new size, the held log count, free) and how much memory the text gets. What the text is and
where Ctrl-S puts it belong to its **client**, through two callbacks (`fsedit_client_t`):

- **`save`**, on Ctrl-S: the client reads the text with `editor_export()` into the host's
  terminal buffer (lent for the call), a piece at a time, stores it where it likes, and answers
  with `fsedit_saved(ok, message)`. A failed save leaves the text "modified", so quitting warns
  and Ctrl-S tries again.
- **`closed`**, once, after the view and its memory are gone: how it ended, as two flags.
  `FSEDIT_SAVED`: a save went through at least once. `FSEDIT_DISCARDED`: changes made since the
  last save were dropped (Ctrl-Q twice, or the session went away, which `cancelled` tells
  apart). Neither: nothing was changed. The same flags are the host's result for the view
  underneath, which gets them after `closed`.

A client makes the view (`fsedit_new()`), gives it its text (`fsedit_open()` returns the buffer
to fill, so a file is read straight in with no second copy, then `fsedit_opened()`; or
`fsedit_open_text()` for text already in RAM), and shows it: `fsedit_run()` as a command's first
view, or `fsedit_show()` over the view on top now. Until it is shown the view is the client's to
give back (`fsedit_discard()`), and `closed` isn't called.

- **Memory:** the text's buffer is allocated whole when it is opened, for the text plus 32 KB
  of typing room, so it never has to grow while typing (a realloc would hold the old and the new
  block together) and a small text costs little while an editor sits open. The room is less when
  the heap has less to spare: 64 KB stays free (`HEAP_RESERVE`, what a TLS handshake needs), and
  if no block of that size can be had the room is halved, down to 1 KB. On a board with a PSRAM
  pool (the Plus 2 W) a text the client allows there (`fsedit_open()`'s `bulk`; `edit` allows any
  path but a protected one, docs/design/psram.md §3.3) goes to the pool, its room sized from the
  pool's largest free block (or SRAM's above the reserve, if more: a full pool falls back);
  wiped when freed, as in SRAM. Typing past the room
  says so; save and open again for more. A text that leaves less than 1 KB of room in the heap,
  or is over its limit, is refused, with the sizes in `fsedit_why_t` and one wording for every
  client (`fsedit_why_text()`).
- **The limit** is `EDITOR_MAX_TEXT` (128 KB; `mem limit edit` in a test build), or less if the client says so (the most a mail
  body may be, say). A text with under 1 KB left to its limit opens with what is left.
- The view's block and the text's are zeroed when given back; a command takes the host's memory
  first (`fshost_new()`), so the text is sized with it gone.

## `fslist.c`: the list as a view (#966)

The list (`list.c`) as a view of the host, for any program: keys go to the list, a search is
stepped once a pass (the view asks to be stepped again at once while one runs), and what is the
program's goes to its **client** (`fslist_client_t`, every callback optional):

- **`open`**: Enter on a row. Typically the client opens a view on top (`fshost_open()`, the
  pager, `fsedit_show()`).
- **`key`**: one of the program's keys, with the cursor's row and whether `;` came before it.
- **`answer`**: the program's question (`list_ask()`, `list_choose()`) was answered or
  cancelled, with the cursor's row.
- **`step`**: once a pass while the list is on top, for work without a key (a sync it follows,
  then `list_spliced()` or `list_changed()`); it returns when it next has such work, as a
  view's step does. The host steps only the top view: under a message being read, neither the
  client's step nor a search runs.
- **Work that must not pause** (decided with #1364, for the mail reader #967): the host keeps
  stepping only the top view. A program whose list step drives something the user watches (the
  reader's sync, in the foreground) opens nothing on top while it runs: Enter and the keys that
  would open a view say "syncing: wait, or Ctrl-C stops it", with Ctrl-C bound to stop it.
  Work that must go on under a message being read (a sync in the background, out of scope for
  #967) belongs to the view on top or outside the views; stepping covered views would be a
  change to the host (#963), made when such a program needs it.
- **`result`**: the view opened on top closed, with its result (a message was deleted from the
  reader, a draft saved). The list is drawn again whole after it.
- **`stop`**, once, as the view closes and its screen is still the terminal's, before it is
  freed: end what the program runs for it (a capture it steps) and say what there is to say with
  `fshost_say()` ("the card changed"). `cancel`: the session went away under it, so say nothing.
- **`closed`**, once, after the view and its memory are gone: free the program's own state.
  Called before the view under the list gets its result.

A client makes the view (`fslist_new()`, with its source, title and keys) and shows it:
`fslist_run()` as a command's first view, or `fslist_show()` over the view on top now. `q`
closes it with result 0; the client can close it with another (`fshost_close()`), and changes it
through `fslist_list()`. The view is one block of about 2 KB, zeroed when given back (it holds
what was searched for and the last row read).

**`listdemo [<rows>]`** (`listdemo.c`, test builds only: `-DSOS_TEST_COMMANDS=ON`) is a list of
made-up items, 2000 without a number: the list on a board before a program uses it, and the
short example of a client. Its items keep a number of their own, as messages keep their UID.
Enter opens an item's details (a list on top; Enter there opens them once more, to fill the
host's stack; `d` there deletes the item, the left arrow goes back), the right arrow opens them
too, `t` tags, `d` or Delete deletes the row and `;d` the tagged rows (after a y/n question),
Tab goes to the next "unread" (bold) row, `e` asks a question in the bottom row ("Note: ") and
says the answer back, `a` brings three new items in at the top, `s` runs a "sync" that adds two
every 300 ms while the list is used (a search goes on over them; Enter waits while it runs, and
Ctrl-C stops it). `v` opens the pager on a made-up file in `/var/tmp` (`edit_view_file_show()`,
below): `d` in it closes it and deletes the item, and the other keys are the pager's. `w` opens
the file editor on top, on `listdemo.txt` in the current directory (`edit_file_show()`), and the
list's message says how it ended. The demo claims `g` and `G` (a message says so; Home and End
go to the ends). Arrivals and deletes are told with `list_spliced()`.

## `edit.c`: the `edit` command

The file client of `fsedit.c`: the path, the read, what a leftover `<file>.~edit` means, and the
save.

- Reads the file whole, straight into the editor's buffer (`fsedit_open()`, so there's never a
  second copy), then runs the editor as the host's first view (`fsedit_run()`).
- **On top of another view:** `edit_file_show(h, path, why, cap)` opens the same file in the same
  editor over the top view of a running host (`fsedit_show()`), from that view's key or step.
  One function does the opening for both (`open_file()`: the path, the limits, the leftover,
  the read), and the client's `save` and `closed` are the same, so the limits, the protected
  paths and the save are exactly `edit`'s. What differs is where a refusal goes: `edit` prints
  it, but over a view the shell's output is the screen, so it comes back in `why` (the same
  sentence, no newline: too big, no memory, a directory, a missing directory on the way, a
  read error, a full view stack, which is refused before the file is read) for the caller's
  own bottom line, and nothing is left open. The one sentence that is not `edit`'s is "edit: no
  card" for any card that won't mount (`edit` prints the mount's own message). A file that
  isn't there is a new file, not a refusal. `path` is copied. How the editor ended is
  the result the view under it gets (`fsedit.h`: `FSEDIT_SAVED`, `FSEDIT_DISCARDED`, 0 when
  nothing was changed). The session ending with the editor open frees it as it does any view.
- **The card** is reached through the file layer (`src/fs`) as the shell that runs the command
  (`files_cred(sh)`): the stats, the read, and the save's writes, removes and rename alike.
- **Saving:** through the file layer's test of owner and mode (so `/sys` and `/var/conf` are root's), into `<file>.~edit`,
  then the old file is removed and the new one renamed into place. The file isn't held open
  between saves. If the rename fails the text stays "modified", so quitting warns and Ctrl-S
  tries again. Power lost between the two leaves only `<file>.~edit`: `edit <file>` then opens
  that, and says it may be incomplete (it is if the power went while a new file's first save was
  being written); if both exist it says the leftover is incomplete and will be replaced.

## `view.c`: the `more` command, `edit_view()` and the pager on top (fspager.h)

- `more <file>` keeps the file open for as long as the pager runs (`files_hold()`, so the card
  can't be unmounted under it) and reads it through `fs_seek()`/`fs_read()` as the window moves,
  as the shell that asked (`files_cred(sh)`; `man` and `mail read` pass their shell too).
  Reads happen inside the job's step, so a search through a large file holds the main loop for
  as long as the card takes (about a second per megabyte, measured 0.4 s for 414 KB on dev-1).
- **Memory:** about 20 KB while it runs on an 80-column terminal (5 KB more on the widest),
  whatever the file's size (the 16 KB window, the host's row scratch and terminal buffer, the
  file handle); small enough that it doesn't apply
  the editor's heap reserve check. `edit_view()` holds the copy of the text besides. On a board
  with a PSRAM pool the window and that copy are the pool's (docs/design/psram.md §5), but for a
  protected file's window (in /sys or /var/conf, a path `path_is_protected()` doubts, or one not
  absolute: SRAM, as the editor's text, §3.3). `edit_view()` puts any text in the pool: not for
  protected text. The view's own block stays in SRAM, read on every key and redraw.
- **Long lines:** a line longer than the window is read again from the card for every row it
  is on in every frame (the next line is found by scanning it). A file without newlines, such as
  a binary opened by mistake, reads itself again on each keystroke: slow, but correct.
- `edit_view(sh, name, text, len)` copies the text to the heap and pages it: for any command with
  more to show than a screen (the manual pages, once there are some; nothing calls it yet).
  `edit_view_take()` pages a block it takes over (`<command> | more` once the command ended).
- **On top of another view** (`edit_view_file_show()`, `fspager.h`), as `fsedit_show()` is to
  `fsedit_run()`: a program that is already running a host (the mail reader's list, which
  shows a message) opens the pager on a file of the card over its current view, from that
  view's key or step. It is the same view `more` runs, reading the file as the host's shell
  does, with a **client** (`fspager_client_t`, both callbacks optional) that `more`, `man` and
  the pipe pager don't have:
  - **`key`**, tried before the pager's own: it returns true if it took the key, and the pager
    never sees it (nor a key it closed the view with). This is how a program uses keys the pager
    has a use for (`d`, `u`, `g`, `F`: delete, undelete, reply to all, ...), and the Left arrow
    as "back" where the pager scrolls columns; the pager's Ctrl-D, Ctrl-U, Home and `<` still
    scroll as those did. It is not asked while the pager has the keyboard for itself (a search
    being typed, a scan running: Ctrl-C and q are the pager's then), and it arrives as the view
    has it (Shift+Left as Left). The pager closes with result 0 when the user quits it (q, Q,
    Ctrl-Q, Ctrl-X, Ctrl-C; a client that wants one of these takes it). The view holds no job
    and no logic of its own: the client typically only calls `fshost_close(h, key)`, and the
    list under it, the one view a job can drive, acts on the key in its `result`.
  - **`closed`**, once, after the view and its memory (the file, the hold on the card) are gone
    and before the view under it gets its `result`; `cancelled` when the session went away
    under it. It runs while the host still counts the view on its stack, so it must not call
    `fshost_message()`, `fshost_open()` or `fshost_close()`: only free what `arg` holds (the
    view under it says and opens things in its `result`). `arg` must stay valid until that
    `result` has run.
  A file that can't be shown (not there, a directory, no card, no memory) or a full stack says
  so on the current view's bottom line and returns false; `arg` is still the caller's and
  `closed` is not called. The card must be mounted: the pager doesn't mount it under a full
  screen.
- **A command still running** (`edit_view_growing()`, from `shell_page_growing()`): the source
  is the shell's capture, marked growing before `pager_init()` (so the window is allocated
  whole). Each pass, after the keys, `view_step()` calls `shell_pipe_feed()` (one step of the
  command, its output captured), points the source at the block again (the capture is
  reallocated as it grows), calls `pager_grow()` with the new size, and only then
  `fsterm_step()`/`fsterm_send()`. When the command finishes the block becomes the view's and
  `pager_set_growing(false)` ends the `...` total. Ctrl-C while it runs is not the pager's quit
  key: it stops the command (`SHELL_FEED_STOP`), keeps the text and shows "stopped"; q, and the
  job's cancel (the session's end), end the command first (`SHELL_FEED_CANCEL`) and then leave.
  If the command asks a question the view leaves at once and the shell prints the text.

## `watch.c`, `watch_frame.c`: `watch [-n <seconds>] <line>` (#718)

A view of the host on screen.c, like the pager. Every interval (0.5 to 60 s, 2 s by
default) it runs the line through `shell_capture_start()` (shell_core.c): the line is split and
run as typed, stages included, with the pipeline's sink set to `PIPE_SINK_CAPTURE`, a fixed
block of rows × (cols + 1) bytes (16 KB at most). `paging` and `capturing` are set as the pager
sets them, so the command's output goes to the capture while watch's own frames reach the
terminal. A command that becomes a job is parked in `pipe.prod` and stepped once a pass by
`shell_capture_feed()`; once the capture is full it is ended, as `| head` ends one. A command that
starts a full-screen program or asks a question is ended at once and watch leaves, saying why;
`| more` and stages that don't parse are refused by the command before the screen is taken (a
throwaway `pipe_open()`). A run still going at the interval is left to finish (`slow` in the
header). The frame (`watch_frame.c`, pure, host tested) is the header row, then the output's
lines, cut at the edge, laid out by screen.c. Memory: the host (about 4 KB at 80 columns, 9 KB
at the widest: the row scratch and the terminal buffer) plus the frame shown and the run under
way: two captures,
so up to 2 × rows × (cols + 1), 32 KB at most.

The capture is not watch's alone: a view that runs the shell's work under its screen (the mail
reader's sync and render) uses the same machinery, started by `shell_capture_call(sh, fn, arg,
cap)` for a C entry in place of a command line (`shell_capture_start()` is the same two halves
behind a line: open the block, launch the work with the host's job aside, park what it started).
`shell_capture_feed()` puts the host's job (`sh->job.fn/arg/key`) aside around every step, so a
captured job that starts a second job from its last step (render, then a quote step, then the
editor) hands over to it: the new job is the parked one, the host's is never replaced, and the
caller sees `MORE` across the join. A full-screen job or a question started there is refused as
at the start, the capture ended and `why` saying so. Cancel (`feed(cancel=true)`) calls the
parked job's step with `cancel` once, wherever in a chain of jobs the capture is, so a lock a job
holds is released in its own cancel path. Only one capture runs at a time: a second start is
refused ("the shell's line is busy").
