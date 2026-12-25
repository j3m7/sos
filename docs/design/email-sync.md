# Email phase 2: IMAP client, Maildir sync and accounts (design note)

> **Since [users.md](users.md) step 5:** "console only" in this note means *root's*: the
> serial console, or an SSH login as root. Only the six things of users.md §8.2 (`setup`,
> `config reset`, `passwd`, `rootsecret forget` and `burn`, `poweroff --halt`) are the serial
> console's alone. Where this note gives a reason that needed the console ("SSH can't
> ..."), read it for an ordinary user's SSH session.

Status (2026-11-30): **implemented**; #374 closed. Phase 2 merged and board-tested on dev-1:
2a #400 (0a5b3c1) and #407 (1ba11b5), 2b #419 (bdde377), 2c #427 (3145fdc) and #436 (2d44771),
2d #441 (32ef63c) and #444 (b5e519a), card guard #449 (25176e5), batched UID FETCH #450
(0f0ab9e). Design reviewed by Reviewer (and §2 by Config Store); the user decided P1-P8 (§8): all
as recommended, except P8 (INBOX and Sent). Later, only if asked: a periodic check, compacting
the move-targets file, parallel connections. Builds on docs/design/email.md (§9 Maildir on the card), phase 0's
measurements (#342, #357) and phase 1's parser (`src/mail/`, #375, #379).

Phase 2 makes the board read mail: it adds accounts, keeps a capped copy of each folder on the
card in Maildir++, and lets you list and read it offline. MIME decoding is phase 3; sending is
phase 4.

## 1. What phase 0 and phase 1 settled

- IMAP over implicit TLS works from the board (seven providers; Gmail needs GTS Root R4, #349).
  A connection peaks at 17-28 KB of wolfSSL heap; free heap stayed above 338 KB.
- FatFs directory operations cost time in proportion to the folder (1.1 ms per directory
  sector on dev-1). At 500 messages a rename into `cur/` takes 182 ms and a flag rename 353 ms. A
  rename in a ~24,000-message folder would pass the 8 s watchdog. So the copy is **capped per
  folder**, and **flags don't live in file names**. *Since ext4 (#1230):* a rename is 50 to 90
  ms whatever the folder's size (ext4.md E5), and the names carry the current flags (P2).
- The parser hands everything on as raw server data: names, subjects and file names are
  filtered for the terminal and checked with `path_name_check()` before use (imap.h).

## 2. Accounts: where they are kept (P4)

An account is a name (≤16 bytes, `[a-z0-9-]`), the IMAP host and port, the user name, the From
address, the per-folder cap, and the app password (≤128 bytes, no NUL). Only the password is
secret, but the host matters as much: whoever can change it can send the board, and its app
password, to their own server. Account setup is console-only (D2). Two places were weighed
(the user asked for the card to be considered as well as Config Store's TLV plan):

| | **A. The sealed config record** (repeated TLV tag, #351) | **B. A file per account on the card, password sealed** |
|---|---|---|
| Where | `config_tlv_fields[]`, sealed with the config; settings in the same entry or a card file | `/var/conf/mail/<name>`: settings in clear, password sealed (below) |
| Room | 4 accounts at most, with host and user on the card: 4 × (name + password) = 596 B brings stage 3's worst-case payload to 3970 of 4032 B (62 B left); with host and user too, 4 accounts would not fit | No limit worth stating; one small file each |
| Compatibility | A new tag, no schema bump and no new image floor: stage 2+ firmware carries fields it doesn't know (sealed, up to 1 KB, written back). Bounded by the slot and carry[] sizes | Nothing in the config record changes |
| Host swap | Settings on the card must then be console-only anyway | The password's seal covers the host, port and user name (below): a changed file doesn't open; and the directory is console-only |
| `config reset` | Erases the passwords | The seal key depends on the owner secret, which `config reset` erases: the passwords can't be opened any more (the files are deleted at the next `mail` command) |
| Card moved to another board | The accounts stay with the board | The passwords don't open there: other root secret, other owner secret |
| Card absent | Passwords present, mail absent: nothing to do anyway | Accounts absent with the mail: `mail` says "no card" |
| Plain (unencrypted) card | n/a | The password is still sealed by the board, unreadable with the card key or on a PC; the mail itself is readable by whoever holds the card (`mail add` warns) |
| An old copy put back | Flash slots could be rewritten by someone with the board (the guard and sealing limit it) | Someone with the card can restore an older file: it brings back the old host with the old password it was sealed for, nothing mixed; an app password changed since is revoked at the provider anyway |
| Code | TLV kind, encode/decode, validity, repair, worst case, helpers (Config Store's list) | A key purpose, a small sealed-field format, the protected path, file parsing |

**Recommended: B, the card.** Email already depends on the card, so keeping its accounts there
costs no availability; it leaves the config record and its compatibility rules alone, lifts the
4-account cap, and with the seal below it is as safe as the record on every point above, plus
one the record doesn't have: a tampered account file can't redirect the password.

**The seal (B):**
- **Key:** a new key provider purpose, `KEYPROV_MAIL_SEAL_BASE` ("SOS v1 mail secret seal"), added
  last before the `KEYPROV_PURPOSES` sentinel. Its label is part of the stored format and never
  changes once anything is sealed under it. It is derived at boot before `keyprov_lock()` and kept
  in RAM, as `hostkey.c` and `cardkey.c` do. The account key is
  HKDF-SHA256(ikm = that base, salt = the **owner secret**, info = "SOS v1 mail account key"): the
  same idea as the card's wrap key, but its own construction (not `sdcrypt_wrap_key()`), so the
  two can never coincide (their bases already differ by purpose). The key is the same for every
  account of a board (the info is constant); what ties a password to its account is the
  associated data below, and the random 96-bit nonces keep the seals apart.
- **The owner secret first:** sealing refuses while the owner secret isn't stored (after #372, as
  `cardkey` does: "a stored owner secret is required"); otherwise a refused configuration save
  could leave passwords sealed under a key that is gone at the next boot. `mail add` then says to
  save the configuration first. Phase 2a depends on #372. `config reset` destroys the owner
  secret, which makes every sealed password unopenable (the same erasure the config record gives),
  and the key differs on every board.
- **Field:** the password sealed with AES-256-GCM through the existing sealer (`core/seal.c`).
  Its associated data is the file format's version, the account name, host, port and user name:
  change any of them in the file, or swap two accounts' secrets, and the password no longer
  opens, so it can never be sent to a host it wasn't set for. `from` and `cap` are deliberately
  not bound: changing them can't send the password anywhere.
- **Path:** `/var/conf/mail/<uid>/` (per user since permissions.md §9), under `/var/conf`, which `path_is_protected()` covers with
  everything in it (docs/design/fs-layout.md §3): readable from SSH and SFTP, changed only on
  the console. The mail itself is in `/var/mail`, which stays writable (syncing from SSH writes
  there). The protected names (`var`, `conf`) are valid 8.3 names on purpose: FatFs gives a long
  name that isn't 8.3 (such as `.accounts`) a short alias (`~1.ACC`), opens a path by either
  name, and `path_is_protected()` compares names, so on FAT32 the alias would reach the
  directory past the check (#400 review). An 8.3 name has no alias; `test_path_fatfs` checks
  every name FatFs keeps for it on a real FAT32 image. Names below `/var/conf` may be long: the
  rule covers everything under it. (Since exfat-only.md, SOS mounts exFAT only: there are no
  aliases, and `test_path_fatfs` checks the exFAT spellings instead.)
- **File:** short `key=value` lines, the first `v=1` (the format's version: this file has its own,
  #351's machinery doesn't cover it), then `host=`, `port=`, `user=`, `from=`, `cap=` and `secret=`;
  parsed strictly. `secret=` is the hex of seal.c's blob: nonce (12 bytes, random per seal),
  ciphertext, tag (16 bytes), so the parser checks its length before opening it.
- **The bytes bound:** the associated data is exactly the stored lines
  `v=1\nname=<name>\nhost=<host>\nport=<port>\nuser=<user>\n`, the bytes as written and parsed
  (no case folding, no trimming; the port in the file's own digits), so nothing can differ between
  what was bound and what is used ("IMAP.example.com", a trailing space, "0993"). `mail add` writes
  the file to `<name>.new`, closes it and renames it into place, so a reset leaves no file or the
  whole one, never half. A later change (`mail sent`) is staged and replaces it (`stage_commit()`):
  the old file or the new one. A file that doesn't parse or doesn't open is reported by
  `mail accounts` and not used.

**Commands** (`mail add <name>` on the console): asks for the host (filled in from the address's
domain for the known providers), the user name, the From address and the app password (a hidden
question); checks the login once before saving, so it needs the network up (if the login fails,
nothing is saved and it says why), and says where the password is kept ("sealed on
the card for this board; `config reset` makes it unusable"), with a warning on a plain card that
the mail itself won't be encrypted. `mail accounts` lists them (never the password; a line for one
that doesn't open). `mail remove <name>` deletes the file, and asks whether to delete the
account's mail too.

## 3. The client

A state machine over `tls_conn_t` (like `net/http.c`), one connection per command: connect,
greeting, `CAPABILITY` (again after login when the code was cut), `AUTHENTICATE PLAIN` (SASL-IR),
the work, `LOGOUT`. Commands are built with `imap_cmd_*` (synchronizing literals wait for `+`),
and responses read with `imap_feed()`. A `TLS_USER` slot is held while it runs. Ctrl-C closes the
connection and keeps everything already stored. Every step is bounded: the 8 s watchdog never sees
a blocking call. Heap, as built in 2c: the session (parser and buffers, about 5 KB); the sync's
own block, sized by the cap: 44 bytes a message (its record, the server's listing, the state
file's bytes) plus about 7 KB (a 4 KB write buffer among it, #433), so about 29 KB at the
default cap of 500 and about 93 KB at the 2000 maximum; the LIST table (about 30 KB) and the
targets' choice (3 KB) only while the folders are chosen, freed before the sync's own block is
taken (#1374); its work state (13 KB); and the TLS connection (17-28 KB at its peak in phase 0).
A sync **doesn't take the big-job slot** (#320): that slot is for jobs
whose heap swings by tens of KB, and a first sync takes minutes, which would keep `fetch`, `gzip`
and `tar` waiting in every shell. Instead it checks, before starting, that its blocks plus
`TLS_HEAP_NEEDED`, 32 KB more for everything else and what the file system may still take
(#1372) are free, and that its largest block fits in one free piece (#1369), and refuses with a
message otherwise: 142 KB at a cap up to about 600 and 203 KB at 2000, before the file system's
part. Its blocks are `HEAP_BULK` on a board with PSRAM (psram.md §5, #1161, #1166): they go to the
pool while its largest free block holds them all, and the check then asks SRAM only for the
connection, the 32 KB and the file system's small blocks; on a Pico 2 W they are SRAM's.

The sync's own block comes after LIST, so it can be refused late, when other work took the memory
or left it in pieces since the check. That is before any folder is opened, downloaded to or pushed:
the sync ends with the same message and its figures. What it may have changed by then is the card's
only: replies' kept `\Answered` marks (email-send.md §5.3) are applied before the login, and wait in
their folders' pending changes for the next sync's push.

## 4. Maildir++ on the card

```
/var/conf/mail/<uid>/<name>                 settings and sealed password (root changes, §2)
/var/mail/<uid>/<name>/{tmp,new,cur}/       INBOX
/var/mail/<uid>/<name>/.<folder>/{tmp,new,cur}/   other folders (Maildir++)
/var/mail/<uid>/_state/<name>/<folder>.state      the sync state of each folder (§5)
/var/mail/<uid>/_state/<name>/server-folders      the server's folders at the last sync
                                                  (mail-reader-2.md §2)
```

Since permissions.md §9 (step 6) mail is per user: `<uid>` is the account's owner (0 is root),
`/var/mail/<uid>` is that user's own 0700 directory, and every file of an account is made and
changed with its owner's credential (`src/mail/mailpath.c` is the one place that builds the
paths). The account file is version 3, its sealed password bound to the owner too.

The sync state is kept outside the Maildir tree, so a server folder named `sos` can't clash with
it and PC Maildir readers don't list it as a folder. `_state` can't be an account name
(`[a-z0-9-]`). The layout is docs/design/fs-layout.md §2.

- **Folder names:** INBOX is the Maildir itself, and its children keep it as their first level
  (`.INBOX.Sub`, apart from a top-level `Sub`; Dovecot's default would use `.Sub`). Otherwise
  the server's name decoded from modified UTF-7 (phase 1), the delimiter it
  reports becomes `.`, and `%` itself, `.` inside a name, `/` and controls become `%XX`: what
  Maildir++ and a path need, and no more. Escaping `%` makes the mapping reversible:
  `a%2Eb` and `a.b` on the server stay two names on the card. Each piece goes through
  `path_remote_name_check()`, so a server name like `..`
  or `../conf` can't leave the account's Maildir. Names are their bytes (ext4 phase 4, step 7,
  #1409), so `Work` and `work` are two directories; a name too long for the card (255 bytes)
  isn't synced, and `mail folders` says why. *Before #1230* the bytes FAT refused
  (`\ : * ? " < > |`) and a space at either end of a level were escaped too: `x:y` was
  `.x%3Ay` and is `.x:y` now.
- **Message files:** written to `tmp/` while they download (synced once a second, as `fetch`
  does), then moved to `cur/`. Name: `<uid>.<uidvalidity>.sos` plus Maildir's info part,
  `:2,<flags>` (`12.1700000000.sos:2,FS`); the UID makes a file findable without scanning. The
  flags are the message's current ones, and a flag change renames the file (P2, §6a). *Before
  #1230* the separator was `;` (FAT refused `:`) and the name kept the flags of the download.
- **Mail stored before #1230** isn't converted. Its state files begin `SOSMST1`, where today's
  begin `SOSMST2` (src/mail/state.h). Every command that names an account whose INBOX state
  (or, without one, whose first state file) is such a file is refused before anything is read,
  changed or sent and before any connection, with the two directories to remove
  (`mail_old_store()`, asked by `mail_ref_resolve()` and by `sos.mail`'s lookup: one open and
  one read a command). With no state file at all, the first entries of the INBOX's `cur/` say it
  (32 at most, up to the first name of SOS's): `;2,` files whose state directory was removed are
  still an older SOS's mail, and a sync would fetch every message again beside files nothing
  removes. An account never synced pays one stat for that. After the two directories are
  removed, a sync fetches the mail again. Local changes not yet sent are in the state, so they
  go with it: `mail sync` before the update sends them.
- **A single folder** in the old form, in a store that is otherwise today's (put together by
  hand), fails alone. The sync loads the state first; with none (or a broken one) it reads
  `cur/` up to the first name of SOS's, an entry a step. An old state or an old name fails the
  folder before its directories are made, `tmp/` is emptied or the server is asked to open it;
  it is never started again as a broken state is. A `:2,` name there is a first sync cut before
  its first save, and goes on. For a folder whose state is old, `mail list`, `change.c` and
  `sos.mail` refuse with the same words (`MAIL_OLD_STATE`), not with "sync it again", and the
  reader with a shorter line of its own. A folder with old files and no state is, to them, a
  folder that hasn't been synced, and they say so: they look at no directory, and the `mail
  sync` they name is what refuses it. A folder the sync refuses ends that `mail sync`, as any
  failed folder does: the folders after it aren't tried.
- **The look at `cur/` has no limit of its own.** It reads an entry a step until the first name
  of SOS's, and looks at neither the sync's time limit nor its stop flag: with very many files
  of other programs in a `cur/` that has no state, a scheduled sync runs past its limit by that
  walk. A Ctrl-C ends it at once all the same (the job's end shuts the directory).
- **A state of any other form** (a file that begins `SOSMST` and is neither `SOSMST2` nor
  `SOSMST1`: a later SOS's, most likely) is refused the same way, at the account and at the
  folder, with words that name nothing to remove (`MAIL_OTHER_STATE`): starting such a folder
  again would write this form over it and drop the changes it holds. A file that begins no
  `SOSMST`, or is shorter than the eight bytes of the magic, is a broken state as before: the
  sync starts the folder again and says so, keeping the files it finds.
- **Names of SOS's form in a store are SOS's.** A standard Maildir file from a host called
  `sos` (`1700000000.4242.sos:2,S`) has the same form: copied into `cur/`, it is taken for a
  message of ours with no record, and a complete sync removes it. Other files belong elsewhere;
  names of any other form in `cur/` are left alone.
- **Size:** a message over the per-message cap (P5) is stored as its header only, marked in the
  state. `mail read` says so and shows its decoded header (phase 3, email-mime.md D4); fetching
  its parts from the server comes later, with the session code.

## 5. Sync

The state file per folder holds UIDVALIDITY, the highest UID seen, MODSEQ when the server has
CONDSTORE, and one 16-byte record per kept message: UID (4), size (4), flags and local flag
changes still to send (2 + 2), stored or header-only and a local delete or move pending (1), the
move's target folder index (1), spare (2). The file's name follows from the record: its flags
are the server's with the change still to send applied (`mail_rec_name_flags()`), so the file
is found without scanning the directory. src/mail/state.h has the
exact layout. Records are fixed size and sorted by UID. A sync loads the folder's table
(at most the cap), works on it, and writes it back through `files/stage.h` (staged in
`/var/tmp`, then moved into place; fs-layout.md §4), so a reset never leaves half a table.

`mail sync <account> [folder]` (any shell; a job; with no folder, what P8 says; `-a` and `-A`
for all subscribed folders wait for the default-account file and a later phase). 2c syncs
read-only (`EXAMINE`, steps 1 and 3-5); step 2 comes with 2d:

1. `SELECT` (or `EXAMINE` with nothing to send) gives EXISTS, UIDVALIDITY and UIDNEXT. A changed
   UIDVALIDITY empties the local copy: the old UIDs mean nothing any more. Local changes not yet
   pushed (flags, deletes, moves) are lost with it, so the sync says so and logs it: "INBOX was
   reset by the server; 3 local changes dropped".
2. **Push first:** local flag changes go out as `UID STORE`, and deletes as `UID MOVE` to the
   account's Trash (P3).
3. **What to keep:** the newest `cap` messages: `FETCH <seq>:* (UID FLAGS RFC822.SIZE)` (a
   sequence-number range; each answer carries the message's UID), with `<seq>` =
   `max(1, EXISTS - cap + 1)`. EXISTS is the current one: step 2's moves expunge messages, and
   the `EXPUNGE` and `EXISTS` responses they bring update it before `<seq>` is computed. On a
   24,000-message INBOX that asks about 500 messages, never all of them. The answer gives the current flags (server wins over
   local changes already pushed) and shows what was expunged. A stored message whose flags
   changed has its file renamed to them, one rename a step (§6a). A kept message the server no
   longer lists is deleted locally; one that fell below the cap is deleted locally too (P1 says
   how many stay).
4. **Download** each kept message not yet on the card, newest first, several per command (§5a):
   `UID FETCH <uid>,<uid>,... (UID BODY.PEEK[])` (or `BODY.PEEK[HEADER]` over the size cap),
   each answer streamed from `body()` into a `tmp/` file, then moved into `cur/`, its record
   added. `PEEK`: syncing doesn't mark mail read.
5. Stops cleanly at Ctrl-C, a full card (the file in `tmp/` is deleted), the per-sync byte cap
   (P7), the per-sync time limit (P9), or a dropped connection: the state written so far stays
   valid, and the next sync goes on.

The card must stay the one the sync began on. `mail sync` notes `sdcard_generation()` when it
reads the account, and the engine compares it before every step. If the card was taken out
(whether that card or another one is in now), the sync fails with "the card changed during the
sync" and writes nothing more. Its open download and directory are forgotten without a close or
an unlink, because their names could now be another card's files, and no state is saved. A
state file that is there but can't be read (anything but "no such file") fails the folder too,
because starting again would save an empty table over local changes not yet pushed. A broken
one still starts again. The local commands (`read`, `flag`, `delete`, `move`) load the state
and change it within one call, with no wait in between. After a wait (`delete`'s question,
`move`'s LIST) they load it again, so they need no generation of their own. The command's lookup
and the change (`change.c`) each load the state; the lookup's records are given back before the
change loads its own, so one copy is held at a time (#1370).

Cost at the default cap of 500 on dev-1: from phase 0's figures, about 0.25 s of card time a
message for the first sync (~2 minutes for 500, plus the download), and only new messages after
that. No call nears the watchdog: at the 2000 maximum a rename takes about 0.7 s. (FatFs's
figures. On ext4 a rename is 50 to 90 ms at any size, ext4.md E5; a sync that finds the flags
of N stored messages changed adds N of them.)

### 5a. Several messages per UID FETCH (#439)

Status: implemented (#439). After #438 a first sync spends ~90 ms of card time per message and
~600-700 ms waiting for one round trip per `UID FETCH`. Step 4 therefore asks for a **batch**:

- **What a batch is:** up to `MAIL_SYNC_BATCH` (8) messages, taken in download order (newest
  first), all of one kind: every one `BODY.PEEK[]`, or every one `BODY.PEEK[HEADER]` (over the
  size cap). A message of the other kind ends the batch and starts the next one. Each message
  goes through the same checks as now while the batch is built: one already in `cur/` under its
  name is adopted, not fetched (#438); the records' room is checked. The batch is also never
  longer than `MAIL_SYNC_SAVE_EVERY - since_save`, so the state is still saved at least every
  10 messages, as now. The command: `UID FETCH <uid>,<uid>,... (UID BODY.PEEK[])`. It's at most
  8 × 11 bytes of UIDs, far below the session buffer.
- **One open file, written in arrival order:** the answers come one after another, and each
  one's literal arrives whole before the next starts, so one `FIL` is enough. But `body()`
  knows only the sequence number, and the UID can come after the body in the same response
  (the parser reports it in `fetch()`, when the response ends). Sequence numbers don't identify
  a message safely: an expunge shifts them. So each response's body goes into a neutral file,
  `tmp/batch.part`, and is assigned when the response ends. `fetch()` only decides; it does no
  card work beyond the writes that already happen during streaming:
  - a UID that is in the batch and not yet taken, with the section asked for, its body complete,
    and within **that message's** limit: batch.part is marked "UID X, keep";
  - otherwise it's marked "discard". That covers no UID, a UID not in the batch, a second answer
    for the same UID, the wrong section, and a short body.
  - An answer the parser can't read ends with `error()` instead of `fetch()`. What of it reached
    batch.part is discarded the same way, so the next answer's `fetch()` can't take it (found by
    `fuzz_mail_sync`).

  In both cases `fetch()` also **holds the session**. The parser stops right after that response
  (`imap_feed_some()` says how many bytes it used), and the session keeps the rest of its read
  (at most 256 bytes) and reads nothing more. The sync's next step (`mail_sync_step()` called
  again) does the card work, and nothing else in that step: it closes
  batch.part, then renames it into `cur/` and adds the record (as `downloaded()` does now), or
  unlinks it. Then it releases the hold. A rename costs ~350 ms (phase 0), so this gives one
  completion per step, the same rhythm as today's one download per step. Several small answers
  in one 2 KB read never become several renames in one step. The next response couldn't use
  batch.part before then anyway. The card-generation check (#449) runs before each of these
  steps, as before every card step.
- **The server is trusted for content.** A lying server can still send message Y's body labeled
  as X, and nothing can tell. The engine's promise is only that it never misroutes what it was
  given: a body ends up in the file of the UID its own response carried, or nowhere.
- **The per-sync cap's room:** answers come in the server's order (oldest first), not newest
  first. So a batch also ends where its members' limits would add up to more than what's left of
  the per-sync cap (one message always goes). The cap then cuts a batch only when a server sends
  more than it announced, and a stopped sync keeps the newest messages, as before.
- **Limits (P5, P7), per message:** while the UID isn't known, the bytes are held to the
  largest limit in the batch (they're all the size cap for a header batch). When the UID is
  known, they're checked against that message's own limit, its announced size plus slack.
  Over either, the answer is read to its end without being written, so its UID is known, and
  only that message is skipped (#484): its file goes, its record is kept as `OVERSIZED`, the
  rest of the batch and the folder go on, and the report names its UID ("UID 15: the server
  sent 20000 bytes for a message it announced as 82; skipped, its header comes at the next
  sync"). The next sync fetches its header only, as for a message over the size cap; a header
  over its limit too is given up (`OVERSIZED` and `HEADER_ONLY` without `STORED`, never asked
  for again). Stopping the sync here instead, as the first version did, cut the same batch at
  every sync: the server answers in UID order, so the newer messages after the liar never came.
  The per-sync byte cap (P7) counts every byte as it arrives, kept or not: past it, the batch
  is cut as before. Known residual, by design: a liar whose one body is larger than what's left
  of the per-sync cap is cut before its answer ends, so its UID isn't known and it gets no
  record; its batch-mates and the later folders wait until a sync starts with enough room.
  Learning its UID earlier would mean trusting sequence numbers, which the engine refuses.
- **A message missing from the answer** (expunged meanwhile, or a server that leaves it out) gets
  no record. The sync goes on with the next batch, and the next sync asks for it again. That's
  the same as today's `UID FETCH` that brings no body.
- **Stopping a batch early:** once nothing more of a batch can be kept (a stop, the per-sync
  cap, a card error), the rest of its answers (up to 7 whole bodies) isn't
  read just to be thrown away. The session is ended at once (`mail_session_abort()`), as a
  dropped connection would end it, and what was finished is saved. Ctrl-C at the shell already
  ends the job at once (`mail_sync_save_now()`).
- **Ctrl-C, a cut, a dropped connection:** only `tmp/batch.part` is in progress, and it's
  deleted or left in `tmp/`, which step 0 empties at the next sync. Messages finished earlier in the batch are in `cur/` with
  their records. If a cut comes before the next state save, their files are adopted by name at
  the next sync (#438): a file under exactly the name the listing's flags give is taken as it
  is and not fetched again. One whose flags changed on the server meanwhile isn't found under
  that name: it is fetched again, and the reconcile pass removes the old copy. No record ever
  lacks its file.
- **Reconcile and prune** don't change: they run on records and `cur/`, not on how the files
  came.
- **Timing stats:** `dl_us` becomes per batch, summed. `downloaded` stays per message.

Expected gain: 8 messages per round trip takes the ~650 ms wait to ~80 ms per message. The board
run (`mail-test.py --sync`) gives the per-message times before and after.

Measured (#450, #456, dev-1 with Gmail): batching took the fixed cost per message from ~590 ms to
~300-430 ms. What's left is Gmail's own rate:
- **Gmail IMAP:** about 100 KB/s on one connection.
- **The same stack elsewhere:** `fetch` gets 230-240 KB/s from Cloudflare (http and https alike)
  and 161 KB/s from dl.google.com.
- **The board waits:** larger session reads (1 KB pieces, 16 KB per step, branch `mail-tput`)
  didn't help, and over half of them came back empty.

Each folder's sync logs a second line (daemon, info) next to the per-folder one, saying where the
network time went. That is the place to start the next time throughput is in question:

    mail: net t1 INBOX: 2481 KB in 27384 ms; 11022 reads (230 B avg, 3047 empty), 3341 ms in
    tls_read; 2010 steps, 13624 us apart (max 227 ms), longest step 95 ms

- **`tls_read` time:** lwIP's copy plus wolfSSL's decrypt.
- **Empty reads:** the board was faster than the data.
- **Step gaps:** the main loop's pace.
- **Longest step:** what SSH, USB and the watchdog waited for.

## 6. Reading

- `mail list <account> [folder]` (as built in 2c; `-a` and a default account wait for the
  default-account file): from the card, no network. The date, sender and subject come from the
  folder's summary index (`<folder>.idx`, #961), which sync keeps; a message without a record is
  scanned from its file (header up to its end, in 2 KB pieces, one message per job step). Newest first, numbered 1, 2, ...
  (P6): number, flags (`N` new, `F` flagged, `A` answered), date in the local time zone, sender,
  subject. Names and subjects as sent (RFC 2047 decoding is phase 3), filtered for the terminal.
- `mail read <account> <n> [folder]`: the message in the pager. Phase 2 shows the message as
  stored (quoted-printable and base64 are phase 3). From 2d it marks the message `\Seen`
  locally, pushed at the next sync (2c syncs read-only, so it doesn't yet).
- `mail delete <n>`, `mail move <n> <folder>`, `mail flag <n> [un]seen|[un]flagged`: change the
  local state, and the card file for delete and move. Sent at the next sync.
- `mail folders [-a account]`: the server's folders (LIST, with SPECIAL-USE), which are synced
  and why not, and the unread count from the last sync.

## 6a. Changes made on the board (2d)

What `mail read`, `mail flag`, `mail delete` and `mail move` change locally, how a sync pushes
it, and the order that keeps a cut harmless. The reconcile pass of #436 is the crash recovery
for renames: a file found under other flags than its record's is renamed to the record's. The
record is the truth and is never changed to match a name.

**As built** (src/mail/change.c, host-buildable with a step hook, so `test_mail_change` and
`fuzz_mail_sync` cut before every card step; `mail move` alone logs in, to check its target
against LIST). **Commands** (any shell; no network except `mail move`; refused while a `mail sync` or other mail session runs, the
board's one mail lock, so a sync never reads a state another command is changing):

- `mail read <account> <n> [folder]`: as in 2c, and marks the message `\Seen` if it wasn't (one
  flag change, below: a state save and a rename). Not for a header-only
  message: its text hasn't been read. If the change is refused (no memory, the card), the message
  is shown all the same, and `mail read: not marked seen: <why>` is on the screen when the pager
  closes.
- `mail flag <account> <n> [un]seen|[un]flagged [folder]`.
- `mail delete <account> <n> [folder]`: P3, to Trash at the next sync.
- `mail move <account> <n> <to-folder> [folder]`: to another folder at the next sync.

**The record.** `pending` (16 bits) holds a local flag change: bits 0-4 say which flags changed
(IMAP_FLAG_* positions), bits 8-12 their new values. The push sends `+FLAGS` for each changed
flag set to 1 and `-FLAGS` for each set to 0, whatever the server's flags meanwhile: the local
change is what the owner asked for. The file is named by the server's flags as last seen with
`pending` applied (`mail_rec_name_flags()`), which is also what `mail list` shows.

**Locally, in this order:**

- *Flags:* (a) set the change in `pending` and save the state; (b) rename the file to its
  flags. The state goes first because it is what the next sync pushes: after (a) the change
  stands, whatever happens to the name. A cut between the two, or a rename the card refuses,
  leaves the file under its old flags. It is still found (`mail_rec_file()` looks under the
  record's flags, then under the others), read, flagged again and deleted as before, and the
  next complete sync's reconcile pass renames it. The other order would leave a name that no
  record explains, and taking a name for a change could send the server a flag nobody set.
  Nothing is lost either way. One flag change is one staged state save and one rename (before
  #1230: two saves and one rename). A change of many messages (the reader's marks, `sos.mail`)
  saves the state once, then renames a file a step.
- *Delete:* mark the record `MAIL_REC_DELETE` and clear `MAIL_REC_STORED`, save the state, then
  delete the file. A cut after the save leaves a file whose record isn't STORED: the reconcile
  pass deletes a file whose record is DELETE or MOVE (a rule added in 2d). Never a STORED
  record without its file. `mail list` doesn't show DELETE or MOVE records; the mail
  reader does, so the index keeps their summaries until a sync has sent them.
- *Move:* the same as delete with `MAIL_REC_MOVE` and `move_to`. The message reaches the target
  folder's Maildir when that folder syncs. Nothing is copied locally: the target's UID for it is
  the server's to give.
- *Undelete* (the mail reader's `u`, `mail_change_undelete()`; no command): a DELETE or MOVE record's
  state goes back to 0 and the state is saved, one step. The delete removed the file and cleared
  `pending`, so neither comes back: `file_due()` in sync.c reads a record with no state bit as a
  message whose file is to be downloaded, and every sync path (the pruned listing, the one that
  can't be trusted, the second pass after a lost file) does so, its flags the server's, and
  pushes nothing for it. A message that has dropped out of the newest `cap` is pruned instead,
  and one already pushed to Trash has no record: "no such message here". Also takes back a
  confirmed permanent delete not yet pushed (the push expunges only DELETE|PERMANENT records). A
  cut before the save leaves the delete as it was. A change that names the folder's UIDVALIDITY
  (`mail_change_t.uidvalidity`: a delete, move, undelete or flag chosen from a list shown earlier)
  is refused with "the folder was reset since" when another sync has reset the folder meanwhile.

**Server flags and the file's name.** The listing updates a record's `flags` to the server's,
and a stored message whose name no longer says them is renamed there and then, one rename a
step (ext4.md §4.6 rule 5: no step holds the card for long), before the state is saved. A
stop (Ctrl-C) and the sync's time limit are honoured before each rename, as before each
download. The renames count towards the periodic save like downloads do, and a sync that
stops or fails with renames not yet saved saves the state as it ends (while the card is the one
it started on; after a failure from `mail_sync_step()`'s own frame, not from under the step
that failed), so only a power cut leaves a record that names another file than the card has.
The two can't be made one write, and don't need to be: a cut after some renames leaves files
that a state from before doesn't name, the next sync's listing gives the same flags again, and
its reconcile pass renames whatever is still under other flags. A file that is there twice (a copy
made by hand) keeps the one under its record's name, as before. So a name is right after
every complete sync, and between a cut and the next one it is the old name or the new, never
neither. The cost is one rename (50 to 90 ms on ext4) for each stored message whose flags
changed on the server since the last sync; before #1230 the listing cost the card nothing and
the names went stale. A sync whose listing can't be trusted still renames, and removes
nothing. A file renamed from outside (a Maildir client over the card, SFTP) is not a flag
change: the next complete sync renames it back.

**The folder index for `move_to`:** a record has one byte for the target. Targets are kept in
`<state dir>/<account>/folders`: one server folder name per line (as LIST gave it, modified
UTF-7), in order of first use, at most 255. A move appends its target if new (a staged write)
before the record is saved. The directory is writable from any shell, so the file is parsed
strictly: each line at most `IMAP_TOKEN_MAX` bytes, no CR, NUL or control byte in it, at most 255
lines, and a file that breaks any of that means no move is pushed this sync (reported), never a
guess. Lines are never removed (a record may point at any of them), and a sync doesn't remove them
either: once 255 targets are used (or the file is full), `mail move` refuses a new target and
only folders already moved to work (#563, F051). Compacting the file once nothing points at a line
is left for later: it needs every folder's state.

**Folder names on the wire.** Neither the target the owner types nor a line of the folders file
reaches the server as typed: `mail move` accepts a target only as an exact match of a name in
the account's current LIST (fetched for it, as `mail folders` does), and the push sends a name
only if it is still in that sync's LIST, through `imap_cmd_string()` (a quoted string with `\`
and `"` escaped, or a literal). Names with CR, LF or NUL are refused outright. Tests cover
quotes, backslashes and CRLF in names.

**At sync** (step 2, before the listing; `SELECT` instead of `EXAMINE` when the folder has
anything pending):

1. Flags: `UID STORE <uids> +FLAGS (...)` / `-FLAGS (...)`, one command per distinct change, the
   UID set cut to at most 1000 characters a command (Gmail drops lines past about 8 KB) and
   looped. On OK the changes are cleared and the flags updated; a NO leaves them for the next
   sync, reported.
2. Deletes: `UID MOVE <uids> <Trash>`, Trash being the folder LIST marks `\Trash` (SPECIAL-USE),
   else one named `Trash` or `[Gmail]/Trash`. With no MOVE capability: `UID COPY`, then `UID
   STORE +FLAGS (\Deleted)`, then `UID EXPUNGE` (UIDPLUS). Without UIDPLUS, the messages are
   flagged `\Deleted` and left for the server or another client to expunge: a plain `EXPUNGE`
   would also remove what other clients flagged, so it is never sent. With no Trash folder,
   deletes stay pending and the sync says so. On success the records are removed. A cut between
   `UID COPY` and `UID EXPUNGE` copies again at the next sync: a duplicate in Trash, accepted
   (MOVE servers, Gmail among them, don't have the gap).
3. Moves: `UID MOVE <uids> <target>` per target, the same fallbacks and chunking. A target no
   longer in LIST leaves its moves pending, reported.
4. The `EXPUNGE` and `EXISTS` answers update EXISTS, then the listing (step 3 of §5) as in 2c.
   The listing's unreliable-EXPUNGE rule of #436 counts only expunges that arrive during the
   listing itself, not these.

A record whose UID the listing no longer shows is dropped, with its pending changes: the
message went away on the server, and the server wins. A UIDVALIDITY reset drops every pending
change too (the UIDs mean nothing any more), and the sync says how many: "INBOX was reset by the
server; 3 local changes dropped" (§5 step 1).

**Review additions (#441).** The push expunges only records carrying `MAIL_REC_PERMANENT`, set
when the owner answered "y" to the question, and only in a folder this sync's LIST marks as Trash:
a delete in Trash that asked nothing (the folder wasn't known as Trash yet) is dropped and the
message comes back with the listing, to be deleted again with the question; a confirmed one in a
folder that isn't Trash is moved to Trash like any delete. The question remembers the message by
UID and UIDVALIDITY (one slot per shell), never its number, and the answer deletes nothing if
either changed. `mail move` refuses the folder the message is in. A UID set is cut to what the
command's buffer leaves after the target's escaped name. The state is saved after every chunk
the server took. Without UIDPLUS a Trash delete is reported as flagged `\Deleted`, not expunged.
A message another client flagged `\Deleted` isn't kept: the listing drops it and reconcile
removes its file. Follow-up (#441's fuzzing): a delete is permanent only in the folder LIST
marks `\Trash`; in a Trash known only by name, deletes made there can't go anywhere and are
dropped (the message comes back), as is a move whose target is its own folder. No COPY is
remembered: a `UID STORE \Deleted` refused after a `UID COPY` copies again at the next sync,
the same accepted duplicate as a cut between them. The choice of Trash and targets from LIST is
`mail_folder_pick()` (pure, fuzzed over packed names).

**Decision D-2d-1 (the user's, 2026-11-29): a delete in the Trash folder itself is permanent.**
Moving Trash to Trash means nothing, so there `mail delete` first asks "Delete permanently?
[y/N]" (it can't be undone), and the push sends `UID STORE <uids> +FLAGS (\Deleted)` then `UID
EXPUNGE <uids>`: exactly those messages, and only with UIDPLUS. Without UIDPLUS they are left
flagged `\Deleted`, with a message saying so; a plain `EXPUNGE` is never sent. The sync reports
"permanently deleted N". (Recommended was a refusal; the user chose this.)

## 7. Security (additions to email.md §6)

- `/var/conf/mail/` is console-only to change, and the app password is sealed for this board and
  owner, bound to its host and user (§2).
- Server names reach the card only through §4's mapping and `path_name_check()`; message files
  are named by the board (UIDs), never by the server.
- Everything shown (lists, headers, bodies) goes through the terminal filter: the pager's cell
  rules, `term_out()` for shell output.
- The client never follows a referral or a redirect to another host; the login happens only after
  the certificate and host-name check.
- The app password is never logged and never shown (`mail accounts` lists the account without
  it); after it is unsealed for a login it is wiped from RAM as soon as the AUTHENTICATE line is
  sent, as phase 0's `imaptest` did.

## 8. Decisions (the user's, 2026-11-29)

- **P1 Cap:** the newest **500** messages per folder by default, settable per account up to
  **2000**.
- **P2 Flags in file names:** the flags a message had at download are in its name, which is never
  renamed after; `.state` is the truth. *Changed with ext4 (#1230, decision 25 of ext4.md):*
  the name is Maildir's own, `:2,<flags>`, with the message's current flags, and a flag change
  renames the file (§6a). `.state` is still the truth: it is saved first, and a name that
  differs is renamed to it.
- **P3 Delete:** move to the account's Trash (SPECIAL-USE `\Trash`).
- **P4 Where accounts are kept:** a file per account on the card in a console-only
  `/var/conf/mail/`, the password sealed for this board and owner and bound to the host and user
  (§2, B). Phase 2a depends on #372.
- **P5 Size cap:** messages over **1 MB** are stored as their header only until phase 3.
- **P6 Numbering:** 1 = the newest in the folder, recomputed each time.
- **P7 Bytes per sync:** at most **50 MB** downloaded by one `mail sync`.
- **P8 `mail sync` with no folder:** **INBOX and Sent** (the Sent folder found by SPECIAL-USE
  `\Sent`, else a folder named Sent); `-A` for all subscribed folders.
- **P9 Time per sync:** a `mail sync` downloads for at most **15 minutes** from its start
  (`MAIL_SYNC_TIME_LIMIT_MS`, on the boot clock, so setting the time changes nothing). A download
  holds the files layer (#849), so `sd unmount` waits for it; the session's progress floor (1 KB
  in 2 minutes) alone would let a server that trickles just above it keep the hold for days.
  Past the limit, a batch out is cut (the message under way dropped with `tmp/batch.part`, the
  finished ones saved, the connection ended), no further batch is sent, no further folder
  starts, and the folders say "the sync's time limit was reached; the next sync goes on"; one
  log line (daemon, notice) says it too. The next sync downloads only what has no record yet.
  The other phases end by the limit as well: past it no further change is pushed (it stays
  pending), and a command out while a folder is opened, pushed to or listed gets 60 s, from the
  limit or from when it was sent if later (`MAIL_SYNC_WAIT_GRACE_MS`), then is cut the same way.
  The steps of a change already begun (copy, then delete) are all sent. Below the sync, the session gives any
  command 20 minutes in all (`MAIL_SESSION_CMD_MS`) and the logout 30 s, however the server
  paces its answer; `mail check`, `folders`, `send`'s copy and the sync's
  own list of folders have only those.
  15 minutes: a healthy first sync of a full folder (500 messages at ~0.35 s each, plus its
  bytes at Gmail's ~100 KB/s, §5a) fits with room, and P7's 50 MB at that rate is ~8.5 minutes.

## 9. Phases (each a PR with Reviewer's review and a dev-1 run)

- **2a Accounts:** the key purpose and sealed field (or, with A, the TLV tag on #370 with
  Config Store reviewing), `/var/conf/mail/`, `mail add|accounts|remove`, and the client up to a
  checked login.
- **2b Folders:** `mail folders` (LIST, STATUS), the name mapping.
- **2c Sync and reading:** state files, `mail sync`, `mail list`, `mail read`.
- **2d Changes:** `mail delete|move|flag`, pushed at sync.
