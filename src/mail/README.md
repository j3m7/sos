# mail: email (IMAP, later SMTP)

Email on the board: reading, composing and sending mail over TLS, with copies kept on the card
in Maildir++ (docs/design/email.md; tracking issue #374). It is built in phases, under the `MAIL`
build feature. So far the `mail` command manages accounts (`mail add|accounts|check|remove`, phase
2a): it logs in over IMAP to check an account, and keeps it on the card with its password sealed.
`mail folders` (phase 2b) lists an account's folders with their counts and says which can't be
kept on the card. `mail sync`, `mail list` and `mail read` (2c) copy folders to the card and read
them there. Changes (delete, move, flags) come with 2d. What exists now:

## `folder.c`: folder names on the card (pure C, host tested, fuzzed)

`mail_folder_map()` turns a server's folder name (modified UTF-7, with its hierarchy delimiter)
into a Maildir++ directory name: `INBOX` is the Maildir itself (""), other folders `.` + levels
joined with `.`, with `%`, `.`, `/` and controls written as `%XX` (what Maildir++ and a path
need; the bytes FAT refused are a name's own since #1230), then `path_remote_name_check()`. It
knows nothing of where the Maildir is.
INBOX's children keep INBOX as their first level (`.INBOX.Sub`), apart from a top-level `Sub`;
Dovecot's default puts them at `.Sub`, so a Maildir reader set up like it shows them under
`INBOX`.
`fuzz_mail_folder` checks that the mapping can be undone (so two server names never share a
directory) and that a mapped name never holds a separator. The card compares names by their
bytes (ext4), so folders whose names differ only in case ("Work", "work") are two directories.

`mail_folder_unmap()` is the way back, for a folder the card has and no LIST names.

## `folderlist.c`, `browse.c`: the server's folders kept on the card (mail-reader-2.md §2, §3)

Each sync writes LIST's answer to `<state>/<account>/server-folders` (`sync_keep_list()` in
`mail_cmd.c`: staged, only when it differs, a failure is a log line). `folderlist.c` is the file's
format, parsed strictly and fuzzed (`fuzz_mail_folderlist`); a last line `+` marks a list that
isn't whole. `mail_folder_resolve()` (`mail_read.c`) asks it first and takes its answer as final;
without one it tries `/` and `.` between levels. A list that is there and can't be read (memory, the
card) is neither: the lookup says so and guesses nothing. Lookups walk the file a line at a time in
3 KB, as a move makes one with its connection open. A save that failed leaves the last good list.
`mail_folder_standing()` says whether the server
still has a folder. `browse.c` is what the reader's `c` shows: the saved list, the folders with a
state file that it doesn't name, and their counts, read a folder at a time.

## `mail_cmd.c`, `store.c`: the command and the account files (board)

`mail add <name>` (any user, for their own accounts; root for any user's as `<user>/<name>`) asks for the servers, their ports, the sending server's security, user, From address and app password;
the answers wait in a static form, not on the heap, because a question can be dropped without its
answer ever arriving (the console locks, the session ends). The password's answer is sealed at
once (`mailkey_seal()`), kept in the login job only until the session has encoded it, then wiped.
The account is saved (`store.c`: written as `<name>.new`, renamed into place) only after the
login worked. `mail check` opens the stored password and logs in with it; `mail accounts` lists
the accounts and says when a password no longer opens, never showing it; `mail remove` (console
only) deletes the file. One mail session runs at a time on the board (a TLS connection and
`HEAP_MAIL`).

`store.c`, `change.c`, `answered.c`, `mail_read.c`, `mime_view.c`, `mail_save.c`, `outbox.c`,
`mail_send.c`, `sync.c` and `mail_cmd.c` go through the file layer (`src/fs`, docs/design/ext4.md
§8, #1197). Mail is per user (docs/design/permissions.md §9, step 6): an account is a user's and a
name, and `mailpath.c` is the one place that builds its paths and turns what a caller typed into
(uid, name). The account's file is `/var/conf/mail/<uid>/<name>` (directory root's, 0700; file its
owner's, 0600), everything else of it is in the user's own `/var/mail/<uid>/` (0700): the Maildir
`<name>/`, `_state/<name>/`, `_drafts/<name>/`, `_out/<name>/` and `_saved/<name>/`. Nothing else
puts `/var/mail` and a name together (`cardpaths.h` has only the parts).

The resolver (`mail_ref_parse()`, `mail_cmd.c`'s `mail_ref_resolve()`): `work` is the caller's own
account (the caller's uid is the shell's: cron's runner has its entry's user, so scheduled mail
is its user's own accounts, and a root entry's is root's); `<user>/<name>` or `<uid>/<name>` is another user's and only
root may type it; a user is never told whether another user has an account. The uid in a path
always comes from the resolver, the name from `mail_name_ok()`, so nothing typed chooses a
directory. The reference (`mail_ref_t`) carries the owner's credential (`files_cred_own()`; root's
for uid 0; the caller's when the owner has no record), and **every file call for an account runs
with it**, whoever typed the command: `mail_change_t.who`, the `who` of `mail_store_*()`, of
`mail_save_start()`, of `outbox_*()`, `mail_sync_opts_t.who`, and the `mail_ref_t` that
`answered.c` and `mail_read.c` take. `mail_cmd.c`'s own calls (`mail add`'s claim of the sync
state, the stamps) go as the owner too. The account files are the exception, as §9 has it: read
as `FS_SYSTEM` (the directories are root's), written by the firmware as `FS_SYSTEM` when the account's owner (or root) runs `mail add`,
`mail sent` or `mail remove`, and then given to their owner (`store.c`'s `give_to_owner()`); the user's
`/var/mail/<uid>` and `/var/tmp/<uid>` are made the same way (`mailpath.c`'s `mail_make_dirs()`,
`stage_user_dir_make()`), since their parents are root's.
Results are worded by `fs_strerror()`. `mail_read.c` (`mail list`, `mail read` and the other
commands' message lookup), `mime_view.c` (the render, by `mime_text.c`, and its view file, private, in the user's
staging directory `/var/tmp/<uid>`) and `mail_save.c` are the account owner's for the mail and
the shell's for the staging. `mail send` keeps the account's reference with the question
(`pending_t.ref`) for the build, the send that follows and the settle.

`mail accounts` is a job (`accounts_step()`): `mail_store_walk()` gives one account per pass of
the main loop (a user's own, or all of them for root, shown as `alice/work`), so there is no cap
on how many accounts there are; the reader's list of accounts keeps its own (`READER_ACCOUNTS_MAX`).
A store in the shape from before mail was per user (an account file at the top of
`/var/conf/mail`, or anything in `/var/mail/_state`) is refused by every `mail` command
(`mail_store_old_shape()`): nothing is moved, root removes it and adds the accounts again. An empty
`/var/mail/_state` is removed at mount (`files/owners.c`), and `sd format` no longer makes it.

`mail_owner.c` (`mail owner <user>/<name> <user>`, root): takes the one mail session; seals the
password again for the new owner (open with the old seal, seal with the new, never asked for);
writes the new account file with a mark (`<name>.from`, holding the old uid) beside it; then a job
gives the five trees' inodes to the new owner one at a time (the count every 500 files),
renames them into the new owner's `/var/mail/<uid>/`, removes the old file and last the mark. A run
that was stopped goes on from the mark, and without it a destination with an account of that name,
or mail kept under it, is refused. `sd adopt` (`files/owners.c`'s `adopt_mail()`) treats each
`/var/mail/<uid>` as that uid's home: kept if the home was, else root's, 0700; `mail owner` hands
out what root took.

## `sync.c`, `state.c`, `maildir.c`: copying a folder to the card (2c)

`sync.c` syncs one folder over a logged-in session and the file layer, read-only on the server in 2c
(`EXAMINE`): the Maildir and the state's directory made, leftovers in `tmp/` deleted, the state
read (a file that doesn't parse is no state), a new UIDVALIDITY empties the local copy, `FETCH
<from>:* (UID FLAGS RFC822.SIZE)` lists the newest `cap`, what left the list is deleted, and
what's missing is downloaded newest first (`UID FETCH <uid> BODY.PEEK[]`, `[HEADER]` over 1 MB)
into `tmp/` in 4 KB blocks (#433: one write per parser piece was half of each message's time),
then moved to `cur/`; a message already in `cur/` under its exact name is adopted instead. The state is written every 10 downloads and at the end,
through `files/stage.h` (staged in `/var/tmp`, put in place by one rename); Ctrl-C saves it
as it stands
(`mail_sync_save_now()`). `test_mail_sync` runs it end to end against a small IMAP server in the
test over the layer's card in memory and over ext4.

The summary index (#961, `index.h`): each download's Date, From and Subject are scanned as it is
written (`summary.c`), and its record is appended to `<folder>.idx.new` just before the next
state save. After the last save of a sync that wasn't stopped, the index pass:
- marks the stored messages that `.idx` or `.idx.new` already has a record for;
- makes records for the rest, newest first, by reading each one's header from its file (adopted
  files, an index lost or from before #961), for up to a minute per folder (`MAIL_SYNC_BACKFILL_MS`,
  #962). One step opens a file or reads 2 KB of it, so the console and SSH stay responsive: on
  dev-3, 500 messages took 22 s with the longest main-loop pass at 37 ms. A minute covers the
  default cap of 500 in one sync; a cron sync's time limit stops it sooner;
- merges both files into a new `.idx` through `stage.h`, in UID order, then removes `.idx.new`.
  When nothing changed, `.idx` is left as it is.

The sync's allocation grows by 728 bytes on the board (measured: 624 of them are the scan's
state); the rest reuses the state's and the download's buffers, free by then. Nothing about the index can fail a sync: a step that can't be done leaves it
as it was. `test_mail_sync` checks the index against the files after downloads, backfills, hostile
index files, a new UIDVALIDITY, a dropped link, and a Ctrl-C at every step.

Prune only removes records, and the state without them is saved before any download; the files
go at the end, in a reconcile pass over `cur/` that deletes every file whose name is ours but
no record's (pruned, an old UIDVALIDITY's, or a second copy of a message downloaded again after
a lost state). A file under other flags than its record's (a flag change cut before its rename,
a rename the card refused, a Maildir client's or SFTP's) is renamed to the record's name: the
record is the truth, never changed to match a name. If the record's own file is there too, the
other is a copy and is deleted. So a cut anywhere leaves at most a file too many or a name behind
its record, which the next complete sync puts right, never a record without its file. Names that aren't ours are left alone. A listing
during which the server expunged messages or shrank EXISTS deletes nothing that time
(`stats.unreliable`). Found by `fuzz_mail_sync` (#430).

`state.c` is the per-folder state file (src/mail/state.h has the layout), parsed strictly since
`/var/mail` is writable from any shell (`fuzz_mail_state`: what parses writes back the same).
`maildir.c` names message files `<uid>.<uidvalidity>.sos:2,<flags>`, Maildir's own form (#1230;
before it ';' stood for ':', which FAT refused). The flags are the message's current ones: the
server's as last seen with the change not yet sent applied (`mail_rec_name_flags()`), so the name
follows from the record and the file is found without a scan. A flag change renames the file:
`change.c` for one made here, the sync's listing for one made on the server, one rename a step
(`stats.renamed`).

Mail stored before #1230 (`;2,` names, a state that begins `SOSMST1`) isn't converted.
`mail_old_store()` (`mail_cmd.c`) reads the first eight bytes of the INBOX's state (one open and
one read, no memory taken; without an INBOX state, of the first state file in the account's state
directory); `mail_ref_resolve()` asks it, so every command that names the account is refused
before anything is read, changed or sent, with the two directories to remove, and `sos.mail`'s
lookup asks it too. With no state file at all it looks at the first entries of the INBOX's
`cur/` (32 at most): `;2,` names (`mail_maildir_old()`) whose state directory was removed are
refused the same way. A state the card won't give refuses the command as well. A single folder
in the old form fails alone (`MAIL_OLD_STATE`): the sync loads the state before it makes or
removes anything, and with none reads `cur/` up to the first name of SOS's (`step_look()`); it
never starts such a folder again as it does a broken state, and `change.c`, `mail list`, the
reader and `sos.mail` refuse it in the same words. Any other state that begins `SOSMST` is
another version's (`mail_fstate_refused()`, `MAIL_OTHER_STATE`) and is refused like it, with
nothing named to remove. Nothing in the firmware removes such mail; that is done by hand (`man
mail`, "Updating").

The state directory's `owner` stamp (whose mailbox the states are, `claim_state()`) is written
by `mail add`. A sync that finds none writes it (`sync_stamp()`): the directory was made anew
after its removal by hand, and the states that sync makes are this mailbox's.

Names of the form above in a store are SOS's: a file with such a name and no record is a
leftover, and a complete sync removes it. That includes a standard Maildir file from a host
called `sos` (`1700000000.4242.sos:2,S`) that someone copies into `cur/`. Other files belong
elsewhere; names of any other form are left alone.

## `change.c` and the push: changes made here (2d)

`mail flag|delete|move` and `mail read`'s `\\Seen` go through `change.c` (host-buildable; a
step hook lets `test_mail_change` and `fuzz_mail_push` cut before every card step): a flag is
saved as a change in `pending` first, then the file renamed to its flags; a delete or
move saves the record as DELETE or MOVE (no longer STORED), then deletes the file. So a cut never
loses a change or leaves a STORED record without its file; a file left under its old flags is
still found (`mail_rec_file()`), and the reconcile pass renames it and deletes one whose record
is DELETE or MOVE. `sync.c` pushes before the listing (SELECT
when anything is pending): `UID STORE ±FLAGS`, deletes with `UID MOVE` to Trash (or `UID COPY` +
`\\Deleted` + `UID EXPUNGE` with UIDPLUS, or only flagged without; in Trash itself, permanent,
D-2d-1), moves to targets the caller found in this sync's LIST (names through
`imap_cmd_string()`, never CR/LF); UID sets at most 1000 characters; never a plain `EXPUNGE`.
Move targets are kept by index in `<state>/<account>/folders`, parsed strictly
(`mail_targets_parse()`).

`mail_change_undelete()` (the mail reader's `u`) sets a DELETE or MOVE record's state back to 0, so the
next sync downloads the message again (email-sync.md §6a). A `mail_change_t` with `uidvalidity`
set refuses a flag, delete, move or undelete if the folder was reset since.

## `mailbox.c`: a folder as the mail reader's list shows it (#967)

`mailbox_t` (docs/design/mail-reader.md §3), pure over the file layer and host-tested
(`test_mailbox`, with `change.c` making the changes it reloads): the folder's records (read in 4 KB
pieces into a block that is always `MAIL_STATE_MAX` records, so a reload never allocates), a row
map newest first (the records that are STORED, DELETE-marked or due, and not MOVEd), and a cache
of summaries by UID, as many as its caller says (64 to 264: the reader keeps a tall screen's
rows where the cache is PSRAM, and 64 with its screens held to 65 rows where it is SRAM).
`mailbox_window()` reads the `.idx` (one binary search, then sequential reads) and, for rows it has no record for, the
`.idx.new` a stopped sync leaves;
the files are opened and closed inside the call, so an idle reader holds nothing. Every file it
reads is checked (header and its count, UIDVALIDITY, size, record parse and UID, UID order) and one that fails gives
rows with no summary, never wrong ones. `mailbox_row_layout()` fixes the columns of a row (flags
`NFAD`, date from 64 columns, sender, subject) and `mailbox_row_text()` draws it by `list_cell()`; `mailbox_row_cached()` says whether
a row's summary is in the cache, for a reader whose card is out.
The heap blocks are `HEAP_MAIL`: the one with a file handle and the read piece `FS_HEAP_FILES`,
the records, rows, cache and `.idx.new` map `HEAP_BULK`; `mailbox_open_need()` says what an open
takes, for a refusal in words. `mail_folder_resolve()` and `mail_folder_maildir()`
(`mail_read.c`) find a folder from what the user typed, as `mail list` does.

## Entries for the mail reader (#967)

The reader (docs/design/mail-reader.md §4) runs the commands' own code, so each job has one
implementation. The jobs run under `shell_capture_call()` (`shell.h`): their output goes to the
capture and a failure is the capture's. `mail_sync_run()` and `mail_move_run()` (`mail_cmd.c`)
are the bodies of `mail sync <account> <folder>` and `mail move`, the latter by UID and the
folder's UIDVALIDITY (the command resolves its number to those at its start, before the login);
`mail_sync_progress()` reads the running sync's counts. `mail_reply_make()` and `mail_send_make()`
(`mail_send.c`) are `mail reply` and `mail send` with a callback where the command opens the
editor or asks its question; `mail_send_answer()` and `mail_send_drop()` take the answer. In a
captured run `mime_view.c` and `mail_reply_make()` treat the output as no line with stages
(`shell_captured_for_view()`), so the render's `done` may start the quote step. `mail_compose_make()`
is direct: a reason string, no words, no lock, no editor. `mail_msg_path_uid()` and
`mail_msg_uid()` (`mail_read.c`) name a message by UID.

## Memory: the admission (#1369, #1373)

Every command that takes a large block asks `mail_admission()` (`mail_cmd.c`) first, before the
lock, a connection, a question or a change: what it takes at its most plus what it leaves (the heap
reserve, or a connection's room) must be free, and its largest block must fit in one free piece. The
refusal says what is short, with figures. Only SRAM's part is counted: `mail_files_sram()` and
`heap_bulk_sram()` are 0 for a block that will be in the PSRAM pool. `new_job()` admits the commands
that log in; `mail_account_admission()` those that need little more than their account read. `mail
sync` admits twice, the second time for the folders' block, taken after LIST. A block taken later
can still fail, when other work took the memory meanwhile: that is "out of memory", or figures where
the block is a folder's state. `mail move` loads the folder's state once before it connects, so that
a state that doesn't fit is refused there, and makes its change after the logout, when the connection
and its memory are gone (`login_job.after`, #1509).

## `reader.c`: `mail` and `mail open` (#967)

The reader (docs/design/mail-reader.md §3 to §7) is a client of the full-screen list
(`fslist_client_t`, src/edit) over a `mailbox_t`: rows newest first, the cursor kept by UID across
a reload, nothing held between keys (the mail lock is taken for a change or a render and given
back). Enter and Right read: the seen mark first (`mail_change_flag()`; the file is renamed, so the
reader reloads and asks `mailbox_msg_path()` again), then `mime_view_render()` under
`shell_capture_call()`, which takes over the lock and releases it before it is done; the list
follows the capture a pass at a time (`shell_capture_feed()`) and shows the pager on top
(`edit_view_file_show()`). The pager's client closes the view with the key as the result and takes
nothing else, so `d`, `N`, `F`, `$`, `J` and `K` run the list's own code. `u` stays the pager's.
The card is told apart three ways before any read or change: the same one, none (`sdcard_mounted()`;
the rows shown stay, changes are refused) or another (`files_card_last()`; the reader closes with
`FILES_CARD_CHANGED`). The words for a marked or not-fetched row are the design's. `mail` alone
opens the only account's INBOX or, with several, a list of accounts.

`$` and `s` run the commands' own code under the same capture. `$` is `mail_sync_run()` on the
folder shown (the whole name the user typed, `INBOX` for none); the list steps it a pass at a
time, shows `mail_sync_progress()` in the status row, and says every key but Ctrl-C waits (it
moves about, it opens nothing). Ctrl-C ends it through its own cancel path (the state saved, the
lock released). Whatever ends it, the state is read again: new mail above with the cursor on its
message by UID, the summaries dropped (the sync made records for messages that had none), and the
job's last line (the report, or why not: the sync's own "busy", no network, "not enough free
memory for a sync") on the message line. A folder that was never synced is opened at the path its
own name maps to; the first sync decides the real one (the server's delimiter), and the mailbox is
pointed at it with `mailbox_retarget()`. A sync of another shell's, or cron's, is seen by
`mail_sync_count()` (`mail_cmd.c`: every sync's end counts, whatever its account or outcome): the
list's step compares it with the count at its last such read and reads the state again as after
its own `$`, once no job, question, typed prompt or running search is in the way. With a message
open the list has no step, so it is read when the message closes. `tell_new()` then says how many
messages are new, once the bottom line is free, counted from the last one told of. `s` opens
the folder browser to pick from (`r->pick`); it closes first, giving its memory back, then `move_one()` puts the server's name in the targets
file and marks the record, both under one hold of the mail lock, with the message's UID and the
folder's UIDVALIDITY as they were when `s` was pressed, so a list that changed meanwhile moves the
right message or refuses. There is no login: the sync finds out if the folder has gone, and the
record waits. Without a saved folder list `s` asks for the name in the bottom row (`list_ask()`) and
runs `mail_move_run()`, which logs in to check it. The pager's client closes with `s` as it does
with `d`. A moved message stays a row (dim, `M`) until a sync has sent the move; the sync's index
pass keeps the summary of a deleted or moved record for that long.

`c` opens the folder browser (`browse.c`) as a list view on top. Enter there calls `switch_to()`,
which points the open mailbox at the folder (`mailbox_retarget()`, nothing allocated) and starts
the reader's own notes afresh; the browser then closes, with `$` as its result when the folder is
to be synced. A folder the list doesn't name goes by its name as shown, only if that finds it and
no other; `$` in it is refused, and in one the server no longer has, `d`, `s`, `N` and `F` too: asked again under the
mail lock right before each change (`no_change_now()`), as another shell's sync may have saved a new
list since.
`h` opens a page of the keys, over the list or a message.

`t` and `T` tag messages: the mailbox keeps the UIDs (`mailbox_tag()`), over a reload, until the
folder is reset or another is opened. `;` and `d`, `u`, `N`, `F` or `s` is `mail_many_*()` (`change.c`):
the state read once, every record marked and saved once, then a file renamed or removed a pass of
the list. The reader holds the mail lock and the card for its length,
and `many_end()` gives both back however it ends; with the card out or another one in, nothing more
is written. The one-message changes are the same code with one UID. `mail_rec_file()` finds a file
whose change was cut before its rename.

`l` limits the list to the messages that match (`limit.c` has the words, pure). The mailbox keeps the
UIDs that did and makes rows of those only (`mailbox_limit_*()`), so a row stays whatever becomes of
its flags, over a reload, and `mailbox_find()` finds only what is shown. What is about the folder and
not the list asks for it all: the tags (`mailbox_here()`), the count of new messages
(`mailbox_newer()`). Text is looked for in the index, 64 messages a pass of the list
(`JOB_LIMIT`, `limit_step()`): no lock, no hold on the card, and not while a frame is part out or a
search runs, as it takes the summary cache. A sync's end looks again and keeps the cursor's message
a row, so that no other one comes under it; whatever stops a look shows
every message.

`r`, `g` and `m` write. `r` and `g` (the list's, or the pager's, which closes first so the stack
stays within four views) are `mail_reply_make()` by UID under the capture: its render hands over
to the quote step, its `done` only tells the reader the draft's path, and the lock is the
render's. `m` is `mail_compose_make()`, direct. Then `edit_file_show()` opens the editor over the
list and the list's `result` says how it ended (`FSEDIT_*`; the reader knows the result is the
editor's by its own `editing` flag): saved, `mail_send_make()` builds under the capture and its
`ready` callback copies the summary (the envelope is valid only inside it) and the question's
sequence number; the reader asks in the bottom row (`list_choose()`, from the step, retried while
the row is taken by a search being typed): y runs `mail_send_answer()` under the capture, e and l
drop it (`mail_send_drop()`; e reopens the editor), q drops it and leaves. Every way out of the
reader drops a question still held (`drop_question()`: the stop, a cancelled answer, the card
closing the reader), so the lock is free (the build released it at its end) and the built `.eml`
is removed, unless the card is out or another one (`mail_send_drop()` leaves a file it can't be
sure is its own: it stays in `_out`). The question is fitted to the list's columns when it is
asked and again when the terminal is resized (`fit_question()`): the answers whole, the address
before its `@domain` cut or its end behind an ellipsis, the subject first. No key of the reader's
acts while `ask_seq` is set, and `ask_send()` does not run while another job does. What became of
a stopped send is read from the card (`stopped_words()`: the draft gone is a message the server
took, the maybe-sent mark one that may have gone), since the capture's words go with the cancel;
leaving the reader says it with `fshost_say()`, a session ending logs it. A sent reply's `\Answered` is applied by `mail_send.c` and shows after the reader reads
the state again; the lines the job printed (the report, a copy in Sent, a mark that couldn't be
applied) are the message line, joined. Ctrl-C ends the draft's making, the build or the send by
their own cancel paths; after the send's connection it says it may have been sent when the draft
carries the maybe-sent mark (`outbox_maybe_sent()`).

Tested by `test_mail_reader` (and its `_ext4` and `_psram` twins) in a real shell, with the real
list, pager, mailbox, change, render, capture, `mail_cmd.c` and sync (against the fake IMAP server
behind a stand-in for TLS, `tests/mail_reader_net.c`, which also reaches the fake SMTP server), the
real file editor, and the terminal of `tests/termemu.h`; the account store, the card's presence and
the clock are the test's own.

## `answered.c`: reply marks kept for later (#915)

After a sent reply, `mail_send.c` applies `\\Answered` once SMTP is closed. When that fails for
memory or a card error, `mail_answered_keep()` moves the mark to
`<state>/<account>/answered/<uidvalidity>-<uid>-<folder FNV-1a>.re` (numbers only, at most
2,000). `mail sync` calls `mail_answered_flush()` before logging in: up to 4 marks per sync go
into the folder's `pending` through `change.c`, so the normal push sends them. A final reason
(`mail_change_final()`: not synced, reset since, no such message, ...) drops a mark with a log
line; others leave it, and the next sync starts past it (so a few stuck marks can't hold back the
rest). A state file the card can't open is not final; only a missing one is. `mail add` taking
over a state drops them all.

## `mail_read.c`, `header.c`: reading the card (2c)

`mail list` and `mail read` need no network. `mail list` reads the folder's state and, for each
message, its record in `<folder>.idx` (#961): read backwards in step with the list, newest first,
at most 32 reads a step. A record that doesn't parse is skipped; UIDs that don't strictly
increase, or a card change, mean the index is abandoned for the run. A message without a record
has its file's header scanned in 2 KB pieces by `summary.c`, so a line is the same either way
(`test_mail_cmd` compares both paths with a copy of the old algorithm). A record is trusted
without its file: a file removed by hand keeps its line until sync fetches it again. `mail read` reads the file through `header.c` (a field unfolded, NULs dropped; RFC 5322
dates to UTC, shown in the board's zone). A refused `\Seen` mark is said and the message shown.
The commands that change a message look it up in their own copy of the state and give its records
back (`change_of()`) before `change.c` loads the state, so one copy is held at a time (#1370).
`fuzz_mail_header` checks the fields stay bounded and single-line.

## `summary.c`, `index.c`: a folder's summary index (#961; pure C, host tested, fuzzed)

- **`summary.c`:** what `mail list` shows of a message.
  - `mail_hdr_scan_t` is a streaming scan of the first 16 KB of a message, fed in pieces of any size
    (sync feeds it the bytes it writes). It captures Date, From and Subject exactly as `header.c`'s
    `mail_header_field()` does on the same window.
  - `mail_summary_make()` turns the captured fields into the time, the decoded sender and the
    decoded subject that `mail list` cuts to its columns.
  - Every path makes its summary the same way, so the list can't show a message differently
    depending on which path it took.
- **`index.c`:** the `<folder>.idx` file of those summaries and the `.idx.new` side file sync
  appends to (the layout is in `index.h`).
  - Header and records are parsed strictly, and a size that doesn't match the count means no index.
    Any shell can write the file, so a record parses only as the summary writes it: a date Date can
    give, and text with no control character, valid UTF-8 and 0s after its NUL. A record that
    parses shows exactly as the message's file would.
  - The merge's UID map is sorted, keeping the later record of a UID that came twice.
- **Tests:** `test_mail_index` compares the scan with `mail_header_field()` at every cut of
  edge-case headers and on random ones. `fuzz_mail_summary` does the same on any bytes and any cuts.
  `fuzz_mail_index` checks that what parses writes back the same, and that the map comes out sorted
  and unique.

## `session.c`: one IMAP session (pure C, host tested, fuzzed)

`mail_session_append()` (4c) sends APPEND with a literal streamed from a `mail_source_t` (the
`.eml`), waiting on `+` or using LITERAL+. It sends all but the literal's last byte, then the
source must be at its end, exactly the declared size, with its check (the SHA-256 the person
confirmed) agreeing. Otherwise the session fails one byte short and the server can't complete
the command. `fuzz_mail_session` checks that a refusing source's literal never goes out whole.

Once logged in, the caller runs its own commands: `mail_session_command()` gives an
`imap_cmd_t` to add arguments to, `mail_session_send()` sends it (a synchronizing literal waits
for the server's `+`; with LITERAL+ it goes at once), and the session is READY again with
`mail_session_result()` when the command completes. Untagged data (LIST, STATUS, FETCH, ...)
goes to the handler given with `mail_session_handler()`. A refusal before a literal drops the
rest of the command; a `+` with nothing waiting fails the session.

The greeting, `CAPABILITY` unless the greeting carried it, `AUTHENTICATE PLAIN` (one line with
SASL-IR, else after the server's `+`), `CAPABILITY` again after login when the server's answer
didn't include it, then ready for the work, then `LOGOUT`. Over a transport the caller gives
(`mail_io_t`: TLS on the board, a script in `test_mail_session`), non-blocking, with time from the
caller and a 30 s limit on silence. Refused: no `AUTH=PLAIN`, `LOGINDISABLED`, not IMAP4rev1, a
`PREAUTH` greeting (nothing about the account would be checked), a second challenge (cancelled
with `*`). The encoded credentials are wiped from the session as soon as they have been handed
to the transport; `fuzz_mail_session` checks that, and that they go out at most once and only in
the AUTHENTICATE exchange, whatever the server sends. Server texts it keeps (errors, `[ALERT]`)
are printable ASCII only.

## `starttls.c`: asking for TLS in the clear (pure C, host tested, fuzzed)

The whole conversation before TLS on port 587 ([docs/design/email.md](../../docs/design/email.md)
§10): the greeting, `EHLO [127.0.0.1]`, `STARTTLS`, the server's 220. It writes those two fixed
lines and nothing else, and it isn't given the account, so it can't leak it. No `STARTTLS` offered,
any other answer, or bytes behind an answer in the same read end it, and `tls_start_tls()` refuses
what is still unread after the last one: there is no login without TLS. It has no clock; the connection's timeout covers it. `smtp_start_greeted()` then starts `smtp.c` from zero with
a new `EHLO`, inside TLS. `test_starttls`, `fuzz_starttls`.

`smtp_conn.c` opens the connection as the account says and steps this part, for `mail add`,
`mail check` and `mail send` alike: `smtp_conn_poll()` stands in for `tls_poll()` until TLS is ready, and
only then is the password unsealed. The part in the clear has about 1 KB on the heap, freed before
the handshake.

## `smtp.c`, `smtp_reply.c`: sending (pure C, host tested, fuzzed; phase 4a)

One SMTP submission session (docs/design/email-send.md §5.1) over `mail_io_t`, TLS on the
board (from the start on 465, or after `starttls.c`'s part on 587), `tests/smtp_fake_server.c` in `test_smtp`.
- **Login:** greeting, `EHLO [127.0.0.1]` (once more with the From domain on a 501), then
  `AUTH PLAIN` with the initial response, or `AUTH LOGIN`.
- **Each message:** `MAIL FROM` (with `SIZE=` when offered), `RCPT TO` for each address, `DATA`,
  then the message from the caller's source, with CRLF line ends and dot-stuffing.
- **The final dot** is written only if the source's `check()` agrees at the end. That is where
  phase 4b compares the bytes against the hash the person confirmed.
- **Outcomes:** not sent, sent (250 after the dot) or maybe sent (the dot went out, no answer).
  A refused recipient means `RSET` and nothing goes out.
- **Limits:** 2 minutes of silence (10 after the dot), 90 s to log in, 20 recipients, addresses
  without spaces, `<`, `>` or controls whatever the caller checked.
- **Credentials:** the encoded copies are wiped once sent or when the session ends.
  `fuzz_smtp_session` checks they go out at most once and only in the AUTH exchange, that a
  refused source never gets its dot, and that "sent" needs one.
- **Replies:** `smtp_reply.c` parses them incrementally (512-byte lines, 32 lines, one code per
  reply). `fuzz_smtp_reply` checks that any split of the input gives the same replies.

## `draft.c`, `message.c`, `mime_enc.c`: drafts and the message built from them (phase 4b)

- **`draft.c`** reads a draft (docs/design/email-send.md §3): To, Cc, Bcc, Subject,
  In-Reply-To and References, each at most once. Anything else before the empty line is
  refused with its line number. Addresses follow a narrow grammar, so every one that passes goes
  into `RCPT TO:<...>` and a header unquoted. The body is UTF-8 with no control character but
  tab, and CRLF is taken as LF. Caps: 4 KB of header block, 256 KB of body, 20 recipients,
  200-byte subjects; the parser stops at the first byte past one. It is fed in pieces and hands
  the body on through a callback, so nothing large is held.
- **`message.c`** writes the message's headers itself from the parsed draft: Date in UTC, From,
  To/Cc one address per line, Subject, Message-ID from random bytes, In-Reply-To/References one
  id per line, MIME. Bcc is never written. The body is 7bit when ASCII with lines of at most 998,
  otherwise quoted-printable. The send guard is in `outbox.c`: a digest of the draft from each of
  the two parses must match, or the build is refused. `mail_draft_same()` is only used by tests.
- **`mime_enc.c`** has base64 (also the SASL credentials of both sessions), a streaming
  quoted-printable encoder (76-column lines, white space at a line end encoded, soft breaks that
  never cut an `=XX`), and RFC 2047 words (75 at most, folded within 78, whole characters).
  Display names go as atoms, quoted, or as words. Phase 3 writes the decoders, in their own
  files.
- **Tests:** `test_mail_draft`, `test_mime_enc` (which round-trips through a reference decoder)
  and `test_mail_message`, which checks the exact bytes. `fuzz_mail_draft` builds the message
  from every draft that parses and checks it for foreign header fields, a Bcc address, long
  lines and bare line ends. `fuzz_mime_enc` round-trips both encoders.

## `outbox.c`, `mail_send.c`: mail compose, drafts, send (phase 4b)

- **`outbox.c`** (pure C over the file layer and wolfCrypt; `test_mail_outbox` on a RAM card with
  the fake SMTP server) builds `/var/mail/<uid>/_out/<account>/<id>.eml` from a draft in bounded steps.
  - One `draft_t` serves both parses, and a SHA-256 digest compares their shape and envelope.
  - The draft is held open for the whole build, so the layer's open-file table refuses anyone
    writing it meanwhile.
  - The build leaves an `outbox_env_t`: what the confirmation shows and what `RCPT TO` uses,
    plus the `.eml`'s size and SHA-256.
  - The SMTP body source hashes the file again on the way, and its check refuses the final dot
    unless size and hash match.
  - `outbox_settle()` handles the files after the outcome: sent removes the draft; not sent
    removes the `.eml`; maybe sent marks the draft `<draft>.maybe` and keeps both.
- **`mail_send.c`** is the commands.
  - `compose` writes the template (staged) and opens the editor.
  - `drafts` parses each draft's header block.
  - `send` runs the build as a job and shows the envelope and the body's first lines. The
    `Send? Type yes:` question owns its envelope and hash (one pending at a time; a replaced or
    unanswered one removes its `.eml`).
  - On `yes` a second job connects (implicit TLS), logs in and sends. For a `sent=append`
    account it then closes SMTP, logs in over IMAP, finds the folder LIST marks `\Sent`, and
    APPENDs the `.eml` (`\Seen`) through a fresh hashing source (`outbox_source_literal()`). On
    OK the `.eml` is removed; on failure it's kept, and the send still counts as sent.
  - The mail lock and the big-job slot are held during each job, not while the question waits.
  - A send is logged with its Message-ID and recipient count, never addresses.

## `imap_parse.c`: IMAP responses (pure C, host tested, fuzzed)

`imap_feed()` takes what the server sends in whatever pieces TLS delivers and calls the
`imap_handler_t` as responses complete. No line is buffered: the lexer goes one byte at a time
(atoms, `BODY[...]` items whole with the spaces and parentheses inside their brackets, quoted
strings, literals `{n}` and `~{n}`, parentheses, line ends, a status response's `[code]` and
text), and the grammar gets whole tokens and knows which response it is in from its first
words.

- **Read:** tagged and untagged status responses (code and text kept up to `IMAP_TEXT_MAX`),
  continuations, CAPABILITY, EXISTS/EXPUNGE/RECENT, LIST/LSUB (attributes as a bit mask,
  SPECIAL-USE included), SEARCH, STATUS. `imap_code_is()` and `imap_code_number()` take a code
  apart (`UIDVALIDITY 626565732`).
- **FETCH** (phase 1b): UID, FLAGS (system flags as bits, keywords counted), RFC822.SIZE,
  INTERNALDATE, MODSEQ and ENVELOPE (date, subject, the first From and To with recipient counts,
  Message-ID, In-Reply-To; strings as sent, RFC 2047 left for phase 3) come in one `fetch()`
  call when the response ends. BODYSTRUCTURE is read as it arrives: each leaf part goes to
  `part()` with its section (`1`, `2.1`), type, charset, encoding, size, file name and
  disposition, so no array of parts is kept (multipart containers and the parts inside a
  message/rfc822 aren't reported; sections longer than `IMAP_SECTION_MAX` aren't either). A body
  section's value (`BODY[...]`, `BINARY[...]`, `RFC822...`, literal or quoted) goes to `body()` in
  pieces as it arrives, never into a token: a 20 MB attachment costs nothing here.
- **`[` opens a section only after BODY, BODY.PEEK, BINARY, BINARY.PEEK or BINARY.SIZE.** In any
  other atom (a keyword, a Gmail label, a mailbox name) it is an ordinary character, and inside a
  section a `{` still starts a literal: otherwise a keyword like `$x[` would let a following
  literal (message content, which anyone can send) be read as protocol (#375 review).
- **Skipped whole:** every other response (FLAGS, ID, NAMESPACE, ...), literals included, so a
  literal's bytes (CR LF, parentheses, quotes) never look like the next response.
- **Bounds:** tokens kept up to `IMAP_TOKEN_MAX` bytes and marked cut beyond, lists nested at most
  `IMAP_DEPTH_MAX` deep, literals at most `IMAP_LITERAL_MAX` and never buffered whole.
- **Errors:** a response that can't be read is reported (`handler.error`) and skipped to its end.
  Only input after which the next response can't be found (an oversized or broken literal, a CR
  without LF) stops the parser (`imap_failed()`); the client then drops the connection.
- **Any split of the input gives the same calls**, checked by `fuzz_imap` against byte-uneven
  pieces.

## `imap_cmd.c`: IMAP commands (pure C, host tested, fuzzed)

`imap_cmd_start()` ... `imap_cmd_end()` build `tag NAME args CRLF` into a caller's buffer.
Arguments from elsewhere (folder names, search terms, user names) only go in through
`imap_cmd_string()`: a quoted string when they are printable ASCII (`\` and `"` escaped), else a
literal, so no argument can end the command or start another (design §6). A NUL is refused.
Without LITERAL+ a literal is synchronizing: `wait_at[]` says where the client stops and waits
for the server's `+`. The client's own fixed text (`imap_cmd_raw()`) must be printable ASCII.

## `account.c`: account files (pure C, host tested, fuzzed)

One file per account, `/var/conf/mail/<uid>/<name>`, in a strict `key=value` layout (account.h has
it line by line; version 3, or 4 with the line `smtp_tls=starttls`): every value has one spelling, so what parses formats back to the same
bytes and the lines the password is bound to are exactly what the file says. The owner is the
directory's, never a line of the file, but the bound lines gain `owner=<uid>`, so a file copied
into another user's directory opens nothing. Files of versions 1 and 2 are refused ("made before
accounts were per user: remove the account and add it again"). `/var/conf` is root's by owner and mode:
only the firmware writes an account file there, for its owner, so a user changes their own accounts
with `mail` and nobody else's. The mail, in `/var/mail/<uid>/<account>/`, and its sync state, in
`/var/mail/<uid>/_state/<account>/`, aren't protected (docs/design/fs-layout.md §2); they are the
user's own.

## `mailseal.c`, `mailkey.c`: the sealed password

The app password is kept on the card sealed (AES-256-GCM, core/seal.h) under the account key (one per board and owner):
HKDF-SHA256 of the mail seal base (`KEYPROV_MAIL_SEAL_BASE`, from the root secret, derived at
boot before the key provider locks) salted with the owner secret. The associated data is the
account's `v`, `owner`, `name`, `host`, `port` and `user` lines, so an edited or renamed file doesn't open,
a card read elsewhere gives nothing, and `config reset` (which erases the owner secret) makes
every stored password unopenable. `mailseal.c` is the pure part (host tested); `mailkey.c` holds
the base key and refuses while the board has no owner secret.

## `mutf7.c`: folder names (pure C, host tested, fuzzed)

Modified UTF-7 (RFC 3501 §5.1.3) both ways. The decoder is strict (no non-shortest forms, no
ASCII inside a shift, no leftover bits, no lone surrogates, no adjacent shifts), so one name has
one spelling: `fuzz_imap` checks that what decodes encodes back to the same bytes.
