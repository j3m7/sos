# mailfilter: design, and what it needs from SOS

## What SOS has (main d4aec913, 2026-12-24)

- A script runs as the user who started it, and that user's mail is plain files they own, in
  `/var/mail/<uid>/<account>/cur`. So a script can already read headers and bodies.
- A move is not a file operation: it is a record in the folder's sync state, which the next
  `mail sync` pushes as an IMAP move. A script that renamed files would be undone by the sync.
- `mail move` makes that record, but a script can't run commands, and the command logs in to the
  server for every message.
- `mail_many_start()` (src/mail/change.h), made for the reader's `;s`, records a move of many
  messages by UID with one save and no login.

So the one thing missing is a way for a script to ask for that.

## `sos.mail` (built: sos #1645)

| Call | |
|---|---|
| `sos.mail.messages(account [, folder])` | an iterator over the stored messages: `{uid=, uidvalidity=, path=, size=, seen=, flagged=, answered=}`. Not deleted or moved ones. Raises an error, as `sos.dir` does, when it can't list |
| `sos.mail.move(account, folder, uidvalidity, uids, to)` | up to 500 messages: `{moved=, gone=, passed=}`, or `nil` and why |

How `move` works on core 0:
- the account is the script's user's own; a script root starts is "nobody" and has none;
- `to` must be in the folder list the last sync saved, and not be `folder` itself;
- it takes the mail lock, or answers "busy", and is refused if `uidvalidity` is no longer the folder's;
- the UIDs fit one 4 KB request. Core 0 copies and checks them, then does a file a pass, as the
  reader does, and answers at the end. A stop or a power cut leaves what
  `;s` leaves: all the messages moved or none, and files the next sync tidies.

## Decided (the user, 2026-12-24)

1. **Consent.** A script already has its user's rights over their mail files, sync state included,
   and may make web requests. `move` therefore gives a hostile script nothing new.
   So no extra permission here, and "may this script read mail" stays with the script
   security model (sos #415).
2. **Actions.** Moves only, to start. Marking read, flagging and deleting (to Trash) are small
   additions on the same call. Never a permanent delete, and never sending.
3. **Creating folders.** SOS has no IMAP CREATE, and gets none for this: make folders in another
   mail program.

## Where the code goes (agreed with the MicroPython session, 2026-12-24)

So that Python can use the same requests; names may still change with the second part of the split.
- `LR_MAIL_LIST` and `LR_MAIL_MOVE` beside the other requests (`src/script/script_bridge.h`).
- Core 0: `src/script/script_mail.c`, modelled on `script_net.c`, with `tests/test_script_mail.c`; nothing
  of Lua's in it. `script_host.c` gets only the calls, `script_mail_drop()` at a script's end included.
- **A script stopped during a move:** before the state is saved nothing has changed. After it the move
  stands; core 0 lets go of the lock at once, and the next sync removes the files still there. This is
  what Ctrl-C does to the reader's `;s`.
- **The UIDs are copied out of the payload before they are checked:** core 1 can write it at any time.
- **Whose mail:** from the script's uid, never the shell's.
- **A page of messages** goes on from a UID, not a count, so changes between pages skip none. Its
  records are `lua_info.h`'s lists of named fields, as a Wi-Fi scan's are.

## Size and order

One pull request in sos: the request in src/lua, a small `src/mail` part shared with the reader,
host tests, the mailbox fuzzer extended, docs/lua.md and man/lua.txt; then one board run with the
test account. The merge sequencer wants it after the split of src/lua.

## The program

`rules.lua` and `headers.lua` are pure; `mailfilter.lua` does the rest.

- **Any size of folder in a small memory:** `sos.mail.messages` and the record both rise by UID and are
  gone through side by side. At most 500 moves wait in memory.
- **Looked at once:** `~/.mailfilter-<account>` has the UIDVALIDITY and the folder, then the UIDs left
  there. It is a list and not a highest UID, because a sync stopped halfway brings the older messages later.
  A run writes its own `.mailfilter-<account>.<random>` and renames it at the end, so two runs at once
  can't mix theirs; one left by a stopped run goes after a day.
- **Not remembered:** a message whose move failed, one that couldn't be read, and anything in a preview.
- **A message moved back to the INBOX** has a new UID, so the rules take it again. A `keep` rule
  is the way out.
- **A header over 16 KB** isn't judged: the field that would have kept the message may be in the rest.
- **Written by strangers:** what is printed of a message has no control characters, and the parser's
  time grows with a header's length only. One that needs too much memory is left alone, so it can't
  stop the messages after it. Encoded words are decoded from UTF-8 and Latin-1 only.
