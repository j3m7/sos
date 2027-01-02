# Keeping users apart: design note

> **Since 2027-01-01** `man install`, `tools/man-install.sh` and `src/man/man.c` are gone, and the
> firmware has no `man`. Where this note speaks of them it describes the time before.

Status (2026-12-21): **built.** The eight steps of §15 are merged; where this note and the code
differ, the code is the reference. The user decided the ten questions of §2,
and then the nine points that followed from them (§2.1), on 2026-12-17, and on 2026-12-19 that
this is a breaking change: cards are formatted again, nothing is converted (§2.2). Four
independent reviews of the text against the code are folded in (§17). It follows
[users.md](users.md), which gave the board named users and a root user and left ordinary users
with everything an SSH session had before (its §10). It is the "Permissions" phase of
[ext4.md](ext4.md) §8.

It needs ext4 to be the card's only file system, which it has been since ext4.md's phase 4
(finished 2026-12-18): FatFs is gone, and every inode has an owner and a mode to use.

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
  (`core1 stop`) and stop root's scheduled task (`cron stop`).

The goal: what an ordinary user keeps on the board (files, mail, a running script) is theirs.
Another ordinary user can't read it or change it unless its owner allows it, and no ordinary
user can change what runs for everybody or take the board away from the others. Root is
unchanged: root has absolute control (users.md, decision 11).

Not the goal, and said plainly in §12: fair shares of the board's memory, processor and card
between users; hiding that other users exist; protecting a card that someone holds in their
hand.

## 2. Decisions

The user's, 2026-12-17.

| # | Question | Decided |
|---|---|---|
| 1 | Where a user's files live, and what is private | A home directory per user, `/home/<name>`, that only its user may enter (0700). New files stay 0644 and new directories 0755: what is in a home is private by where it is. The top of the card becomes root's; `/var/inbox` is the one shared place (§5) |
| 2 | The path rule for `/sys` and `/var/conf` | It goes. Unix's model is the whole protection: owners, modes and the execute flag. A file runs if whoever runs it may execute it, wherever it is; users.md decision 8's rule about where root's scripts must be is dropped (§7) |
| 3 | Who a script is | The user who started it, with that user's rights. *Changed 2026-12-31 (the user, #1906):* root's scripts have root's, as on Linux: started by hand, with `sudo`, by root's schedule and at the boot; in return they load no module that someone else can change. Until then they were "nobody" (§8) |
| 4 | Scheduled tasks | A table per user: each user schedules tasks of their own, which run as that user, root's as root (§8.1) |
| 5 | Whose a mail account is | One user's. Users add accounts of their own, as many as they like, each with names of their own (§9) |
| 6 | `reboot` and `poweroff` | Root's. A task in root's own schedule runs as root, so it may |
| 7 | Reading the log | Root's: the files in `/sys/log` and `dmesg` |
| 8 | What every user still sees of the others | As today: `who`, `ssh` (names, session numbers, addresses), `user`, `key list`, `config`, `wall` and `chat` |
| 9 | A plain card whose owners were written under another configuration | Root only until root runs `sd adopt` (§6) |
| 10 | Room kept for root | One of the 3 SSH sessions; the last part of the card's space and file count; the last files of the open-file table; one network connection (§11). No shares between ordinary users |

### 2.1 What followed, and its answers

The first draft recommended keeping the path rule (2), root managing every scheduled task
(4) and root naming each account's owner (5). The answers went the other way, and each
brought choices of its own. The user's, 2026-12-17:

On decision 2:

- **Unix's model wins**: it is well worn, with established practice and ways of checking.
  No rule of SOS's own stands beside owners, modes and the execute flag.
- **users.md decision 8's first rule is dropped.** A root shell's `sh <file>` ran a file
  only from `/sys` or `/var/conf`. Root now runs any file that has an execute flag, and
  looking at it first is root's job. The two trees were more like a shell's `PATH`, places
  where commands are expected to be, than a protection.
- **A tool that checks the card's owners and modes** (a Lua script that walks it and
  reports what is odd) is the Unix answer to wrong modes. It is out of scope here.

| # | Point | Decided |
|---|---|---|
| 1 | What needs the execute flag | Scripts: `sh <file>`, `lua <file>`, a scheduled entry's script, the boot script. A module loaded by `require` and a file given to an install are read, not run (§3). And a runtime's gate: executing `/sys/bin/lua` is starting Lua, by the starter's credential and its groups (groups.md §5) |
| 2 | Scripts that are there at the upgrade | Nothing runs until it is marked: no file on a card from before has an execute flag, and root marks what should run after looking at it. Since §2.2 no card from before is used: the files copied back onto a new card come without the flag, and their owners mark what should run |
| 3 | Scheduled entries | At most 4 for an ordinary user, and 12 of the table's 16 for the ordinary users together, so root always has 4 |
| 4 | How long a user's task runs | 10 minutes at most, today's default; root's up to a day, as today |
| 5 | A user's task's output | `cron.log` in the user's home; the board's log gets one line per run |
| 6 | Whose rights root's entries run with | Root's, as in Unix; a Lua task's too since 2026-12-31 (decision 3). This reverses users.md §8.3 ("cron's runner is unprivileged") |
| 7 | Mail account names | Each user's own: the accounts and their mail are in a directory per user under `/var/mail`, so two users can both have `work` (§9) |
| 8 | How many accounts | No limit: the count of accounts is a matter of card space, which decision 10 covers. The listing's cap of 16 goes; `mail accounts` becomes a job |
| 9 | Root and a user's account | Root can use any account, as root can do anything on the board |

### 2.2 A breaking change

The user's, 2026-12-19. No card, mail store or scheduled table from before this note is
converted. The design drops every part that would have done it (the layout's version, the
move of the mail trees, version 2 account files, the table switched off once, `sd adopt` on a
card with no id), and §17's answers that rested on them are history.

| # | Point | Decided |
|---|---|---|
| 1 | Cards from before | Formatted again. Every board that runs an image from before this note has its card made anew with `sd format`, and its users copy their files back, as ext4.md §11 did for the move to ext4. The configuration in flash (users, keys) is untouched: only the card changes |
| 2 | A card from before, under the new image | Mounted for root and the firmware only, as a card that isn't adopted (§6): every ordinary credential is refused, nothing runs from it, and root copies off over SFTP what is to be kept. `sd adopt` (from step 5) refuses it and says to copy off and `sd format` |
| 3 | Releases | None until the whole of §15 has landed. Between the steps a dev board is formatted once, at step 3, and at step 6 its mail accounts are added again (§15) |

- **Copy off under the new image.** Today's SFTP reports 0755 for every file
  (`sftp_wolf.c`), and an upload takes the client's mode (§10), so a copy taken with the old
  image comes back marked to run. From step 3 the card from before is mounted for root and
  SFTP reports the real modes: every file an old image made is 0644, and what is copied back
  from that copy carries no execute flag. A copy taken earlier is marked again with `chmod`
  before it goes back, or after.
- **What root copies back is root's to look at first.** Two files on a card from before
  get more than they had once they are back: the scheduled table (`/var/conf/cron.tab`),
  whose lines carry no user and are read as root's (§8.1), so from step 8 they run as root
  where they ran as "nobody"; and the boot script, which from step 7 runs only with read and
  execute for others (`chmod 755`, §3). Root reads both before copying them back.
- **Mail needs no copy.** Its messages sync again from the server; an account is added again
  with its password. Drafts and saved messages are the exception: they are copied off like
  any file, or lost.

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
- **Nothing is made writable by group or others**: a fixed mask of 022, Unix's usual, on
  every file and directory that anything makes, a copy, an extracted archive and an upload
  included, whatever mode the source had. Only an explicit `chmod` widens that. Without it
  a file root copied from a user's would stay writable by that user (review, §17). There is
  no command to change the mask.
- **Who asks is one of three classes**, tested in this order: the owner (the credential's uid
  is the file's), the group (the file's gid is the credential's own gid or one of its groups,
  [groups.md](groups.md) §3.1), everyone else. Each class has its three bits.
- **A user's gid is their uid** (users.md §4.1), and a user also belongs to the groups root
  put them in (`group join`; [groups.md](groups.md)). The credential carries those gids, at most
  8, and the group class matches them after the own gid. A change of membership counts at the next
  check of a credential that is held (a shell, an SFTP session, a script), and a file that is
  open stays open. The group bits of a file its owner made mean nothing until root puts someone
  else in its group (`chown x:<group>`); on a file of root's they give it to a group:
  `chown root:alice` with mode 0640 gives a file of root's to alice to read and to nobody
  else, and `chown root:dev` the same to every member of `dev`.
- **What the bits mean:**

  | Bit | On a file | On a directory |
  |---|---|---|
  | read | open it to read | list it |
  | write | open it to write, append or truncate | add, remove and rename its entries |
  | execute | run it: `sh <file>`, `lua <file>`, a scheduled entry's script, the boot script | pass through it to what is inside |
  | sticky (01000) | nothing | an entry is removed or renamed only by its owner, the directory's owner or root |

  The set-uid and set-gid bits mean nothing and `chmod` doesn't set them. One on a card that
  has been to a computer is shown and ignored.
- **Root passes every test but one.** Root is the credential's flag (`FS_CRED_ROOT`), never
  uid 0 (users.md §7). The firmware's own credential (`FS_CRED_SYSTEM`) passes too. As in
  Unix, root runs a file only if at least one of its three execute flags is set.
- **A script needs read and execute for whoever it runs as** (§8's table): the user, for a
  user's shell, script or task; root, for what root starts, its schedule's and the boot script.
- **This is stricter than Unix in one place**: Unix's `sh file` needs read only, and the
  flag is for running a file by its name. SOS asks the flag where the file is named to `sh`
  and `lua` (`lua -b` and `lua -p` are `lua <file>`), and of a file found by its name
  ([run-by-name.md](run-by-name.md)), which the shell turns into `lua <file>` or `sh <file>`.
- **The flag marks, it doesn't wall.** Whoever can read a file can still feed it to an
  interpreter another way (`lua -e` with the file's text, or `require`). The flag says what
  its owner meant to be run; rights come from who runs, never from the file.
- **A new file has no execute flag** (0644). An upload, a download or a file an editor made
  doesn't run until its owner says so with `chmod +x`. `cp`, `tar` and an SFTP upload carry
  the flag the source had (§5, §10), as Unix's do; root's copy of a user's script is
  therefore marked as the user marked it.
- **A missing execute flag has its own answer**, `FS_NOEXEC` ("not marked to run: chmod
  +x"), given only when the read right is there, so it tells nothing about a file the
  caller can't read. `lua <file>` and `lua -b` test it at the command, where the user sees
  the answer; a script that starts later (a task, the boot) says it in its user's
  `cron.log` or in the log.
- **A script gets nothing from its owner.** There is no set-uid: a script has the rights of
  whoever runs it, whoever wrote it. What can go wrong is only what someone chooses to run.
- **What is read isn't run.** A Lua module loaded with `require`, a file given to
  `timectl zone install --from`, and a file a script itself loads
  need read, as a library does in Unix.
- **Checked when a file is opened**, as in Unix. An open file stays usable after a `chmod`.
  The handle keeps no user. A running script is the exception, because neither interpreter
  holds its file open (§4): a `chmod -x` or a change of owner stops it at its next read.
- **No links** (ext4.md §4.7, decided): the layer makes none and follows none. That decision
  was taken for this note: with no links, one path names one file, nobody can point a name at
  another user's file, and a private directory is private for everything below it.
- **A file that is open isn't given away.** `chown` of a file someone has open is refused
  as busy, as a remove of it is: otherwise a user who holds a file open
  to write goes on writing it after root has made it root's. Ordinary users who only read it
  lose it instead ([ext4.md](ext4.md) §4.3).
- **The mode's owner changes it; root changes owners.** `chmod` is for a file's owner and
  root. `chown` is root's alone: a user can't give a file away, so an owner always means "this
  user made it, or root said so".

## 4. What each call needs

| Call | Needs |
|---|---|
| Any call that names a path | execute on every directory on the way |
| `fs_open()` to read | read on the file |
| `fs_open()` to run (a flag of the open) | read and execute on the file |
| `fs_open()` to write, append or truncate a file that exists | write on the file |
| `fs_open()` that creates; `fs_mkdir()` | write and execute on the directory it goes into |
| `fs_opendir()` | read and execute on the directory. Unix lists names with read alone; SOS's listing gives each entry's size and date with its name, which is what execute is for, so it asks for both |
| `fs_stat()` | nothing beyond the way there |
| `fs_remove()` | write and execute on the directory; in a sticky directory, the rule of §3 |
| `fs_rename()` | the same on both directories; in a sticky one the rule of §3, for the entry moved and for one it replaces; write on a directory that moves to another parent |
| `fs_set_mode()`, `fs_set_times()` | the owner, or root |
| `fs_close_as()` (a mode as an open file closes), `fs_set_open()` (a mode, a date or both while it is open: a program's `fchmod()`, `futimens()`) | a handle opened to write, and the owner, or root; on a card that isn't adopted (§6), root |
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
- **"To run" is asked at two places, at every read.** `sh` opens its script again for every
  line (`script_read_at()`, `src/files/script_fs.c`), in its check pass and in its run
  pass, and tells a changed file by its identity, size and time. Lua's first core reads the
  script for the second in pieces through the read that `sos.read` and `require` also use
  (`script_held.c`), drops the handle after two idle seconds and opens by path again. Neither
  has one handle to test once. So: the run flag is tested at each of those opens; the
  identity both compare gains the owner and the mode, so a file swapped, given away or
  unmarked between two reads stops the script; Lua's read carries "this is the script" and
  the starter's credential, and the first piece's identity goes with every later piece, as
  `sos.lines` does today. §14's lint names exactly these two places.
- **No gap between the test and the act.** Every call that names a path runs whole on the
  first core, and lwext4 resolves the path again inside the same call; nothing else runs
  between.
- **Every path call already has `who`** (ext4.md §4.1), so no caller's signature changes.
- **A refusal is `FS_ACCES`**, for a missing right on the way as for one on the last name; a
  path the caller may not reach is not told apart from one that isn't there by anything but
  that code. Its text is "read-only" today, which is wrong for a private file; it becomes
  "permission denied", for `/sys` and `/var/conf` as for a home: the path rule's own words
  ("needs root") go with the rule (§7).
- **Tab and the wildcards** list directories with the shell's credential, so they show
  nothing `ls` wouldn't.
- **A known gap: `..` is read as text.** `path_resolve()` (and a client's `wolfSSH_RealPath()`)
  take `..` away before the layer sees the path, so the directory a path leaves is not tested
  for search: `cat /home/alice/secret/../x` walks `/home/alice/secret` only in the string. What
  it can reveal is whether a path exists (`x` is named under the parent that was left, which
  the caller may search anyway), not what the directory holds, since the final name is looked
  up in the directory that remains. Not changed; resolving `..` by a walk would test it, at
  the cost of a stat per `..`.

## 5. The card's layout

| Path | Owner | Mode | What changes |
|---|---|---|---|
| `/` | root | 0755 | An ordinary user can no longer make files at the top of the card |
| `/home` | root | 0755 | New |
| `/home/<name>` | the user | 0700 | New: made for each user |
| `/root` | root | 0700 | Root's home (since 2026-12-29). Not in `/home`, whose entries `sd adopt` holds against the users table |
| `/sys`, `/sys/man`, `/sys/tz` | root | 0755 | |
| `/sys/bin` | root | 0755 | New: the runtimes' gates (groups.md §5) |
| `/sys/bin/lua` | root | 0755 | New: an empty file whose owner, group and mode say who may start Lua; open as made, root's to narrow (`chown root:<group>`, `chmod 0750`). A new runtime's gate is made 0700 |
| `/sys/log` | root | 0700 | The log is root's (decision 7) |
| `/sys/tmp`, `/var/conf/tmp` | root | 0700 | |
| `/var`, `/var/conf`, `/var/conf/tls` | root | 0755 | |
| `/var/conf/cron.tab` | root | 0600 | Each user's lines are theirs to see (§8.1) |
| `/var/conf/httpd.conf` | root | as made | The web server's rules, if root writes one; not read if anyone else may write it ([httpd.md](httpd.md) §8) |
| `/var/conf/mail`, `/var/conf/mail/<uid>` | root | 0700 | An account's file names its server and login; the firmware writes it for the account's owner (§9) |
| `/var/mail` | root | 0755 | |
| `/var/mail/<uid>` | the user | 0700 | New: a user's accounts and all their mail, in today's shape one level down (§9) |
| `/var/bin` | root | 0755 | New: the scripts run by their name for everyone, root's to put there (run-by-name.md §3); a user's own `/home/<name>/bin` is the user's to make |
| `/var/apps` | root | 0755 | New: the apps of several files, one directory each, with a launcher in a `bin` (run-by-name.md §7); a user's own `/home/<name>/apps` is the user's to make |
| `/var/lib` | root | 0755 | New: shared libraries, looked for here alone ([shared-code.md](shared-code.md)) |
| `/var/include` | root | 0755 | New: headers from packages, for `cc` ([packages.md](packages.md) §4) |
| `/var/www` | root | 0755 | New: the web server's own pages ([httpd.md](httpd.md) §5); a user's are in `/home/<name>/public_html`, theirs to make |
| `/var/lua`, `/var/lua/lib`, `/var/man` | root | 0755 | Root alone changes the boot script, the shared modules and the added manual pages |
| `/var/inbox` | root | 1777 | Stays the shared place: anyone leaves a file there, only its owner removes it |
| `/var/tmp` | root | 0755 | Was open to all |
| `/var/tmp/<uid>` | the user | 0700 | New: each user's staging directory, root's included |
| `/lost+found` | root | 0700 | lwext4's format makes it 0777 |

- **`sd format` makes this**, where it makes today's skeleton (`stage_make_layout()`), which
  gains `/home` and `/var/man`, and writes `/sys/owners` (§6). Its own fresh lwext4 format
  leaves the top and `/lost+found` 0777, which it narrows.
- **Every mount puts it right.** At mount the firmware looks at each directory of the table
  and each user's three (home, mail from step 6 of §15, staging), and sets its owner and
  mode if they differ: a few dozen lookups, and a write only where something is wrong. It is
  a repair, for a card changed on a computer or a mode root got wrong, not a conversion
  (§2.2): the card is made in this shape by `sd format`. On a card that isn't adopted (§6)
  it does nothing. **A gate is the exception**: a missing one is made, but an existing one's
  owner and mode are not put right, since they are root's choice (groups.md §5.2); `sd adopt`
  (§6) is what resets them. **`/var/bin` and `/var/lib` are half of one**: root, or `sd adopt`, may have closed them, since everybody may
  start the programs there (native.md §8). So bits are taken from them where there are too many, never given back.
- **A user's directory is the user's or not there.** It is made and given its owner in
  `/var/conf/tmp`, which only root enters, and renamed into place: a reset between leaves no
  directory of root's where the user's should be.
- **Homes.** `user add` makes the user's three directories if a card is mounted; a mount
  makes them for every user who has none. Neither touches a card that isn't adopted (§6).
  The mail directory is the third only from step 6 of §15: until then mail keeps one tree
  for the board, where a directory named by a uid could be an account's. A shell and an
  SFTP session start in the user's home (`/root` for root; `/` when there is no card or
  it isn't adopted), and `cd` alone goes there. The console starts at `/`.
  `scp file alice@sos:` lands in alice's home.
- **A home whose owner is someone else is left alone**, and the log says so; the same for
  the mail and staging directories. That is the
  case of `user del alice` followed by `user add alice`: the new alice has a new uid (uids
  aren't used twice) and can't enter the old one's home until root decides (`chown -R`, or
  `rm -r`).
- **`user del` leaves the files.** They are shown with the uid's number where a name would
  be. The command says so.
- **A user's own Lua modules** stay possible: a script already searches its own directory
  before `/var/lua/lib` (`src/lua/lua_script.c`), so they lie beside the script, in the home.
  The other side of that: a script kept in a directory where others may make files
  (`/var/inbox`) loads whatever module someone puts beside it, with the rights of whoever
  runs it. It is Unix's "." in the `PATH`. Scripts belong in a home or in root's trees (a
  user's `bin` and root's `/var/bin`, where a name finds them), and `cron add` says so when a
  script's directory is writable by someone else.
- **Staging is per user.** Mail writes each file in a staging directory and moves it into
  place by one rename, and at every mount the firmware empties the staging directories of what
  a power cut left (`stage_sweep()`). Today `/var/tmp` serves every user and the sweep runs
  with the system's credential. Until ext4 phase 4's step 8 (#1417) each staged set held a
  record naming its target, which the sweep acted on, so with modes a user could have forged
  one and had the firmware move a file of theirs into another user's mail (review, §17). The
  records are gone and the sweep only removes, but a shared directory still lets one user
  guess another's stage names and make one first, so that stage fails, or, with modes, open a
  staged file that isn't theirs. So each user stages in a directory of their own, and the
  sweep of `/var/tmp/<uid>` runs with that user's credential and is refused whatever the user
  would be (on a card that isn't adopted it doesn't run); a directory whose number is no
  user now is emptied. The same directories end the guessing of another stage's names.
  `stage_dir_for()` takes the credential. The text of a message that `mail read`, `reply`
  and `compose` put in a file for the pager (`/var/tmp/mail-view-<k>.txt` today, one place
  for all users) goes to the user's staging directory too.
- **No version of the layout is recorded.** `/sys/owners` says the card was made by `sd
  format` under this note; a card without it is from before, or from a computer, and is
  used only by root (§6). The old sweep of `/var/tmp`'s top never runs on such a card.
- **Files that must stay private while they are written.** Two patterns make a new file and
  would drop a mode on the way; each is fixed where modes start being stored (§15, step 3):
  - a file saved through a `.part` and a rename (the editor, `cp` over a file)
    is made private and takes the mode of the file it replaces before it moves into place:
    `cp` onto a script that is there keeps that script's mode, as Unix's does. When root
    replaces it, the file keeps its owner and group too, so what root corrects for a user (a
    mail draft, a page in `public_html`) is still the user's. Anybody else's save of a file
    that isn't theirs, which the group's or others' bits allowed, makes it theirs: only root
    gives a file away. A replace goes ahead only when the old file's owner and mode were read
    and given to the new one (`fs_take_mode()`, which takes a name as new only when the look
    says there is none): failing that, nothing is renamed, the old file stays as it was, and
    the new one stays under its temporary name, with mode 0600 (`cp`, `fetch`, `gunzip`, `gzip`,
    `tar c`, `scp` and `sftp` say where it is; the editor says `only saved as`), or is
    removed (a staged file, a script's download). `cp`, `tar c`, `fetch`, `sign`, `pkg pack`,
    `gzip`, `gunzip`, `scp` and `sftp` remember which file they made (`files_open_new()`), and
    change, install or remove what is at the temporary name only while it is that file;
  - the output of `gzip` and `gunzip` gets the input's mode under the mask of §3, also where it
    replaces a file: it is the same data in another form. Root's output keeps the input's
    owner and group. Anybody else's is their own, and where the input's group isn't their own
    (a group they belong to besides it doesn't count), its group gets no more than others;
  - `cp` to a new name gives the copy the source's bits under the mask of §3; the copy's
    owner is who copied;
  - a file that `tar x` or `unzip` writes is made private and gets the archive's mode as its
    `.part` closes, before the rename: `fs_close_as()` closes a file with a date and a mode.
    The mode goes to the file the handle has open, so no name is looked up for it, and it is
    given as `fs_set_mode()` gives one: to a handle opened to write, by the file's owner or
    root (read from the open file; on a card that isn't adopted, §6, by root alone), at most
    07777, without set-uid, set-gid or the sticky bit. Over ext4 the date and the mode go into
    the close's one write of the inode, which is never on the card before the file's create
    and its data (ext4.md §4.4, §16): after a power cut the file is not
    there, or is private as it was made, or has both. A mode that is refused, and a close that
    fails, leave the file closed with the mode it had, and the entry is skipped and said, its
    `.part` removed. (The temporary made in the target directory for a deep file stays
    private there and takes its mode after the rename: archives.md §6.4.)

## 6. A card from another configuration

Uids are only unique while one configuration lives (users.md §4.1). After `config reset`, or
on a card moved from another board, uid 1000 is somebody else.

This is about plain cards. An encrypted card's key comes from the owner secret
(`src/files/cardkey.h`), so it doesn't open at all under another configuration, short of its
recovery key.

- **The configuration has an id**: 8 bytes derived from the owner secret, which `setup` and
  `config reset` make anew. It is not a secret and needs no new field in the record.
- **The card records it** in `/sys/owners`, written by `sd format` and by `sd adopt`.
- **At mount** the two are compared. If the file is missing or names another configuration,
  the card is *not adopted*: root and the firmware use it as always, and every ordinary
  credential is refused on every path, with words that say why (`the card's owners aren't
  this configuration's: root runs 'sd adopt'`, or for a card without the file `the card was
  made before owners: root copies off and runs 'sd format'`). `sd info` shows the state. A file
  that can't be read at a mount closes the card the same way until it is mounted again; the
  mount's log and `sd info` say so (a refused path still gets the other configuration's words): `sd adopt` reads the file again and changes
  nothing unless it names another. A card whose file is gone since the mount or can't be read is
  taken by `sd adopt lost`, which shows the top of the card and `/home` and asks first.
- **`sd adopt`** (root), on a card whose file names another configuration, shuts the former
  users' doors, then writes the id. A card without the file it refuses (below):
  - a home is kept only if a user of this configuration has both its name and its owner's
    uid; every other home is given to root, the directory itself, which stays 0700;
  - a user's mail directory goes the way of that uid's home, kept or given to root (the
    passwords' seals don't open under another configuration in any case, §9);
  - every scheduled entry is switched off, root's too, and those that aren't root's are
    removed (§8.1): root's now run as root, so root looks before it switches them on;
  - the boot script, `/var/lua/autorun.lua`, loses its execute flag for the same reason (since 2026-12-31, when it got root's
    rights): a card written elsewhere can have it as root's, and the next boot would run it unseen;
  - every staging directory is emptied;
  - every runtime's gate (`/sys/bin/lua`, groups.md §5.2) is put back to root's owner and group
    and its default mode, since a gate names its group by gid and a new group may have that
    gid after `config reset`;
  - it lists what it kept and what it took, for root to hand out (`chown -R`, `mail owner`)
    or remove.

  It doesn't walk the card. Files inside a home that was taken keep the old numbers; nobody
  reaches them but root, since the only way in is through the home. The first version of
  this note listed only the homes "whose owner is no user now", which misses the very case
  the id exists for: a new user who was given the old number (review, §17).
- **What stays loose:** files of former users in `/var/inbox`, and whatever root had handed
  out at the top of the card. `sd adopt` names the top-level entries that aren't root's.
- **A card with no id at all** is one from before owners (or one made on a computer). On
  it "root's" says nothing about who wrote a file: every file was made as uid 0, and any
  user could write the boot script and `/var/lua/lib`. `sd adopt` refuses it (§2.2): root
  copies off what is to be kept, runs `sd format`, and copies it back.
- **Nothing runs from a card that isn't adopted**: no scheduled entry, root's or anyone's,
  and no boot script, which would start three seconds after the board does. A card from a
  computer or from another board can carry files marked to run, and entries that would run
  as root. An ordinary user's script
  reads nothing from such a card. Root's may read its files, but loads no module from it, also when the card was changed
  while it runs (§8).
- The first mount after the upgrade therefore finds a card without the file, which waits for
  root to copy it off and format it (§2.2).

## 7. The path rule goes

Decision 2: Unix's model is the whole protection. `fs_may_change()` is removed in the step
that switches the test on (§15, step 7). `/sys`, `/var/conf` and `/var` are then root's as
everything else is somebody's: by their owners and modes (§5's table, put right at every
mount).

- **What rested on the rule, and what each rests on now:**

  | Today | Becomes |
  |---|---|
  | Only root changes `/sys` and `/var/conf` (`fs_may_change()`) | Their owner is root and their mode gives others no write |
  | A root shell's `sh <file>` runs a file only from those two trees (users.md decision 8) | Root runs any file with an execute flag (§3) |
  | A scheduled entry's script must be in those two trees (`cron add`) | It must be readable and executable by whoever the entry runs as (§8.1) |
  | `man install --from` and `timectl zone install --from` take a file only from those two trees (users.md §8.1) | From anywhere root can read. The zone install removes the file it was given when it is done, as today, wherever that is |
  | The boot script and the modules in `/var/lua/lib`: no protection | `/var/lua` is root's (§5); the boot script needs its execute flag |

- **Root looks at what root runs.** Nothing stops root from running a script that a user
  wrote and marked executable, in that user's home or anywhere. That is Unix's rule. The
  file gets root's rights, whatever language it is in. Where nobody is there to read a warning, in root's
  schedule and at the boot, such a file is refused (§8.1).
- **No `PATH`, a fixed search.** There is no variable to set: a first word no command table
  knows is looked for in the user's `bin`, then `/var/bin`, and in root's shell in `/var/bin`
  alone ([run-by-name.md](run-by-name.md) §3), so root doesn't run what a user can put in a
  home of their own, as a root `PATH` with only root's directories would have it.
- **The commands' own checks go with the rule.** About a dozen commands ask
  `files_write_allowed()` before they start (the editor, `fetch`, `tar`, `gzip`, `rm`,
  Lua's file calls, SFTP's `may_change`), to refuse early and in their own words ("needs
  root"). With modes the answer depends on the directory and the file, so the layer gives
  it and the commands word what it says. What changes for the user: `rm -r` no longer
  knows before it starts, and stops part way at what it may not remove, as Unix's does.
  Three places read `FS_ACCES` from a `mkdir` as "it is there already" (`files_make_dirs()`,
  and two in mail); each is read again.
- **The record of root's changes** (users.md §8.4) keeps its list of paths: a root shell's
  file commands that change `/sys` or `/var/conf` are still recorded. It is a list of what
  to record, no longer a rule. SFTP's records follow the same test as the shell's (root's
  changes there), where today SFTP would record anyone's.
- **What a wrong mode costs.** A file or directory in root's trees that is left writable is
  writable: the log's files, the scheduled table, a mail account's file, a shared module.
  The mount puts the fixed directories right (§5) and nothing else. (The added trusted
  roots are pinned by a hash kept in the configuration, so a change to that file is caught
  whatever its mode.) Checking the rest is the tool of §2.1.

## 8. Who a running thing is

| What runs | Its credential |
|---|---|
| A shell, and every job it starts | Its user's (as built: `files_cred()`) |
| An SFTP session | Its user's (as built) |
| A native program | Its starter's, root's too, as in Unix (native.md §10, question 1); "nobody" until 2026-12-31 |
| A script in Lua or Python | Its starter's, root's too (decision 3); root's were "nobody"'s until 2026-12-31 |
| The boot script | Root's |
| A user's scheduled task, a command line or a Lua task | That user's (§8.1) |
| A command line, an `sh` script or a Lua task in root's schedule | Root's (§2.1, point 6) |
| The firmware (the log, the layout, mail's account files, the manual and zone installs' fixed paths) | The system's |

- **One mapping, used everywhere a script starts:** a script gets the credential of the
  shell that starts it. That covers `lua <file>` typed in
  a shell, a `lua` line inside a script that `sh` runs, and both inside a scheduled entry,
  whose runner shell is the entry's user.
- **The credential is kept in the job**, not looked up from the shell when it is needed: a
  `lua -b` script and a scheduled one have no shell, or outlive theirs.
- **The system's credential is for paths the firmware names itself.** A path that a user
  typed, or that came from a file a user can write, is opened with that user's credential,
  never the system's: otherwise a command becomes a way to read through the firmware what
  the user may not. Today the fixed credentials are used in about 60 places outside the
  layer; each is checked against this rule in step 4, and a lint keeps the list (§14).
  `samepath.c`, which asks as "nobody" today, takes the caller's.
- **Lua on the second core** already sends its file calls to the first with a credential in
  the call (ext4.md §4.6, rule 9); the script's replaces the fixed one.
- **Who may start Lua at all** is the gate's (groups.md §5): `/sys/bin/lua` is tested with the
  *starter's* credential, in the one place every start goes through, before the script's
  own credential above is taken.
- **`kill <id>`** (`core1 stop` before) is for who started it, and root. **`ps`** (`core1` before) tells everyone
  that something runs, its name, whose it is and how busy it is; its path and arguments are for its starter and root
  ([ps-kill.md](ps-kill.md) §4).
- **`user del`**: the user's sessions end (as built) and their jobs with them; a Lua script
  and a mail session of theirs are stopped; their scheduled entries are removed; their
  home and their mail stay, under the uid's number (§5, §9); the credential record that
  anything late may still point at becomes "nobody"'s, so nothing runs on with a removed
  user's files.
- **A user with no credential record doesn't log in.** The table holds 16 uids since the
  board started and gives out "nobody"'s when it is full (`files_cred_of()`): harmless
  today, but with owners that user would lose their own files and gain "nobody"'s. The
  login is refused, saying the board needs a restart; 16 is 7 users and 9 removals.
- **A start without a shell says whose it is:** the boot, root's schedule or a user's entry (`script_by_t`). The start
  looks at it again: a uid that isn't what the kind says, "nobody", or one that is no user now is refused. So a
  value that was never set starts nothing, and never as root.
- **`sos.reboot` and `sos.dmesg` are for a script with root's rights,** as `reboot` and `dmesg` are root's.
- **A root script loads only code that is root's alone** (the user, 2026-12-31: no exceptions, in every language). `require`
  and `import` ask core 0 for a file as a module (`SCRIPT_READ_MODULE`), and core 0 asks the question of §8.1 about it
  right after the open, in one pass, so nothing can be put in its place between the two. It is asked again each
  time the file is opened again, and the file is compared with the one the first piece came from. Why: the directory where root
  stands is on the module path, and in a shared one anybody could put a module that is then run as root.
  - It is core 1 that says "this is a module". That is enough: the rule is there for an honest script of root's. A
    hostile one has root's rights already.
  - What a script reads and then runs itself (`load`) is data to core 0. So an app's launcher isn't covered for its
    main program. The manual says so.
  - Anybody can stop a root script with a file that has the name of a module it looks for and doesn't have elsewhere, where
    root stands. That is the price of refusing instead of passing over it: who passes it over would never
    learn that it is there.
- **What a root script changes in `/sys` and `/var/conf` is in the log,** as what a root shell's commands and a program of root's
  change is.
- **Root's files are the whole board.** A root script can write root's schedule, so the box (script-box.md) keeps it from
  memory, and not from the board.

### 8.1 Scheduled tasks

Decision 4. Today root alone adds entries, every task runs as "nobody", and anyone lists
the table and stops the running task ([cron.md](cron.md)).

- **One table, each entry somebody's.** The table stays 16 entries in one file,
  `/var/conf/cron.tab`; an entry's line gains `user=<uid>` beside `limit=<n>`, and a line
  without it is root's. The file is root's, 0600, and
  so are the `.part` and `.old` it is saved through, which are made private (§3) and are in
  the mount's repair. The firmware writes it for whoever ran the command, as it writes a
  mail account's file: users never open it. A user's text now goes into a file of root's,
  so a line with a control character is refused.
- **Every `cron` word works on the caller's own entries**: the list, `add`, `del`, `enable`,
  `disable`, `run`, `status`, and `stop` for a task of theirs that is running. Root works on
  all of them, sees whose each is, and adds one for a user with `-u`. `cron on` and `off`,
  which switch the scheduler, stay root's, and a user's `cron run` obeys them (today `run`
  works with the scheduler off, which is right for root alone). An entry's number is its
  place in the table, as today, so a user's own may be 3, 7 and 9.
- **Nothing of another user's entries is shown** by `cron` (while a script of one runs, `ps` tells everybody its name): the list, `status` (the running entry, the
  next ones, what is waiting) and the lines the table kept because it couldn't read them are
  filtered by owner; a number that is someone else's answers as a number that isn't there. A
  line the table couldn't read is root's: only root sees it, and only root's `del` removes it
  (today `del <n>` drops a kept line of that number too, and `add` may give out a number a
  kept line has). An entry's user comes from the file or from root's `-u`, never from what a
  user types after `cron add`. A full table says it is full, which tells a user that others
  have entries and no more (§12).
- **Limits.** An ordinary user has at most 4 entries, and the ordinary users together 12, so
  4 are always root's to use. A user's entry has the default time limit, 10 minutes, or
  less; root's may have up to a day, as today.
- **A task runs as its entry's user**: the runner's shell is given that user after it is
  bound (`shell_bind()` alone makes it "nobody"), so the line has that user's commands and
  files and no more, and starts in that user's home. Everything that resolves a task's
  paths starts there, at adding as at running: the runner's directory, the check of an
  `sh` script, a Lua task's line and `script_host_start_bg()` all start from `/` today, so a
  user's `sh tasks/x.sh` would have meant `/tasks/x.sh`. A Lua task has no runner shell
  (`cron_port_lua_start()`): the entry's uid goes with the start, and the script gets its
  credential by §8's mapping. A run whose user can't get a credential record (§8) is
  refused and logged, where the table today would hand it "nobody"'s.
- **Root's entries run as root** (§2.1, point 6), as in Unix, where today every entry runs
  as "nobody" and `cron add` refuses a line that needs root (users.md §8.3, §13). A line of
  root's may be anything root may type over SSH: the runner is not the console, so the six
  things of users.md §8.2 stay refused. The check at adding and the one when the table is
  read ask as root for root's lines (they ask with no rights today, and would set such a
  line aside). What it costs: a script in root's schedule that someone else can change is
  a way to root, kept shut by its owner and mode alone, and by those of the directories
  above it. So a file that someone else can change is refused, at `cron add`, at each run and in the list (below).
- **A table from before is never read where it lies** (§2.2): it is on a card that isn't
  adopted, from which nothing runs (§6). After `sd adopt` root's entries are loaded off and
  the others removed (§6). A table root copies back onto a formatted card is read: its
  lines carry no user and are root's, and run as root. Root reads it before copying it
  back (§2.2).
- **The runner asks nothing and takes nothing over.** A question stops a task today. A root
  runner must also never take over a root shell's idle question (`question.c` lets one root
  take another's).
- **A change a task makes is recorded as the task's**: `by root (scheduled entry 3)`, or the
  user's name the same way, where the record's tail today has only a session to name.
- **The entry's user must be a user**, tested each time the table is read and each time an
  entry starts, not only at `user del`: the table is on the card, and a card can be away
  when a user is removed. An entry whose uid belongs to no user now is dropped and logged.
- **What a line may be** is tested each time it runs, as its user: a user's line that needs
  root is refused, and a script it names (`sh <file>`, `lua <file>`) must be readable and
  executable by whoever it runs as (§3), wherever it is. `cron add` makes the same test,
  with the same directory to start from, so that a mistake shows at once; the test that
  counts is the one at the run. Whoever schedules a script that someone else can change
  has given that someone their rights at every run: Unix says the same of a crontab.
  `cron add` warns when the script, or a directory on the way to it, is writable by anyone
  but the entry's user and root. For a user's entry it doesn't refuse. For root's it does, and so does each run, for
  `sh` scripts, programs, Lua tasks and a `lua` line in an `sh` script; the list says which file and what to do. The boot script is refused the
  same way: in the log at the boot, and at the top of root's `cron`.
- **Output.** A user's task appends its output to `cron.log` in the user's home, as the
  user; past 64 KB the file becomes `cron.log.1` and a new one starts. For a Lua task the
  output is what the script prints and logs, which the host sends to the board's log today
  and sends to the file for a user's scheduled script. The log gets one line for each run,
  with the entry, its user and how it ended, and none of the output. Root's tasks write to
  the log as today.
- **What a user can't read in the log is said to the user**: an entry switched off after a
  crash (the marker that names the task running at a watchdog reset, cron.md) and a run
  that was refused or skipped show in the user's own list, and a refusal goes to
  `cron.log`.
- **Turns.** One task runs at a time on the board. Today an entry that comes due while
  any task runs is skipped (`due()`), which was fair while every entry was root's: with
  users' entries, one user's task every minute would make root's entries skip. So an entry
  that comes due waits: root's first, then one per user in turn, the user who ran longest
  ago first. Root's entry waits at most for the task that is running, which is at most a
  user's time limit. An entry that comes due again while it still waits is skipped once and
  logged.
- **What ends a user's entries:** `user del` removes them, and stops the one that is
  running. `sd adopt` removes every entry that isn't root's and switches root's off, and a
  card not yet adopted runs none at all (§6): the table is on the card, and its uids are
  the card's.
- **The record:** root's changes to the table are recorded as today, and say whose entry it
  was. A user's change to their own entries is logged with who made it.

## 9. Mail

Decision 5, and §2.1's points 7 to 9. Today root adds an account and every user then uses
every account; accounts and mail are in one set of directories for the board.

- **A directory per user.** A user's account files are in `/var/conf/mail/<uid>/`, and
  everything else of theirs in `/var/mail/<uid>/`, which is the user's, 0700, and holds
  today's shape one level down: `<name>/` (the Maildir), `_state/<name>/`,
  `_drafts/<name>/`, `_out/<name>/`, `_saved/<name>/`. Root's are under uid 0. One closed
  directory keeps all of a user's mail private.
- **Every file call for an account runs with its owner's credential**, whoever typed the
  command. Mail uses the caller's today (`files_cred(sh)`), which would leave root's files
  in alice's directories whenever root synced or saved for her, and her own flagging,
  moving and deleting, which rename files, would then be refused.
- **One resolver gives an account's paths.** About a dozen places build paths under
  `/var/mail` from the macros of `cardpaths.h` today, the mark a reply leaves on the
  message it answers among them. Each takes its paths from one function of (uid, name),
  which is also what reads `<user>/<name>` for root. Tab's completion of account names
  lists the caller's own.
- **Names are each user's own.** Two users can both have an account `work`. A user names
  only their own accounts; another user's doesn't exist for them.
- **Anyone adds an account, for themselves**: `mail add <name>` asks its questions and the
  account is the caller's. `mail remove` and `mail sent` are the owner's too, where all
  three are root's today.
- **No limit on how many** (§2.1, point 8): accounts are a matter of card space. The cap of
  16 in `mail_store_each()` bounds how long `mail accounts` holds the board, reading every
  account's file in one go; the listing becomes a job that does a little each pass of the
  main loop, as `ls` is, and the cap goes.
- **Root uses any account** (§2.1, point 9), naming it `<user>/<name>`, or `<uid>/<name>`
  for a user who is gone: every mail command, and `mail add <user>/<name>` for an account
  made on a user's behalf. `mail accounts` shows root everyone's.
- **`mail owner <user>/<name> <user>`** (root) gives an account to another user. It takes
  the board's one mail session and is refused while that is busy. In order: the new
  owner's account file is written, sealed for them and marked as arriving; the files are
  given (one inode written per message, as a card job with its count shown); the
  directories are renamed into the new owner's; the mark and the old file are removed. Run
  again after a power cut, it finds the mark and goes on. Without the mark it is refused
  if that user has an account of the name. A mail reader that has the account open holds
  paths, not a lock: its next act finds them gone and says the account has moved.
- **The store finds the directory from the caller.** `mail_store_load()` and the store's
  other calls take `who` and build the path from its uid; only root's may carry another.
  They read account files with the system's credential, as today, and now write them with
  it too (a write goes as the caller today, which a user can't do under `/var/conf`): the
  uid comes from the session and the name is checked (`mail_name_ok()`), so nothing a user
  types chooses a directory. §14's lint lists it as the firmware acting for a user.
- **The password's seal binds the owner.** The sealed password's associated data (the
  fields `mailseal.h` binds today: the name, both servers and ports, the login, the sender)
  gains the owner's uid, as version 3 of the account file. The key stays one per board. An
  account file copied or moved into another user's directory on a computer opens nothing,
  and on a card from another configuration no seal opens at all (§6).
- **Nothing is moved at the upgrade** (§2.2). A card from before is formatted, and each
  user adds their accounts again; the messages sync again from the server.
- **A store in the old shape is refused, not read.** A card formatted between steps 3 and 6
  of §15 can hold accounts in today's shape, which a dev board needs while the mail reader is
  tested. In that shape `/var/conf/mail` holds an account's file at its top, or
  `/var/mail/_state` holds an account's state; in the new one each holds only directories
  named by a uid. When mail finds either it does nothing and says so: root removes the
  contents of both and adds the accounts again. That is a test, not a conversion, and it
  can't take an account named `1000` for a user's directory. `sd format` stops making
  `/var/mail/_state` in step 6, and an empty one that an earlier format made is removed at
  mount, so a card with no accounts is never refused.
- **Only version 3 account files are read.** A version 2 file (no owner in its seal) is
  refused wherever it is. `mail owner` seals the password again for its new owner, without
  asking for it.
- **One question at a time.** `mail add` and `mail remove` each ask, and the board keeps
  one such question's state for each (users.md §8.1). Now that every user may ask, one user
  could hold them shut for the rest. Today's rule (a question idle for 5 minutes may be
  taken over, root from root) goes by the last key typed, which a key every four minutes
  defeats. For an ordinary user's question the clock is the question's age: 5 minutes after
  it started, anyone who asks takes its place. Root's keep today's rule.
- **`user del`** leaves the user's mail where it is. Root reaches it by the uid's number,
  and gives it away or removes it.
- **One mail session at a time** on the board stays (§12). The refusal names no account.
- **Nothing in `mail add` was safe only because root ran it** (review, §17): it takes any
  server and port already, and a certificate the board doesn't trust is refused with a hint
  to ask root.
- **The mail reader being built now** ([mail-reader.md](mail-reader.md)) lists accounts
  through the store and keeps copies of an account's paths; it moves onto the resolver
  with the rest. Its session needs to know before step 6.

## 10. Commands

New, and changed in what they show:

```text
ls -l [<path>...]             the listing with mode, owner and group before size and date
chmod [-R] <mode> <path>...   (the owner, root) 644, or u+w, go-r, a=r, +x
chown [-R] <user>[:<group>] <path>...  (root) a new owner, and group
sd adopt                      (root) take this card's owners as this configuration's (§6)
mail add <name>               an account of the caller's (was root's)
mail ... <user>/<name>        (root) any mail command, on that user's account
mail owner <user>/<name> <user>   (root) give an account to another user
mail remove, mail sent        the owner's, and root's (were root's)
cron, cron add, del, ...      the caller's own entries (were root's; the list was open)
cron add -u <user> ...        (root) an entry for that user
```

- **`ls`** without `-l` is as today. (2026-12-23: `ls` now lays its output out as GNU `ls`
  does, names alone without `-l`; `src/files/ls.c`.)
- **`sh <file>` and `lua <file>`** refuse a file that whoever runs it may not execute,
  saying that `chmod +x` marks it (§3).
- **Root's changes are recorded** (users.md §8.4): `chown`, a `chmod` by root of a file that
  isn't root's, `sd adopt`, `mail owner`, what root does to another user's account or
  scheduled entry, and every change to root's own schedule, as today.
- **SFTP** reports each file's real mode, owner and group, where it says 0755 for everything
  today. A client's `chmod` is carried out for the owner and root; a change of owner is
  refused to anyone but root (both are silently ignored today). An upload takes the mode the
  client sends under the mask of §3, so a file that was private on the laptop is private on
  the board, and a script that was marked there is marked here.
- **`tar`**: an archive records each file's mode and owner. Extracting gives every file to
  whoever extracts, with the archive's bits under the mask of §3. A date
  it can't set on a directory that was there and isn't the extractor's is passed over
  quietly. A directory the run made gets its date and mode after the last entry, by its path:
  only while the name still leads to that directory (its identity is kept and looked at in
  the pass that sets them, [archives.md](archives.md) §6.5).

Gates that move (decisions 4 to 7):

| Command | Today | Becomes |
|---|---|---|
| `reboot`, `poweroff` | anyone | root (a line of root's schedule runs as root) |
| `core1 stop` (now `kill <id>`) | anyone, any script | the script's starter; root |
| `cron` (the list), `cron status`, `cron stop` | anyone, every entry | the caller's own entries; root, all |
| `cron add`, `del`, `enable`, `disable`, `run` | root | the caller's own entries; root, all |
| `mail add`, `mail remove`, `mail sent` | root | the account's owner; root |
| every other `mail` command | anyone, every account | the account's owner; root |
| `dmesg` | anyone | root |
| Lua's `sos.reboot`, `sos.dmesg` | any script | a script of root's (§8) |

What stays open to every user: `who`, `ssh`, `user`, `key list`, `config`, `wall`, `chat`,
`logger` (rate limited, and named), `sd info`, `load`, `mem`, `uptime`, `temp`, `power`,
`health`, `timectl` and `timectl sync`, `net`, `ping`, `http`, `fetch`, `man`, and a shell's
own `jobs`, `kill`, `fg`, `bg`, `attach` (already per user: users.md §5.4).

## 11. Room kept for root

- **One SSH session.** Ordinary users hold at most 2 of the 3 sessions; the third is taken
  only by a login as root. On a Pico Plus 2 W, with 4 places for shells and 2 for SFTP (the user,
  2026-12-24), they hold at most 3 shells and 2 SFTP sessions, and the fourth shell is root's. With
  both SFTP places taken root gets no SFTP session either, but has the shell to end one from
  (`logout <n>`). This is the open item of users.md §13: without it users can keep root out from
  afar. The guarantee covers logged-in users: it is decided where the login is
  verified, so a refused user has a failed login (penalized like one) and no session. A
  connection that has not logged in yet, from anyone, can't keep the slot: when all are in
  use, a new connection takes the place of one older than 2 s (5 s once it has offered a
  listed key), and one that ends without a login then counts twice toward its address's
  penalty (#1448; `src/ssh/README.md`). The limits are per address: the slot is available to
  root, not guaranteed, and the console is always a way in.
- **Card space and file count.** When less than a reserve is free (the larger of 16 MB and
  1% of the card, a first figure, and the same share of the card's inodes, whose number is
  fixed at format), a write or a create under an ordinary credential gets `FS_NOSPC`; root
  and the log go on. Otherwise one user can stop the log by filling the card, or by making
  small files until none can be made. The file handle keeps one bit for this from its open,
  since `fs_write()` has no `who`.
- **The open-file table.** It holds 16 files and 32 handles for the whole board. The last 4
  files and 8 handles (first figures) are for root's and the system's opens, so that three
  users with everything open can't stop the log or root's `ls`. SFTP's own count of open files
  and directories (`src/ssh/sftp_fs.c`) keeps its last 2 for root in the same way.
- **One network connection.** Ordinary users hold at most 2 between them, whatever opened them
  (`http`, `fetch`, `sos.http`, a program, `ssh`); root may open one more, and the time sync always
  has its own (`src/tls/tls_admit.h`). A connection still needs its free memory, which on a Pico 2 W
  may be missing for a third. Root alone may hold all three, and then every ordinary request is refused
  until one ends. It doesn't keep one ordinary user from holding both, and the others
  from the network, until root ends that program (§12, shares).

## 12. What this does not protect

- **A card in someone's hand.** A plain card's owners and modes mean nothing in a computer
  (ext4.md §3); encryption is what protects a card at rest. A card that has been edited
  elsewhere and put back is root's problem; §5's repair at mount limits what such a card
  can do, and that is all.
- **The card's id is no authenticator.** It is public: anyone who can read `/sys/owners` from
  an adopted card can write it onto a crafted card, and that card's `cron.tab` and autorun
  would then run. Encryption is what protects a card, not its id.
- **Shares.** The heap, the processor, the 16 open files, the network
  connections, the background jobs and the card's
  space beyond §11's reserve are first come, first served. One user can slow the board or
  fill the card for the others. The same goes for the three things the board does one at a
  time: a Lua script, a mail session, a scheduled task. A user's task is stopped at its
  time limit and takes turns with the others' (§8.1); beyond that, root can stop each.
- **Knowing who is there.** Every user sees the other users' names, sessions and addresses
  (decision 8), and `wall` reaches everyone.
- **Root.** Nothing here limits root, or the serial console. Root reads every home and every
  account's mail, and may use every account, a user's own included; nothing records a read:
  the record is of changes (users.md §8.4).
- **`..` leaves a directory untested** (§4): a path can show that a directory exists that
  the caller can't search, and nothing else.
- **A wrong mode in root's trees.** With the path rule gone (decision 2), a file or
  directory under `/sys` or `/var/conf` that root leaves writable is writable.
- **What root chooses to run, and to schedule.** Root may run any executable file, a
  user's included (§7); a root shell says so in one warning line before it runs (`sh`,
  `lua`, `native`) or installs (`timectl zone install --from`) a file that isn't
  root's or that group or others can write, and goes on (`files_warn_untrusted()`). Root's schedule doesn't: there nobody reads the line, so a program or
  script that someone else can change is refused at each run (§8.1), and the boot script at the boot. Nor does root's `make`
  read a Makefile, or a file it includes, that someone else can change (the user, 2026-12-31): its lines would run as root.
- **A user's script in a shared directory** loads the modules someone else puts beside it (§5). Root's refuses them (§8).
- **A user's own mistakes.** `chmod 777` on a home, a script run from another user's
  directory, a key shared between two people.

## 13. Cost

To be measured in step 3, before the test is switched on, and again after:

- **Card reads:** none added for the directories on the way; one inode for the last name
  before the act, which the act then reads again from the cache (§4). A create writes the
  owner and mode in the transaction that makes the inode. `mail owner` and `chown -R` write one
  inode per file.
- **Time:** one comparison per directory on a path. Measured with `tools/board/bench.py`
  before and after on a listing, a deep `tar`, and a mail sync; a step that slows any of
  them by more than 5% stops and comes back here.
- **RAM:** nothing per file and nothing per handle but §11's bit; a few dozen bytes for the
  reserves' counts. The credential table
  exists.
- **Flash:** the comparison, three commands (`chmod`, `chown`, `sd adopt`), `ls -l`, SFTP's
  real attributes. No figure yet.
- **The record:** nothing new in the flash configuration. A scheduled line gains its user
  (the table's size on the card grows to hold it); an account's file changes only its
  version, since its owner is where it lies and in its seal.

## 14. Tests

- **Host, the comparison:** a table of class against bits against call, with the sticky
  cases, root, the system and "nobody".
- **Host, the layer:** every row of §4 as three users (alice, bob, root) on the in-memory
  backend and on ext4, with the test that compares the two backends call by call
  (`test_fs_diff`) run under an ordinary credential as well as root's.
- **Host, the layout:** its repair at mount; a user's three directories made at `user add`
  and at mount, and one with the wrong owner left alone; a forged staging set, swept as its
  directory's user and refused; a file made private that is never seen wider; the mask on a
  copy, an extracted archive and an upload of a 0777 file, by a user and by root; `cp` onto
  a script that is there.
- **Host, the card's id:** missing, another, ours; `sd adopt` with a new user who has a
  former user's number, and refused on a card without the file; a card that isn't adopted
  and carries files marked to run and entries of root's: nothing runs, and root alone reads
  it.
- **Host, running:** the execute flag as a table of who runs what (a user, root with no
  flag set and with one) for `sh`, `lua`, `lua -b`, a scheduled script and the boot script, and a module that
  needs read only; `FS_NOEXEC` only where the read right is there; a script swapped, given
  away or unmarked between two lines of `sh`, and between two pieces of Lua's read with the
  handle dropped; `lua -b` after its shell has gone; a `lua` line inside an `sh` script
  inside an entry, of a user's and of root's; a script in a shared directory with a module
  put beside it; a Lua script's file calls as its starter.
- **Host, schedules:** entries of two users and root (each sees and changes only their own;
  the limits; the turns, with root's entry waiting behind a user's task; the output file;
  a user's line that needs root, at adding and at running; a line of root's that needs
  root, which runs, and one that needs the console, which doesn't; root's lines loaded off
  after `sd adopt`; a kept line that a user's `del` and `add` leave alone; the runner refusing
  to take over a question; the record's words for a task's change; the warning for a
  script someone else can write; an entry whose user is gone; a path in a user's line,
  from the home); `user del` with a job, a script, a task and an account.
- **Host, mail:** accounts of the same name for two users; a user naming another's; root
  naming any, and the files root's sync and save leave in a user's account (the user's);
  `mail owner`, cut short at each of its steps and run again, and refused while mail is
  busy; the seal's refusal after a file is moved between users' directories, and of a
  version 2 file; accounts named `0` and `1000` beside users' directories; the text for
  the pager in the user's own directory; a long listing as a job; a user's question ending by its
  age.
- **Host, the rest:** the reserves, with users holding every file they can; the login
  refused when the credential table is full; the gates of §10 in the three-actor test that
  users.md §12 built.
- **Lint:** every use of a fixed credential (`FS_SYSTEM`, `FS_ROOT`, `FS_USER`) is on a list
  with its reason; a new one fails until it is added. So are the places that run a file
  from the card, the two of §4: each opens it "to run".
- **Board, a card from before:** a card the old image used, under the new one: mounted for
  root alone, SFTP's copy off showing the real modes, `sd adopt` refusing, then `sd format`
  and the copy back, with the boot script marked.
- **Board:** two users and root on a board with an ext4 card. Each user tries the other's
  home through every door: the shell's file commands, wildcards and Tab, the editor, `tar`,
  `fetch` into a file, SFTP and `scp`, a Lua script, a scheduled task of their own, and
  mail. Each adds an account and a task. Then the card moved to a board with another
  configuration.

## 15. Build plan

Each step is one pull request, reviewed, with the board run where it says. The goal of §1
holds for files and mail after step 7 and whole after step 8; until then each step closes
one door. No release is cut until step 8 has landed (§2.2).

First, two steps that store nothing new on the card:

1. **The gates** for `reboot`, `poweroff`, `dmesg`, `core1 stop` and `core1` (§10), with the
   exception for Lua (§8). Scheduled entries stay "nobody" for now, and until step 8 the
   runner alone may still `reboot` and `poweroff`, so that a scheduled restart keeps
   working. Until step 7 a user can still read the log's files directly; the commands are
   closed first because they are independent. Built: `cron_restart_allowed()` (cron.c) for
   `reboot` and `poweroff`, `cmd_dmesg()`'s own check, and `script_rights.c` for `core1 stop`,
   `core1` and the flag Lua's `sos.reboot` and `sos.dmesg` ask.
2. **A session kept for root** (§11), and no login without a credential record (§8).
   *Built:* `verified_cb()` in `sshd.c` decides both where the login is verified (a refusal is
   a failed login), and `session_login_ok()` asks again at the session's start; both use
   `ssh_login_admit_slots()` and `files_cred_own()`. SFTP serves only a session so admitted. The count is of the slots other ordinary users
   hold (shell or SFTP; detached shells hold none); root's sessions are not counted, so the
   users' limit is 2 whoever else is logged in, and three of root's are fine.

Then:

3. **Owners and modes stored and shown, nothing tested.** The create with its owner and
   mode (the lwext4 patch) and the mask; `ls -l`, `chmod`, `chown`; SFTP's and `tar`'s
   attributes; the two patterns of §5 that would drop a mode; the layout's modes at `sd format`
   and their repair at mount; homes and the per-user staging with its sweep, without the
   mail directories, which wait for step 6; the configuration's id and `/sys/owners`
   written by `sd format`, and a card without it mounted for root alone (§6, §2.2), so that
   the repair, the homes and the sweep never touch a card from before. Each dev board's card
   is copied off, formatted and copied back here, once. Until step 5 a card whose
   `/sys/owners` names another configuration (after `config reset`) has no `sd adopt`
   either: root copies it off and formats it. Shells and SFTP sessions start in the home.
   The first measurements of §13. A board behaves as before except that files have their
   makers' names. Built so far (part A): the create's owner and mode
   (`ext4_fopen_owned()`, `ext4_dir_mk_owned()`, ext4.md §5.2 item 10; `fs_made_owner()` and
   `FS_O_PRIVATE` in the layer, `fs_mkdir_flags()`), `fs_set_mode()` for the owner and root
   and `fs_set_owner()` for root, refused as busy on an open file, and `ls -l`, `chmod` and
   `chown` (`src/files/modes.c`). Part B: SFTP's attributes (the real mode, uid and gid),
   SETSTAT through `fs_set_mode()` and `fs_set_owner()`, an upload's mode under the mask
   (`src/ssh/sftp_fs.c`); `tar` records modes and owners and extracts the bits under the
   mask; every `.part` and staged `.new` is made private and takes its mode before the
   rename (`fs_take_mode()`; an extracted file's `.part` as it closes, `fs_close_as()`, §5; the
   temporary `tar x` and `unzip` make in the target directory for
   a deep file stays private there, and the file takes its mode after the rename: archives.md
   §6.4); root's `chown` and `chmod` of another's file are recorded. Part C,
   and with it step 3 is built: the layout's modes at `sd format` (`stage_make_layout()` over
   `stage_layout()`, `src/files/stage.c`) and `/sys/owners` with the configuration's id
   (`cardkey_owners_id()`, `src/files/cardkey.c`: HMAC-SHA256 keyed by the owner secret over
   its own label, `sdcrypt_owners_id()`); at every mount `owners_mount()`
   (`src/files/owners.c`) compares it and tells the layer (`fs_set_card_owners()`), which on a
   card that isn't adopted refuses every ordinary credential in `fs_open()`, `fs_stat()`,
   `fs_opendir()` and every changing call (`card_refuses()`, `src/fs/fs.c`), with §6's words
   from `fs_strerror()`; on an adopted card it repairs the layout, makes or puts right each
   user's home and `/var/tmp/<uid>`, and sweeps each of those as its user. Until step 5 the
   words for a card of another configuration say to copy off and format. Cron
   (`cron_port_card_adopted()`) and the boot script start nothing from such a card. `user add`
   makes the home (`sdcard_owners_user_added()`), `user del` says the files stay; shells and SFTP
   start in the home (`files_home_dir()`); `stage_dir_for()` takes the credential; mail's view
   files are in the user's staging directory; `cron.tab` is written private.
4. **Who runs what** (§8): a Lua script's credential, the fixed credentials checked one by
   one with their lint, `user del`.
   *Built:* `program_uid()` (`script_rights.c`) maps the starting shell to a uid (root's scripts to "nobody" until
   2026-12-31); `start_job()` (`script_host.c`) keeps
   `files_cred_own()` of it as the job's `cred`, refusing the start without a record,
   and every file call core 0 serves for the script is made with it (`script_held_t.who`,
   `script_hash_file()`, `samepath_move()`, `fs_may_change()` for writes). `samepath_move()` and
   `rm_cwd_within()` take the caller's credential. The fixed credentials outside `src/fs`, 62
   uses, were checked one by one: those that served a script or a typed path took the
   script's or the caller's, the rest name the firmware's own paths (the log, the layout,
   homes and staging, `cron.tab`, the roots file, the manual and the zones, and mail's
   account files until step 6) and are listed with their reasons in
   `tools/lint-fixed-creds.allow`, which `tools/lint-fixed-creds.py` (`just lint`) holds the
   tree to. `user del` stops a script of the user's (`script_host_stop_user()`) and turns their
   record into "nobody"'s (`files_cred_removed()`, `files.c`; the uid gets none again until the
   restart); their sessions end at sshd's next pass, and their jobs, a mail command among them,
   with the shells. The lint's second half of §14, the places that run a file from the card,
   comes with the execute flag in step 7.
5. **`sd adopt`** (§6), for a card whose `/sys/owners` names another configuration, and
   the reserves (§11).
   *Built:* `owners_adopt()` (`src/files/owners.c`, host tested in `tests/test_owners.c` and its
   ext4 twin) does it in §6's order and `cmd_adopt()` (`sdcard.c`, root's) calls it with the
   caller's credential, which it asks again: the homes (a directory of `/home` is kept only if
   a user has its name and its owner's uid; any other is given to root by `stage_put_right()`
   at 0700, and not walked), the per-user mail directories (step 6 filled in
   `adopt_mail()`: each `/var/mail/<uid>` is kept only where its home was, else given to root
   at 0700), every scheduled entry switched off in the file (`cron_switch_all_off()`, `cron.c`, which refuses
   a table with lines that don't load, since those can't be switched off in their text),
   every `/var/tmp/<uid>` emptied whole as the system (`empty_tree()`, which removes links and
   directories too and fails before the id if it can't), an entry of `/home` that isn't a directory
   given to root, the top-level entries that aren't root's
   named, then the id written to `/sys/owners` last and `owners_mount()` run on the card, which
   reads it back and repairs, makes the homes and sweeps as a mount does. A step that fails
   stops before the id is written, so `sd adopt` can be run again. A card without the file is
   refused with the words of §2.2, and the not-adopted words for another configuration's card
   now say `root runs 'sd adopt'`. Root's change is recorded as `chown`'s is
   (`shell_log_change()`). The reserves are in the file layer: the backend's `room()` (ext4's
   superblock counts, in memory, or `fs_mem`'s) gives the card's size and free space and its
   inodes, cached in `fs.c` and read again when the estimate gets within twice the reserve of
   the line, after 1 MB written or 64 files made, and at a card change; an ordinary
   credential's `fs_write()` (by a bit the handle keeps from its open), `fs_seek()` past the end
   (the gap is zeros on the card), create and `mkdir`
   that would leave less than the larger of 16 MB and 1% of the card, or the same share of the
   inodes, is `FS_NOSPC`, and a card under 64 MB (four times the floor) keeps no reserve. The
   open-file table gives an ordinary open 12 of its 16 files and 24 of the 32 handles
   (`FS_ROOT_FILES`, `FS_ROOT_HANDLES`): past that is `FS_NFILE`. The lint
   (`tools/lint-fixed-creds.py`) also holds `FS_CRED_ROOT` and a `files_cred_own()` or
   `files_cred_of()` called with a number or a root-uid macro to the same list.
6. **Mail per user** (§9): the resolver, the owner's credential for an account's files,
   root's naming of any account, `mail owner`, the listing as a job. `mail add`, `remove`
   and `sent` stay root's for this step. Nothing is moved: a store in the old shape is
   refused (§9), and on each dev board root removes it and adds the accounts again. The
   session building the mail reader is told before it starts.
   *Built:* `src/mail/mailpath.c` is the one place that builds an account's paths and the
   resolver (`mail_ref_parse()`: `work` is the caller's own, `<user>/<name>` and `<uid>/<name>`
   are root's to type, and the words never say whether another user has one); the
   `mail_ref_t` it makes carries the owner's credential (`files_cred_own()`, root's for uid
   0), and `mail_cmd.c`, `mail_read.c`, `mail_send.c`, `mail_save.c`, `answered.c`, the
   reader, `change.c` and the sync all take their paths and their `who` from it. The
   caller's uid is the shell's, cron's runner included: it is nobody (§8.1), who has no
   accounts, so a scheduled mail command finds none and can't name another's; scheduled mail
   waits for step 8's schedule per user. The account file is version 3 (the owner
   in the seal's associated data, not in the file); versions 1 and 2 are refused. The store
   writes the account file as the root shell that runs `mail add`, `sent` or `remove` and then
   gives it to its owner with the system's credential (`give_to_owner()`), 0600 in a root 0700
   directory, and reads as the system, as the note says. `mail accounts` is a job (a walker,
   one account a pass; the cap is gone, the reader's own list keeps 16), and shows root
   everyone's as `<user>/<name>`. `mail owner <user>/<name> <user>` (`mail_owner.c`, root's)
   follows §9's order: the new file sealed again and marked (`<name>.from` holds the old uid),
   one inode given at a time with the count every 500 files, the five trees renamed, then
   the old file and the mark removed; run again it goes on from the mark. A store in the old
   shape (a file at the top of `/var/conf/mail`, or anything in `/var/mail/_state`) is refused
   by every `mail` command (`mail_store_old_shape()`), and so is one that can't be read (it
   fails closed); the listing skips the `.from` marks and `.new` leftovers; `/var/mail/<uid>`
   is made private and the user's whoever makes it, and `mail owner` refuses a new owner's
   that is a link, a file or another user's, and puts theirs right to 0700; `sd format` no longer makes
   `/var/mail/_state` and the mount removes an empty one; the mount makes each user's (and
   root's) `/var/mail/<uid>` 0700 and theirs, as it does homes. Host tests: `test_mail_path.c`
   (the resolver), `test_mail_cmd.c` (the owner's files and modes, a user's own accounts, root
   naming any, cron, the old shape in both forms, `mail owner` whole, stopped and cut),
   `test_owners.c` and its ext4 twin (the mount's and adopt's mail directories). The dev
   boards' test tools (`tools/board/mail-test.py`, `bench.d/mail.py`) use root's uid-0 paths
   and were edited, not run.
7. **The test on** (§3, §4), the execute flag with it, and the path rule off (§7), in one
   change, so that at no commit do the rules that rested on the path rule rest on nothing.
   `mail add`, `remove` and `sent` open to users. The board tools and tests that write at
   the top of the card as an ordinary user move to its home, and those that run a script
   mark it first; on each dev board root marks the boot script and the scripts root
   schedules (§2.2). The second measurements, and the board run of §14 for files and mail.
   *Built:* the test is in the backends (`fs_ext4.c` `lookup()` for each directory's search bit
   and the file's own, `fs_mem.c` `walk()`/`has_access()`), through two comparison functions in
   `fs.c` that nothing else repeats (`fs_access_ok()`, `fs_sticky_ok()`, declared in
   `fs_backend.h`); every backend call takes the caller's credential (`who`, NULL for the
   firmware's own internal calls, which test nothing), the layer asks for the test before
   `FS_BUSY`. Owner, group, others, with the gid equal to the uid (the group class also matches the groups the credential carries, groups.md §3.1);
   root (`FS_CRED_ROOT`, `FS_CRED_SYSTEM`; the flag, never the uid: an unflagged uid 0 matches
   nothing of root's) passes all but running a file with no execute bit at all. A sticky
   directory lets an entry go only for its owner, the directory's owner and root.
   `files_write_allowed()`, `files_change_allowed()`, `fs_may_change()` and `path_is_protected()`
   as a rule are gone; `files_note_change()` only records root's changes in the auth log.
   *Running a file* is `fs_open()` with `FS_O_EXEC` (read and execute): a file with read but no
   x is `FS_NOEXEC` ("not marked to run: chmod +x"), one that can't be read `FS_ACCES`
   ("permission denied", which replaces "read-only" in the words). The places that run a file:
   `script_read_at()` (`sh`, a script's `sh`, cron's script lines and the boot script, tested
   again at each line), Lua's `script_held_read_id()` with the `run` flag (each read of a loaded
   script; the mark carries the owner and mode, so a file given away or re-marked meanwhile is
   `file_changed`), `script_host.c`'s `may_run()` (at `lua`, `lua -b`, cron's `lua` and the autorun
   at boot, which logs why it didn't start) and `cron_port_may_run()` (at `cron add`; the table
   isn't probed when it loads: the run's own open is the test that counts). §14's lint half is
   `tools/lint-fixed-creds.py` with `tools/lint-run-files.allow`: every `FS_O_EXEC` use outside
   `src/fs` is a listed function that opens with the token, every `script_command(`,
   `luaL_loadbuffer*(` and `luaL_loadfile*(` call is a listed site, and a stale entry fails;
   `tools/test/lint-fixed-creds-test.sh` holds the lint itself to this.
   *The path rule off (§7):* `path_is_root_only()`, `PATH_ROOT_ONLY_WHY` and the hints built on
   it are gone; a root shell's `sh`, `cron add`'s scripts and the `--from` installs take a
   file from anywhere (the installs stay root's). `mail add`, `remove` and `sent` are open to
   users for their own accounts (`alice/work` stays root's to type): the firmware writes the
   account file as `FS_SYSTEM` and gives it to its owner, and makes `/var/mail/<uid>` and
   `/var/tmp/<uid>` the same way, since their parents are root's (`mail_make_dirs()`,
   `stage_user_dir_make()`). The board tools (`tools/board/*`, `smoke.py`, `bench.d`) put
   an ordinary user's top-of-card files in the user's home (`Ssh.at_top()`, `to_board()`) and
   run a script only after `chmod +x`; edited, and checked against their fakes
   (`tools/test/bench-test.sh`, `board-scripts-test.sh`), not run on a board.
   *The two review points.* (a) `config reset` without a restart: `user_reset_all()` stops
   every user's running Lua script (`script_host_stop_user()`) and hands every credential record
   to "nobody" (`files_cred_removed()`) before the settings are erased; `user add` refuses a
   next uid that has no record (it was used before this boot) and says to restart first, so a
   new user can't be given an old uid while the old one's `lua -b` script or job still runs.
   (b) `/var/tmp` is root's 0755 in the layout (`stage.c`) and the mount's repair puts it right
   if it is anything else (test: `test_owners.c`, `var_tmp_stays_roots_and_the_mount_enforces_it`,
   with its ext4 twin).
   *Host tests:* `test_fs_layer.c` (every file mode by every class of caller, directories, search
   on each directory on the way, the execute words, sticky, owner calls), `test_script_fs.c`
   (the execute flag and the identity at each line; any path resolves), `test_script_held.c` (the
   run read and its mark), `test_cron_file.c` (the runner's test of a script), `test_cron.c`,
   `test_mail_cmd.c` (add, sent and remove as users), `test_user_cmd.c` (`config reset`), and the
   suites whose fixtures now belong to the user they run as (`tests/fs_own.h`). *Compiled only,
   not run:* the board's own code (`script_host.c`, `lua_core1.c`, `cron_board.c`, `shell.c`'s reset
   message), built in `build-release` with no warning; the board tools; the second measurements
   and the board run of §14 are not made.
   *After the review:* a root shell prints one warning line (`files_warn_untrusted()`,
   `src/files/untrusted_warn.c`) before `sh`, `lua` and `lua -b`, `man install --from` and
   `timectl zone install --from` take a file that isn't root's or that group or others can
   write, and goes on (§12); a mail command from a uid with no credential record is refused
   (`mail_ref_resolve()`); `..` read as text leaves its directory untested (§4).
8. **A schedule per user**, and root's entries as root (§8.1). A dev board's lines from
   before carry no user and are root's; they ran as "nobody" until then, so root looks at
   them when the step lands.
   *Built:* each table line may carry `user=<uid>` after `limit=` (`cron_sched.c`); root's are
   written without it, so a line from before reads as root's. `cron.c` gives each runner its
   entry's user after the bind (`shell_set_user()`, the user's home as its directory, the
   credential from `files_cred()`; a user with no record is refused, a user who is none is
   dropped, at the read and at the start); a Lua task passes the uid and name to
   `script_host_start_bg()`, whose script is the user's (a root entry's was "nobody"'s
   until 2026-12-31). `cron_is_runner()` implies nobody nowhere any more: mail's
   caller, `cron_restart_allowed()` (plain root) and the question rule (`io->unattended`: an
   unattended shell never takes another's idle question) use the shell's own user, and a change
   a task makes is recorded "by root (scheduled entry 3)". `cron add`, `del`, `run`, `enable`,
   `disable`, `status`, `stop` and the list are open to users for their own entries (another's
   number answers "no entry"); `on` and `off` and `add -u <user>` are root's; 4 entries a user, 12
   for the users, a user's limit at most 10 minutes; a control character in a line is refused (a
   forged `user=` can't be typed). `cron add` warns when a script isn't its user's or root's to change
   (`files_untrusted_why()`), and a root Lua task says so in the log at each run. *Since 2026-12-31* (the user)
   root's programs and `sh` scripts that others can change, or that have a directory above them that others can, are
   refused, at `cron add` and at each run (`cron_refuses()`). `sd adopt`
   (`cron_switch_all_off()`) switches root's entries off and removes every other; `user del`
   and `config reset` (`cron_user_removed()`) remove a user's and stop their task. Host
   tests: `test_cron.c` (per user, no reach into another's, as whom a task runs, credentials,
   limits, adopt, `user del`), `test_cron_sched.c`, `test_cron_file.c`, `test_owners.c`,
   `test_user_cmd.c`, `test_mail_cmd.c` (scheduled mail), `test_question.c`, `test_gates.c`.
   *Turns:* an entry that comes due while a task runs waits (`st.queue`, an entry at most once);
   root's first, then one for each user, the user who had a turn longest ago first; one due again
   while it waits or runs is skipped, said once and noted. *Output:* a user's goes to
   `cron.log` in their home as them (`cron_port_user_log()`, 64 KB then `cron.log.1`, the 10
   lines a second as before), a user's Lua script's too (`script_host.c`); the log has each run's
   start and end. *Notices:* a crash's switch-off, a skip and a refusal show in the owner's
   `cron` and `cron status`; a refusal is written to `cron.log`. A card not adopted loads none of
   its users' lines; `sd adopt` reads them to remove them. A line with two scripts warns for each.
   *Compiled only, not run:* `cron_board.c`,
   `script_host.c` (including its output to `cron.log`), `ssh_cmd.c`'s calls, `sdcard.c`'s log line. Also in this step: SFTP answers a refusal by
   the mode checks (`FS_ACCES`, `FS_NOEXEC`) as permission denied, not "no such file" or a
   failure (`sftp_fs.c`, and `wolfsftp-permission-denied.patch` for the server's own codes).

- **Between steps 3 and 7 the board shows modes it doesn't enforce**: a home says 0700 and
  anyone reads it. (The line `ls -l` and `chmod` ended with, saying modes are stored and not
  yet checked, went with step 7.)
- **The three orders that follow are about what code is on main together, not about
  releases.** With no release until step 8 a step needn't leave a board in shape for anyone
  outside, but it must still keep them.
- **Mail per user comes before the test goes on, not after.** With the test on and mail still in
  one tree for the board, a user could no longer write the state, drafts and saved
  messages that mail makes under `/var/mail`, which becomes root's (review, §17).
- **Users get their new commands** (`mail add`, `cron add`) **only once the test is on**
  and the card has its id. The first order had them before: a user's own mail and a task's
  output would have been written where everyone reads, and a card moved from another board
  would have run its entries as whoever has the number here (review, §17).
- **Root's entries become root's only in step 8**, after the card has its id (step 3) and
  `sd adopt` (step 5): before that,
  a table on a card from another board would run as root the moment the card is mounted
  (review, §17).

## 16. What this changes in other notes

Each is changed in the step that builds it, not before.

- **users.md §10** ("what doesn't change") is what this note ends, line by line.
- **users.md decision 8, and §8.1, §8.3**: "only a file in `/sys` or `/var/conf`", for a
  root shell's `sh`, a scheduled script and the `--from` installs, is dropped (§7). (Marked
  in step 7 in users.md, cron.md and fs-layout.md; ext4.md §4.1 and the "nothing checks owners" line the same.) The
  rest of decision 8, that Lua never has root's rights, went on 2026-12-31 (§8).
- **users.md §7, §8.3 and §13** ("cron's runner keeps the unprivileged credential", "cron
  is unchanged", "`cron add` refuses a line that needs root, and a script outside
  `/var/conf` and `/sys`"): root's entries run as root, a user's as the user (§8.1).
- **users.md §7**: a Lua script a user starts is no longer "nobody" (decision 3); a removed
  user's credential record becomes "nobody"'s where the note says it stays "with no
  rights"; "nothing checks owners or modes yet" ends.
- **users.md §8.1**: "mail accounts" and "scheduled tasks" leave the list of what is
  root's. (Mail's `add`, `remove` and `sent` opened in step 7; scheduled tasks in step 8.)
- **users.md §13**, open items: the session kept for root is here (§11). The idle limit for
  root's SSH sessions, a detached root shell's rights and a pin left driven are about root,
  not about users apart, and stay there.
- **ext4.md §4.1**: as it says, modes replace the path rule. **§12, decision 7** ("a card
  stays with its board"): `sd adopt` is a way for a plain card not to.
- **cron.md**: (marked in step 8 in cron.md and users.md) §2 and §8 (who a task is), §3.2 (a script's path must be root-only), §4
  (only the console writes the table and its scripts), §6.1 (the skip rule, the runner's
  directory), §6.2 (the refusals), §9 (the commands, `cron stop` for any session).
- **mail-reader.md** §2: "at most 16 accounts", and where accounts are listed from. (Done in
  step 6.)
- **fs-layout.md**: "everything else on the card is the user's own" becomes "is root's to
  hand out"; `/home` and the directories per user are new; `/var/lua` and `/var/man` are
  root's to change; staging "with the same protection as its target" (§3) becomes one
  staging directory per user; §3.1's `--from` paragraph.
- **email-sync.md and mail's other notes**: where accounts and mail are (§9). (Done in step 6:
  email-sync.md, email-send.md, email-mime.md, fs-layout.md, `docs/files.md` and `src/mail/README.md`.)
- **Words in the code and the manual that state the old rules** (done in step 7: the man pages
  `sh`, `cron`, `lua`, `mail`, `man`, `timectl`, `config`, `chmod`, `ls`, and the READMEs of `files`,
  `fs`, `ssh`, `edit`, `lua`, `tls`, `cron`, `mail` and `net`; `tools/man-install.sh` still says root,
  which `/sys` needs): `PATH_ROOT_ONLY_WHY` and
  the hints built on it, `man sh`, `man cron`, `man mail`, `tools/man-install.sh` and
  `tools/tz-install.sh`, and the READMEs of `files`, `fs`, `ssh`, `edit`, `lua`, `tls`,
  `cron` and `mail`.

## 17. The review of the draft (2026-12-17)

An independent reading of the first draft against the code. What it found, and where the
text answers it:

| Found | Answer |
|---|---|
| The sweep of the shared staging directory, run as the system at every mount, moves a forged set into another user's mail or into `/var/lua` | Staging per user, swept as that user (§5) |
| `sd adopt` listed only owners that are no user now, so a new user with an old number kept a former user's home | It gives homes and mail to root unless name and number both match (§6) |
| Nothing can make a file with a mode: a private file would exist as 0644 first | The create takes owner and mode in one transaction (§3) |
| A task's `reboot` and a script's `sos.reboot` and `sos.dmesg` contradict users.md, with no mechanism | Root's lines run as root (§8.1); one named exception for Lua (§8) |
| A full credential table turns a user into "nobody" | That login is refused (§8) |
| Users can fill the open-file table, and the card's inodes, and so stop the log | Reserves (§11) |
| "Busy" is answered before "not allowed" | The test comes first (§4) |
| A test placed beside lwext4's open would truncate first | Right after the walk (§4) |
| Steps 3 to 5 show modes nothing enforces | Said by the commands until the test is on; the steps split (§15) |
| The card's top and `/lost+found` are 0777, not 0755; old mail stays readable until given away | The mount narrows all three (§5) |
| The store's calls take no `who`; `user del` left a script and a sync running; root's new commands weren't in the record; `mail add` over old directories; `tar x` and a directory's date | §9, §8, §10 |

Checked and found sound: the removal directory is closed and hidden; a path isn't resolved
twice across a gap; the sticky and rename rules are Linux's.

The review read the draft's recommendations. Three decisions then went another way (2, 4
and 5), and a second review read §6, §7, §8.1, §9 and the plan as rewritten for them:

| Found | Answer |
|---|---|
| An entry due while a task runs is skipped today, so one user's task every minute would starve root's; a user's `cron run` ignores `cron off` | Entries wait their turn, root's first; `run` obeys `off` (§8.1) |
| A user's Lua task has no runner shell to bind to a user, and its output goes to the log | The uid goes with the start; the output to the user's file (§8.1) |
| A rule keyed on "this is cron's shell" would hold for a user's task too | The runner is its entry's user, and rights follow that (§8.1) |
| Entries outlive their user when the card is away at `user del`; user text goes into root's table | Tested at every read and start; control characters refused (§8.1) |
| The table's `.part` and `.old` would be readable; the list and `status` show every entry | Private files; filtered by owner (§8.1) |
| "16 accounts, as today" is a listing cap, not a limit | No limit; the listing becomes a job (§9) |
| The idle rule for a question is defeated by a key every four minutes | A user's question goes by its age (§9) |
| Users' new commands came before the test was on and before the card's id | The plan's order (§15) |
| The commands' own checks, SFTP's, and three readings of `FS_ACCES` weren't named | §7 |
| A user holding a file open to write keeps writing after `chown root` | `chown` of an open file is refused (§3) |
| The added trusted roots are pinned by a hash, so the draft's worry about their mode was wrong | §2.1 |

The second review also found three faults in a test this note had then: that a script root
runs be "root's all the way down" (a card with no id passed it before root could adopt;
`sh` reads a script by opening it again for every line; what "nobody else may write" means
for the group bits). The user then dropped that test with the rule it stood in for (§2.1):
Unix's model has none. What remains of the three is in §6 (the boot script doesn't run on a
card that isn't adopted).

A third review read §3's execute flag and §7 as rewritten after that decision:

| Found | Answer |
|---|---|
| Lua has no "open to run": the second core's script comes through the read that `sos.read` and `require` use, as "nobody", with the handle dropped after two idle seconds | The read carries "this is the script" and the starter's credential, tested at every open (§4) |
| `cp` and `tar` carried the source's write bits, so root's copy of a user's 0666 file stayed writable by the user | A fixed mask of 022 on everything made (§3) |
| `sh` opens its script again for every line, and what it compares ignores mode and owner | Tested at every read; owner and mode join the comparison (§3, §4) |
| "No file has an execute flag" is false for a card from a computer or another board; "nobody" is an ordinary credential | Nothing runs from a card that isn't adopted (§6) |
| A script in a directory others can write loads the module someone puts beside it | Said plainly; `cron add` warns (§5, §8.1) |
| A missing execute flag would be reported only in the log, which its user can't read | `FS_NOEXEC`, tested at the command, and said in the user's list and file (§3, §8.1) |
| Who "whoever it runs as" is, for `lua -b`, nested scripts and root's Lua | One mapping, kept in the job (§8) |
| A scheduled line's paths start from `/` | From the entry's user's home (§8.1) |
| `cp` onto a file that is there: two bullets disagreed | The file's mode stays (§5) |
| `sh f` needing the flag is stricter than Unix; the flag is no wall | Both said (§3) |

Checked and found sound: nothing else on the card is run as commands or code (no startup
file, no `source`, `dofile` and `loadfile` are absent, the table's lines and the install
bundles are read as data), and the two `--from` installs hold their source open across
their steps.

A fourth review read the answers to §2.1's points 6 to 8 as written into §8, §8.1 and §9:

| Found | Answer |
|---|---|
| Root's entries as root in the plan's first step would run a foreign card's table as root, and lines added to run as "nobody" would start succeeding | Root's entries become root's in step 8, after the card's id; a table from before is loaded off once (§8.1, §15) |
| With the test on and mail still in one tree, users can't write mail's state, drafts or saved messages | Mail moves a step before the test (§15) |
| Root's sync or save for a user leaves root's files in the user's mail | An account's file calls run as its owner (§9) |
| The move of existing mail, entry by entry, can't tell an account named `1000` from a user's directory, nor resume after a power cut | Whole trees, three renames each (§9) |
| The pager's file for a message's text is one place for all users | In the user's staging directory (§5) |
| Staged sets from before name the old paths | The old sweep runs once before the move (§5) |
| The store writes as the caller, which can't write under `/var/conf`; a version 2 file has no owner in its seal | Written by the firmware; version 2 read only in root's directory (§9) |
| `mail owner` cut short can't be run again; it doesn't take the mail session; a reader can't be seen | Its order, a mark, the session (§9) |
| A dozen places build mail's paths from macros | One resolver (§9) |
| A user's `del` drops a kept line of that number; a kept line has no owner | Root's, and left alone (§8.1) |
| The runner is "nobody" after its bind; "anything root may type" is too wide; a root runner could take over a question; the record has no words for a task | §8.1 |
| A task's paths start from `/` in four places; where a Lua task's output goes | The home, in all four; the file (§8.1) |

Checked and found sound: a user's line can't carry a second entry or a user into the table;
no file on the card stores an absolute path that the move would leave stale; a user's name
can't be taken for a uid.

Not reviewed: this last round's answers themselves (the order of §15 as it now stands,
`mail owner`'s steps). Since §2.2 (2026-12-19) the answers above about the layout's version, the
move of existing mail, staged sets from before, version 2 files and the table from before are
history: no
card from before is converted.
