# shell: the command shell

Every channel gets its own `shell_t`: the USB/UART console, and one per SSH session. Shells
share nothing, each with its own line buffer, working directory and running job. The channel is
a `shell_io_t`, with a non-blocking `read()`, a `write()`, an optional `logout()`, newline
translation (`crlf`), and `console` (true for the serial console only, a fact about the channel; what a shell may do
is `shell_is_root()` and `shell_is_console()`).

A `shell_t` also knows its user (docs/design/users.md §6.1), read through `shell_uid()` and
`shell_user()` for whom the running line acts as, or `shell_login_uid()` and `shell_login_user()` for who
logged in (docs/design/sudo.md §5.2; they differ while a `sudo` line runs): `shell_bind()` makes
the console's shell root and any other channel's nobody (`SHELL_UID_NOBODY`, no name), and an SSH
session sets its login's user with `shell_set_user()`. Lua's shells keep no user; cron's runner is given its entry's user (`io->unattended`: it never takes over another shell's question).
`shell_is_root()` is a root user (uid 0) on any channel: the console, and a login as root over SSH.
The rule is one function, `shell_user_is_root(uid)`, which the shell's commands
(`shell_is_root()`) and the file credential (`files_cred()`, `files_cred_of()`: a shell's and
SFTP's, which has no shell) both ask, so one body decides for both.
`shell_is_console()` is the channel alone. `shell_rights()` is both as the `SHELL_ROOT` and
`SHELL_CONSOLE` bits, which Tab and a script's check use.

## `shell_core.c`: line editing and control (pure C, host tested)

- **`shell_poll()`** reads whatever input is waiting and edits the line, handling the editing
  keys (below), Up/Down, Tab, Ctrl-C and Ctrl-D. On Enter it calls `shell_execute()`. It never
  blocks. The line takes UTF-8 (a Wi-Fi network named `Mjölnir`): a character's bytes are
  gathered in `pend` and go into the line once complete, a byte that can never be UTF-8 is
  ignored, and a character cut short at Enter is left out.
- **Line editing** (#355, docs/design/line-editing.md): the line is a `lineedit_t`
  (`lineedit.c`: text, cursor, kill buffer). The editing keys of `man intro` work only with
  cursor editing: a terminal (`shell_io_t.columns` not -1; an SSH session without a pty has
  none) and not a secret prompt. Keys change the line; `edit_flush()`, once per
  `shell_poll()` pass and before anything is printed below the line, renders the difference from
  `shown` (what the screen holds) through the renderer, text via `write_out()` and control via
  `shell_term_ctl()`. So a paste is one redraw, and typing or Backspace at the end of the line
  sends the same bytes as before line editing. A changed width redraws the whole line. The
  width: the io's `columns()` (SSH: pty-req and window-change), or for the console a single
  query (`ESC 7`, `ESC[999;999H ESC[6n`, `ESC 8`) when a line nears 80 columns, its answer
  counted only within `WIDTH_WAIT_US` (320 ms: a time, as a hurried pass is short, #1079); 80
  otherwise. Enter and Ctrl-C move the cursor to the end of the line first; `line` gets the
  entered text, NUL-terminated. The kill buffer is wiped with the history and when Ctrl-C
  cancels a question.
  `lineedit.c` (pure C, host tested and fuzzed) holds the state and the edits, and never writes
  to a terminal: the cursor is a byte offset on a character boundary, never between a character
  and its combining marks. Moves: a character (Left/Right, Ctrl-B/F), a word (Alt-B/F,
  Ctrl-Left/Right), the ends (Home/End, Ctrl-A/E). Kills put the text they take in the one-entry
  kill buffer, replacing it: Ctrl-W back to whitespace (a path or URL goes whole), Alt-Backspace
  and Alt-D by letters and digits (any non-ASCII character counts as one, so `https://a.b/c`
  stops at each `/` and `.`), Ctrl-U to the start, Ctrl-K to the end; Ctrl-Y yanks it back at
  the cursor. `edit_key()` in shell_core.c maps the keys. The renderer is the drawing half of
  lineedit.c: `lineedit_draw()` draws a whole line, `lineedit_render()` brings the screen from
  one view to another, and `lineedit_erase()` takes it back to the prompt; they hand bytes to an
  emit function marked as text or control. Cursor editing is `editing()`: off at a secret prompt
  (append and Backspace only, so the screen shows nothing of the length or position) and
  without a terminal (`columns()` -1: an `ssh -T` session), where `plain_echo()` echoes as
  before line editing, with no layout and no control sequences but `"\b \b"`, so a script that
  pastes a long line can compare the echo. SSH's width is the session's `term_cols` from
  pty-req and window-change (`session_columns()` in `ssh/sshd.c`); the console's query is sent
  once a line reaches `WIDTH_ASK_AT` (72) columns, its answer (`KEY_CURSOR_POS`, 10 columns or
  more) is kept in `console_cols`, and without one within `WIDTH_WAIT_US` the session stays
  at `WIDTH_FALLBACK` (80).
- **Ctrl-L, Ctrl-T, Ctrl-R** (#371, docs/design/line-editing-2.md): with a terminal only, the
  same over SSH and on the console. Ctrl-L sets `redraw`; `edit_flush()` clears the screen
  (`ESC[H ESC[2J`) and draws the prompt and line, at a secret prompt too (only the prompt shows).
  On the console it first asks the width again (`width_send()`) and holds the drawing
  (`redraw_held`) until the answer or `WIDTH_WAIT_US`; with no answer the last width stays.
  Enter, Tab, Ctrl-C, Up/Down and logout draw at once (`redraw_now()`); hide/show do nothing while
  held. (Ctrl-L and Enter in one batch can start a raw-mode program, `edit` or the pager, before
  the answer arrives; it then reaches that program as a key: `fsterm_size_key()` takes it as its
  own size if it had asked (the same far-corner question) and ignores it otherwise, and the
  shell's wait times out as phase 3's lazy query does.) Ctrl-T is
  `lineedit_transpose()` (bash's transpose-chars, by visible characters). Ctrl-R
  (`search_*()`): only at the command prompt. While `search.on`, `le` holds the matched entry
  with the cursor at the match, `draft` the line typed before (as for Up), and `prompt()` writes
  `(reverse-i-search)'<q>': ` (`failed ` when nothing older matches), drawn again once a batch
  (`search.dirty`). Keys: characters extend the query, Ctrl-R goes older (an empty query takes the
  last), Backspace searches again from the newest, Ctrl-G puts back the line from before, Ctrl-C
  discards; any other key accepts the match (`history_pos` = its entry) and is handled as usual.
  One stop per entry, at its last occurrence. `q` is wiped whenever a search ends, `last` with
  the history, and a search that ends with nothing matched or by Ctrl-C leaves no draft.
- **History:** each command run (trimmed; not a repeat of the one before) goes into the
  session's `history`, `SHELL_HISTORY_BYTES` of packed strings, oldest dropped first. Up and
  Down replace the line with older and newer entries through `shell_hide_input()` /
  `shell_show_input()`; Down past the newest gives back what was being typed. Answers to
  questions never go in, and Up/Down do nothing while one is pending. It is wiped by
  `shell_bind()` (a new session), `shell_end()` (the session ended), `shell_discard_input()`
  (the console locking itself) and `shell_clear_history()`, which login.c calls on `logout` and
  at login (so a line the gate refused while locked is never offered by Up).
- **Tab completion:** Tab completes the word at the end of the line from the command tables that
  `shell_command_tables()` gives (shell.c; NULL while the console is locked): `complete.c` (pure
  C, host tested) walks the words before it, a command and then the words that may follow
  (`shell_word_t`), and offers the names that start with it. One match: the rest of it and a
  space. Several: as far as they agree; when they agree no further, a bell, and a second Tab in
  a row lists them in columns and redraws the line. `SHELL_ROOT` and `SHELL_CONSOLE` words are
  offered only to a shell that may run them (`shell_rights()`), `SHELL_HIDDEN` ones never. At a question, only if it has a completer
  (`shell_ask_complete()`, refused for a secret one): the whole answer, spaces included, from
  that function (`complete_answer()`); the SSID questions use the names a scan hears.
  `shell_ask_complete_words()` completes only the last word instead (single-word values, a space
  after one): the chat prompt, with `/who`, `/quit` and the names in the room.
  `shell_ask_complete_chars()` takes the word as a run of given characters instead (nothing
  added after it): the Lua prompt, whose names core 1 lists between lines (`lua/lua_complete.c`,
  raw table access only, so no script code runs). Nothing at a password.
  After a command or word marked `SHELL_PATH` the words are paths: `complete.c` asks
  `shell_list_dir()` (files.c: only while the card is mounted, at most 256 entries, since the
  main loop waits) for the directory named up to the last `/`, and offers its entries that start
  with the rest; a directory ends with `/` instead of a space, and
  `SHELL_DIR` keeps to directories. The line is read with the shell's quoting rules
  (`words_at()` in words.c, up to the cursor): the word starts after the last unquoted space or
  operator, a quote open at the cursor is part of it, and it and the words before it in its
  segment are matched de-quoted. After an unquoted `|` the word is a stage name
  (`pipe_stage_table`); after an unquoted `>` or `>>` (the shell's redirect, any command) it is
  a path. What Tab adds is spelt for the line (`tab_spell()` in shell_core.c): a space, quote,
  `\`, `|` or `>` backslash-escaped outside quotes, raw inside the open quote (`'` as `'\''`
  inside `'...'`, `"` and `\` escaped inside `"..."`), which stays open (no space after a whole
  match there). Names match what was typed byte for byte, case included (a name is its bytes on
  the card).
  A `SHELL_NOSPACE` word (`https://`) ends with nothing instead of a space, and a word list that
  is a `shell_values_t` (`SHELL_VALUES_OF`) comes from a function: key numbers, saved networks,
  hosts. Those values pass the file-name check; their notes (a key's comment, an SSID) show only
  in the list, one match a line, through `termtext`. Names that aren't valid UTF-8 from U+0020
  up (other spaces, controls, C1 controls), that have a space at either end or two in a row (in
  a list they would look like another), or hold what `termtext_hidden()` names (bidi controls,
  invisible characters) are never offered: a file name can't send the terminal an escape
  sequence, nor look like another.
- **Questions:** `shell_ask(sh, prompt, secret, fn, arg)` replaces the command prompt. The next
  line typed goes to `fn` instead of being run as a command; with `secret` it isn't echoed (Wi-Fi
  passwords). Ctrl-C cancels. `setup`, `wifi set` and `tls roots approve` use it, and the loop
  keeps running while the question waits. `shell_ask_eof()` is the same for a stream of lines
  (the Lua prompt): there, Ctrl-D on an empty line answers `SHELL_EOF` instead of logging out.
  When an SSH client's input ends with a question open, `shell_input_ended()` answers it the same
  way, or cancels it as Ctrl-C does if it isn't one of these.
- **Jobs:** a long command (`cat`, `cp`, `ls`, a Lua script) runs as a job,
  `shell_run_job(sh, step, arg)`. `step()` is called once per main-loop pass, does a bounded
  amount of work, and returns false when it has finished. Ctrl-C, or the session ending, calls
  it with `cancel` so it can clean up. Input typed meanwhile is kept and run afterwards. A job whose
  output is still going out (`out_backlog`) isn't stepped, but Ctrl-C and Ctrl-Z reach it, until the
  type-ahead (256 bytes) is full; a full-screen program reads its keys once it is stepped again.
- **Raw input:** `shell_run_raw(sh, step, key, arg)` runs a job in raw input mode, for
  full-screen programs: every key typed goes to `key()` as it arrives (decoded by `keys.c`)
  instead of being kept for afterwards, and Enter is always `'\r'`. Ctrl-C is an ordinary key
  there, so the program needs its own way out; the session ending still cancels it. For one that
  Ctrl-C does end (`shell_raw_ctrl_c_first()`: the pager, `watch`, a program's screen; not the
  editor, where it copies), a Ctrl-C typed behind keys that still wait is given to it at once and
  they are dropped, as on Linux. It is looked for in the type-ahead (256 bytes) and behind that in
  what SSH has ready (1 KB, `io->drop_to`); one further back, and one while the program's output
  is stuck, waits its turn. At most 256
  input bytes are handled a pass, then one `step()`. `shell_raw_mode()` says a shell is in it: then
  `shell_hide_input()`/`shell_show_input()` leave the screen alone, and the log holds console
  messages back (`log_hooks_t.hold`) until the program ends.
- **Output:** `shell_printf()` and `shell_write()` go to the channel. `write_space()` (SSH) lets
  a job slow down for a slow client instead of losing output.
- **Input:** one `shell_poll()` pass runs at most four command lines and starts nothing more, no
  line and no key, once it has run 100 ms (`pass_over()`); a line also waits while the channel has more
  output still to send than leaves room for a long answer (`line_waits`; SSH: over 1 KB of its 8), and a Ctrl-C drops it (`waiting_cancel()`). The rest stays in `ahead`, in its order, for the next pass.
- **Words:** `run_line()` splits the line with `words_split()` (`words.c`, pure C, host tested
  and fuzzed; design in `docs/design/shell-quoting.md`): sh-style quotes and backslashes, and
  `|`, `>`, `>>` outside quotes are operators. The command's words go to `shell_execute()`.
  A table entry (`shell_cmd_t`) has one of two handlers: `runv(sh, argc, argv)` gets the words
  as they are (every command flagged `SHELL_PATH`, so `cat 'my file'` gets one path), `run(sh,
  args)` gets them joined with single spaces (`words_join()`) as one flat string (free text such
  as `echo`, `wall`, and the commands not moved yet). `shell_tables_check()` (`cmdcheck.c`)
  checks the rule: in debug builds at startup, and in `tests/test_files.c`.
- **The home** (#1771): `words_split()` marks a word that starts with a bare `~` (`WORD_HOME`), and
  `line_expand()` in `shell_core.c` replaces it before the patterns, in all the places a line runs.
  The words then lie in one block in line order, so `words_join()` works on them. `shell_home()`
  (`files.c`) finds the home: with `mount` for a word where a path is expected, without a wait for
  `echo` and other text. `SHELL_KEEPS` marks the commands that keep their line for later (`watch`,
  `cron`) and get it as typed (`shell_args_line()`). Tab looks after `~/` in the home and leaves the
  `~`; it writes a name that starts with one as `\~`.
- **Captured lines** (`shell_capture_start()`/`shell_capture_feed()`, #718, for `watch`): a
  line run under a full-screen job with the sink `PIPE_SINK_CAPTURE`, a fixed block. It uses the
  pager's `paging`/`capturing` flags (the job's frames reach the terminal, the command's output
  the capture) and keeps a command that became a job in `pipe.prod`, stepped by the feed; the
  full-screen job's own `job`/`key` are put back around the command's start. Not in `piped()`
  (`to_pipe()` checks the sink), so `line_started()` never releases it.
- **File forms** (`fileform.c`, pure C, host tested, #715): `head [-n <n>] <file>`, `grep ... <text>
  <file>` and `wc [-lwc] <file>` are rewritten on the line's words, right after `words_split()`, into
  `cat <file> | <filter>` with any later stages kept, so they run as any pipeline. `tail <file>`
  and `tail -f` are a command of their own (`files/tail.c`: it reads only the file's end).
- **`free`, `uname`, `date`, `sleep`, `df`** (`info_cmds.c`, host tested): laid out as on Linux.
- **Options** (`options.c`, pure C, host tested): a command reads its options with `options_begin()` and
  `options_next()`, as GNU's `getopt()` does, and refuses one it doesn't know: it says `o.why` and its
  usage and calls `shell_job_misused()`, the call for a line typed wrong for SOS (a wrong word or
  value too), which the shell tells from a command that ran and failed (`shell_job_failed()`).
- **Running a script by its name** (`docs/design/run-by-name.md`): a first word no command
  table knows is looked for as a file (`byname.c`, pure C, host tested; the card behind
  callbacks, `files/byname_fs.c` over the file layer as the shell's user): in `/home/<name>/bin`
  then `/var/bin` (root's shell and one with no user: `/var/bin`), or the file a word with a
  `/` names. The file's first line (`#!/sys/bin/lua`, perhaps with `-p` or `-s`, `-m <size>` and `-f`, or none)
  says Lua or `sh`, and
  `byname_run()` in `shell_core.c`, a frame of its own entered only for an unknown word, turns
  the line into `lua <path> <words>` or `sh <path>` and runs it again through `shell_execute()`.
  The four places that said "unknown command" call `execute()`, which does both. The same lookup
  is made after a `|` (`stage_script()` in `pipe.c`: a Lua app is a command that reads the pipe, a
  shell script is refused as `sh` is) and in a script's check (`sub_check_name()`, from
  `shell_sub_check()` with its shell; `shell_sub_check_as()`, cron's, passes none and looks
  nothing up). `cron add` refuses a name or a word with a `/` (`shell_line_unknown_word()`).
- **Several commands in a line** (`docs/design/shell-operators.md`): `a; b`, `a && b`, `a || b` at the
  prompt. `run_line()` checks the whole line (`words_list_check()`) and keeps it in `sh->list`; one part
  runs at a time as a line of its own, the next is started from `poll_fg()` in a later pass, when
  `prompt()` would have been printed. `job.status` (0, 1, 2 typed wrong, 127 no such command) decides
  which. In scripts, cron and make a line's parts run as inner lines, one after another (`sub_part_over()`). `a && b &` and `watch 'a; b'` are one job that does the same, with a working directory of its own (`list_job_step()`).
- **Pipes:** `<command> | grep x | head 5 | more` and `<command> > file` (`pipe.c`, pure C, host
  tested; design in `docs/design/shell-pipes.md`). `|` is always a pipe and the word after it
  must be a stage name or a command flagged `SHELL_STDIN` (below); `> file` / `>> file` at the
  end is a quiet `tee`. `pipe_open()` checks
  the line and opens every stage from its words before the command runs (one that doesn't
  parse prints why and nothing runs); the file of a `>` is opened just before its command
  (`shell_redirect_open()`). The command is the only job; `write_out()`
  hands what it prints to the filters, on its call stack, and the last one emits to the sink:
  the terminal, or the capture for `more` (a HEAP_EDIT block up to `SHELL_PIPE_MAX` = 32 KB,
  paged through `shell_page()` when the command ends). A command that became a job is paged as
  soon as it has given output (`page_early()`, from `run_line()` or `poll_job()`): its job moves
  into the pipeline (`prod`), the pager becomes the shell's raw-mode job through
  `shell_page_growing()`, and the pager steps the command itself, once a pass, through
  `shell_pipe_feed()`, which turns `capturing` on around that step only: while `paging`,
  `write_out()` sends to the capture only while `capturing` (the pager's frames go to the
  terminal), and `shell_write_space()` is 1024 for the command and the channel's room for the
  pager. Typed-ahead input is dropped at the hand-over, not fed to the pager as keys. The feed
  hands the block to the pager when the command finishes (or is stopped, `SHELL_FEED_STOP`:
  Ctrl-C; the filters flush), drops it on `SHELL_FEED_CANCEL` (q, the session's end), and
  releases the line if the command asks a question: the pager leaves, then `poll_raw()` prints
  the text and resumes the command as an ordinary job if it still runs. If the pager can't start
  (`page_later`) the line pages at the end, as before. The line's state is `shell_t.pipe`, a
  `pipeline_t`. When the command ends the filters flush (`tail`'s lines, `wc`'s count); Ctrl-C
  and the session's end drop them and the capture; a command that asks a question or enters
  raw mode releases the pipeline (filters closed, the capture printed) and runs unpiped. `head`
  and a full capture set `done`: further output is dropped and a job is ended silently (its step
  called with `cancel`, no `^C`) at the end of that pass. `shell_screen_held()` is true only while
  capturing or in raw mode (the pager, so console log lines are held too); output between
  `shell_hide_input()` and `shell_show_input()` (chat messages) skips the filters. A locked
  console runs the command without its stages.
- **Commands that read a pipe** (#320, `docs/design/binary-pipes.md`): a command flagged
  `SHELL_STDIN` (`sha1sum`, `sha256sum`, `sha512sum`, `gunzip`, `zcat`, `gzip`, `tar`, `lua`, `cat`) may follow a `|`:
  `fetch <url> - | gunzip | tar x`. `pipe_find_commands()` finds them; a command after `|`
  without the flag gets "`<name>`: doesn't read a pipe", and a line takes at most
  `PIPE_CMDS_MAX` (3) commands. Such a line is a chain (`shell_t.chain`, `run_chain()`): the
  shell's one job, `chain_step()`, steps each command's job in turn. Command k's output goes
  through the filters typed after it into a ring (`pipe_ring_t`, `PIPE_RING` bytes of room, grown
  up to `SHELL_PIPE_MAX`, past which the command fails with "output over 32 KB for a pipe");
  the last command's output goes through `shell_t.pipe` as any line's does, so `more` and `>`
  are allowed only at the end ("only at the end of the line"). The commands start from the last
  to the first, so a reader's checks run before anything is produced; one that refuses, asks a
  question or enters raw mode ("not in a pipeline") stops the others without a word. A reader
  calls `shell_read_in(sh, buf, len)` from its job's step: > 0 the bytes, 0 none yet (return
  from the step, never wait in a loop), `SHELL_IN_END` the input ended cleanly,
  `SHELL_IN_FAILED` the command before failed or was stopped, so what came is incomplete.
  Without a pipe in it returns `SHELL_IN_END`. `shell_input_piped()` says a pipe comes in (the
  counterpart of `shell_output_piped()`); the keyboard is never an input, so a command that
  reads stdin without a pipe says its usage. A command that ends early (tar at its archive's
  end) stops the commands before it quietly, as Unix's SIGPIPE, except up to a file stage.
- **Messages:** `shell_eprintf()` and `shell_ewrite()` are the shell's stderr: they go to the
  terminal (through the terminal filter, as all terminal output), or into the pager's text under
  `| more`, but never down the pipe to the next stage or command, nor into a `tee` or `>` file,
  where they would corrupt the data. With no pipeline they are `shell_printf()` and
  `shell_write()`. A chain command stopped without a word (`stop_quietly()`) says nothing
  while it cleans up (`muted`).
- **Failure:** a command that failed (and said why) calls `shell_job_failed()` from the command
  or its job's step, before it ends. In a chain the commands before it are stopped and the ones
  after it read `SHELL_IN_FAILED`; the line's `pipeline_t.failed` is set, and a `tee` or `>`
  file that got some bytes says at the end "`<file>`: incomplete, N bytes written (the line was
  stopped)" (`tee_incomplete()` in pipe.c). Ctrl-C and the session's end say the same of a
  partial file, which stays, as in Unix. A failed write of the file says why instead
  ("tee: `<path>`: ..."), once.
- **Draining into a file:** a stage that wants no more (`head`, and q in the pager) doesn't cut
  a file earlier in the line: `pipe_shut()` and `pipe_drain()` stop the last `tee` passing bytes
  on (or, with the file in an earlier segment, set `discard`) and the stream runs on into the
  file. q in the pager is `SHELL_FEED_QUIT`: without a file stage it is `SHELL_FEED_CANCEL`;
  with one, `shell_pipe_feed()` drops the capture and sets `drain`, and once the pager has gone
  `poll_raw()` says "writing the rest into the file; Ctrl-C stops" and runs the command on as
  the shell's job, its output going nowhere but the file.
- **`>` isn't paced by the terminal:** when the line ends in `> path` (`to_file`),
  `shell_write_space()` gives the command `SHELL_FILE_SPACE` (4096) instead of the channel's
  room, since nothing goes to the channel; a slow SSH client doesn't slow the write. Under a
  pager the command gets 1024, and inside a chain the room of its ring.

## `login.c`: the console's lock (pure C over the shell API, host tested)

The console asks for the console password before it takes any command (issue #64).

- **Locked** means the shell has a pending secret question, "Password: ". A right answer opens
  the console; a wrong one asks again. Nothing else is printed meanwhile: `main.c` starts the
  console with `shell_bind()` (no greeting), holds the log (`log_hooks_t.hold`) and skips
  `chat_deliver()` while `login_locked()`.
- **Everything else on stdio is closed too.** Libraries print straight to stdout (the Wi-Fi
  driver's boot banner includes the MAC address). While the console is locked `main.c` selects
  a stdio driver that is never registered (`stdio_filter_driver()`), so nothing is sent or
  read; the shell's own reads and writes open that gate for as long as they take.
- **The gate:** `run_line()` calls `login_gate()` for every console command line, on the line as
  typed and before it is split into words, and it refuses while locked. So the lock doesn't
  depend on the question staying pending.
- **Checking** a password is slow on purpose (`core/pwverify.c`: PBKDF2, then keyed with a
  root-derived key). It runs as a shell job, a slice per main-loop pass, through
  `login_hooks_t`; `core/settings.c` holds the verifier and the key.
- **Delays:** after the nth wrong answer since the last right one the next question waits 1 s,
  2 s, 4 s ... up to 30 s (`next try in <n> s`, then `Password:`), and the answer is checked at
  once (#667, Linux's FAIL_DELAY). The wait and the check are one job in raw input mode: keys
  typed meanwhile are dropped and wiped, never echoed or taken as an answer. Ctrl-C drops a
  check (still counted, so it earns its wait) and doesn't shorten a wait. `passwd`'s check of
  the current password has no question to hold back: within the delay it is refused at once,
  unchecked and uncounted. The typed password is wiped from the line buffer and from
  `login.c`'s copy as soon as its check starts.
- **The count survives a reboot** through three optional hooks (`kept_failures`,
  `count_attempt`, `clear_count`; on the board `core/failflash.c`). An answer is counted before
  its check begins and the count is cleared after a right answer, so a check cut short by a
  reset or by Ctrl-C counts as wrong, and `login_start()` begins with the wait already earned.
- **No password set:** the console is open and `first_use` starts setting one (`setup` on a
  board that was never set up).
- **No usable root secret:** the console stays locked whatever the configuration says, and
  takes only `rootsecret`, `rootsecret forget` and `reboot`.
- **`logout`** on the console locks it again (`console_io.logout` in `main.c`).
- **It locks itself** (`login_poll()`, called from the main loop): when `stdio_usb_connected()`
  goes from true to false for `LOGIN_DISCONNECT_MS`, at once when a host configures or
  unconfigures the USB device (`login_link_reset()`, from `tud_mount_cb()`/`tud_umount_cb()` in
  `main.c`), and when nothing was typed (`login_activity()`, from the console's
  read) for the idle limit. It discards the line being typed and any typed-ahead input
  (`shell_discard_input()`) and asks for the password. Not while no password is set. A running
  job or an open question (not a password's) is held, not ended (#701): see `console_hold.c`.
  A password question, the login's own check, or a lock without the memory to hold ends the job
  with `shell_end_because(sh, "the console locked")`, which the job reads with
  `shell_stop_reason()`.

## `console_board.c`, `console_cmd.c`: the console's ports (the command host tested in test_console_cmd)

- **USB** (#1259): output waits in TinyUSB's transmit buffer, 1 KB (`CFG_TUD_CDC_TX_BUFSIZE`), which
  its interrupt sends. `console_usb_space()` is the console's `write_space`: what is free, and nothing
  from three quarters full until half empty, so a job doesn't trickle through its step. `WAKE_CONSOLE_ROOM` comes once half the buffer is free and a job was
  offered less than it could take. Output that isn't sized by the room (`help`, the log) still waits
  for the host once the buffer is full, and after 0.5 s without progress the SDK drops it.
- The buffer is emptied when a terminal closes the port and when one opens it: the next one
  mustn't read it before the password. One packet (64 bytes) already with the USB block stays.
  With the UART off, there is no room for two seconds after the terminal goes (closed, unplugged,
  the host asleep), so a job waits for the lock to hold it.
- **UART0** runs only with `console uart on`, a saved setting. It has no buffer, so it
  holds the main loop for every byte, and paces the output for USB too. Nothing may touch its
  registers once `console uart off` has put it in reset.

## `console_hold.c`, `holdbuf.c`: a console command behind the lock (host tested in test_login)

When the console locks itself while a command runs or asks, `login.c` calls the `hold` hook.
`console_hold()` allocates (HEAP_SHELL, `heap_alloc_or_reclaim`, ~7 KB) a password shell and a
4 KB buffer, rebinds the console's shell to a holding channel (no input; output into the buffer,
`holdbuf.c`; write space = the room left less 256 B, 0 for a full-screen program; no terminal,
so no progress line), and binds the password shell to the real channel. A full-screen program's
alternate screen is left first, so its page doesn't stay on the locked screen; a job that takes
bytes (`shell_run_bytes()`: an SSH session to another machine) gets KEY_LOCKED just before and puts
back what it set itself. `console_shell`
keeps the job, its cwd and every pointer to it (chat, Lua, rm). After the right password and the
greeting, `console_resume()` replays the buffer (with `[... <n> bytes not shown ...]` and from a
whole line if output that doesn't wait overflowed it), wipes it, rebinds the console's shell and
sends KEY_ATTACHED or redraws its line; `console_hold_poll()` frees the password shell on the
next pass. Messages and log lines wait while locked as always, never in the buffer.

## `keys.c`: terminal keys (pure C, host tested)

`keys_feed()` takes input one byte at a time and turns escape sequences into key codes: the
arrows, Home/End, Insert/Delete, PgUp/PgDn (CSI, SS3 and vt220 `~` forms, modifiers ignored),
and the terminal's answer to a cursor position query (`KEY_CURSOR_POS`). Other bytes come back
as themselves. A control character inside a sequence abandons it, so a stray ESC can't swallow
Enter or Ctrl-C. A terminal's answers that are strings (`ESC ]`, `ESC P`, `ESC ^` or `ESC _`, up to
BEL or `ESC \`) are dropped whole, Enter included. One without an end is given up at Ctrl-C, after
4096 bytes or after a second, by the time `keys_time()` is told before each byte. Alt+] and the
like, typed, begin the same way: a string needs a character that answers begin with, read within 100 ms. Alt+B/F and Ctrl+arrows give `KEY_WORD_LEFT/RIGHT`, Alt+D and Alt+Backspace
(ESC DEL or ESC Ctrl-H) `KEY_WORD_DELETE/BACKSPACE`; other Alt keys are dropped. The line editor
uses them (line editing, above); the full-screen editor and the pager ignore codes they don't
know.

## `charwidth.c`: columns on the terminal (pure C, host tested)

`charwidth(cp)` says how many columns a code point takes: 2 for East Asian wide and fullwidth
characters (CJK, Hangul, most emoji), 0 for combining marks, ZWNJ/ZWJ and Hangul medial and
final jamo, 1 otherwise. The editor lays out its lines with it. The range tables in
`charwidth_table.h` are generated from the Unicode database by `tools/gen_charwidth.py`
(Unicode 16.0 now); rerun it with a newer Python to update them. The host test
`charwidth_table` (`tools/gen_charwidth.py --check`) fails when the committed tables aren't what
the script gives, under a Python with the same Unicode version; under another it compares nothing.

## `termtext.c`: outside text on the terminal (pure C, host tested)

Text that comes from outside (an HTTP response, say) goes through `termtext_filter()` before
it's printed, so it can't send the terminal escape sequences. Printable ASCII, newline, tab
and valid UTF-8 from U+00A0 up pass; C0 controls, DEL, the C1 controls (raw bytes 0x80–0x9F,
where 0x9B is CSI on 8-bit terminals, and U+0080–U+009F in UTF-8) and invalid UTF-8 become
`.`. A UTF-8 character split between two pieces of input is held until it's complete.

## `shell.c`: the commands

`shell_execute()` looks the command up in the tables `command_tables[]` lists (`shell_cmd_t`,
shell.h): `commands[]` here, then `files_commands[]`, `sums_commands[]`, `gzip_commands[]`,
`tar_commands[]` and `unzip_commands[]` (`files/`), `pkg_commands[]` (`pkg/`), and runs it with its arguments: its words (`runv`) or their join
(`run`). Each entry also lists the words Tab offers after the name. Tab offers commands in
table order, so `commands[]` is one list in a chosen order, even for commands whose code is
elsewhere (docs/design/build-features.md §4.1).

The core's commands are implemented here: `help`, `config`, `hostname`, `setup`, `passwd`,
`log`, `dmesg`, `logger`, `mem`, `uptime`, `temp`, `power`, `version`, `glitch`, `health`,
`bootkey`, `rootsecret`, `reboot`, `logout`/`exit`. `dmesg` is root's; `reboot` and `poweroff` are
root's (`cron_restart_allowed()`: a root entry's runner is root; a user's entry's is refused). Others belong to a subsystem, which exports
the handler and its Tab words: `wifi_command()` and `net_command()` (`net/wifi_cmd.c`),
`ping_command()`, `timectl_command()` and `nts_command()` (`time/time_cmd.c`), `tls_command()`
(`tls/tls_cmd.c`), `user_command()`, `key_command()` and `ssh_command()` (`ssh/ssh_cmd.c`), `sdcard_command()`
(`sd`), `lua_command()`, `edit_command()`, `view_command()` (`more`), `man_command()`,
`http_command()`, `fetch_command()`, `pin_command()` (`pin_cmd.c`, over the hardware in
`pin_board.c`), `clocks_command()` (`core/clocks_board.c`), and the chat commands. `config` shows the Wi-Fi settings
with `wifi_show()`, and `setup` asks for the network with `wifi_ask_ssid()` and adds a key for
root with `key_add_line()`.

Commands that change the configuration first call `shell_require_root()` (`rights.c`), which
refuses a shell that is not root; the few that stay on the console whatever the user (`setup`,
`config reset`, `passwd`, `rootsecret forget` and `burn`, `poweroff --halt`) call
`shell_require_console()`. The words differ: a refusal for want of root says to log in as root or
use the console; one for the console says it is only on the serial console, root or not. Root's
changes are recorded with `shell_log_change()` (`record.c`: who, the key and the address); the
prompt is `shell_prompt()` (`root@sos# ` for root, `alice@sos> ` otherwise).

## Adding a command

Put its code in the subsystem it drives, exported through that subsystem's header, and add it
to `commands[]` and to `help` in `shell.c`, and a man page (`docs/commands.md` is generated from
them). Commands that change the configuration call `shell_require_root()`, then
`settings_change()` or `settings_set()` (`core/settings.h`), and give what it returns to
`shell_change_failed()`. One that asks something first, or does more than save, gets the flag
`SHELL_SAVES`: the shell refuses it while nothing can be saved. Give it the
subcommand words its parser takes, so Tab offers them (`SHELL_ROOT` on those only root may run,
`SHELL_CONSOLE` on those only the console may; `tests/test_gates.c` counts every gate and must be
told when you add one), `SHELL_PATH` where it takes paths on the SD card (`SHELL_DIR`: directories; such a
command takes its words, `runv`, so that a quoted path reaches it whole), and a
`shell_values_t` where its values are known only at run time. If it takes
more than a few milliseconds, make it a job so the watchdog and the other sessions keep running.
If it changes the configuration or other protected state, call `shell_require_root()`.

In a line its output may be another command's input or a file, so:

- Print data with `shell_printf()`/`shell_write()`, and errors, warnings and progress with
  `shell_eprintf()`/`shell_ewrite()`, which never go down the pipe or into a file.
- When it fails, say why and call `shell_job_failed()` before it ends (from the command or its
  job's step), so the line stops and a file it was writing is reported incomplete.
- If it can read a pipe (`cat f | sha256sum`), flag it `SHELL_STDIN` and make it a job: read
  with `shell_read_in()` from the step, return on 0, finish on `SHELL_IN_END`, and on
  `SHELL_IN_FAILED` don't report a result for the cut input (`sha256sum` calls
  `shell_job_failed()`). Use `shell_input_piped()` to choose between the pipe and its file
  arguments; without either, print its usage. A command that asks a question or enters raw mode
  is refused in such a line.
- Pace a job's output with `shell_write_space()`, not the channel's own room: it is the ring's
  room in a chain and `SHELL_FILE_SPACE` for `>`. To wait for one message's room use
  `shell_job_room()`, never a comparison of your own: an output may never offer that much
  (cron's offers 480), and it then asks for no more than the output has when empty.
