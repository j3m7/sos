# The mail reader, phase 1: a full-screen `mail` (design note, #967)

Status (2026-12-17): **PR 1-8 built: phase 1 is complete (the local reader, `$`, `s`, `r`, `g`, `m` and send).** The user's decisions of 2026-12-16 are §1; the rest is
what the code allows, read from main (5b1344e7). It builds on the full-screen toolkit
(`src/edit/README.md`: #963-#966, #1364), docs/design/email-sync.md (state, changes, sync),
email-mime.md (render), email-send.md (drafts, send) and psram.md (heap classes). The heap figures
are from the audit of 2026-12-16 (mail-heap-audit report §7; `sizeof` of the Release build, so
measured; the rest marked *est.*).

Phase 2 (folders, tags, limit) is designed in [mail-reader-2.md](mail-reader-2.md).

Goal: `mail` with no arguments opens a list of the messages on the card, newest first; Enter reads
one; the keys triage, reply, write and sync, each doing what the `mail` subcommand of the same
name does. The reader adds no mail logic: it is a view over the card's state and index and a driver
of the existing jobs.

## 1. Decided by the user (not reopened here)

- `mail` alone opens the reader; `mail <verb> ...` stays for scripts. One account and one folder at
  a time. Out of scope: folder browser, tags, limit, threads, attachment menu, background sync.
- Rows newest first, the cursor on the first unread. Columns: flags, date, sender, subject. Unread
  bold, deleted dim. A narrow terminal drops the date first, then shortens the sender; the subject
  stays.
- Enter or Right reads full screen and marks the message seen; `q` or Left goes back.
- `d` marks deleted (dim), `u` undeletes; the delete is pushed at the next sync, nothing is purged
  on leaving. `N` toggles unread, `F` flagged, `s` moves (asks for the folder).
- `r` reply, `g` reply to all, `m` new message: the editor on a draft, then "Send to ...? (y)es,
  (e)dit, (l)ater". `$` syncs in the foreground with progress on the bottom line, Ctrl-C stops it,
  nothing opens on top meanwhile. No sync on open. `q` quits.
- Tested on the Plus 2 W. The Pico 2 W must build and refuse in words; its memory doesn't shape
  the design. Every action does what the existing subcommand does: same card state, same server
  effect.

## 2. Entry and account (decision 1)

`mail` with no arguments prints usage and fails today (`run_mail`, mail_cmd.c:1874; `usage`
:1857). There is no default account: accounts are files, listed by `mail_store_each()` (store.c). Since
permissions.md §9 (step 6) the reader lists the caller's own accounts only (root's, for root), and keeps its own cap of 16 (`READER_ACCOUNTS_MAX`); `mail accounts` is a job with
no cap. **Decision:** no arguments (and `mail open <account> [<folder>]`, new, with Tab
completion beside the other verbs, mail_cmd.c:1935) open the reader. With no account: "no mail
account (mail add <name>)". With one valid account: its INBOX. With several: a list view of the
accounts first (an `fslist`, one row per name, Enter opens the account's INBOX on top). The stack
(`FSHOST_DEPTH` 4) is then exactly used: accounts, folder list, message, editor.
*Lost:* a `default=` setting in the account file (a stored format for one convenience).

The reader runs only where `mail reply` does: a terminal, foreground, not in a line with stages
(`mail_reply_cmd` :1446, `mail_read_cmd` :458). It loads no account and holds no secret: the sealed
password is read inside the sync, send and reply entries as today.

## 3. The list's source (decision 2)

**What it holds.** `mailbox_t`, new (`src/mail/mailbox.c`, pure over the file layer, host-tested
like change.c): the folder's records, a row map, and a window of summaries. It does *not* reuse
`list_job_t` (mail_read.c:120): that block keeps the state file's raw bytes (half its size) for
write-back, which the reader never does (`mail_change_*` load and write the state themselves,
change.c:45).

- **Records:** `mail_fstate_header()` then `mail_fstate_record()` (state.h), the file read in 4 KB
  pieces, no raw copy. Capacity is `MAIL_STATE_MAX` (2000 x 16 B) whatever the folder holds, so a
  reload after a sync never allocates and so never fails for memory.
- **Rows:** `uint16_t rows[]`, record indexes newest first, for the records that are `STORED`,
  `DELETE`-marked, or *due* (state 0, what `u` leaves; below), and never `MOVE`d (until phase 2: [mail-reader-2.md](mail-reader-2.md) §5; a move takes the
  row away, a delete dims it). `mail list` shows `STORED` only (mail_read.c:219), so row *i* is not
  message *i*; the reader always names a message by UID, never by number. A due row reads "(not on
  the card: $ fetches it)". Facts behind it: `take_away` zeroes `pending` (change.c:208), so a
  delete drops the message's unpushed flag changes; the sync's push removes a pushed `DELETE`
  record, so **nothing can be undeleted after a sync**; and a due record that fell out of the
  newest `cap` is pruned by the listing (`step_prune`, sync.c:1238), not downloaded.
- **Summaries:** only the rows of the last `window(first, n)` and up to 64 more around them, in a
  cache of 181 B a row (a 176 B summary with its UID and whether the index had it). A frame's
  window is the rows on the screen and a search step's is 64 (`LIST_SCAN_ROWS`, kept without the
  rows around it), so the cache must hold a screen's rows: the first build kept 64 whatever the
  screen, and a terminal taller than 65 rows showed no summary below its 64th row (#1404). How
  many it keeps is the reader's choice by where `HEAP_BULK` is (§10, item 19): 264 with PSRAM
  (the 199 rows of the tallest screen's list and 64 around them), 64 without, where the reader's
  screens are held to 65 rows. The index has two files and the reader reads both.
  `<folder>.idx` is sorted by UID: one binary search for the oldest row's UID (at most 11
  four-byte reads at 2000), then sequential 4 KB reads up to the newest (3 for 64 rows, 4 for a
  24-row screen's 87 with PSRAM, 12 or 13 for 263). `<folder>.idx.new` holds what a sync
  downloaded
  since the last merge, **unsorted, newest first, perhaps a partial last record**; a sync that
  stopped (Ctrl-C, a limit) skips the index pass (sync.c:2102, `!stats.stopped`), so the newest
  messages are *only* there. The mailbox builds a UID-to-position map of it per load, as the sync's
  merge does (`mail_index_map_sort`, index.h; a later duplicate wins), built on the first window
  that needs it and dropped with the summaries; a row is looked up in the `.idx` first, then in
  it. A `.idx.new` whose header count isn't 0 is one the sync discards, and is not read. A merge drops the
  `.idx` record of a message that is no longer `STORED` (`ix_stored`, sync.c:1704), so a row still
  `DELETE`- or `MOVE`-marked may have no summary: it shows as a row with no record (next item).
  Both files are written by any shell (fs-layout.md §7), so each is validated before use: header
  UIDVALIDITY equal to the state's, `mail_index_size_ok()`, every record parses
  (`mail_index_rec_parse()`), `.idx` UIDs strictly increasing. As built: a header, UIDVALIDITY or
  size that fails, or `.idx` UIDs out of order in the part read, give no summaries from that file
  (a card read error is the call's failure, not "no index"); a single record that doesn't parse, or
  doesn't name the row's UID, costs only its own row. A record is used only if it names the row's
  UID, so a hostile file can give "no summary", never another message's.
  Files are opened and closed per window: the reader holds no file at rest, so `sd unmount` is
  never blocked by an idle reader (a hold is `files_hold()`, holds.h:45).
- **A message with no index record** (a folder synced before #961, or an index that doesn't parse)
  shows the date column `-` and `(no summary: $ builds it)` as its subject; Enter still reads it.
  A row whose summary was not read (no window covered it, or the window's read failed) says
  `(summary not read)` instead: a sync is not what it is missing.
  The sync's index pass backfills missing records (sync.c, `PH_IX_FILL`), so one sync repairs it.
  *Lost:* `mail list`'s fallback of scanning each message's header (mail_read.c:306): up to 10 KB
  of reads per row, which a 64-row search window must not do in one step.
- **Row text** is `mailbox_row_layout(cols)` (pure, tested at 20-200 columns): flags `NFAD` (as `mail
  list`, plus `D` for a marked row), then date `Mon dd hh:mm` in the saved zone (`tzshow_rule()`),
  sender, subject. The date is shown from 64 columns. Below that the sender keeps 20 columns
  down to 49, then shrinks (to 6 at 35 columns), so the subject keeps at least 24 columns; under 35
  the sender stays 6 and the subject takes the rest (*est.*: starting figures, fixed with the test). Columns by `list_cell()`. Attributes: bold when not `\Seen`
  (`mail_change_seen_flags()`, change.c:126), dim when marked deleted.
- **Cursor on open:** the first row, from the top, that isn't seen; row 0 when all are.
- **Never held:** the account, the folder's messages, any file handle between operations.

**Opening a folder** needs `resolve()` and `mail_folder_map()` (mail_read.c:71 and folder.c:56
are static to mail_read.c today): PR 4 exports them. The reader keeps the folder's **shown name**
(`only_matches` in mail_cmd.c:1240 accepts the server's name, the shown one, or INBOX) and passes
it to `mail_sync_run` and `mail_move_run`.

**Refreshing.** After every change the reader re-reads the state (8-32 KB, a few ms on ext4;
the change itself wrote the same file) rather than patching its copy: a second implementation of
change.c's rules would drift, and the reload picks up another shell's changes too.

| Event | List call |
|---|---|
| flag, unread, delete, undelete (row stays) | `list_redraw()`; after a delete, `list_goto(row + 1)` (§10, 5) |
| move (row goes) | `list_spliced({row, 1, 0})` |
| sync done, reset, state changed by another shell | `list_changed(l, row of the cursor's UID)`, `LIST_KEEP` if the UID is gone |

`list_changed()` keeps the item on its screen row, so mail arriving above doesn't move what the
user looks at (README, "Rows changing underneath"). The window cache is dropped on a sync and a
move only (a summary never changes once indexed; flags come from the records).

## 4. The jobs: one implementation each (decision 3)

**What the capture allows.** `watch` runs a command line through `shell_capture_start()`
(shell_core.c:1103). Facts, from reading it:

| | |
|---|---|
| Allowed | a command that becomes one job: parked in `pipe.prod`, stepped once a pass by `shell_capture_feed()` (:1196); all `shell_printf`/`shell_eprintf` output and the failed flag go to a fixed block (never grows); Ctrl-C is `feed(cancel=true)`, which runs the job's own cancel path (a sync saves its state, `sync_end` mail_cmd.c:1098) |
| Refused at start | a busy line (:1106); a `SHELL_SCREEN` command (:1037); a command that took the screen (`raw`) or asked a question (:1180); no memory for the block |
| Refused later | a question asked while stepping: the job is ended, the text dropped (:1230) |
| **Not handled** | a job that starts a **second job** from its last step. `shell_run_job()` overwrites `sh->job.fn/arg/key` (:1960): started inside a feed step it would replace the reader's own job, and the capture would step a freed one. `mail reply` (render, then `reply_step`, then the editor) and `mail send` (build, question, send) do exactly this. **Also:** under a capture `shell_output_piped()` is true (`to_pipe`, shell_core.c:415, while `capturing`), so `mail_reply_cmd` refuses (mail_send.c:1448) and mime_view.c's `in_line()` (:402) makes `finish()` report "not replaced" although `reply_rendered` just started `reply_step` (:457), and mime_view.h's rule that `done` starts no job when piped applies |
| Full block | the command is ended "as `| head` ends one" (:1212): silently |
| Block | the output of a one-folder sync is a login line (about 0.4 KB), the kept-answers line (0.3 KB) and the report line (at most about 1.5 KB, `sync_report` :1289): *est.* 2 KB at most; **4 KB**, `HEAP_BULK` (:1148) |

**Decision (a, generalised):** run each existing entry under the capture; add the missing pieces to
the capture once (PR 3), instead of splitting every job into a steppable object the view drives
(b), which would pull `login_job_t` and its three-phase sync (mail_cmd.c:1388) out of mail_cmd.c.
Two additions to shell_core.c: `shell_capture_call(sh, fn, arg, cap)`, the tail of
`shell_capture_start()` for a C entry (no command line to quote: a folder name with a space or a
quote is a word, not a line), and a **handover** in `shell_capture_feed()`. It saves and restores the
host's whole job context (`fn`, `arg`, `key`, `wait` and the `failed` flag: `shell_job_failed()`
sets `sh->job.failed`, shell_core.c:2015, and one failed sync must not mark the reader's own job
failed). A job the step started becomes the parked one **whenever `sh->job.fn` changed, whatever the
step returned** (a step that replaces itself returns "keep going" by mime_view.h's rule); a raw job
or a question is refused as at the start. PR 3 also adds a predicate, `shell_captured_for_view(sh)`,
true from `shell_capture_call()` to the capture's end; PR 5 makes mime_view.c's `in_line()`,
`mail_reply_cmd`'s refusal and mime_view.h's piped rule treat that as *not a line*.
`shell_capture_start()` is rebuilt on the same two halves; `watch` is unchanged (its lines are
lines).

| Action | Mechanism | What changes in existing code | Lock |
|---|---|---|---|
| `$` sync | (a) `mail_sync_run(sh, account, folder)` under the capture: the `mail sync <a> <f>` body (mail_cmd.c:1517), which already prints only, asks nothing and starts one job | the entry, and `mail_sync_progress(out, cap)` (a static pointer to the running job's `mail_sync_stats`, cleared in `sync_end`): "syncing: 37 new, 1.2 MB", set as the list's status (`list_set_status()`, redrawn only on change). The captured text is not needed for progress; on DONE its last line (the folder's report, or the failure) is the list's message | `new_job` takes it (:521); held until the job ends |
| Read | (a) `mime_view_render()` (mime_view.h) under the capture, its `done` callback only recording the status: it is one job and its callback already runs in the last step | `mailbox_msg_path(uid)` (what `msg_file`, mail_read.c:195, does from a record); the seen mark is `mail_change_flag()` as `mail_read_cmd` (:476) does it, **its result checked** (the command ignores it; the reader says "not marked seen: <why>" and reads on) | taken by the reader, handed to the render, released before `done` runs (mime_view.h) |
| Reply `r` `g` | (a) with handover: `mail_reply_make()` under the capture; the draft is written, the editor is the reader's | `mail_reply_cmd` becomes `mail_reply_make(..., uid, all, done)` plus a `done` that opens `edit` (:1356 is the only editor start); the message is named by UID: `mail_msg_path` resolves a number at call time (:445) | held through the **render only** (mime_view.c:439 releases it before `done`; `reply_step` and the draft's write take none) |
| New `m` | (c) direct, synchronous, **silent**: `mail_compose_make(sh, account, NULL, path)` returns a reason string or NULL (the draft file `compose_draft`, mail_send.c:272, minus its `shell_printf` of the draft's name, :318, and `fail()`, which prints and calls `shell_job_failed`; no editor, :341) | split at :341; `mail compose` prints and opens `edit` around it | none (the command takes none) |
| Edit | the file editor as a view on top (`edit_file_show()`, §5) on the draft path | edit.c's `start()` ends in `fsedit_run()` (:335); the same with `fsedit_show()` | none |
| Send `y` | (b') split at the existing seam. The build runs under the capture; `show_and_ask()` (mail_send.c:541) calls a `ready` callback instead of `shell_ask()` when the caller gave one; the reader asks its own question; "y" runs `mail_send_answer(sh, seq)` (the body of `on_answer`, :1077, which re-checks card, account and clock) under the capture, with handover into `send_step` | the callback, `mail_send_answer()`, `mail_send_drop(seq)`; `mail send` passes the callbacks that print and `shell_ask()` | build: held to its end; between: none; send: the job's |
| Move `s` | (a) `mail_move_run(sh, account, folder, uid, uidvalidity, target)`: the command's LIST check needs a login (mail_cmd.c:1628), so it is a job | `mail_move_cmd` resolves its number to a UID **at its start**, not after the network (:1690 keeps the string until :1681): the entry takes the UID, `mail_move_local()` too | the job's |
| `d` `u` `N` `F` | (c) direct: `mail_change_delete/flag()` (change.h) under `mail_lock_take()`, as each command (mail_read.c:429) | `mail_change_undelete()`, new (below) | for the call (ms) |
| `d` in Trash | `list_choose("delete permanently? (y/N)")`, then `mail_change_delete_permanent(uid, uidvalidity)`: `delete_answer` (:553) with the folder's UIDVALIDITY from the reader | none | for the call |

Why a direct call where there is one: `mail flag`, `mail delete` and `mail compose` are synchronous
commands (a staged state write and a rename); the reader does the same in its key handler, with the
lock only for the call. **A direct entry returns a reason string and prints nothing**: the
commands' wrappers print it (`mail_change_*` already do this); anything that prints, or calls
`shell_job_failed()`, would write over the frame from a key handler, so it runs under
`shell_capture_call()` instead.

**Undelete has no subcommand (§10, 1).** `mail delete` removes the message's
file at once (`take_away`, change.c:193-224): after `d` the row is dim because the *index* still
has it, but the message is not on the card. `u` is therefore `mail_change_undelete()`: the record's
state goes back to 0 (no `STORED`, `DELETE` or `MOVE`; `pending` is already 0, change.c:208), which sync.c already treats as "file due"
(`file_due`, sync.c:1395; #531): the **next sync downloads the message again**, flags as the
server last had them. Until then the row is normal text with the subject and `(not on the card: $
fetches it)` in the status; Enter says so. No `mail undelete` command is added in phase 1 (it would
need a UID; `mail list` doesn't show marked messages).

**What a second shell's `mail` sees.** The mail lock (`busy`, mail_cmd.c:88) is `mail_lock_take()`
or a job's `new_job`. The reader holds it only inside a call or a job, never at rest, so another
shell's mail command runs normally beside an idle reader. During a reader sync, render, reply or
send, another shell's command says "busy: a mail command is running in another shell" (the text of
the commands today). The reader meeting a taken lock says the same on its bottom line and does
nothing. `mail list` takes no lock (audit L7) and runs beside anything.

## 5. The message view (decision 4)

The pager exists as a view only as a host's first view (`view.c`'s `run()` :173 → `fshost_run` :191),
with no client. **New (PR 1):** `fspager.h`, in view.c: `edit_view_file_show(h, sh, path, name,
client, arg)`, as `fsedit_show()` is to `fsedit_run()`, with a client of two callbacks:

- `key(h, arg, key)`: tried **before** `pager_key()`; returns true if it took the key. The pager
  keys it shadows are `d`, `u`, `g`, `F` (pager.c:716-748); their Ctrl-D, Ctrl-U, Home and `<` stay.
  The reader's client also takes **Left**, the user's "back", which the pager uses to scroll
  columns left (pager.c:753); a message view scrolls sideways with Right and Ctrl-arrows only.
- `closed(arg)`: after the view and its memory are gone, before the list's `result`.

The reader's client does nothing but `fshost_close(h, key)`: **the message view holds no job and
no logic; every action runs in the list view**, which is the only one the host steps while it is
the one a job drives. The result is the key itself (`d`, `u`, `N`, `F`, `r`, `g`, `s`, `m`, and
`J`/`K` for the next and previous message); the list's `result` callback runs the same `act(key,
cursor row)` as its own key callback, then, for `J`/`K`, moves the cursor and reads that message.
So a delete in the message view returns to the list with the row dim, and reply and next work
without a job under a pager. The status row names the message (`<account> <folder> <row>/<n>`).

Reading is: Enter, `act`: lock, seen mark, then the state is **reloaded and the path computed from
the reloaded record** (the mark renames the file: `mail_read_cmd` reloads for the same reason,
mail_read.c:477-479), render under the capture (the list's step follows it;
Ctrl-C stops), then `edit_view_file_show()` on the render's file. The view file is the per-shell
`/var/tmp/mail-view-<n>.txt` (`mime_view_path`, mime_view.h; "every mail view is in use" when the
slots are taken); it lives as `mail read`'s does until the shell's end (`mime_view_forget`).

**`g` conflicts**: the list's go-to-first-row is `g` (list.c:464) and the program's keys are only
looked at after its own (:370), so `g` could never be reply-all. PR 1 lets a list's program claim
`g` and `G` (`list_init()` doesn't validate the key string, so today a program that names them is
accepted and the keys silently never fire); Home and End stay, as does the pager's `<`.

## 6. Memory (decision 5)

*Measured* sizeof from the audit; *est.* where marked. Plus 2 W: PSRAM is `HEAP_BULK` (and
`FS_HEAP_FILES`, fs.h:138-146, on an ext4 board); the Pico 2 W has no pool, and every block is SRAM
(BULK falls back keeping the 64 KB reserve).

| State | Block | Size | Class |
|---|---|---|---|
| At rest | host (`fshost_t` and row scratch) | 8.8 KB + 1.3 KB at 80 columns | internal |
| | `fslist_t` | 2.1 KB | internal |
| | `reader_t`: paths, a 4 KB read piece, one file handle | about 6 KB *est.* | `FS_HEAP_FILES` (it embeds a handle) |
| | records 2000 x 16 B, row map 2000 x 2 B, summary cache 264 x 181 B with PSRAM and 64 x 181 B without, `.idx.new` UID map 2000 x 8 B | 32 + 4 + 48 + 16 = 100 KB with PSRAM; 32 + 4 + 12 + 16 = 64 KB without | `HEAP_BULK` |
| Reading | render (`view_t` + `mime_parse_t`), until the file is written | 27.5 KB | internal, plain |
| | pager (state, 16 KB window, handle) | 2.4 + 16 + 0.7 KB | internal |
| Syncing | capture block | 4 KB | `HEAP_BULK` |
| | the sync's own | 96 KB admission at any cap and the file system's small blocks (Plus 2 W); 142 KB at cap 500, 203 KB at 2000 and the file system's part (Pico 2 W) | as `mail sync` |
| Writing | reply head, transient | 61.5 KB, then 42 KB for the quote | internal, plain |
| | editor: view 1.9 KB + the draft + up to 32 KB room, 64 KB left free | a draft up to 128 KB | fsedit's own |
| | send build, then the connection | 29.4 KB, then 56 KB with TLS | as `mail send` |

The records are plain data filled from `reader_t`'s read piece, so they are `HEAP_BULK` and not
`FS_HEAP_FILES` (which is for blocks that embed a handle or are `fs_read()`'s target); both are PSRAM
here.

Resident on the Plus 2 W: about 18 KB of SRAM and 100 KB of PSRAM, at any cap. On the Pico 2 W
about 81 KB of SRAM *est.* (the `.idx.new` map is always allocated, so a reload never allocates) (the user: it doesn't shape the design; the refusals below say it).
The reader holds no `list_job_t`, so the audit's finding that it would sit on 20-67 KB while a sync
needs 142-203 KB does not arise. The sync admission counts `heap_free()`, and PSRAM blocks don't
lower it.

**Refusals, in words with figures.** Each job checks `mail_admission(need, block)` before it takes the
lock (all of `need` free, the largest block in one piece) and says `not enough free memory to <what> (<N> KB needed, <F> KB free; closing an SSH session
may help)`, N including the 64 KB reserve (the wording of mail_cmd.c's sync check):

| Action | Said | Need *est.* |
|---|---|---|
| open | "to open INBOX" | 18 KB + reserve, SRAM (Pico: 81 KB) |
| read | "to read this message" | the larger of the render, 27.5 KB, and the pager after it, 22 KB, + reserve (Plus 2 W: the pager's state, 6 KB, no reserve) |
| reply | "to reply" | 60.5 KB + reserve (Plus 2 W: the account's 0.6 KB) |
| send | "to send" | the build 28.5 KB + reserve (Plus 2 W: 12 KB); the answer, the command's own sum (`answer_yes()`) |
| sync | the sync's own (`sync_need()`, mail_cmd.c) | 96 KB (Plus 2 W), 142-203 KB (Pico 2 W), and the file system's part |
| editor | `fsedit_why_text()`: "too big to edit (140 KB, 128 KB at most)" | its own |

The commands typed by hand make the same checks (#1373): the reader's are the
commands' own. The render's block is given back before the pager takes its window. The sync's
admission asks for its largest block in one piece too (#1369); a reader's sync refused for that, or
after LIST, says the sync's own line; the reader adds nothing. #1370
(the commands held the state twice; fixed) did not apply: the reader calls `mail_change_*` with no
copy of its own loaded in the same call.

## 7. Failure and edge behaviour (decision 6)

- **Never synced:** the state file is missing. The reader opens with an empty list, the words "not
  synced yet: $ syncs INBOX", and `$` works; after it the list is loaded. (`mail list` refuses.)
- **Empty folder:** "no messages" (`list_set_empty()`); `$` works.
- **State that doesn't parse:** "the folder's state isn't valid; sync it again": the sync starts
  the folder again (`state_broken`, sync_report).
- **Card unmounted or changed:** the reader remembers `files_card_last()` at open and, before each card call,
  compares it with `files_card_last()` now and tests `sdcard_mounted()` separately:
  `files_card_changed()` is also true whenever nothing is mounted (files.c:56-59), so it can't tell
  "unmounted" from "another card". Unmounted (`sdcard_mounted()` false): the rows in the cache stay, an action says "the card isn't mounted
  (sd mount)", a row outside the cache shows "(card not mounted)". Mounted again as another
  card: the reader closes, saying "the card changed". Read-only after an error: the change's
  refusal in `fs_strerror()`'s words ("the card is read-only after an error: sd unmount, then sd
  mount", #1371) on the bottom line, nothing else changes.
- **The session ends under it** (the job's cancel): `stop` on each view from the top down. A running
  sync gets `feed(cancel)` (state saved, "stopped" dropped); a render or a reply is ended
  (the reply removes its placeholder, `reply_free` :1312); a draft with unsaved changes is lost
  as the editor says; a send question left open is dropped with `mail_send_drop()` (removing the
  built `.eml`), which the shell's own question path doesn't do (audit L2).
- **A sync changes rows under the cursor:** by UID (§3): new mail above leaves the cursor and its
  screen row; the cursor's message gone from the server: the cursor stays at the same index and
  the list says "the message you were on is gone". A search is stopped by `list_changed()` (a sync
  isn't started during one: keys other than Ctrl-C wait).
- **A message deleted on the server:** the sync's listing drops the record and its pending changes
  and the report says so ("N local change(s) dropped"); the row goes at the reload.
- **Another shell changed the folder:** nothing shows until the next call. An action by UID that
  finds it gone ("no such message here", change.h) reloads and says "that message is gone".
- **UIDVALIDITY:** `mail_change_delete()` and `mail_change_move()` pass 0 today (change.c:226-235),
  so they would act on whatever message now has that UID after the server reset the folder. PR 4
  adds the check to delete, move and the new undelete (`mail_change_flag()` has it, `c->uidvalidity`);
  the reader passes the UIDVALIDITY of the state it loaded, and says "the folder was reset since;
  the list is refreshed" on refusal. `mail delete` and `mail move` pass the one they load.
- **A marked or due row:** Enter, `r`, `g`, `s`, `N`, `F` and `d` say "deleted: u undeletes" (a
  marked row) or "not on the card: $ fetches it" (a due one); only `u` and `$` act. A header-only row (over 1 MB)
  reads as `mail read` does (header and a line saying so) and isn't marked seen.
- **A detached SSH session** (ssh-detach.md §6) keeps its raw job: the reader and a running sync go
  on, nothing is sent while detached (`write_space` is 0), and `KEY_ATTACHED` redraws the host's top
  view whole. A sync that ends meanwhile leaves its result on the bottom line for the attach; an open
  send question waits for the user (its `.eml` stays until it is answered or the session ends,
  when `mail_send_drop()` removes it). Nothing in the reader needs a key to finish a job.
- **While a job runs** every key but Ctrl-C says "syncing: wait, or Ctrl-C stops it" (README, "Work
  that must not pause"); the list's step returns `FSHOST_NOW` while it runs, as `watch` does.
- **A draft quit unsaved** stays on the card as `mail compose` leaves it; the list says "draft
  <name> kept (mail drafts <account>)".
- **Send refused** (clock not set, :616; account changed; card changed) shows the command's
  sentence and keeps the draft.

## 8. Tests

Host tests in `tests/`, in the style of test_mail_change.c (the file layer in memory), test_fslist.c
(the host with a scripted terminal) and test_mail_cmd.c (fake IMAP and SMTP behind the TLS stub).
Each PR adds its own to the existing targets; the reader's own is `tests/test_mail_reader.c`
(built on the mail stubs and the host). Under ASan and UBSan with the rest, plus the exact-width row
buffer check every renderer has (`tests/rowscratch.h`). The reader's test drives keys into a real
fshost with a real `mailbox_t` over a fake folder, runs a sync against the fake server under the
capture, and asserts the lock is free at rest and after Ctrl-C.

## 9. The PR sequence

Each is mergeable and useful alone; 1 to 5 are independent of each other (different directories),
6 needs 1, 3, 4 and 5; 7 and 8 follow 6 (the same file), 8 also needs 2. "Board" is whether a run has a strong
reason; the user has made board runs optional.

| # | PR | Scope, files | Tests | Board |
|---|---|---|---|---|
| 1 | **The pager as a view on top; a list may claim `g`/`G`** | view.c (`edit_view_file_show`, client), pager.h, list.c, README, listdemo (Enter opens a pager on a made-up file, `d` in it closes with a result) | test_fslist (g/G claimed, Home stays); the host test of the pager view with a client (key taken first, result, closed order) | no: the frame code is the host's, tested |
| 2 | **The file editor as a view on top** | edit.c: `edit_file_show(h, sh, path)` sharing `start()` with `edit`; result is the `FSEDIT_*` flags | test_fsedit-style: saved/discarded/untouched reach the list's result | no |
| 3 | **The capture: `shell_capture_call`, handover, `shell_captured_for_view()`** | shell_core.c, shell.h, README (watch). The handover rule (any change of `sh->job.fn`, whatever the step returned), the predicate, and the host's whole job context saved and restored, `failed` included | test_shell_line.c: a C entry; a job that starts a second; a step that returns false after starting one; a refused second raw/ask; cancel mid-handover; a failed captured job leaves the host's `failed` unset; the full block | yes, short: `watch` and `\| more` still behave (the one place that steps jobs from a view) |
| 4 | **`mailbox`: records, rows, windows, summary layout, `mail_change_undelete`** | src/mail/mailbox.c/.h; `.idx.new` read through a UID map and both index files validated; the row rule (`STORED`, `DELETE`-marked or due, never `MOVE`d); UIDVALIDITY checked in `mail_change_delete/move/undelete` (change.c/.h, the commands pass what they load); `resolve()` and `mail_folder_map()` exported (mail_read.c, folder.h); email-sync.md §6a | test_mailbox.c and test_mail_change.c: row map with `DELETE`/`MOVE`/due/header-only, index window over gaps, a stopped sync's `.idx.new` (unsorted, partial last record), a marked row with no `.idx` record, a corrupt or wrong-UIDVALIDITY index, an index in the wrong order, undelete then a sync re-downloads (and prunes a due record past the cap), a reset folder refused, layout at widths | no |
| 5 | **Entries for the reader** (behaviour of every command unchanged) | mail_cmd.c (`mail_sync_run`, `mail_sync_progress`, `mail_move_run` by UID and the shown folder name, the number resolved at the start), mail_send.c (`mail_reply_make`, silent `mail_compose_make`, the `ready` callback, `mail_send_answer`, `mail_send_drop`), mail_read.c (by UID path), mime_view.c and mail_send.c using PR 3's predicate (a captured run is not a line), the admission sentences; direct entries return a reason and print nothing | test_mail_cmd.c: each command's existing tests unchanged and green; each entry called under `shell_capture_call()` (reply and render hand over, `done` runs, the lock is free after the render); a move's number resolved before the network | yes: a real sync, reply and send on dev-3 with the mail test account (`tools/board/mail-test.py`), since the real servers differ from the fakes |
| 6 | **The reader, local: `mail`, `mail open`, the account list, the list, read, `d u N F`, `q`** | src/mail/reader.c/.h (the card test, Left in the message view's client, the marked-row words, a detached session), mail_cmd.c (dispatch, Tab), man/mail.txt, docs/commands.md, docs | test_mail_reader.c: open/refresh/keys/cursor-by-UID, the narrow layouts, the lock free at rest, a card unmounted and a card replaced (told apart by `files_card_last()` and `sdcard_mounted()`), session end, Left in the message view, the words on a marked or due row, the path after the seen mark's rename; a render under the capture | yes: the first screen on a real terminal, PSRAM placement, a real index on dev-3 |
| 7 | **The reader: `$` sync and `s` move** | reader.c; progress; Ctrl-C | the sync against the fake server (new mail above, a gone message, `$` on a never-synced folder, Ctrl-C leaves the lock free); a move by UID after a renumbering | yes: a sync under the capture against a real IMAP server, and Ctrl-C |
| 8 | **The reader: `r g m` and send** | reader.c; the question; the editor stack | reply, compose, "later", "edit", "yes" through the fake SMTP server; a send question open when the session ends | yes: one real send to the test account itself (the standing self-send rule) |

PRs 1-5 can be written in parallel (five agents or one in any order); 6, 7, 8 follow in order on
`reader.c`. The man page and the manual (`docs/commands.md`, regenerated by `tools/man-bundle.sh`)
change with PR 6, and each later PR adds its keys.

## 10. Settled while building (the user's to change)

The user asked for the reader to be built through without stopping (2026-12-17). These five were
not among their decisions of §1; each is the choice that changes least, and each is one line to
change later.

1. **Undelete costs a download.** `d` removes the file as `mail delete` does (it must, to match the
   command), so `u` can only bring the message back at the next sync, and the status says so.
   *Lost:* keeping the file until the push (the state's meaning and `mail delete` change, and
   every other reader of `DELETE` records with them).
2. **`g` was go-to-first-row** in the list and the pager (Home and `<` stay). PR 1 takes `g` and `G`
   from the list only when a program claims them.
3. **Next and previous message while reading** are `J` and `K` (the pager's `j`/`k` scroll lines).
   Tab is next unread in the list, as in `listdemo`.
4. **`$` syncs the folder shown** (`mail sync <account> <folder>`), not INBOX and Sent as plain
   `mail sync` does, so a Sent folder opened with `mail open <account> Sent` syncs itself.
5. **After `d` the cursor moves to the next row**, as mutt's does, so several messages are
   deleted with several `d`s; on the last row it stays. `u` leaves the cursor where it is.
6. **`u` stays the pager's in the message view.** A message that is open is never marked deleted
   (the reader doesn't read one), so the client takes `d`, `N`, `F`, `J`, `K` and Left, and not `u`.
   *Lost:* nothing the user can reach; `u` in the list undeletes.
7. **A folder never synced opens only for INBOX (PR 6); every folder with PR 7.** `$` arrives
   with PR 7, so until then a never-synced folder other than INBOX was refused with the command
   that makes it. PR 7 lifts the refusal: the list opens empty with "not synced yet: $ syncs
   <folder>", on a path made from the name typed (`/` between levels) that has no state, and
   when the first sync makes the folder, where the server's delimiter puts it, the mailbox is
   pointed there (`mailbox_retarget()`).
8. **The words that name `$`** ("not on the card: $ fetches it", "not synced yet: $ syncs ...") are
   the design's and are in the status row before `$` acts. PR 6 said `mail sync` instead until `$`
   existed; PR 7 puts `$` back. An empty list is read again every 2 s (the list has no key for
   it: another shell's sync, or a read that failed once, would be a dead end), only while the card
   is the same and no job of the reader's runs.
9. **`s` asks for the folder as typed text** (`list_ask()`, at most 64 bytes, the last answer to
   start from; a failed one stays to be mended), not from a list of the server's folders: the
   reader has no list of them (it would need a login), and `mail move` already checks the name
   against LIST. A longer name is for `mail move`. *Lost:* completing a name.
10. **A job's words are its last line.** A sync's or a move's result, or its refusal (busy, no
    network, "not enough free memory for a sync"), is the last line the command printed, said on
    the message line; a stopped one says "sync stopped; what it downloaded is kept" or
    "stopped". The capture's own block (4 KB for a sync) is the first thing a short memory
    refuses ("not enough free memory for its output"), before the sync's admission with its
    figures can say its own. While a job runs the list still moves (j, k, Home, End, search) and
    only the program's keys wait.
11. **A move reloads the list; it does not splice it, and keeps the summaries.** §3's table says
    `list_spliced({row, 1, 0})` and that the window cache is dropped on a move. The reader reads
    the state again after every job (`list_changed()`, the cursor by UID), which also shows what
    another shell changed meanwhile, and a summary is keyed by UID and never changes, so the cache
    stays. Only a sync drops it (it made records for messages that had none).
12. **A job's end is judged by the card, not only by what the capture said.** A move
    whose logout failed is made all the same, and says "moved to ..." when the row is gone from
    the same folder (same UIDVALIDITY, same card). *(2026-12-24, #1509:)* the change is made after
    the logout, so a move ended by Ctrl-C before that has moved nothing. After a reset of the folder
    the cursor's UID is another message: it is gone ("the message you were on is gone"), whatever
    number it has. A job that ended with the card out leaves the list as it is and reads it when
    the card is back.
13. **The send question names the subject and the first To**: `Send "<subject>" to <address>
    +<more>? (y)es, (e)dit, (l)ater`, fitted to the columns of the list (and again if the terminal
    is resized while it is open): the answers always whole, then the address (whole when it can
    be; else its name part cut before `@domain`; else its end behind an ellipsis), the subject
    last with an ellipsis, or not at all; under 28 columns just `Send? y/e/l`. The address is
    the first To (the first of any kind when there is none), `+n` the others. The whole summary
    `mail send` prints is not shown: `e` and `mail send` have it. The keys are `y`, `e` and `l`;
    Ctrl-C and Ctrl-G cancel as `l`; **`q` answers "later" and leaves the reader**, saying "draft
    <name> kept, not sent (mail drafts <account>)" as it goes. Any other key is ignored; only `y`
    sends. While a built message waits for the row to ask its question no key of the reader acts.
    *Lost:* the preview of the text before sending (the editor just showed it).
14. **Saving is what asks.** The editor closed after a save (Ctrl-S, Ctrl-Q) goes on to the send
    question; closed with nothing saved (changed or not) sends nothing and says "draft <name>
    kept, not sent" (with "changes dropped; " first if some were). A draft the build refuses
    (the clock, the lock, no memory, a header that doesn't parse) says the command's sentence and
    "draft <name> kept", and the question is never asked.
15. **A reply's notes** (addresses left out, nothing quoted, no mark) are the editor's message
    line when it opens, as the lines `mail reply` prints.
16. **A send's words** are the lines the command printed, joined with "; " (the report, the copy
    in Sent, a mark that couldn't be applied), cut to the message line; the progress lines are
    left out. A send ended by Ctrl-C, `q` or the session ending has no lines (the capture drops
    them), so what became of the message is read from the card: the draft gone means the server
    took it (check Sent for its copy), the `.maybe` mark means it may have been sent, neither
    means it was not. Ctrl-C and `q` say it; the session ending logs it.
17. **The message goes out as last saved.** The question comes if a save went through at least
    once, so text typed after a save and dropped is not in what is sent, and a failed save with
    no earlier one asks nothing. `q` during a send leaves the reader at once (the list's own `q`
    can't be refused by the client): it ends the send as Ctrl-C does and says so.
18. **A card out or replaced while a question is open** leaves the built `.eml` in `_out`:
    `mail_send_drop()` only removes it on the card it was built on. The next send of the draft
    builds another. With the card out at the yes, nothing is sent and the question is gone.
19. **A board without PSRAM uses 65 rows of the terminal** (the user, 2026-12-17, after #1404:
    "65 rows is a good start for the pico"). A summary kept is 181 B of `HEAP_BULK`, which is
    SRAM on the Pico 2 W: the reader's list keeps 64 there, as it did at first, and the host
    holds every screen of the reader (the list, a message, the editor on a draft) to the 64 rows
    those cover and the status row (`fshost_max_rows()`, `READER_ROWS_SRAM`). A taller terminal
    is used from its top and blank below. With PSRAM (`heap_pool_ready()`) the reader takes the
    terminal's rows and keeps 264 summaries, 36 KB more of PSRAM (if the pool has no room for
    the blocks they are SRAM, all 100 KB, and the open is admitted or refused on that count).
    *Lost on the Pico 2 W:* the rows of a terminal taller than 65. *Not chosen:* 200 summaries
    on every board (25 KB more SRAM on the Pico 2 W), or 64 summaries read again as the rows are
    drawn, the way the pager reads its text (no memory, two to four index reads a frame on a
    tall screen).
20. **Keys and another shell's sync** (2026-12-23, #1404). `h` and `?` say the keys in the list
    too, on the bottom line as in the message view. `$` in the message view closes the message and
    syncs, as `d` and `s` close it and act. A sync that ends in another shell, or cron's, is read
    into an open list with no key: `mail_sync_count()` counts every sync's end in RAM, and the
    list's step, which the host runs at least once a second, compares it. Nothing on the card is
    polled. What came is said ("2 new messages"), as the cursor's row keeps its place and new
    mail is above the screen in a long list, once a key has cleared any other words there. The
    reload waits for an open question, a search or row number being typed, a running search, and
    for an open message to close. *Not covered:* a flag, delete or move made in another shell
    shows at the reader's next read of the state, as before; and a sync of several folders is
    read once, at its end.
