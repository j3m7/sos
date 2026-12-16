# Users and root: design note

Status (2026-12-16): **draft, nothing built.** The user decided every question of §2 on
2026-12-16; nothing is open.
This note covers identity only: who a session is, and what root may do over SSH. Keeping
ordinary users apart from each other (file owners and modes, mail, reading) is a later note,
after ext4 is the only file system ([ext4.md](ext4.md) §8, step 5).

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
| 3 | One key for several users | Allowed, as in Unix. An owner with one key lists it for `root` and for their own user and chooses with the name. This protects against accidents, not against a stolen key |
| 4 | What the console is | `root`, behind today's console password. It stays the way back: removing the last root key can't lock the owner out |
| 5 | What stays on the console | `setup`, `config reset`, `passwd`, `rootsecret forget` and `burn`, the log levels, and changes to the log files (§8.2). The rest of what is console only today moves to root |
| 6 | Root's rights over SFTP | The same as in root's shell: an SFTP session as root may change `/sys` and `/var/conf` (not the log files) |
| 7 | Who manages users and keys | Root only. A user adding or removing their own keys comes later, if wanted |
| 8 | Scripts in a root shell | `sh <file>` runs only a file in `/sys` or `/var/conf`, as `cron add` already requires. Lua scripts stay unprivileged whoever starts them |
| 9 | The log's record of changes | Every change that needs root says who made it: the user, the key and where from |
| 10 | What an existing board's keys become | Nothing: they are dropped (§4.4). Only the development boards run SOS, and they are provisioned again |
| 11 | `sd format`, `sd unmount`, `sd mount` | They stay on the console, with decision 5's list: a format erases the log files and an unmount stops the log reaching the card |
| 12 | A prompt that shows root | `sos# ` in a root shell, `sos> ` otherwise |
| 13 | The command directory of the `user-commands` branch | It follows the user, not the channel: root's is `/var/conf/bin` on the console and over SSH (§3) |

## 3. Notes on the decisions

- **Decision 11:** `sd check` needs an unmounted card, so in practice it stays on the console
  with `sd unmount`.
- **Decision 12:** the board tools that read the prompt (five places in `tools/board` name
  `sos> `) take both.
- **Decision 13** matters only if the `user-commands` branch merges first. It gives the console
  `/var/conf/bin` and SSH sessions `/var/bin`, by channel.

## 4. Users and keys in the configuration

### 4.1 Users

- `root` always exists, with uid 0. It isn't stored and can't be removed or renamed.
- Up to 7 other users. A user is a name and a uid.
- A name is 1 to 16 characters: a lowercase letter, then lowercase letters, digits, `_` or `-`.
  `root` and `console` are refused.
- Uids start at 1000 and are never used twice while a configuration lives: the record keeps the
  next one to give out. A removed user's uid therefore can't come back as someone else, which
  matters once files have owners. `config reset` starts again at 1000; what that means for a
  card formatted under the old configuration is the later note's question.
- There are no groups. A user's gid is their uid.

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
| a trusted key (repeated, at most 8) | blob length (u8), blob, comment length (u8), comment, then its uids (u16 each, one at least) |

Tag 5, today's trusted key, is retired: no reader uses it (§4.4). A record is refused
whole for a key with a uid no user has (0 aside), a uid or a name twice, or a name that breaks
§4.1's rule. `CONFIG_TLV_WORST_CASE` grows by about 300 bytes and must still fit a sealed slot;
the static check says so at build time.

The test build that fakes a newer record (`SOS_TEST_CONFIG_SCHEMA_BUMP`) moves from 13 to 14.

### 4.4 Records from before

A schema 12 record loads through the migration chain with every setting but its trusted keys,
which are dropped (decision 10): a key from before has no user, and nothing here guesses one.
The boot log says how many were dropped. The board then has no SSH until a key is added on its
console or it is provisioned again, as a board with no trusted key behaves today.

### 4.5 Provisioning and setup

- **`provision.conf`:** `ssh_key = <users> <authorized_keys line>`, the users separated by
  commas: `ssh_key = root,alice ssh-ed25519 AAAA... laptop`. Each name other than `root` makes
  the user, in the file's order. A line with no user list is refused, saying how to write it:
  a file from before doesn't silently make root keys.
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

The session's user comes from the request whose signature was verified, not from any earlier
one. pico-sshd calls `auth_cb()` before wolfSSH has checked a signature, and a client may offer
several keys, and in principle several names, before the one it signs with. Today
`user_auth_result_cb()` records the key of the verified request. It records that request's
user name beside it, and the session's uid is resolved from the two at its start. (Today the
name shown is read from wolfSSH when the session is accepted; that stays for display only.)

This is a small change to the copied pico-sshd, with an upstream twin if upstream wants it.

### 5.3 When users and keys change

`sshd_poll()` ends a session whose key was removed. The rule becomes: a session ends, shell or
SFTP, when its key is no longer listed for its user, whatever caused it (`key del`, `user del`,
`config reset`). Its shell is freed, not detached, as today.

### 5.4 Detached shells

Today only the key that started a shell may see or attach to it. With one key for two users
that isn't enough: a root shell must not be reachable from the same key logged in as an
ordinary user. The rule becomes the same user and the same key. Root sees what every detached
shell runs, as the console does today.

### 5.5 On the client

`ssh root@sos`, `ssh alice@sos`, or `User` lines in `~/.ssh/config`. With no name the client
sends the local account's. `scp` and `sftp` take the name the same way. There is no `su`:
another user is another connection, one of the 3 sessions.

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
it for §8.2's list. The command tables' `SHELL_ADMIN` becomes `SHELL_ROOT`, with
`SHELL_CONSOLE` for the words that stay; Tab and `help` offer a word only where it would run.

### 6.2 Which uses are which

Most of the checks are about rights and move to root (§8.1). These are about the channel and
stay as they are:

- the console's lock: the gate before every line, and the empty command table while locked;
- the log lines held while a full-screen program runs on the console ([src/edit/fsterm.c](../../src/edit/fsterm.c));
- `logout` with background jobs, which a console's lock doesn't end;
- the name a session is given in cron's log lines.

### 6.3 Names shown

`who`, `ssh`, the chat and the log name a session by its user (`alice`, `alice/2` for a second
login), where they show the key's comment today. `ssh` and `key list` still show the comment,
as the key's label. The console stays `console`.

## 7. The file credential

`fs_cred_t` ([src/fs/fs.h](../../src/fs/fs.h)) already has a uid and a gid, both unused.

- **A shell's credential** is its user's: `files_cred(sh)` returns it, so the 26 files that call
  it don't change. Its flag says whether it may change protected paths: `FS_CRED_ROOT`, for
  root on any channel, where `FS_CRED_CONSOLE` is today. The log directory needs the console
  as well (§8.2), so the console's credential carries both flags.
- **Privilege is the flag, never `uid == 0`.** A credential with uid 0 and no flag has no
  rights beyond a user's. That is what lets root's scripts run unprivileged.
- **SFTP** uses one fixed credential today and doesn't know its session. Its calls take the
  credential of the session being served; the SSH server serves one at a time, from the main
  loop.
- **Lua scripts** keep today's unprivileged credential whoever started them, the console
  included (decision 8).
- **Cron's runner** keeps it too. The table itself is written with root's.
- **Nothing checks owners or modes yet**, and nothing limits reading. A file made by `alice`
  can be changed by `bob`, as today.

## 8. What root may do

### 8.1 Moves to root

Everything that is console only today and isn't in §8.2: the Wi-Fi and network settings, the
trusted roots, the clock and time zone settings, users and keys, the hostname, mail accounts,
scheduled tasks, the card's maintenance commands (not all: §8.2), the pins, the
glitch detector, the calibrations, `health run` and `health full`, the manual's `--clean` and
`--from` installs, the test builds' commands, and writes to `/sys` and `/var/conf` outside the
log directory. Of the card's commands that is `sd test`, `speed`, `scan`, `probe`, `detect`
and `dirtable`.

Reasons given today for keeping some of these at the board no longer hold once a root login
exists: `mail add` asks for a password, which an SSH session carries encrypted; `health full`
and `sd test` take the CPU for a while, which root may decide to do.

### 8.2 Stays on the console

| What | Why |
|---|---|
| `setup` | It runs before any key exists |
| `config reset` | It destroys the owner secret and every key, and it is the way back from a lockout |
| `passwd` | The console's own password |
| `rootsecret forget`, `rootsecret burn` | The burn needs the BOOTSEL button held; forgetting loses everything sealed |
| `log console`, `log history`, `log file`, `log rotate` | The log is the record of what root did. A root session can read it and can't turn it down or rotate it away |
| Changes under `/sys/log` | The same. The firmware writes the log files; file commands and SFTP change them only on the console |
| `sd format`, `sd unmount`, `sd mount` (and so `sd check`) | A format erases the log files; an unmount stops the log reaching the card |

This is a limit on what a stolen root key can hide, not on what it can do, and it holds only
as far as this list goes.

### 8.3 Scripts

- **`sh <file>` in a root shell** runs the file only from `/sys` or `/var/conf`, where only
  root writes. From anywhere else it is refused, saying to copy it there first. Otherwise a
  root shell would run, with root's rights, lines that any user could have written. The
  console is a root shell, so this is a change there too.
- **`sh <file>` in a user's shell** is as today.
- **Lua** never has root's rights, so `lua <file>` runs any file from any shell, as today.
- **Cron** is unchanged: its runner is unprivileged, and its scripts must already be in `/sys`
  or `/var/conf`.

### 8.4 The record of changes

Lines such as `config: trusted key added (laptop)` don't say who did it. Each change that needs
root is logged to the auth facility with the user, the key's number and comment, and the
address: `config: trusted key added (laptop) for alice, by root (key 2 desk) from 192.168.1.20`.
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
  blob twice.
- The greeting says who the session is: `logged in as root (key 2 desk)`.

## 10. What doesn't change

Until the later note, an ordinary user has what an SSH session has today, no less:

- the whole card outside `/sys` and `/var/conf`, other users' files included, and
  `/var/lua/autorun.lua`, which runs at boot;
- every mail account;
- `reboot`, `lua stop`, `cron stop`, `wall`, `logger`;
- reading everything, the auth log and `/var/conf` included.

So this note gives "root, and everyone else as before", not users protected from each other.

## 11. Cost

- **RAM:** about 270 bytes in the live configuration (7 users, and up to 8 uids for each of 8
  keys), and about 24 bytes per shell.
- **Flash:** the record's worst case grows by about 300 bytes of its 4 KB slot.
- **Code:** small. The checks exist; they change which question they ask.

## 12. Tests

- **Host:** the record (round trip, the refusals of §4.3, an old record's keys dropped); the login check as a
  table of name against key; sessions ending when a key or a user goes; the attach rule with
  one key for two users; and one table-driven test that runs every gated command as the
  console, as root over SSH and as a user, against the lists of §8.1 and §8.2.
- **Lint:** `tools/lint-console-only.py` and the manual pages' marks take three values: any,
  root, console only. `docs/commands.md`'s *Where* column follows.
- **Board:** two users and root on one board; steps 1 and 2 below on a board without a card,
  steps 3 and 4 on one with a card.

## 13. Build plan

Each step is a PR that leaves the board usable, and only the last changes anyone's rights.

1. **The record and the commands** (§4, §9): users, keys with users, schema 13, old keys
   dropped, `mkconfig` and the provisioning file, `setup`, `config`. Login still ignores the
   name.
2. **Login and the shell's identity** (§5, §6): the name must match, the session and its shell
   have a user, the names shown, the prompt, sessions ending, the attach rule. `admin` splits
   into `console` and root, and root's rights are still the console's alone.
3. **The file credential** (§7): per shell, and per SFTP session. No new rights yet.
4. **The gates** (§8): root over SSH gets root's rights; the console-only list; the script
   rule; the record of changes; the manual pages, the lint and the docs.
