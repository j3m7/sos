# Users and root: design note

> **Since 2027-01-01** `man install`, `tools/man-install.sh` and `src/man/man.c` are gone, and the
> firmware has no `man`. Where this note speaks of them it describes the time before.

> **Storage:** what this note says about schemas, tags and slots describes the record of its time.
> The settings are stored as [settings-store.md](settings-store.md) says now.

Status (2026-12-17): **all five steps of §13 are built** (the record and the commands, §4 and
§9; login by user, the shell's identity, and the names shown, §5, §6 and part of §9; the file
credential, §7; the rules that narrow, §8.1 and §8.3; and the gates, §8.1, §8.4 and the prompt).
Root over SSH has root's rights; §13 step 5 says what the build showed wrong in this note. The user
decided every question of §2 on 2026-12-16, the last after a review of the note against the code
(§3). Nothing is open.
This note covers identity only: who a session is, and what root may do over SSH. Keeping
ordinary users apart from each other (file owners and modes, mail, reading) is a later note,
after ext4 is the only file system ([ext4.md](ext4.md) §8, step 5): it is
[permissions.md](permissions.md).

## 1. The problem

Privilege in SOS is one bit, "this shell is the serial console" (`shell_io_t.admin`,
[src/shell/shell.h](../../src/shell/shell.h)). About 60 command checks and the file layer's
write check for `/sys`, `/var` and `/var/conf` read it. Everything that changes the board needs
someone at its USB port.

SSH has no users. Any login name is accepted, every trusted key is the same anonymous user, and
a key's comment is the only thing that tells two sessions apart. So no restriction can be lifted
"for the owner over SSH" without lifting it for all 8 keys.

The goal: a `root` user who logs in over SSH with keys of their own and may do what the console
does today, with the exceptions of §8.2, and named ordinary users who keep exactly what an SSH
session has today.

## 2. Decisions

| # | Question | Decided |
|---|---|---|
| 1 | Users, or a root flag on each key | Named users, each with a stable uid. The uid is what the file layer's credential (`fs_cred_t`) already has a field for, and what files will be owned by |
| 2 | What the SSH login name does | It selects the user, and the key must be listed for that user. A key alone never decides: with several keys in an agent, nobody becomes root by the order the client offered them in |
| 3 | One key for several users | Allowed, as in Unix. An owner with one key lists it for `root` and for their own user and chooses with the name. This protects against accidents, not against a stolen key. For that, a key marked `+sudo` instead of listed for root needs the console password too ([sudo.md](sudo.md)) |
| 4 | What the console is | `root`, behind today's console password. It stays the way back: removing the last root key can't lock the owner out |
| 5 | What stays on the console | Only what sets a board up or brings it back: `setup`, `config reset`, `passwd`, `rootsecret forget` and `burn`, `secure`, `bootkey add` and `revoke`, and `poweroff --halt` (§8.2). Everything else that is console only today moves to root |
| 6 | Root's rights over SFTP | The same as in root's shell: an SFTP session as root may change `/sys` and `/var/conf` |
| 7 | Who manages users and keys | Root only. A user adding or removing their own keys comes later, if wanted |
| 8 | Scripts in a root shell | `sh <file>` runs only a file in `/sys` or `/var/conf`, as `cron add` already requires (*dropped by permissions.md §7: any file marked to run, by its owner and mode*). Lua scripts stay unprivileged whoever starts them |
| 9 | The log's record of changes | Every change that needs root says who made it: the user, the key and where from |
| 10 | What an existing board's keys become | Nothing: they are dropped (§4.4). Only the development boards run SOS, and they are provisioned again |
| 11 | The log, and what root may do to it | Anything. Root means absolute control of the board: root may turn the log down, change its files, format or unmount the card. A log that root can't touch would need a copy kept off the board (syslog), which is a feature of its own (§3) |
| 12 | A prompt that shows root | `root@sos# ` in a root shell, `alice@sos> ` otherwise: the user, the hostname, and `#` for root (*until 2026-12-24 `sos# ` and `sos> `, with a fixed `sos`*) |
| 13 | The command directory of the `user-commands` branch | It follows the user, not the channel: root's is `/var/conf/bin` on the console and over SSH (§3) |

## 3. Notes on the decisions

- **Decision 11** replaced an earlier answer. The first design kept the log levels, the log
  files and `sd format`, `unmount` and `mount` on the console, so that a root session over
  SSH couldn't hide what it did. The review showed that the list could not be completed on the
  board: a card job leaves the card unmounted and `sd probe` erases it, `poweroff` (open to
  every session) unmounts it, and root can step the clock or name a time server of its own,
  which falsifies the times and brings rotation on. A rule with those gaps protects little, so
  it was dropped whole (the user, 2026-12-16).
- **What that gives:** after a `poweroff`, root can mount the card again from afar (`sd mount`),
  where today only the console or a reboot can.
- **Decision 12:** the board tools that read the prompt (`tools/board/boardio.py`) take both,
  and the prompts of older images.
- **Decision 13** matters only if the `user-commands` branch merges first. It gives the console
  `/var/conf/bin` and SSH sessions `/var/bin`, by channel.

## 4. Users and keys in the configuration

### 4.1 Users

- `root` always exists, with uid 0. It isn't stored and can't be removed or renamed.
- Up to 7 other users. A user is a name and a uid.
- A name is 1 to 16 characters: a lowercase letter, then lowercase letters, digits, `_` or `-`.
  Refused: `root`, the names the system shows for things that aren't users (`console`, `cron`,
  `lua`, `ssh` alone or followed by digits), and any name that starts as a key's type does
  (`ssh-`, `ecdsa-sha2-`, `sk-ssh-`, `sk-ecdsa-`), so that a key's type is never read as a
  user (§4.5).
- Uids start at 1000 and are never used twice while a configuration lives: the record keeps the
  next one to give out. A removed user's uid therefore can't come back as someone else, which
  matters once files have owners. `config reset` and a new provisioning start again at 1000,
  so a card written under the old configuration will name the wrong owners under the new one.
  Nothing checks owners yet; the later note has to solve it (an id for the configuration that
  the card records, for one).
- A user's gid is their uid. Groups exist since [groups.md](groups.md) (up to 8, named, kept in
  tag 37 of the record, their gids from the same counter); a user's name can't be a group's,
  and `nobody` is refused as the name of a user or a group. The file system tests them: a credential
  carries its user's groups (groups.md §3.1).

### 4.2 Keys

A trusted key is its blob, its comment and the users it is listed for, at least one. The limit
stays 8 keys. Removing a key's last user removes the key.

The comment stays a label for the key ("laptop"). It no longer names the person: the user does.

### 4.3 The record

Schema 13, with `min_schema` 13 ([config-format.md](config-format.md) §3.3). The meaning of a
trusted key changes, from "may log in" to "may log in as these users", so firmware that doesn't
know users must not use the record. It keeps the record and starts unconfigured, as for any
newer record it may not use; it can't edit the keys under a user list it doesn't see.

New fields, at the next free tags when this is built:

| Field | Value |
|---|---|
| a user (repeated, at most 7) | uid (u16), name (1..16 bytes, no NUL) |
| the next uid | u16 |
| a trusted key (repeated, at most 8) | blob length (u8), blob, comment length (u8), comment, then its uids (u16 each, one at least; 65535 among them: "may sudo", [sudo.md](sudo.md) §4.3) |

Tag 5, today's trusted key, is retired: no reader uses it (§4.4). A bad entry is dropped by
itself and the boot log says so, as [config-format.md](config-format.md) §4.1 does for every
field: a user whose name breaks §4.1's rule or whose uid or name is there twice, a uid on a key
that no user has (0 aside), and a key left with no uid. The record isn't refused for them: it
also holds the owner secret and the console password. It is refused whole only when its list
of fields is malformed, as today. `CONFIG_TLV_WORST_CASE` grows by about 300 bytes, to about 3,740 of the 4,032 a sealed slot
holds; the static check says so at build time.

The test build that fakes a newer record (`SOS_TEST_CONFIG_SCHEMA_BUMP`) moves from 13 to 14.

### 4.4 Records from before

A schema 12 record loads through the migration chain with every setting but its trusted keys,
which are dropped (decision 10): a key from before has no user, and nothing here guesses one.
The boot log says how many were dropped. The board then has no SSH until a key is added on its
console or it is provisioned again, as a board with no trusted key behaves today.

### 4.5 Provisioning and setup

- **`provision.conf`:** `ssh_key = <users> <authorized_keys line>`, the users separated by
  commas: `ssh_key = root,alice ssh-ed25519 AAAA... laptop`. Each name other than `root` makes
  the user, in the file's order. A line with no user list (its first word is a key type) is
  refused, saying how to write it: a file from before doesn't silently make root keys. The
  same key on two lines is one key with both lines' users.
- **`setup`:** its last question becomes "a public key for root". Other users are added
  afterwards with `user add`.
- A console-only board takes no provisioning file, as today.

## 5. Logging in

### 5.1 The check

`auth_cb()` in [src/ssh/sshd.c](../../src/ssh/sshd.c) already gets the login name and throws
it away. It now accepts a public key request only if the name is a user (`root` or one of the
table) and the key is listed for that user. An unknown name and a key not listed give the same
answer, the one an untrusted key gets today, so the answers don't tell names apart. As with
OpenSSH, someone who holds a public key can learn whether it is listed for a name.

Public keys only, as today. No passwords over SSH.

### 5.2 What a session is bound to

The decision is made where the signature has been checked. pico-sshd calls `auth_cb()` before
wolfSSH has verified anything, and calls `user_auth_result_cb()` after, with the verified
request's name and key; that callback can refuse the login. So:

- `auth_cb()` answers as §5.1 says. This only tells a client which key to sign with.
- `user_auth_result_cb()` makes the same check again on the verified request and refuses the
  login if it fails. It records the user beside the key it records today.
- The name is compared by its length, not as a C string: wolfSSH gives a length and no
  terminator.
- A key too long for the session's record makes the login fail. Today it is silently not
  recorded.
- `session_start()` and the SFTP start check the recorded user and key once more, and end the
  session if either is missing.

wolfSSH (1.7.0, the pinned version) fixes the name at a connection's first request and
disconnects a client that sends another, so the name can't change between the question and the
signature. The design doesn't depend on that.

These are small changes to the copied pico-sshd, with an upstream twin if upstream wants it.

### 5.3 When users and keys change

`sshd_poll()` ends a session whose key was removed. The rule becomes: a session ends, shell or
SFTP, when its key is no longer listed for its user, whatever caused it (`key del`, `user del`,
`config reset`). Its shell is freed, not detached, as today.

### 5.4 Detached shells and `attach`

Today a shell belongs to the key that started it, and every test is on the key alone. With one
key for two users that isn't enough: a root shell must not be reachable from the same key
logged in as an ordinary user. Every such test becomes the same user and the same key:

- the greeting's list of detached shells, and `attach`'s own list;
- `attach d<n>`, and `attach <n>`, which takes over a live session;
- what `ssh` shows of a detached shell's command (root sees every one, as the console does);
- the test that frees a detached shell whose key has gone, which becomes §5.3's: a detached
  shell is freed when its key is no longer listed for its user. A detached root shell never
  runs on with rights nobody holds any more.

### 5.5 On the client

`ssh root@sos`, `ssh alice@sos`, or `User` lines in `~/.ssh/config`. With no name the client
sends the local account's. `scp` and `sftp` take the name the same way. There is no `su`:
another user is another connection, one of the 3 sessions. One line as root is `sudo`
([sudo.md](sudo.md)).

A name that isn't a user fails as a wrong key does (`Permission denied (publickey)`). The
board's auth log says which it was.

## 6. The shell's identity

### 6.1 Two questions, not one

`shell_io_t.admin` answers two questions today, and they come apart:

- **Is this the serial console?** A fact about the channel. It stays in `shell_io_t`, renamed
  `console`.
- **Is this root?** A fact about the session. `shell_t` gets the user (uid and name), set when
  the shell is bound: the console's is root, an SSH shell's is its session's user.

`shell_require_admin()` becomes `shell_require_root()`, with `shell_require_console()` beside
it for §8.2's list. The checks that read the bit directly today, about as many again, go
through the same two, so that one test (§12) can see every gate. The command tables' `SHELL_ADMIN` becomes `SHELL_ROOT`, with
`SHELL_CONSOLE` for the words that stay; Tab and `help` offer a word only where it would run.

### 6.2 Which uses are which

Most of the checks are about rights and move to root (§8.1). These are about the channel and
stay as they are:

- the console's lock: the gate before every line, and the empty command table while locked;
- the log lines held while a full-screen program runs on the console ([src/edit/fsterm.c](../../src/edit/fsterm.c));
- `logout` with background jobs, which a console's lock doesn't end;
- the name a session is given in cron's log lines.

### 6.3 Names shown

`who`, `ssh`, the chat and the log name a session by its user, with its slot as today
(`alice/2` is alice on session 2), where they show the key's comment today. `ssh` and `key list` still show the comment,
as the key's label. The console stays `console`.

## 7. The file credential

`fs_cred_t` ([src/fs/fs.h](../../src/fs/fs.h)) already has a uid and a gid, both unused.

- **A shell's credential** is its user's: `files_cred(sh)` returns it, so the 26 files that call
  it don't change. Its flag says whether it may change protected paths: `FS_CRED_ROOT`, for
  root on any channel, where `FS_CRED_CONSOLE` was. No path needs the console itself.
- **Credentials live in a small fixed table**, one per user, root's and the unprivileged one
  beside them. Jobs keep the pointer `files_cred()` gave them (a download, a mail sync, a
  tree walk, a Lua script), and a job can outlive its shell's memory. A pointer into the table
  never dangles. A removed user's entry becomes "nobody"'s (uid 65534, no flag) at `user del`,
  so whatever still holds it goes on as nobody, never as the user, and the uid gets no entry
  again until the board restarts (permissions.md §8).
- **Privilege is the flag, never `uid == 0`.** A credential with uid 0 and no flag has no
  rights beyond a user's. That is what lets root's scripts run unprivileged.
- **`files_write_allowed()`** takes the same credential. It is the file commands' check before
  the layer's own. SFTP, which has no shell, asks the same rule (`fs_may_change()`) with its
  session's credential.
- **SFTP** uses one fixed credential today, and wolfSSH's file calls carry no session. The
  server sets "the session being served" around each SFTP step (it serves one at a time, from
  the main loop), and the SFTP calls take that session's credential. With none set they take
  the unprivileged one.
- **A Lua script** has the credential of the shell that starts it, root's too (permissions.md §8, decision 3; until
  2026-12-31 root's scripts were "nobody"'s, by decision 8 here). It is kept with the script, which may outlive its shell (`lua -b`).
- **Cron's runner** has its entry's user's credential (*permissions.md §8.1, step 8*; it was
  "nobody"'s). The table file is written with root's, where the console's is named today.
- **The unprivileged credential gets a uid of its own** (65534, "nobody") where it has 0 today,
  before anything gives uid 0 a meaning on the card.
- **Nothing checks owners or modes yet**, and nothing limits reading. A file made by `alice`
  can be changed by `bob`, as today. (*Ended by permissions.md step 7: every call is tested.*)

## 8. What root may do

### 8.1 Moves to root

Everything that is console only today and isn't in §8.2: the Wi-Fi and network settings, the
trusted roots, the clock and time zone settings, users and keys, the hostname, mail accounts,
scheduled tasks (*a user's own since step 8: permissions.md §8.1*), every `sd` command, the log levels and rotation, the pins, the glitch
detector, the calibrations, `health run` and `health full`, the manual's `--clean` and `--from`
installs (below), the test builds' commands, and every write to `/sys` and `/var/conf`, the
log files included.

Reasons given today for keeping some of these at the board no longer hold once a root login
exists: `mail add` asks for a password, which an SSH session carries encrypted; `health full`
and `sd test` take the CPU for a while, which root may decide to do; `sd unmount` is for
taking the card out, which root may ask someone else to do.

Two things this makes possible for the first time, and their rules:

- **Two root sessions at once.** `mail add`, `mail remove` and `tls roots add` keep one
  question's state in one place, because only the console could ask. A second one started
  while the first is open is refused, saying who has it. Every other command whose gate
  moves is checked for the same when it moves.
- **`--from` and a shared card.** `man install --from` and `timectl zone install --from` took
  a file from `/var/inbox`, which every user can write, and installed it unchecked. They take a
  file only from `/sys` or `/var/conf`, as `sh` does in a root shell (§8.3). Root puts it
  there over SFTP (step 5): `tools/man-install.sh root@<host>` and `tools/tz-install.sh
  root@<host>` upload beside the final name, rename into place, run the install over `ssh -T`
  (`tools/board/rootrun.py`) and, for the manual, remove the file; with a login that isn't
  root's they say root is needed. The interim workflow (upload to `/var/inbox`, print a hash,
  `mv`, `sha256sum` on the console) is gone from the tools, the firmware's hints, the manual
  and the docs.

### 8.2 Stays on the console

| What | Why |
|---|---|
| `setup` | It runs before any key exists |
| `config reset` | It destroys the owner secret and every key, and it is the way back from a lockout |
| `passwd` | The console's own password |
| `rootsecret forget`, `rootsecret burn` | The burn needs the BOOTSEL button held; forgetting loses everything sealed |
| `secure`, `bootkey add`, `bootkey revoke` | They write OTP for good, with the BOOTSEL button held, in a boot with only the console |
| `poweroff --halt` | As today: it stops the board, and only someone there can start it again |
| `wifi ap on`, `off`, `key` | On and off end every session over the network the board leaves; the passphrase is for whoever has the board ([access-point.md](access-point.md) §6, §9) |

These are about setting a board up and getting it back, not about limiting root. Root has
absolute control of a running board, the log included (decision 11).

### 8.3 Scripts

- **`sh <file>` in a root shell** runs the file only from `/sys` or `/var/conf`, where only
  root writes. From anywhere else it is refused, saying to copy it there first. Otherwise a
  root shell would run, with root's rights, lines that any user could have written. The rule
  makes the copy an act of root's, after which no other user can change the file; it does not
  say the copy is the file root meant, so root reads what it copies (or checks its hash). The
  console is a root shell, so this is a change there too.
- **`sh <file>` in a user's shell** is as today.
- **Lua** never has root's rights, so `lua <file>` runs any file from any shell, as today.
- **Cron** (*changed by permissions.md §8.1, step 8*): each entry is its user's and runs as
  that user; root's entries run as root, never with the console's rights.

### 8.4 The record of changes

Lines such as `config: trusted key added (laptop)` don't say who did it. Each change that needs
root is logged to the auth facility with the user, the key's fingerprint and comment, and the
address: `config: trusted key added (laptop) for alice, by root (SHA256:R8wH... desk) from
192.168.1.20`. Not the key's number, which changes when another key is removed. `key del`
names the removed key the same way, since two root sessions can renumber under each other.
On the console: `by root on the console`. One helper makes the tail, so no command words it
itself.

## 9. Commands

```text
user                          the users, their uids and how many keys each has
user add <name>               (root) a new user, with no key yet
user del <name>               (root) remove the user; ends their sessions; their keys lose them

key [list]                    the keys: number, type, fingerprint, comment, users
key add <users> [<line>]      (root) trust a key for these users; a key already trusted gains them
key del <n>                   (root) remove the key
key del <n> <user>            (root) stop listing it for that user
```

- `user` and `key list` are open to everyone, as `key list` is today.
- `key add` with a key the board already trusts adds the users to it; it doesn't store the
  blob twice. It doesn't make a user: a name that isn't one is refused.
- The greeting says who the session is: `logged in as root (key desk)`.

## 10. What doesn't change

Until the later note, an ordinary user has what an SSH session has today, no less:

- the whole card outside `/sys` and `/var/conf`, other users' files included, and
  `/var/lua/autorun.lua`, which runs at boot;
- every mail account;
- `reboot`, `poweroff`, `lua stop`, `cron stop`, `wall`, `logger`;
- reading everything, the auth log and `/var/conf` included.

So this note gives "root, and everyone else as before", not users protected from each other.

## 11. Cost

- **RAM:** about 270 bytes in the live configuration (7 users, and up to 8 uids for each of 8
  keys), and about 24 bytes per shell.
- **Flash:** the record's worst case grows by about 300 bytes, leaving about 290 of a sealed
  slot's 4,032.
- **Code:** small. The checks exist; they change which question they ask.

## 12. Tests

- **Host:** the record (round trip, the refusals of §4.3, an old record's keys dropped); the login check as a
  table of name against key; sessions ending when a key or a user goes; the attach rule with
  one key for two users; and one table-driven test that runs every gated command as the
  console, as root over SSH and as a user, against the lists of §8.1 and §8.2.
- **Lint:** `tools/lint-console-only.py` and the manual pages' marks take three values: any,
  root, console only. `docs/commands.md`'s *Where* column follows. The lint sees whole
  commands only; the forms inside a command are the table-driven test's.
- **Board:** two users and root on one board; steps 1 and 2 below on a board without a card,
  steps 3 to 5 on one with a card.

## 13. Build plan

Each step is a PR that leaves the board usable, and only the last gives anyone new rights.

1. **The record and the commands** (§4, §9): users, keys with users, schema 13, old keys
   dropped, `config`, `setup`; `mkconfig`, `provision.conf.example`, `tools/setup-provision.sh`
   and the config fixtures. Login still ignores the name.
2. **Login and the shell's identity** (§5, §6): the name must match, the session and its shell
   have a user, the names shown, sessions ending, the attach rules. `admin` splits into
   `console` and root, behind the two helpers, and root's rights are still the console's alone.
   `tools/test/ssh-hw-test.sh` asserts today that any name logs in; it and the board tools'
   targets change here.
3. **The file credential** (§7): the table, per shell and per SFTP session. No new rights yet.
4. **The rules that narrow, first** (§8.1, §8.3): the script rule, `--from`'s paths, one
   question at a time. Each of these only narrows what a shell may do. Built 2026-12-17: all
   three are written against `shell_is_root()`, never "is the console", so step 5's one-line
   change to `shell_user_is_root()` covers root over SSH. The script rule is in the file
   adapter's resolver (`script_resolve()`), the `--from` rule in `install_from()` of `man.c` and
   `tzzone.c`, both over `path_is_root_only()` (cron's check, renamed); one question at a time
   is `shell_question_taken()` (`src/shell/question.c`), asked by every flow that keeps one
   question's state in a static (§8.1's three, and `tls roots approve`, `wifi set` and `wifi
   add`, `key add <users>`, `sd format` and `man install --clean`, which the audit found keep one
   too). The refusal names the holder as §6.3 does: `console`, or `alice/2` (the shell has the
   session's slot for it).
5. **The gates** (§8.1): root over SSH gets root's rights; the prompt; the record of changes;
   the manual pages, the lint and the docs.

   **Built 2026-12-17.** `shell_user_is_root(uid)` is uid 0 on any channel; everything built on
   it follows (the shell's commands, the file credential, SFTP's). §8.2's list is
   `shell_require_console()`/`SHELL_CONSOLE`; every other gate is `shell_require_root()`/
   `SHELL_ROOT`, and the refusals say what would work (log in as root, or the serial console).
   The prompt shows root (decision 12, `shell_prompt()`). The record
   of changes is `shell_log_change()` (`src/shell/record.c`): one line, `<what>, by <who>`, where
   who is `root on the console`, or `<user> (SHA256:<fp> <key comment>) from <address>` for SSH,
   built by one helper from the session's `identity` hook; SFTP reports root's changes in
   protected paths through the same helper (a rename into one is `renamed into <to> from <from>`;
   an upload is `opened to write <path>`, as the size is not known then). The file commands of a
   root shell are recorded the same way, once per command line (`files: <command>: changing
   <path>`, then once `... changing more protected paths in the same line`), and so are the
   commands that act on the board without a setting to show it (`pin`, `log rotate`, `health`,
   `sd test|scan|probe|rbench|format|clock|fsops`, `wifi connect|iovar`, `nts ke`, cron's `add`
   and `del` with the schedule and the start of the command). Idle question takeover (§8.1's one question at a
   time): a question with nothing typed for 5 minutes is taken over by another root shell asking
   for the same command; the holder is cancelled as by Ctrl-C and told who took it. The man pages'
   marks, `tools/lint-console-only.py` and `docs/commands.md` take any, root, console only.

   What the build showed the note had wrong or left out:
   - *The log line is 160 bytes with its time*, so a record whose tail is an SSH key's
     fingerprint, comment and address does not always fit; the record then goes on two lines (the
     first ends `by <user> (key and address on the next line, #abc)`, the second starts
     `#abc by <who>: <start of the change>`; both carry the same short tag, so the halves can be
     paired when other lines come between) rather than raising `LOG_LINE_MAX`, which is the core
     log's.
   - *`pin`*: only pins the console set go back to input when the console locks; a pin root set
     over SSH stays driven, since that lock is not its. The watch is one shared struct, so a
     second `pin watch` is refused with the holder's name.
   - *The console's idle lock is the console's*: a root SSH session is never locked by idle time.
     This note's §10 should not be read as saying otherwise (open item, below).
   - *`sd format`* of an encrypted card shows the card's key once, and §8.1 makes `sd` root's, so
     the key now goes to a root SSH terminal (inside the encrypted session). The code comment that
     said formatting was console only was wrong and is corrected. This follows from decision 11
     (root over SSH has the console's power except §8.2's list): left as it is, and for the owner
     to confirm; `man sd` says where the key is printed. Not a recommendation to refuse it.
   - *The record of file commands* needed a once-per-line hook, as `files_write_allowed()` is
     also asked as a plain question (is this path read-only?): `files_change_allowed()` is asked
     where a command goes on to write, and records. A command that stops to ask, or writes many
     files, still records once.
   - *A watch of `pin watch` is kept in the watch itself* (the shell that has it), so a watch
     inside a pipeline counts; it ends when its session detaches. A watch in a job stopped with
     Ctrl-Z is not stepped and hears neither: after 5 seconds another root shell's `pin watch`
     takes it, and the stopped one ends when it is continued.
   - *A question taken over after 5 minutes* is recorded (`<command>: the question of <who>, idle
     for 5 minutes, taken over`), and the holder's line is cleared before the note is printed.

   Open after step 5 (each a change of its own, none of it needed for the gates):
   - *Root SSH sessions have no limit on idle time* (the console locks after 10 minutes), and a
     detached root shell keeps its rights for the 30 minutes `attach` allows. Recommended: an
     idle limit for root logins, the same 10 minutes as the console.
   - *Ordinary users can occupy every SSH session slot* and so keep root out remotely; the
     console is the way back. A slot kept for root would be a change to the session table.
     *Built* (permissions.md §15 step 2): ordinary users hold at most 2 of the 3 sessions.
   - *A pin root sets over SSH stays driven* until it is set again or the board restarts: the
     console's lock does not take it back, as it is not the console's.
   - *Lua stays unprivileged* as §8.3 says (*cron's tasks run as their entry's user since step 8: permissions.md §8.1*): a cron task ran with an ordinary user's
     rights, so `cron add` refuses a line that needs root, and a script outside `/var/conf` and
     `/sys` (*the path rule is gone, permissions.md §7: `cron add` refuses a script the runner
     may not run, by its mode*).

