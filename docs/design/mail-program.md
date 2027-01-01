# Mail as a program, with the Maildir as the truth: design note

Status (2026-12-28): **steps 1 to 3 of §10 are done; of steps 4 and 5 the sync, as a program, which has run on a board.** Mail leaves the firmware and
becomes a native program for the Pico Plus 2 W ([native.md](native.md)), over the generic calls of
[program-net.md](program-net.md). At the same time the Maildir's files take the place of the state file as
the record of what the user wants, which ends the board's mail lock. §11 has the user's
decisions, §12 what is not verified.

## 1. Why

- **What strangers send is parsed in the box.** Today a fault in the MIME, HTML or IMAP code is a fault
  of the firmware. In a program it reaches what that program may reach (§8).
- **Less on core 0:** parsing, rendering, the sync's logic. TLS and the card stay there.
- **Updates without flashing**, as a package ([packages.md](packages.md)).

The code of `src/mail` was about 150 KB of flash in a build of 2026-12-22, 23,400 lines. About a third is
plain C already; `session.c`, `smtp.c` and `sync.c` run over a transport that is passed in.

**The Pico 2 W loses mail** (the user, 2026-12-27): it has no native programs, and a second form of the code
for it isn't wanted. So no firmware has mail in the end, and `src/mail` becomes the program's source.

## 2. What is there now

`<folder>.state` is the truth ([email-sync.md](email-sync.md) §5, §6a). It has the server's flags as last
seen, the changes not sent yet, deletes and moves. The files' names follow it: a file renamed by anyone else
is renamed back, one that was deleted is downloaded again.

So the state file has two writers: whoever changes a message, and the sync, which reads it at its start
and saves its own copy every 10 downloads. The mail lock keeps them apart, one mail job at a time on the whole
board, for as long as a sync takes.

A Maildir needs no such lock, since a message is one file and a change is one rename. That was given up for
two reasons: a rename took about 350 ms on FAT, and a name that no record explains "could send the server a
flag nobody set" (§6a). The first is gone with ext4 (50 to 90 ms). The second is answered in §4.

## 3. Who writes what

| On the card | Says | Written by |
|---|---|---|
| `cur/` file names | what the user wants, and what is here | anyone; the sync |
| `requests/`, new (§5) | moves, and deletes for good | anyone; the sync removes them |
| `<folder>.state` | what the server had when we last agreed | **the sync only** |
| `<folder>.idx` | date, sender, subject; whether only the header is here | the sync only |
| `server-folders`, `owner` | as now | the sync only |
| `_drafts/`, `_out/`, `_saved/` | as now | the reader, sending |

The reader needs no state file: it lists `cur/`, reads `requests/`, and takes the summaries from the
index.

**The state** (`SOSMST3`) keeps UID, size, the agreed flags and whether the message is stored, whole or
header only. The pending flags, DELETE, MOVE and their targets go.

**The index** gets a bit in each record for "header only", which the reader takes from the state today,
and is version 2 by that: the firmware takes it for no index. The sync writes it once, at a
folder's end; until then the new summaries that don't fit in memory wait in `<folder>.idx.new`.

## 4. Flags

For each message the sync has three values of each flag: **agreed** (the state), **here** (the
name) and **the server's**. For one flag:

| Here | Server | Then |
|---|---|---|
| as agreed | as agreed | nothing |
| changed | as agreed | send ours |
| as agreed | changed | rename the file |
| changed | changed | they are the same now, a flag has two values: only the agreed one follows |

There is no conflict to settle, and two flags of one message are judged apart.

**The order** makes a cut harmless: first the server's OK or the rename, then the state. After a cut the
agreed flags are old and both sides already say the same, which is the last row. **A record's flags
are only agreed once the change was made.** If a rename fails, they stay as they were; to save them
all the same would make the next sync take the old name for a wish of the user's.

- **The file was renamed meanwhile** (the reader, during a sync): the sync's rename finds no such file,
  leaves it, and the next sync sees both changes.
- **What is left:** after a cut between a rename and the save, a flag that the user turns back before the
  next sync is taken for the server's change and set again. It costs one flag, once.

**A file without a record** (a cut between a download and the save, or a state that was lost): there are no
agreed flags. If the server has the message, a flag that is set on either side stays set on both, and the
file is kept. If it doesn't, and the listing can be trusted, the file is removed, as today.

**As today:** a message that has gone from the server goes here too, with any change still waiting. A new
UIDVALIDITY empties the folder. One that falls out of the newest `cap` is removed, but not while it has a
change to send. Files whose names aren't SOS's are left alone.

**`T` means one thing: delete this.** The server's own `\Deleted`, set by another client, isn't put into the
name any more. As today, a message that has it counts as gone: it isn't kept here, and a delete on a server without
`MOVE` and `UIDPLUS`, which can only mark the message, doesn't bring it back.

**A flag nobody set.** With this design a rename by any program of the user's reaches the server. That is
the point of it, and how mbsync with Mutt works. The worst of it is a faulty script that adds `T` to many
messages: they go to Trash on the server, where they can be had back until the provider empties it. There is no
limit on how many; the sync says how many it moved, on the screen and in the log.

## 5. Deletes and moves

**Delete:** the file gets `T`. The reader shows it dim. The sync moves the message to Trash on the
server, then removes the file, then the record. Undelete takes `T` off, and until a sync has run nothing is
lost by it: today the file and its unsent flags are gone at once.

**A file that is missing is not a delete.** A listing can miss a file that is being renamed; a
damaged card loses files; someone tidies up over SFTP. The sync looks once more, then downloads it again, as
today. Only `T` deletes.

**A move** can't be said by a name, so it is a small file:

    /var/mail/<uid>/_state/<account>/requests/<uidvalidity>-<uid>-<folder hash>.move

with the folder, the target's name as the server has it, and a version. The kept `\Answered` marks have this
form now (`mail/answered.h`). It is made in one step (written beside, renamed), and taken back by removing it.
The message's file stays until the server has moved it.

**A delete for good** (in Trash) is the same with `.purge`, written when the person has said yes. `T` in Trash
without one is left alone and reported. Undelete removes the `.purge` with the `T`, and the sync removes one
whose message has no `T`, so an old yes doesn't count for a later delete. Between two syncs another program can take `T` off
and set it again; the yes then still stands, for the message it was given for.

| Both are there | The sync |
|---|---|
| a move and `T` | moves, as nothing is lost by that |
| a request for an old UIDVALIDITY, or for a message that has gone | removes it and counts it in its report |
| a target the server doesn't have | leaves it, and says so each time |

**An answered mark** is now only a rename to add `R`. It needs no memory for a folder's state, so the
marks kept for later (email-send.md §5.3) aren't needed.

## 6. What still excludes what

| | How |
|---|---|
| Two syncs of one account | `_state/<account>/sync.lock`, open for writing for the sync's length. The second gets `EBUSY` and says so |
| Sending a draft twice | `_out/<account>/send.lock`, the same way. The `.maybe` mark (email-send.md §5.2) stays for a send that was cut |

Accounts share nothing on the card, so nothing is locked for the board. The locks need no call: see
program-net.md §2.3. They end with the program. **The price:** while a sync runs, `sd unmount` is refused.

**Changing a file that is open.** Today the file layer refuses to rename, replace or remove an open file
(`EBUSY`, ext4.md §4.3), other than Linux. Only root, the system and the file's owner go ahead of other
ordinary users who read it, and those lose the file; with A they read on after a rename.
The refusal is a rule, not a limit of the disk format: it came over from
FatFs, whose handles know where the file's directory entry is. A handle over ext4 knows the inode, which a
rename leaves alone; renaming a *directory* above an open file works already. Two changes:

| | What | Size |
|---|---|---|
| A | **A plain rename goes ahead while the file is only being read.** Its readers read on. Refused as before: a file open for writing (whoever writes a `.part` finds it again by its path), and any path in `/sys/log`, which has its own rule | small: `fs_rename()`'s test of the source, and its tests |
| B | **A replace or a remove goes ahead too, and readers keep the old contents.** The old file goes to `/.removing`, where long files go already and which every mount empties; the background passes over what is still open. Its space comes back at the last close | medium: the background's queue, power cuts, a full card, `sd unmount` |

A comes first, as a change of its own, since the shell, SFTP and scripts gain by it too. With it the sync can
change a message's flags while it is being read. B is for a new index over one that is being read, and for
removing a message someone reads. It matters once programs share core 1, and can wait until then.

**Lua's and Python's `os`** (asked by the user). Neither needs code of its own: `os.rename` of both is the same
call as a native program's (`SOS_CALL_RENAME`, `do_rename()` in `files/openfiles.c`), so a change in `fs_rename()`
reaches all three. What A owes them:

- **The call always asks for a replace.** The new test of the source must hold there too, not only for a plain
  rename; an open file at the *target* stays refused until B.
- **Tests** for each: a script renames a file it has open to read and reads on; one open to write stays error 16
  (`test_lua_file`, `test_py_files`, `test_openfiles`).
- **Words that change:** `lua_os.h`'s head, [lua.md](../lua.md) (files that are open; the files that
  `sos.copy` and `require` read in pieces, which can't be renamed meanwhile today), [files.md](../files.md),
  `man mv`, and micropython.md if it says so. `os.remove` keeps today's rule until B.

Until B, whoever meets `EBUSY` tries again for a moment. The sync then passes the file over with its record as
it was; an index or state that can't be put in place is left for the next sync.

**A path that has gone** when it is opened: the reader looks for the UID in `cur/` once more.

**One UID twice** in a listing: list once more, as a rename may have been seen from both sides. If both
stay, the one whose flags are the agreed ones is removed. If neither or both have those, both stay, nothing
is sent for that UID, and the report says so.

## 7. The program

A program can't start another, and core 1 runs one. So the reader has the sync and the sending inside it,
from the same libraries:

| | Does |
|---|---|
| `mail` | the reader: list, message, folders, reply, write, send, `$` |
| `mail sync <account>`, `mail list`, `mail flag` ... | the commands of now, by the same program without a screen; for cron and `sh` scripts |
| `mail add`, `check`, `accounts`, `remove` | the account's settings, a file of the user's; `check` logs in |

- **The firmware has no command and no file of mail's.** The password is a secret of program-net.md §3, bound
  to both servers. `mail add` asks for the settings and then says which `secret add` line to type; `mail check`
  logs in with it. *Lost:* one step more than now, so that the program isn't given the password.
- **The settings** (servers, user, From, cap) are in the user's own `/var/mail/<uid>/`. Editing them can't send
  the password elsewhere, since the servers are bound to the secret. *Lost:* today `user=` and `from=` are bound
  too, so an edited file can't log in or send under another name; then only the mail server checks them.
- **`mail owner` goes.** Root gives the files to another user, who adds the secret again.
- **The name:** the shell looks for its own commands first, so while both existed the program was `pmail`. It
  is `mail` now that the firmware's is gone.
- **The screen:** the list, the pager and the editor are firmware (`src/edit`, 213 KB of source, plain C in
  large part) and become libraries in `sdk/`, over the screen's calls. Other programs get them too. This is
  the largest piece of work.
- **The code moved** from `src/mail` to `apps/mail/proto` when the firmware's mail was gone, and the host's tests
  and fuzzers build it from there.
- **Memory:** 1.3 MB of PSRAM, which its file asks for (a heap of 640 KB; 768 until 2027-01-01, and before 2026-12-29 the default, then 2 MB in all). No heap of core 0's but for the connection.

**Lua:** `sos.mail` goes with the firmware's mail, and `mailfilter`, its one user, is deprecated (the user,
2026-12-27). Sorting mail by rules becomes a later feature of the mail program, not part of this work.

## 8. What a hostile message can still do

It takes a fault in a parser first. Then it has what the program has:

| It can | Because |
|---|---|
| read and change this user's mail | that is the program's work |
| send mail as the user, and so send out what it read | sending is in the same program |
| read the user's other files, and connect to any server | nothing holds one program to less than its user (program-net.md §4) |

It can't reach core 0's memory, the keys or other users' private files. It isn't given the password, but
can get it from the server (program-net.md §3; accepted by the user). Today such a
fault is in the firmware and reaches all of that. The capabilities system planned for later can close the third
row. The second needs a sending program of its own, once a program can start another or several can run.

## 9. From the old store to the new

- **Nothing is converted**, as only the user's boards have mail. Sync with the old firmware first, so that
  nothing waits to be sent. Then remove the account's Maildir and state, and sync with the program. Drafts
  stay as they are.
- **The two can't mix.** The firmware refuses a state it doesn't know (`SOSMST` with another number:
  `mail_fstate_refused()`), before it changes anything, and the program refuses the firmware's. So no lock
  between them is needed while both exist. An account belongs to one of them.

## 10. Steps

| # | What | Judged by |
|---|---|---|
| 1 | **A message viewer as a program:** the MIME and HTML code, a file in, text out. On the PC only | The same text as the firmware's code gives, for the fuzzers' whole corpus, in the emulator. *Stop if* the compiler gets it wrong in ways we can't find. **Done 2026-12-27** (`apps/mail`): see below |
| 2 | **A board run:** the viewer's time on a large message; listing `cur/` with 500 and 2,000 files | *Stop and think again if* 2,000 take over 2 s: then the reader needs a list of its own |
| 3 | **Renaming a file that is being read** (§6, A), in the file layer | Its tests on both backends: the reader reads on to the end; a writer still refuses; the log's rule as it was; cuts |
| 4 | The store (§3 to §6) as a library: state, flags, requests | Host tests. A cut before every card step, then a sync; **another writer's change before every step**, then a sync: nothing lost, nothing sent that nobody asked for. `fuzz_mail_sync` moved to it |
| 5 | The sync as a program, after steps 1 to 5 of program-net.md; cron | The fake server's tests; then the test account. Core 0's time against the firmware's sync |
| 6 | The list, pager and editor as libraries | The emulator, with keys from a file. **Done 2026-12-28** (`sdk/view`): see below |
| 7 | The reader, accounts, reply, send | Then daily use beside the firmware's |
| 8 | Mail leaves the Plus 2 W's image, `sos.mail` and `mailfilter` with it; the source moves; the option `SOS_FEATURE_MAIL` goes. **Done 2026-12-29** but for the source's move, a change of its own | The image's size; `secret`'s and `ssh`'s saved secrets still open |

**Step 1, as measured:** the firmware's text code (`mime_text.c` and the decoders) builds unchanged as a program. 1,269
messages, the MIME fixtures and the fuzzers' corpus for mail and MIME in seven forms each and 100 made at random, give the same text from the PC's compiler
and from ours at `-O0` and `-O2`, in the emulator; so do 1,500 more at random (`-O2`), and the finished viewer on the 13 MIME fixtures.
The program is 69 KB at `-O2`. `just test-sdk` repeats all but the 1,500. It says nothing of speed: that is step 2.

**Step 2, as measured** (dev-3, 2026-12-27, one run): the names of 500 messages are read in 0.07 s and of 2,000 in 0.29 s, sorted in
0.03 s more, so the reader needs no list of its own. A rename takes 5 ms among 500 files and 8 ms among 2,000. The viewer turns
a message of 1 MB into a file of text in 8 s (base64) and 15 s (HTML of 1.3 MB). Core 0 works 6 s and 11 s of that, for
2.3 and 2.8 MB read from the encrypted card and 0.9 and 1.5 MB written; into a pipe the first takes it 3.9 s. *Open:* how that compares with
the firmware's `mail read`, and why more than twice the message is read.

**Step 4 and the sync of step 5, as written** (`apps/mail/store.c`, `sync.c`; on the PC only): a program may wait, so the sync is
written from top to bottom: 950 lines, and 530 for the store, where the firmware's `sync.c` alone has 2,400, its index's included. It keeps the
firmware's session, parser and names. `tests/test_mail_app_sync.c` runs it against the fake server, over the PC's files: some 3,490
syncs that are disturbed at one step each, by a cut, another program's change, a card that refuses that write or all from then on, a
connection that drops, a command that is refused, or a change at the server. After two whole syncs both sides agree, no message is lost, and every flag is
what whoever changed it wanted. Of 52 faults planted in the code the tests catch 51; the other takes a message that the server sends
unasked. A server without `MOVE` gets one copy only: until the message is marked, the state remembers the one in Trash, and a file `.copied` beside
the request, with its target, the one of a move. To ask anew or to take it back removes that file first, so nothing is ever marked for a copy
that was meant for elsewhere. After a cut
between the server's answer and that memory, or a lost answer, a second copy can still be made.
**The index, as written** (`apps/mail/index.c`): a summary is made from the message as it comes, in memory, by the firmware's code
(`apps/mail/proto/summary.c`). One that is missing, after a cut or for a file that another program put there, is made from the file
at the next sync. An index that can't be read or written never fails a sync. The records stay on the card: in memory is which message has one and where
(16 KB), and a few blocks of 4 KB. The file isn't kept open, so a sync can replace it while the reader shows it; a record that isn't where it was is
looked for anew. The reader keeps all of them in memory too, up to 352 KB, while that much is free: it gives them back before it opens a message,
syncs, sends or writes, and a limit on sender or subject takes them again. Without the memory it reads block by block. The new ones of a sync wait in one block, those beyond 23 in `<folder>.idx.new`, and all are merged at its end.
**The program** (`apps/mail/mail.c`, `build.sh`): `mail sync <account> [<folder>]`, INBOX and the folder marked as Sent, or the one that
is named. The settings are `/var/mail/<uid>/_accounts/<account>`, a text file (`settings.h`). `mail add` asks for them and says which `secret add` line
to type, `check` logs in, `accounts` lists them, and `remove` takes the settings away but leaves the mail, and says so. The firmware's
session got a hook for a login that somebody else sends (`mail_session_start_login()`), so core 0 sends the secret between the
command and its line's end. `tests/sync.sh` runs it in the emulator against a small server. It is 117 KB at `-O2`
and takes 0.8 MB of memory, 0.2 MB of it the sync's tables. A message that comes in goes to `tmp/` in blocks of 4 KB and gets its name in
`cur/` when it is whole. (Until 2026-12-29 it was kept in memory until then, which took 1 MB more.)

**The sync on a board** (dev-3, 2026-12-28, a real server; INBOX and Sent, 20 messages of each kept, of 24,281 and 572; two runs
of the program's first sync and one of the firmware's, two to four of the others, by `time`'s figures):

| | Core 0 | Core 1 | In all | Written to the card |
|---|---|---|---|---|
| first sync, 2.5 MB: the program | 10.1, 10.2 s | 3.7 s | 25 s | 3.5 MB |
| the firmware | 10.1 s | | 22 s | 3.2 MB |
| nothing new: the program | 0.66 to 0.73 s | 0.4 s | 3.1 to 3.9 s | none |
| the firmware | 0.85 to 0.97 s | | 2.8 to 3.1 s | 0.34 MB |

- Both have the same messages under the same names; six of INBOX's 20 were compared, byte for byte.
- **A download costs core 0 as much as before.** What it does there is the connection and the encrypted card, not mail: `fetch` of 1 MB
  to the card takes it 3.0 s, so about 7.5 s of the 10. The mail code itself is a small part, and that is what moves.
- **A sync with nothing new,** the usual one, costs it about a fifth less, most of all since an unchanged state isn't written again.
- What is gained is therefore the attack surface, once the firmware's mail goes (step 8), and programs that can be changed without flashing; for core 0's time, the reader
  counts more, whose work is with text.
- At first the program took 11.1 and 1.1 s of core 0, and 37 s in all: the session reads 256 bytes at a time, each a call. It reads 4 KB ahead now,
  and doesn't wait for the connection while some of that is left (29 s before that).
- 89 KB of the heap for the connection against 52 KB for the firmware's, and 2.1 MB of PSRAM against 0.08 MB, while it runs.
- **Written as it comes** (dev-4, 2026-12-29, the same account and 20 messages of each folder; two runs each, alternating with the
  program before): the first sync takes 21.2 and 22.2 s against 22.7 and 23.8 s, and core 0 7.6 and 7.9 s against 8.1 and 7.9 s; nothing new, 3.8 and
  3.0 s against 3.2 and 3.1 s. The program takes 2,090 KB of PSRAM instead of 2,962 KB, the reader with its sync too.

**The full-screen views (step 6, `sdk/view`):** the firmware's `src/edit/{list,pager,editor,prompt,screen}.c` build unchanged
as a program's, but for the key that stops a search, whose name is a macro now. `view.c` turns what they write for a terminal into
the rows of the screen calls, and the calls' keys into theirs; a program with all three (80 KB) was tested in
the emulator and tried on dev-3. There, 60 pages through a text of 176 KB cost core 0 0.75 s and 0.76 s, starting the program
included, against 1.17 s twice for `more`, which reads its file from the card again as it goes. The first part of the new page came
after about 48 ms, against 28 ms. Since 2027-01 they are the shared library `libscreen` ([shared-code.md](shared-code.md) §11), which `mail` and `irc` use.

Ctrl-C ends `mail` everywhere (native.md §13.5), also in the editor, where it copies a selection in the firmware.
The reader's editor saves the draft as it is typed instead.

**The reader, its first part (step 7, `apps/mail/{box,reader}.c`):** `mail`, or `mail read <account>`, shows INBOX, a message in the
pager over it, and changes with `d u N F`. `box.c` is a folder as §3 has it: the names of the files, the requests and the index, and
from the state the uidvalidity alone; a change is a rename or a request at once. It only looks at requests: those left over are the sync's to
remove. Dates are in the zone that the environment's `TZ` names (`timectl zone`), or else in UTC. On dev-3, with made-up messages of a few
hundred bytes, two runs each:

| Folder | The list is there after | Core 0 | Core 1 |
|---|---|---|---|
| 500 messages | 1.1, 1.3 s | 0.46, 0.55 s | 0.4 s |
| 2,000 messages | 2.0, 2.1 s | 0.98, 1.06 s | 0.7 s |

That is with the program's start, about 0.8 s of it, so step 2's limit for the list alone holds. The next message is there after
0.06 to 0.09 s.

**Sync, folders and moves in the reader (`apps/mail/{account,folders}.c`):** `$` syncs the open folder and no other. The list stays on
screen, with the progress in the bottom row once a second at most, as each frame is work for core 0; `q` stops the sync where that loses
nothing. The cursor stays with its message when new mail comes in above it. Each sync also saves the server's list of folders in
`server-folders`, the firmware's format. From it `c` opens a folder and `s` moves the message to one: a request, which the next sync of
the folder it is in carries out and `u` takes back. INBOX is always written so here, however the server writes it, as requests are
found by the folder's name. The folders' counts are read one after another while the list of them shows. The reader's folder and the sync are in
memory together, 1 MB with the program, so the 1.4 MB it asks for are enough. A text longer than what is left of it is shown without its
end, and the pager says so. With 2,000 messages on dev-4 (2026-12-29, two
runs) it is as fast as when all summaries always were in memory: the list in 1.5 s against 1.4 s, a limit by the subject 0.22 and 0.23 s against 0.24 and
0.26 s; read from the card for each limit, that took 0.75 s.

*Cron* starts it: `cron add every 15m -- native bin/mail sync work`.

**Fuzzers:** `fuzz_mail_app_state` (the state's file and the requests) and `fuzz_mail_app_sync` (the sync against a hostile server). *A limit they
showed:* if a server announces a size that is far too small, only the message's header is kept; if the state is lost after that, the sync takes that
file for the whole message.

**Tags and the limit in the reader:** `t T ;` and `l` as in the firmware's (mail-reader-2.md §4, §6), with its code for the limit's words
(`apps/mail/proto/limit.c`). `;` with `d u s N F` changes the tagged messages one after another, each as the key alone does, so there is nothing
to finish afterwards if it is stopped (`q`) or the card goes: those that are done are done. Both are kept by UID, and go with a change of folder.
One with two files is left for a sync and the others are done. On dev-3, in a folder of 2,000: a limit by the subject 0.4 s; the 139 it showed
deleted, undeleted, flagged and unflagged in 2.1 to 2.5 s each.

**Sending (`apps/mail/{conn,send}.c`, 2026-12-28):** `mail send <account> <draft>` shows everything that goes out, asks for `yes`, and sends
it, with the firmware's code for the draft, the message, SMTP and STARTTLS (email-send.md §3 to §5, email.md §10), over TLS from the start or after STARTTLS. Other than there:

- **The message stays in memory** from the question to its last byte, up to 0.7 MB with the draft (a longer one is refused and kept). So what goes out is what was shown, and
  no hash and no file in between are needed. `_out` only has a message that was sent and whose copy isn't in the server's Sent yet.
- **The password** goes as with IMAP: `smtp.c` asks a hook to send it (`smtp_start_login()`), and core 0 does. The secret needs both servers.
- **STARTTLS:** the program reads 4 KB ahead, so it looks itself whether anything came behind the server's agreement. Core 0 only knows
  of what it hasn't been asked for yet.
- **The settings** got `smtp`, `smtp-security`, `from` and `sent` (`settings.h`). Without `smtp` an account only reads.
- **Ctrl-C** ends the program at once, and Ctrl-\ even if it hangs. The draft's mark ("may have been sent") is on the card before the message goes, so it stays then.
  Once the server has the message, the files are settled before anything else is waited for.
- **If the card can't keep the copy** for Sent, the draft stays until the server has it.
- **The draft is read once more after the yes** and has to be what was shown. With `send.lock` (§6) two programs can't send it twice. The
  firmware's own `mail send` knows neither, so the two shouldn't send for one account at the same moment while both exist.

*Not run against a real server yet.*

**Writing in the reader (`apps/mail/{drafts,compose,render}.c`, 2026-12-28):** `m` lists the drafts with a new message first (with no draft it
begins one), and `r g f` reply, reply to everyone and pass on, from the list and from a message. Each makes a draft and opens `sdk/view`'s editor on
it. When the editor closes the message is made, and the bottom row asks `y e l d`: send, edit, later, discard. `mail drafts <account>` lists them
for a script.

- **Saved as it is typed:** a second after the last key, and every ten while keys come. Ctrl-C saves once more; Ctrl-\ and a lost
  board lose that much at most.
  Ctrl-Q saves too. If the card takes nothing more the editor says so, leaving without the last changes takes a second Ctrl-Q, and then
  nothing is asked: the older text isn't what the person wrote.
- **Another program that writes the draft meanwhile** is noticed by the file's size and time. The editor then saves only on Ctrl-S, and
  nothing is asked about a text that it didn't show.
- **The question** begins with "MAYBE SENT ALREADY" for a draft with that mark, and discarding asks once more. If something is amiss after a
  message went, such as its copy, a page of its own says so.
- **A draft made by a key and left without a change** is removed again.
- **Replies** are the firmware's: `mail/reply.c` for the head and the quote, and the same `.re` beside the draft with the message it answers. Once
  the server has the reply, that message's file gets its `R`, under whatever other flags it has by then, and the next sync tells the server. A draft
  that was changed to answer another message, or none, marks nothing.
- **Passing on** (`f`, new) takes the message's fields and its text, at most 96 KB, and no attachments: the note in the editor says so.

**The Pico 2 W's mail is gone (2026-12-27):** the option's default is off for that board, whose attack surface shrank
with it, and its Release image by 218 KB (2,489 to 2,272 KB; 3.9 KB of static RAM).
(`irc` left the firmware on 2026-12-29, #1886, and its saved password's use of the key with it.) **`irc` kept its password without mail too**, although the key is mail's: the key's code
(`mailkey.c`) is in every image with a card, for the users' SSH keys as well. In step 8 it left `src/mail` for `src/core`,
its derivation unchanged, or what was sealed would no longer open.

On the Plus 2 W the attack surface shrinks at step 8, not before. Each step is useful or harmless by itself, and
board runs are asked for as [testing.md](../testing.md) has it.

## 11. Decided by the user, 2026-12-27

1. **The Maildir's rules** (§4, §5): outside changes of flags and `T` reach the server, a missing file never does, a
   delete for good is confirmed by the person, and there is no limit on deletes, only a report of how many.
2. **The Pico 2 W** loses mail altogether.
3. **`mailfilter`** is deprecated; rules become a later feature of the program.
4. **Root's mail:** none, mail is for ordinary users. *Lost:* root can no longer read or sync a user's account as
   `<user>/<name>`, as it can now.
5. **While the reader is open, core 1 is taken**, and a scheduled sync is skipped: good enough for now.
6. **`mail -r`**, a reader that can't send: not now.

## 12. Not verified

- **How long a listing takes.** `ls` of 1,000 files took 1.2 s and of 1,500 files 3.5 s on dev-3 (ext4.md
  §9.5), most of it for the inodes, which a program's `readdir` doesn't read. A pattern in a directory of
  1,000, which doesn't either, took 0.16 s with the reading of 10 files. So 2,000 names may take well under a
  second; a program gets 32 of them a call.
- **That the compiler builds `src/mail` correctly.** It has built itself and the C library.
- **The program's size and speed**, from PSRAM through a cache that both cores share.
- **How much core 0 saves.** In one measured sync of 27 s, 3.3 s were in `tls_read()`, which stays (email-sync.md §5).
- **Other Maildir programs** on this store. The names are Maildir's; nobody has tried one against §4.
