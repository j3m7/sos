# The mail reader, phase 2: folders, tags, limit (design note, #967)

Status (2026-12-23): **proposed; nothing built.** The choices in §1 are the user's to make; the
text below assumes the recommended ones. Phase 1 is [mail-reader.md](mail-reader.md); the card's
files are [email-sync.md](email-sync.md) §4 to §6a. Read from main 4eccc513. Figures marked *est.*
are not measured.

Goal: move between folders, act on many messages at once, and narrow the list, without leaving the
reader. As in phase 1 the reader adds no mail rules of its own: what it changes on the card is
what the `mail` commands change, and the next sync sends it.

Tested on the Pico Plus 2 W, as phase 1; the Pico 2 W must build, and refuse in words.

## 1. For the user to decide

| # | Question | Recommended | Instead |
|---|---|---|---|
| 1 | Where the folder browser's names come from | **Each sync saves the server's folder list on the card** (a new small file, §2), so `c` opens at once and offline | Log in every time `c` is pressed (a few seconds, and a login's memory), or show only the folders already on the card |
| 2 | How `s` asks for the folder | **`s` opens the folder list**, the cursor on the last folder used: `s` Enter repeats a move | Typed as today; the list only from `c` |
| 3 | Whether a move still logs in first to check the folder | **No, when the folder was picked from the saved list**: at once and offline. The sync checks the name against the server before it moves anything, as today | Always log in, as `mail move` does |
| 4 | What "new mail" counts | **Unread messages on the card**, per folder in the browser and for the open one in the status row | Ask the server for each folder's count (a login and a question per folder; `mail folders` does that) |
| 5 | What a limit can say | **Text in the sender or subject, and mutt's `~N ~F ~A ~D ~T ~f ~s`**, all of them having to match | Text only; or mutt's whole pattern language (or, not, dates, bodies) |

The cost of 3: if the folder was removed on the server after the last sync, the message is out of
the list and its move waits, reported at every sync, as a move does today when its folder goes
between the check and the sync. §5 gives such a message a way back.

## 2. The saved folder list

A sync sends LIST before it chooses its folders and then frees the answer (`sync_choose()`,
mail_cmd.c). It will first write it to `/var/mail/<uid>/_state/<account>/server-folders`:

- One line a folder: its attributes, the delimiter, and the name as the server sent it (modified
  UTF-7), after a first line with the format's version. At most what the sync holds: 200 folders
  and 8 KB of names. A name with a control byte is left out.
- Written through the staging directory, as the state is, and **only when it differs** from the
  file there, compared a piece at a time: most syncs write nothing.
- The owner's shells can write the directory, so it is parsed strictly. A file that breaks a rule
  is no list at all, and the browser shows the folders on the card. Nothing on the server follows
  from it: the push takes its folders from its own LIST only.
- A failed write is one line in the log; it doesn't fail the sync.

`mail folders` fetches the same LIST but promises to write nothing, and stays so.

## 3. The folder browser: `c`

A list view over the message list (from an open message, which closes first). A row: unread and
total on the card, the folder's name decoded, its use (sent, trash, ...), and "not synced" when
the card has no state for it. INBOX comes first, then the folders on the card, then the others, by
name.

- **Rows** are the saved list and, beside it, every `*.state` file in the account's state
  directory: a folder synced before the list existed, or gone from the server, is there too (its
  name read back from the card's, which is reversible). Folders that hold only folders are left
  out.
- **Counts** come from the state files (at most 32 KB each), one folder a step, so the list shows
  at once and fills in. Nothing is counted for a folder that isn't on the card.
- **Enter** closes the browser and points the open list at the folder: `mailbox_retarget()` reads
  it into the same blocks, so changing folders allocates nothing and can't be refused for memory.
  The cursor goes to the first unread; tags and the limit go. A folder never synced opens empty
  and says "not synced yet: $ syncs <folder>", as today.
- **`$`** in the browser goes to the folder and syncs it. **Left** and **`q`** go back.
- The folder's place on the card is worked out from the name and the delimiter in the saved list,
  so one whose server joins levels with `:` is found, which the typed commands can't do.
- One account at a time, as phase 1: another account is Left to the account list.

The stack stays within `FSHOST_DEPTH` (4): accounts, messages, browser; the browser is closed
before a message or the editor opens. The list needs one addition, `list_set_title()`.

**`s`** opens the same view as "move to": Enter moves the message (or the tagged ones) and the row
of the open folder is refused ("that's the folder the message is in"). With no saved list yet, `s`
asks for the name as today and logs in to check it.

## 4. Tags: `t`, `T` and `;`

- **`t`** tags the message or takes its tag off and moves down. **`T`** tags every row shown
  (under a limit, those that match); if all are tagged already, it clears them. A tagged row has
  `*` in the column after its flags, which is a space today, so no column moves.
- **`;` before `d`, `u`, `N`, `F` or `s`** does it to the tagged messages, those a limit hides
  included; the status row says how many are tagged. Before any other key: "; works with d u N F
  s". With nothing tagged: "nothing is tagged: t tags".
- `;N` and `;F` set one state: all marked, unless every one is already, then all unmarked.
- `;d` in Trash asks once, with the number: "delete 12 messages permanently? (y/N)". Elsewhere it
  asks nothing, as `d`.
- Tags stay after the action, as in mutt, so `;u` takes a `;d` back. They are kept by UID, in RAM
  only: a sync or a reload keeps them, and changing folders, leaving the reader or a reset of the
  folder drops them.

**The change itself needs new code.** Today each change reads the state, saves it and touches one
file; a flag saves it twice. For 50 messages that is 50 to 100 saves of up to 32 KB, and one flag
or delete was measured at 2 to 3.5 s on the Pico 2 W. So `change.c` gets a change of many, in the
order one change has today:

1. read the state once, mark every record, **save once**: from here the change stands;
2. rename or remove the files, one a step;
3. for flags, save again with the new names.

A cut after 1 is the case the sync already repairs: the next complete one removes the file of a
deleted or moved record and takes over a renamed one. The one-message calls become this with one
UID. Step 2 is 50 to 70 ms a file on dev-3 (ext4.md §9, E5), so 50 messages take about 3 s and 500
about 30 s *est.*: a job of the reader's, with progress, holding the mail lock. Ctrl-C stops the
file work and says that the change is made and the next sync cleans up; for flags it does step 3
first. A message that went meanwhile is skipped and counted ("11 deleted, 1 was gone").

## 5. A move that can't be sent

A moved message leaves the list, and nothing in the reader brings it back if its folder never
appears on the server again. With decision 3 that gets a little more likely, so the row stays for
as long as the move waits: dim, `M` in the flags where a deleted row has `D`, and `u` takes the
move back as it does a delete (the file is gone, so the next sync downloads it again). This
changes phase 1's rule that a moved row goes at once (§3 there): the cursor moves to the next row,
as after `d`. `mail list` doesn't change.

## 6. Limit: `l`

`l` asks "Limit: ", with the current one to start from; Enter on nothing shows all again. The
words are matched together, each one having to hold:

| Word | Holds for |
|---|---|
| `text` | the sender or the subject has it (case ignored unless it has a capital, as `/`) |
| `~f text`, `~s text` | the sender only, the subject only |
| `~N` `~F` `~A` `~D` `~T` | unread, flagged, answered, deleted, tagged |

- **Text needs the index**, 176 B a message: 344 KB for a full folder of 2,000, read 64 rows a
  step with progress, about a second *est.* Flags need only the records. Ctrl-C gives the whole
  list back.
- **A row without a summary doesn't match text**, and the message says how many there were ("12 of
  480; 7 have no summary: $ builds them").
- **The rows found stay** while flags change (reading a `~N` message doesn't take it away); `l`
  Enter looks again. After a sync the limit is run again, so new mail that matches comes in.
- The status row names it: "limit: ana ~N". `/`, Tab, `J`, `K` and the row numbers work on the
  rows shown, and a cursor whose message is hidden goes to the nearest row shown.
- Not covered: message bodies. That reads every file of the folder.

## 7. New mail, and the keys' help

The status row says "3 unread" when it has nothing else to say, counted from the records at each
read. The browser has each folder's count (§3).

Phase 1's help line is full at 80 columns, and this adds `c`, `l`, `t`, `T` and `;`. So `h` and
`?` open a page of keys instead, a list view of fixed lines, from the list and from a message; any
way of leaving it goes back.

`c`, `l`, `t` and `T` are free in the list and in the pager. From an open message `c`, `l` and `t`
close it and act, as `d` does.

## 8. Memory

| Block | Size | When |
|---|---|---|
| Tags and the limit's matches, a sorted list of UIDs each | 8 KB each, `HEAP_BULK` | from the first `t` or `l` to the reader's end; refused in words |
| The browser: the saved list, a record a row, the view | 11 + 5 + 2 KB *est.*, the first two `HEAP_BULK` | while it is open |
| A change of many: the state as one change loads it | up to 80 KB, as today | while it runs |
| The help page | 2 KB | while it is open |

On the Plus 2 W the `HEAP_BULK` blocks are PSRAM. On the Pico 2 W they are SRAM; none is needed to
open the reader, so what works there today still does. The sync takes nothing more: it writes the
list from the block it already has.

## 9. The pull requests

In this order, each useful alone; all of them change `reader.c`.

| # | What | Tests on the host |
|---|---|---|
| 1 | **Folders:** the saved list in the sync, `c`, the unread counts, `h` as a page | the file's parser (and a fuzzer) with broken files; written only when it changed; a sync cut at the write; a folder on the card and not on the list; changing folders allocates nothing |
| 2 | **Many at once:** the change of many in `change.c`, `t`, `T`, `;`, the `M` rows | a cut before every card step, then a sync, as `test_mail_change` does for one; Ctrl-C at each step; messages gone, a reset folder, Trash's question; a move taken back |
| 3 | **`s` from the folder list**, offline | a folder gone from the server at the sync; no saved list; its own folder refused |
| 4 | **Limit** | each word; rows without summaries; a sync under a limit; tags hidden by a limit |

One board run on the Plus 2 W at the end of 3, against the test account: a real server's folder
list, and the time of a `;d` and a `;N` of 50. One more after 4 for the limit's time on 2,000
messages.

## 10. Not in phase 2

- Threads and the attachments menu: phase 3.
- Making, renaming or removing folders on the server.
- Syncing several folders from the browser; `mail sync` and cron do INBOX and Sent.
- Two accounts in one list, and tags kept after the reader closes.
