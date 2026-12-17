# Keeping users apart: design note

Status (2026-12-17): **a draft. Nothing is built and nothing is decided.** §2 lists the
questions that are the user's, each with what this note recommends; the rest of the note is
written as if the recommendations were taken, so that their cost can be seen. An independent
review of the draft against the code (2026-12-17) found two holes and a number of gaps; they
are fixed in the text, and §17 lists them. It follows
[users.md](users.md), which gave the board named users and a root user and left ordinary users
with everything an SSH session had before (its §10). It is the "Permissions" phase of
[ext4.md](ext4.md) §8.

Most of it needs ext4 to be the only file system (ext4.md §8, phase 4): exFAT stores no owner
and no mode. §15 says which steps don't wait for that.

## 1. The problem

A board has `root` and up to 7 other users. Between root and the others there is a wall
(users.md §8). Between one ordinary user and another there is none:

- **Files.** Every file and directory on the card is made as uid 0 with mode 0644 or 0755,
  whoever made it (`ext4_fs_alloc_inode()` in `lib/lwext4`), and nothing reads either. The one
  rule is about paths: `/sys`, `/var/conf` and `/var` itself change only for root
  (`fs_may_change()`, [src/fs/fs.c](../../src/fs/fs.c)). Everything else, anyone may read,
  change and remove.
- **What runs for everybody.** `/var/lua/autorun.lua` runs at every boot and `/var/lua/lib`
  holds the modules every script loads. Any user may write both.
- **Mail.** Root adds an account; after that every user may read, send from, move and delete
  the mail of every account. The messages are files under `/var/mail`, open like the rest.
- **The log.** `/sys/log/auth.log` and `dmesg -f auth` give every user the other users' login
  names, key fingerprints and comments, and addresses, and everything root changed.
- **The board itself.** Any user may `reboot` or `poweroff` it, stop another user's Lua script
  (`lua stop`) and stop root's scheduled task (`cron stop`).

The goal: what an ordinary user keeps on the board (files, mail, a running script) is theirs.
Another ordinary user can't read it or change it unless its owner allows it, and no ordinary
user can change what runs for everybody or take the board away from the others. Root is
unchanged: root has absolute control (users.md, decision 11).

Not the goal, and said plainly in §12: fair shares of the board's memory, processor and card
between users; hiding that other users exist; protecting a card that someone holds in their
hand.

## 2. Questions for the user

Each row is a choice this note can't make. "Recommended" is what the rest of the note
assumes.

| # | Question | Recommended | The other way |
|---|---|---|---|
| 1 | Where a user's files live, and what is private | A home directory per user, `/home/<name>`, that only its user may enter (0700). New files stay 0644 and new directories 0755: what is in a home is private by where it is, and what a user puts in a shared place is readable. The top of the card becomes root's, so users write in their home and in the one shared place, `/var/inbox` (§5) | No homes, and every new file private (0600). Simpler to say, but then a file is shared only by `chmod`, and files of all users lie mixed at the top of the card |
| 2 | The path rule for `/sys` and `/var/conf` | It stays, beside the modes. ext4.md §4.1 says modes replace it; this note keeps it because `sh` in a root shell and `cron add` trust "only root writes there", and a mode can be changed by a mistake or by a computer the card visited (§7) | Modes only, as ext4.md says: one mechanism, and the trust rests on those directories' modes being right |
| 3 | Who a Lua script is | The user who started it, with that user's rights and never root's. A script root starts, the boot script and a scheduled script stay "nobody", as today (users.md, decision 8) | Every script stays "nobody": then a user's script can't read that user's own home or mail |
| 4 | Scheduled tasks | Root alone manages them, as today. An entry may name the user it runs as (`cron add -u alice ...`); without one it runs as "nobody". Listing and `cron stop` become root's | A table per user, which each user manages. More to build (limits per user, who runs when); it can follow later |
| 5 | Whose a mail account is | One user's, named by root when the account is added. Only that user and root use it. An account from before belongs to root until root gives it to a user (§9) | Accounts stay shared between all users, and only files are kept apart |
| 6 | `reboot` and `poweroff` | Root's. A task root scheduled may still restart the board, since root wrote its line: a named exception, not root's rights (§8) | Stay open to every user, as today: on a board with two or three people who know each other, anyone can restart it |
| 7 | Reading the log | Root's: the files in `/sys/log` and `dmesg`. The other facilities carry other users' doings too (a scheduled task's output, mail and script lines), not only the auth log. A script root scheduled may still read it, the second named exception (§8) | Ordinary users read everything but the auth facility |
| 8 | What every user still sees of the others | As today: `who`, `ssh` (names, session numbers, addresses), `user`, `key list`, `config` (no secrets in it), `wall` and `chat` | Addresses and key fingerprints shown to root only |
| 9 | A card whose owners were written under another configuration | Root only until root runs `sd adopt`, which gives the former users' homes and mail to root (§6). `config reset` and a new provisioning start the uids again at 1000, so the first new user would otherwise own a former user's files (users.md §4.1). This is about plain cards: an encrypted card doesn't open at all under another configuration | Root only until the card is formatted, with no `sd adopt`: less to build, and what ext4.md's "a card stays with its board" already says. Or nothing, and root is told to check a card after a reset |
| 10 | Room kept for root | One of the 3 SSH sessions is root's alone, and the last part of the card's space, of its file count and of the open-file table is for root and the log (§11). Nothing else about shares | Nothing kept: the serial console is the way back |

## 3. The model

Unix's, cut down to what the board has.

- **Every file and directory has an owner** (a uid), a group (a gid) and a mode, in its ext4
  inode. They are there today, unused: the inode needs no new field and no extended
  attribute (ext4.md §12, decision 11).
- **A new file belongs to whoever made it**: the credential's uid and gid on the call that
  creates it. Today the credential never reaches the backend, and lwext4 makes every inode
  uid 0 with a fixed mode. The create takes the owner and the mode and writes them in the
  transaction that makes the inode (a patch to lwext4's inode allocation, one more for
  ext4.md §5's list), so no file exists for a moment with another owner or a wider mode, and
  a power cut can't leave one.
- **A new file is 0644, a new directory 0755**, or private (0600, 0700) where the caller asks
  (a flag on the open). A file that is to get some other mode is made private and widened,
  never made wide and narrowed.
- **Who asks is one of three classes**, tested in this order: the owner (the credential's uid
  is the file's), the group (its gid is the file's), everyone else. Each class has its three
  bits.
- **There are no groups** (users.md §4.1): a user's gid is their uid. The group bits therefore
  mean nothing on a file its owner made. They mean one thing where root sets them:
  `chown root:alice` with mode 0640 gives a file of root's to alice to read and to nobody
  else. That falls out of the test above and costs nothing.
- **What the bits mean:**

  | Bit | On a file | On a directory |
  |---|---|---|
  | read | open it to read | list it |
  | write | open it to write, append or truncate | add, remove and rename its entries |
  | execute | nothing: SOS runs no file from the card as a program; `sh <file>` and `lua <file>` read it | pass through it to what is inside |
  | sticky (01000) | nothing | an entry is removed or renamed only by its owner, the directory's owner or root |

  The set-uid and set-gid bits mean nothing and `chmod` doesn't set them. One on a card that
  has been to a computer is shown and ignored.
- **Root passes every test.** Root is the credential's flag (`FS_CRED_ROOT`), never uid 0
  (users.md §7). The firmware's own credential (`FS_CRED_SYSTEM`) passes too.
- **Checked when a file is opened**, as in Unix. An open file stays usable after a `chmod`.
  The handle keeps no user.
- **No links** (ext4.md §4.7, decided): the layer makes none and follows none. That decision
  was taken for this note: with no links, one path names one file, nobody can point a name at
  another user's file, and a private directory is private for everything below it.
- **The mode's owner changes it; root changes owners.** `chmod` is for a file's owner and
  root. `chown` is root's alone: a user can't give a file away, so an owner always means "this
  user made it, or root said so".

## 4. What each call needs

| Call | Needs |
|---|---|
| Any call that names a path | execute on every directory on the way |
| `fs_open()` to read | read on the file |
| `fs_open()` to write, append or truncate a file that exists | write on the file |
| `fs_open()` that creates; `fs_mkdir()` | write and execute on the directory it goes into |
| `fs_opendir()` | read and execute on the directory. Unix lists names with read alone; SOS's listing gives each entry's size and date with its name, which is what execute is for, so it asks for both |
| `fs_stat()` | nothing beyond the way there |
| `fs_remove()` | write and execute on the directory; in a sticky directory, the rule of §3 |
| `fs_rename()` | the same on both directories; in a sticky one the rule of §3, for the entry moved and for one it replaces; write on a directory that moves to another parent |
| `fs_set_mode()`, `fs_set_times()` | the owner, or root |
| `fs_set_owner()` | root |

- **Where the test runs.** The ext4 backend has its own path walk (`walk()`,
  [src/fs/fs_ext4.c](../../src/fs/fs_ext4.c)), whose `lookup()` already holds each
  directory's inode while it searches it. The test on the way sits in `walk()`'s loop (not
  in `lookup()`, which the backend also uses for its own purposes) and reads the mode and
  owner from that inode: no card read is added for the directories. The last name's inode is
  not read by the walk, so the test on it reads it: one inode, from the block cache when the
  directory was just searched, which §13 measures. So `who` goes one level down, into every
  backend call that names a path (`fs_backend.h`), `key_of()` included, and one function in
  the layer does the comparison for every backend. The in-memory backend of the tests takes
  the same argument and calls the same function.
- **The test comes first.** Right after the walk, before anything is changed and before the
  open-file table is asked. Two reasons found in review: `e_open()` truncates before it
  opens, and `e_remove()` and the replace move things aside first, so a test placed beside
  lwext4's own call would empty a file and then refuse; and the layer asks the table whether
  a file is busy before it calls the backend (`file_open()`, `clear_to_change()`), so a user
  would learn from "busy" that a file they can't reach exists and is open.
- **No gap between the test and the act.** Every call that names a path runs whole on the
  first core, and lwext4 resolves the path again inside the same call; nothing else runs
  between.
- **Every path call already has `who`** (ext4.md §4.1), so no caller's signature changes.
- **A refusal is `FS_ACCES`**, for a missing right on the way as for one on the last name; a
  path the caller may not reach is not told apart from one that isn't there by anything but
  that code. Its text is "read-only" today, which is wrong for a private file; it becomes
  "permission denied". The path rule's own refusal keeps its words ("needs root").
- **Tab and the wildcards** list directories with the shell's credential, so they show
  nothing `ls` wouldn't.

## 5. The card's layout

| Path | Owner | Mode | What changes |
|---|---|---|---|
| `/` | root | 0755 | An ordinary user can no longer make files at the top of the card |
| `/home` | root | 0755 | New |
| `/home/<name>` | the user | 0700 | New: made for each user |
| `/sys`, `/sys/man`, `/sys/tz` | root | 0755 | |
| `/sys/log` | root | 0700 | The log is root's (question 7) |
| `/sys/tmp`, `/var/conf/tmp` | root | 0700 | |
| `/var`, `/var/conf`, `/var/conf/tls` | root | 0755 | |
| `/var/conf/mail` | root | 0700 | An account's file names its server and login |
| `/var/mail` and its `_state`, `_drafts`, `_out`, `_saved` | root | 0755 | |
| an account's own directory in each of those | the account's user (root, for an account not given to one) | 0700 | §9 |
| `/var/lua`, `/var/lua/lib`, `/var/man` | root | 0755 | Root alone changes the boot script, the shared modules and the added manual pages |
| `/var/inbox` | root | 1777 | Stays the shared place: anyone leaves a file there, only its owner removes it |
| `/var/tmp` | root | 0755 | Was open to all |
| `/var/tmp/<uid>` | the user | 0700 | New: each user's staging directory, root's included |
| `/lost+found` | root | 0700 | lwext4's format makes it 0777 |

- **`sd format` makes this**, where it makes today's skeleton (`stage_make_layout()`), which
  gains the directories it doesn't make today (`/home`, `/var/man`, mail's `_drafts`, `_out`
  and `_saved`).
- **Every mount puts it right.** At mount the firmware looks at each directory of the table,
  each account's directories and each user's two, and sets its owner and mode if they
  differ: a few dozen lookups, and a write only where something is wrong. A card from before
  this note therefore needs no conversion. Everything on it is root's: files 0644,
  directories 0755, and the card's top and `/lost+found` 0777 (lwext4's format), which the
  mount narrows. What users had at the top of the card stays there, readable, until root
  hands it out with `chown` or moves it; the mail of every account is closed to all but root
  from the first mount, until root gives the account to a user (§9).
- **Homes.** `user add` makes the home and the staging directory if a card is mounted; a
  mount makes them for every user who has none. A shell and an SFTP session start in the
  user's home (`/` when there is no card, and for root, as today), and `cd` alone goes
  there. `scp file alice@sos:` lands in alice's home.
- **A home whose owner is someone else is left alone**, and the log says so. That is the
  case of `user del alice` followed by `user add alice`: the new alice has a new uid (uids
  aren't used twice) and can't enter the old one's home until root decides (`chown -R`, or
  `rm -r`).
- **`user del` leaves the files.** They are shown with the uid's number where a name would
  be. The command says so.
- **A user's own Lua modules** stay possible: a script already searches its own directory
  before `/var/lua/lib` (`src/lua/lua_script.c`), so they lie beside the script, in the home.
- **Staging is per user.** Mail writes each file in a staging directory and moves it into
  place, and at every mount the firmware finishes or undoes what a power cut interrupted
  (`stage_sweep()`), reading from each staged set a record that names its target. Today
  `/var/tmp` serves every user and the sweep runs with the system's credential: with modes,
  a user could forge a record and have the firmware move a file of theirs into another
  user's mail (review, §17). So each user stages in a directory of their own, and the sweep
  of `/var/tmp/<uid>` runs with that user's credential and is refused whatever the user
  would be; a directory whose number is no user now is emptied, and nothing in it is moved
  into place. The same directories end the guessing of another stage's names.
- **Files that must stay private while they are written.** Two patterns make a new file and
  would drop a mode on the way; each is fixed where modes start being stored (§15, step 3):
  - a file saved through a `.part` and a rename (the editor, `cp` over a file, an install)
    is made private and takes the mode of the file it replaces before it moves into place;
  - `cp` gives the copy the source's read, write and execute bits; the copy's owner is who
    copied.

## 6. A card from another configuration

Uids are only unique while one configuration lives (users.md §4.1). After `config reset`, or
on a card moved from another board, uid 1000 is somebody else.

This is about plain cards. An encrypted card's key comes from the owner secret
(`src/core/cardkey.h`), so it doesn't open at all under another configuration, short of its
recovery key.

- **The configuration has an id**: 8 bytes derived from the owner secret, which `setup` and
  `config reset` make anew. It is not a secret and needs no new field in the record.
- **The card records it** in `/sys/owners`, written by `sd format` and by `sd adopt`.
- **At mount** the two are compared. If the file is missing or names another configuration,
  the card is *not adopted*: root and the firmware use it as always, and every ordinary
  credential is refused on every path, with words that say why (`the card's owners aren't
  this configuration's: root runs 'sd adopt'`). `sd info` shows the state.
- **`sd adopt`** (root) shuts the former users' doors, then writes the id:
  - a home is kept only if a user of this configuration has both its name and its owner's
    uid; every other home is given to root, the directory itself, which stays 0700;
  - every mail account's directories are given to root, and the account is root's (its
    password's seal doesn't open under this configuration anyway, §9);
  - every staging directory is emptied;
  - it lists what it kept and what it took, for root to hand out (`chown -R`, `mail owner`)
    or remove.

  It doesn't walk the card. Files inside a home that was taken keep the old numbers; nobody
  reaches them but root, since the only way in is through the home. The first version of
  this note listed only the homes "whose owner is no user now", which misses the very case
  the id exists for: a new user who was given the old number (review, §17).
- **What stays loose:** files of former users in `/var/inbox`, and whatever root had handed
  out at the top of the card. `sd adopt` names the top-level entries that aren't root's.
- A card from before this note has no such file, so the first mount after the upgrade asks
  root for one `sd adopt`. Nothing else is asked of an existing board.

## 7. The path rule stays

`fs_may_change()` is unchanged and is asked first: `/sys`, `/var/conf` and `/var` itself
change only under root's or the firmware's flag, whatever the modes say.

- **Why keep it:** two rules of users.md rest on "only root writes there". A root shell's
  `sh <file>` runs a file only from those two trees, and `cron add` takes a script only from
  them. With modes alone that would rest on every directory and file below them having the
  right mode for ever. The mount puts the fixed directories right (§5), not what is inside
  them.
- **The same care for what runs for everybody outside those trees:** the boot script runs,
  and a module in `/var/lua/lib` loads, only if its owner is root and neither group nor
  others may write it. Otherwise the log says which file was passed over. The test is on the
  inode the open has in hand.

## 8. Who a running thing is

| What runs | Its credential |
|---|---|
| A shell, and every job it starts | Its user's (as built: `files_cred()`) |
| An SFTP session | Its user's (as built) |
| A Lua script a user starts | That user's, without root's flag (question 3) |
| A Lua script root or the console starts; the boot script | "Nobody" (uid 65534), as today |
| A scheduled task | The entry's user if it names one, else "nobody" (question 4) |
| The firmware (the log, the layout, mail's account files, the manual and zone installs' fixed paths) | The system's |

- **The system's credential is for paths the firmware names itself.** A path that a user
  typed, or that came from a file a user can write, is opened with that user's credential,
  never the system's: otherwise a command becomes a way to read through the firmware what
  the user may not. Today the fixed credentials are used in about 60 places outside the
  layer; each is checked against this rule in step 4, and a lint keeps the list (§14).
  `samepath.c`, which asks as "nobody" today, takes the caller's.
- **Lua on the second core** already sends its file calls to the first with a credential in
  the call (ext4.md §4.6, rule 9); the script's replaces the fixed one.
- **`lua stop`** is for who started the script, and root. **`lua ps`** tells everyone that a
  script is running and whose, since only one runs at a time on the board; its path and
  arguments are for its starter and root.
- **`user del`**: the user's sessions end (as built) and their jobs with them; a Lua script
  and a mail session of theirs are stopped; their scheduled entries are switched off and say
  why; the credential record that anything late may still point at becomes "nobody"'s, so
  nothing runs on with a removed user's files.
- **A user with no credential record doesn't log in.** The table holds 16 uids since the
  board started and gives out "nobody"'s when it is full (`files_cred_of()`): harmless
  today, but with owners that user would lose their own files and gain "nobody"'s. The
  login is refused, saying the board needs a restart; 16 is 7 users and 9 removals.
- **"Nobody" is one owner.** What a script of root's, the boot script and a task without a
  user write, they write as uid 65534, and each can change what the others wrote.
- **Two named exceptions, not root's rights.** A scheduled task's line may be `reboot` or
  `poweroff`, and a script that a task or the boot starts may call `sos.reboot` and
  `sos.dmesg`. Root wrote the line, and root alone can write the script (§7). The two
  commands' gates and the two calls ask "root, or started by the schedule or the boot" by
  name; the runner's shell gets no other command of root's, and `cron add` goes on refusing
  every other line that needs root (users.md §13).
- **Scheduled tasks**: the table's line gains `user=<uid>` beside `limit=<n>`. The scripts a
  task may run stay where they are (`/sys`, `/var/conf`), whoever it runs as. `cron`'s
  listing and `cron stop` are root's: the lines are root's.

## 9. Mail

- **An account has an owner**, a uid in its file (`/var/conf/mail/<name>`), set by
  `mail add <name> <user>` and changed by `mail owner <name> <user>`, both root's.
- **Every mail command** that names or picks an account takes only the caller's own; root
  takes any. `mail accounts` lists the caller's; root sees all, with their owners. The test
  is inside the store's calls (`mail_store_load()` and the others take `who`), which read
  the account files with the system's credential today: a command, or the reader, can't
  forget it.
- **The files follow.** The account's directories under `/var/mail` (its Maildir, state,
  drafts, sent record and saved messages) belong to the user, 0700, and are made by the two
  root commands above, since `/var/mail` itself is root's; today mail makes some of them
  when first needed, as the user. Mail already works there with the caller's credential, so
  the layer's test and the command's agree.
- **`mail add` over directories that are there** (an account removed and added again under
  its name) takes them only if they are root's or already that user's. Otherwise it is
  refused, saying whose they are.
- **The password's seal binds the owner.** The sealed password's associated data (host,
  port, login, sender, name) gains the owner's uid, as version 3 of the account file. The
  key stays one per board. An owner therefore counts only under the configuration that
  sealed it: on a card from another configuration no seal opens, and the account is root's
  (§6). It also means an owner edited in the file on a computer opens nothing.
- **An account from before** (version 2) reads as root's. `mail owner` seals its password
  again under the new owner, without asking for it, and gives the account's directories and
  everything in them to the user: one inode written per message, as a card job with its
  count shown.
- **One mail session at a time** on the board stays (§12). The refusal names no account.
- The mail reader being built now ([mail-reader.md](mail-reader.md)) works through the same
  store and the same commands, so it gets these rules without a part of its own.

## 10. Commands

New, and changed in what they show:

```text
ls -l [<path>...]             the listing with mode, owner and group before size and date
chmod [-R] <mode> <path>...   (the owner, root) 644, or u+w, go-r, a=r
chown [-R] <user>[:<user>] <path>...   (root) a new owner, and group
sd adopt                      (root) take this card's owners as this configuration's (§6)
mail add <name> <user>        (root) the account, and whose it is
mail owner <name> <user>      (root) give an account to another user
cron add -u <user> ...        (root) the user the task runs as
```

- **`ls`** without `-l` is as today.
- **Root's changes are recorded** (users.md §8.4): `chown`, a `chmod` by root of a file that
  isn't root's, `sd adopt`, `mail owner`, and the user in `cron add -u` and `mail add`.
- **SFTP** reports each file's real mode, owner and group, where it says 0755 for everything
  today. A client's `chmod` is carried out for the owner and root; a change of owner is
  refused to anyone but root (both are silently ignored today). An upload takes the mode the
  client sends, less write for group and others, so a file that was private on the laptop is
  private on the board.
- **`tar`**: an archive records each file's mode and owner. Extracting gives every file to
  whoever extracts, with the archive's read, write and execute bits and no others. A date
  it can't set on a directory that was there and isn't the extractor's is passed over
  quietly.

Gates that move (questions 4, 6 and 7):

| Command | Today | Becomes |
|---|---|---|
| `reboot`, `poweroff` | anyone | root; and a line of a scheduled task (§8) |
| `lua stop` | anyone, any script | the script's starter; root |
| `cron` (the list), `cron status`, `cron stop` | anyone | root |
| `dmesg` | anyone | root |
| Lua's `sos.reboot`, `sos.dmesg` | any script | a script root scheduled (a task, the boot script; §8) |

What stays open to every user: `who`, `ssh`, `user`, `key list`, `config`, `wall`, `chat`,
`logger` (rate limited, and named), `sd info`, `load`, `mem`, `uptime`, `temp`, `power`,
`health`, `timectl` and `timectl sync`, `net`, `ping`, `http`, `fetch`, `man`, and a shell's
own `jobs`, `kill`, `fg`, `bg`, `attach` (already per user: users.md §5.4).

## 11. Room kept for root

- **One SSH session.** Ordinary users hold at most 2 of the 3 sessions; the third is taken
  only by a login as root. This is the open item of users.md §13: without it users can keep
  root out from afar.
- **Card space and file count.** When less than a reserve is free (the larger of 16 MB and
  1% of the card, a first figure, and the same share of the card's inodes, whose number is
  fixed at format), a write or a create under an ordinary credential gets `FS_NOSPC`; root
  and the log go on. Otherwise one user can stop the log by filling the card, or by making
  small files until none can be made. The file handle keeps one bit for this from its open,
  since `fs_write()` has no `who`.
- **The open-file table.** It holds 16 files and 32 handles for the whole board. The last 4
  files and 8 handles (first figures) are for root's and the system's opens, so that three
  users with everything open can't stop the log or root's `ls`.

## 12. What this does not protect

- **A card in someone's hand.** A plain card's owners and modes mean nothing in a computer
  (ext4.md §3); encryption is what protects a card at rest. A card that has been edited
  elsewhere and put back is root's problem; §5's repair at mount and §7's rule limit what
  such a card can do, and that is all.
- **Shares.** The heap, the processor, the 16 open files, the background jobs and the card's
  space beyond §11's reserve are first come, first served. One user can slow the board or
  fill the card for the others. The same goes for the three things the board does one at a
  time: a Lua script, a mail session, a scheduled task. Root can stop each.
- **Knowing who is there.** Every user sees the other users' names, sessions and addresses
  (question 8), and `wall` reaches everyone.
- **Root.** Nothing here limits root, or the serial console. Root reads every home and every
  account's mail, and nothing records a read: the record is of changes (users.md §8.4).
- **A user's own mistakes.** `chmod 777` on a home, a script run from another user's
  directory, a key shared between two people.

## 13. Cost

To be measured in step 3, before the test is switched on, and again after:

- **Card reads:** none added for the directories on the way; one inode for the last name
  before the act, which the act then reads again from the cache (§4). A create writes the
  owner and mode in the transaction that makes the inode. `mail owner` on an old account and
  `chown -R` write one inode per file.
- **Time:** one comparison per directory on a path. Measured with `tools/board/bench.py`
  before and after on a listing, a deep `tar`, and a mail sync; a step that slows any of
  them by more than 5% stops and comes back here.
- **RAM:** nothing per file and nothing per handle but §11's bit; a few dozen bytes for the
  reserves' counts. The credential table
  exists.
- **Flash:** the comparison, three commands (`chmod`, `chown`, `sd adopt`), `ls -l`, SFTP's
  real attributes. No figure yet.
- **The record:** nothing new in the flash configuration. The scheduled table and a mail
  account's file each gain one field.

## 14. Tests

- **Host, the comparison:** a table of class against bits against call, with the sticky
  cases, root, the system and "nobody".
- **Host, the layer:** every row of §4 as three users (alice, bob, root) on the in-memory
  backend and on ext4, with the test that compares the two backends call by call
  (`test_fs_diff`) run under an ordinary credential as well as root's.
- **Host, the rest:** the layout and its repair at mount; homes made at `user add` and at
  mount, and a home with the wrong owner left alone; a forged staging set, swept as its
  directory's user and refused; a file made private that is never seen wider; the card's id
  (missing, another, ours) and `sd adopt`, with a new user who has a former user's number;
  the reserves, with users holding every file they can; the login refused when the
  credential table is full; the two named exceptions, and a task's line that asks for any
  other command of root's; a mail account's owner, the seal's refusal after the owner is edited, and
  the move of an old account; a scheduled task as its user and as nobody; a Lua script's
  file calls as its starter; `user del` with a job still running; the gates of §10 in the
  three-actor test that users.md §12 built.
- **Lint:** every use of a fixed credential (`FS_SYSTEM`, `FS_ROOT`, `FS_USER`) is on a list
  with its reason; a new one fails until it is added.
- **Board:** two users and root on a board with an ext4 card. Each user tries the other's
  home through every door: the shell's file commands, wildcards and Tab, the editor, `tar`,
  `fetch` into a file, SFTP and `scp`, a Lua script, a scheduled task, and mail. Then the card moved
  to a board with another configuration.

## 15. Build plan

Each step is one pull request, reviewed, with the board run where it says. The goal of §1
holds only after step 7; until then each step closes one door.

Not waiting for ext4:

1. **The gates** (§10's table) with the two named exceptions (§8), and `lua ps`. Until step
   7 a user can still read the log's files directly; the commands are closed first because
   they are independent.
2. **A session kept for root** (§11), and no login without a credential record (§8).

After ext4 phase 4 (ext4 the only file system, the boards' cards reformatted):

3. **Owners and modes stored and shown, nothing tested.** The create with its owner and
   mode (the lwext4 patch); `ls -l`, `chmod`, `chown`; SFTP's and `tar`'s attributes; the
   two patterns of §5 that would drop a mode; the layout's modes at `sd format` and their
   repair at mount; homes and the per-user staging with its sweep; where shells and SFTP
   start. The first measurements of §13. A board behaves as before except that files have
   their makers' names.
4. **Who runs what** (§8): a Lua script's credential, `cron add -u`, the fixed credentials
   checked one by one with their lint, `user del`. And the owner test for the boot script
   and the shared modules (§7), which needs only owners. Still nothing else tested.
5. **Mail's owners** (§9). The commands' test works at once; the files are closed at step 7.
6. **The card's id and `sd adopt`** (§6), and the reserves (§11).
7. **The test on** (§3, §4), alone. The board tools and tests that write at the top of the
   card as an ordinary user move to its home. The second measurements, and the board run of
   §14.

- **Between steps 3 and 7 the board shows modes it doesn't enforce**: a home says 0700 and
  anyone reads it. No release is cut between those steps, and until step 7 `ls -l` and
  `chmod` end with a line saying modes are stored and not yet checked.

## 16. What this changes in other notes

- **users.md §10** ("what doesn't change") is what this note ends, line by line.
- **users.md §7**: a Lua script a user starts is no longer "nobody" (question 3); a removed
  user's credential record becomes "nobody"'s where the note says it stays "with no rights".
- **ext4.md §4.1**: the path rule is kept beside the modes, not replaced (question 2).
- **fs-layout.md**: "everything else on the card is the user's own" becomes "is root's to
  hand out"; `/home` is new; `/var/lua` and `/var/man` are root's to change.
- **users.md §8.3 and §13**: "Lua never has root's rights" and "`cron add` refuses a line
  that needs root" get the two named exceptions of §8 (`reboot` and `poweroff` in a task's
  line; `sos.reboot` and `sos.dmesg` in a script root scheduled). Without them, making those
  root's (questions 6 and 7) would take away a nightly restart and a health script.
- **fs-layout.md §3**: staging "with the same protection as its target" becomes one staging
  directory per user (§5).
- **ext4.md §12, decision 7** ("a card stays with its board"): `sd adopt` is a way for a
  plain card not to (question 9).
- **users.md §13**, open items: the session kept for root is here (§11). The idle limit for
  root's SSH sessions, a detached root shell's rights and a pin left driven are about root,
  not about users apart, and stay there.

## 17. The review of the draft (2026-12-17)

An independent reading of the first draft against the code. What it found, and where the
text answers it:

| Found | Answer |
|---|---|
| The sweep of the shared staging directory, run as the system at every mount, moves a forged set into another user's mail or into `/var/lua` | Staging per user, swept as that user (§5) |
| `sd adopt` listed only owners that are no user now, so a new user with an old number kept a former user's home | It gives homes and mail to root unless name and number both match (§6) |
| Nothing can make a file with a mode: a private file would exist as 0644 first | The create takes owner and mode in one transaction (§3) |
| A task's `reboot` and a script's `sos.reboot` and `sos.dmesg` contradict users.md, with no mechanism | Two named exceptions (§8, §16) |
| A full credential table turns a user into "nobody" | That login is refused (§8) |
| Users can fill the open-file table, and the card's inodes, and so stop the log | Reserves (§11) |
| "Busy" is answered before "not allowed" | The test comes first (§4) |
| A test placed beside lwext4's open would truncate first | Right after the walk (§4) |
| Steps 3 to 5 show modes nothing enforces | Said by the commands until step 7; the steps split (§15) |
| The card's top and `/lost+found` are 0777, not 0755; old mail stays readable until given away | The mount narrows all three (§5) |
| The store's calls take no `who`; `user del` left a script and a sync running; root's new commands weren't in the record; `mail add` over old directories; `tar x` and a directory's date | §9, §8, §10 |

Checked and found sound: the path rule covers every spelling ext4 takes for its names; the
removal directory is closed and hidden; a path isn't resolved twice across a gap; the sticky
and rename rules are Linux's.
