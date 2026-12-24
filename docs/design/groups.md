# Groups, and who may start a runtime: design note

> **Storage:** what this note says about schemas, tags and slots describes the record of its time.
> The settings are stored as [settings-store.md](settings-store.md) says now.

Status (2026-12-22): **all three steps of §10 are built** (the record and the commands; the access
test; the gates). Left for later: the WebAssembly and native runtimes, which test their own gates
when they are built. The user took decisions 1 to 3 of §2 on 2026-12-21, and 4 to 7 as recommended. It follows
[permissions.md](permissions.md),
whose eight steps are built, and lifts the one thing that note and [users.md](users.md) §4.1 left
out on purpose: groups. Its use is the runtimes: Lua today, and the WebAssembly runtime and native
programs on core 1 that are planned, each a level of trust root should give per user (§5). One
independent review of the text against the code is folded in.

## 1. The problem

- **There are no groups.** A user's gid is their uid (users.md §4.1, `files_cred_own()` in
  [src/files/files.c](../../src/files/files.c)). The group bits of a mode mean something only
  where root sets them for one user: `chown root:alice` with 0640 (permissions.md §3).
- **Nothing says who may start a runtime.** Any user may run `lua`, and the script runs with
  that user's rights (permissions.md §8). That is right for Lua, whose scripts can only do what
  the `sos` calls let them. A runtime that runs a user's machine code on core 1, behind the MPU,
  is a different level of trust: a bug in its isolation is a way out. Root should choose who
  may use it, and be able to change that without changing the firmware.

Unix answers both with groups and file modes: Linux gives the right to run virtual machines
through `/dev/kvm`, `root:kvm` 0660, and adds users to the `kvm` group. This note does the
same, with no rule beside owners, modes and the execute flag (permissions.md decision 2).

## 2. Decisions

| # | Question | Answer |
|---|---|---|
| 1 | How many groups, and how long a name | **Taken:** 8 groups, names of 1 to 12 characters (§4: the record's room) |
| 2 | Where gids come from | **Taken:** the uid counter (`next_uid`): a group's gid is never a user's uid, and neither is given out twice |
| 3 | How a runtime is gated | **Taken:** a file per runtime, `/sys/bin/<runtime>`: whoever may execute it may start the runtime (§5) |
| 4 | Lua's gate | **Taken:** `/sys/bin/lua`, made `root:root` 0755: open to all, as today, until root narrows it; root only where there is no gate to read (§5.2; changed after the build, the user's call: without a card, what depends on it takes its safe position) |
| 5 | A new runtime's gate | **Taken:** made `root:root` 0700: root only until root gives it to a group; closed where there is no gate to read |
| 6 | When a change of membership counts | **Taken:** at once for every new check, a file opened or a runtime started after it; what runs keeps running (§6) |
| 7 | Who manages groups | **Taken:** root; the list (`group`) open to all, like `user` |

## 3. Groups

- **A group is a name, a gid and its members**, the uids of up to 7 users. Root isn't a member
  of anything: root passes the tests anyway (permissions.md §3). A group may have no members.
- **Names** follow `config_check_username()`'s rule (users.md §4.1: a lowercase letter, then
  lowercase letters, digits, `_` or `-`; the same refused names) with 12 characters at most.
- **A group's name can't be a user's, and a user's can't be a group's.** `chown x:alice` names
  alice's own group, the one every user has by gid = uid, so the two kinds of name share one
  space. `user add` refuses a group's name and `group add` a user's.
- **`nobody` is refused for both.** `ls -l` shows uid and gid 65534 as `nobody`
  (`files_user_name()`, [src/files/modes.c](../../src/files/modes.c)), so neither a user nor a
  group may take the name: `config_check_username()` gains it, and a stored user called
  `nobody` is dropped at load like any other bad name. `chown x:nobody` stays refused (no such
  user or group).
- **Gids come from the uid counter.** `group add` takes `next_uid` and moves it on, as `user add`
  does ([src/core/config.c](../../src/core/config.c), `config_user_add()`). A user's gid is their
  uid, so a group gid from another counter could equal one; one counter that never goes back
  makes that impossible without a check, and a removed group's gid, like a removed user's uid,
  is never given out again. Files that had it show the number. The counter is 64,534 ids long,
  so adding and removing groups in a loop is no practical concern; when it is used up,
  `group add` says "no ids are left", and `user add` says the same (today "no user ids").
  **`config reset` is the exception:** it starts the counter again at 1000 and leaves the card's
  files with the gids they had, so a new group could take a gid some old file still names. Until
  the board restarts `group add` refuses (`settings_was_reset()`, set by `settings_reset()` and
  never cleared; "the configuration was reset in this run: restart the board first"), and after
  the restart root should `chown` or remove the old files of users and groups, as for users'
  (permissions.md §6 for a card from another configuration). `group join` makes no id and has
  no such gate.
- **Up to 8 groups.** The limit is the record's room (§4), not a need.
- **`user del`** takes the user out of every group, as it takes them off every key.
- **`group del`** removes the group and leaves the files, as `user del` does: they show the gid's
  number. A gate (§5) whose group is removed is left as it is (`ls -l /sys/bin` shows the
  number); only root reopens or narrows it.

### 3.1 The access test

The one change to the test of permissions.md §3: the group class matches when the file's gid
is the credential's own gid **or one of its groups**.

- **The credential carries its groups.** `fs_cred_t` ([src/fs/fs.h](../../src/fs/fs.h)) gains a
  count and the gids of the groups its uid belongs to, at most 8 (it grows from 6 to 24 bytes;
  the table holds 16 credentials). `fs_access_ok()` ([src/fs/fs.c](../../src/fs/fs.c)) tests them
  after the own gid. Group gids are 1000 or more, so the test needs no case for gid 0. The test
  stays in the file system layer, with no call into the configuration.
- **The table is updated in place.** `files_cred_own()` fills a credential's groups when it
  makes it; every change of a group (`group add`, `del`, `join`, `leave`, `user del`) refreshes
  each credential in the table, as `files_cred_removed()` changes a removed user's, which also
  empties its groups. Everything that holds a pointer to a credential (a shell, its jobs, an SFTP
  session, a Lua script's `script_held_t.who`) sees the change at its next check.
- **A copy keeps what it copied.** The two places that copy a credential by value (a stage,
  `stage.c`'s `s->who = *who`, and the stage sweep's `w->who = *who`) keep the groups from when
  they started, for the length of one operation: Unix's rule for a running process, on a smaller
  scale. Everything else holds a pointer.
- **"Nobody", root and the system** have no groups.

## 4. The record

The users' list is tag 34 in the configuration ([config-format.md](config-format.md),
`src/core/config_tlv.c`); groups are a new list, tag 37, one entry per group: the gid, the name's
length, the name, and the members' uids. A user entry needs no length for its name (the entry's
length gives it), but a group's name is followed by a list of any length, so it does, as a key's
blob and comment do. The worst case of one entry, with the 4 bytes of tag and length:

| Part | Bytes |
|---|---|
| tag and length | 4 |
| gid | 2 |
| name length | 1 |
| name, at most | 12 |
| members, 7 uids | 14 |
| **one group** | **33** |
| **8 groups** | **264** |

The worst-case payload, `CONFIG_TLV_WORST_CASE`, is 3,735 bytes, and a sealed slot holds 4,032
(`PAYLOAD_MAX`: 4,096 less the 36-byte header and the seal's 28): 297 are free, and groups leave
**33**. With 16-character names they would leave 1, which is why decision 1 says 12. The 3,735
include the 1,024 bytes kept for a newer firmware's fields (`CONFIG_CARRY_MAX`). Built: the
worst case is 3,999, and a host test holds it there.
`config_tlv_worst_case()` gains the list, and the `_Static_assert` in `config.c` keeps the bound
true at build time.

- **Members are uids, not slot numbers**, as a key's users are (`config_key_t.uids`): a user's
  place in `users[]` changes when another is removed; a uid doesn't.
- **No schema bump.** A new tag needs none (config-format.md §4): tag 31 was added the same
  way. A schema 13 firmware carries tag 37 unchanged (`carry[]`) and writes it back, and nothing
  it does makes the carried groups unsafe: it keeps `next_uid` (tag 35), which stays above every
  group's gid, so it can't give a new user one; a uid its `user del` leaves among a group's
  members is dropped when this firmware loads the record (below), and uids aren't used twice;
  and it applies no group in the access test and has no gates, which refuses more, not less.
  The record stays schema 13, so nothing is saved again at boot and the migration chain is
  unchanged.
- **A bad entry is dropped on load and counted** in `config_dropped_t` (`bad_groups`,
  `bad_group_members`), as users' are: a bad or taken name (a user's or another group's), a gid
  that is a user's or another group's, a member uid that is no user (that member only). A user that a firmware without groups added with a group's name keeps
  the name, and the group is dropped. A gid at
  or above `next_uid` raises `next_uid` past it, as a user's uid does today, rather than dropping
  the group.
- **RAM:** `sos_config_t` gains 8 groups of about 30 bytes, in the live copy and in `config.c`'s
  scratch: about 0.5 KB.

The margin left is thin. If the record needs more room later, the next lever is
`CONFIG_CARRY_MAX`, then two-sector slots (config-format.md §4), which move the slots below the
lowest store in `flashlayout.h` and double `config.c`'s two slot-sized buffers.

## 5. Gating a runtime

- **One file per runtime**, `/sys/bin/<runtime>`: `/sys/bin/lua` now, `/sys/bin/wasm` and
  `/sys/bin/native` when those exist. It is empty; what counts is its owner, group and mode.
  This widens what the execute flag means (permissions.md §2.1 lists scripts only): executing a
  gate is starting its runtime.
- **The test:** a runtime starts only for a credential that may execute that file (read isn't
  needed), with the access test of §3.1, root passing as root does: when at least one execute
  bit is set. So `chmod 0600 /sys/bin/lua` keeps root out of Lua too, the boot script and
  root's Lua tasks included, until root sets a bit again; that is Unix's rule for root, kept.
  Otherwise it says `lua: not allowed (ls -l /sys/bin/lua)`.
- **Only root changes a gate.** It is root's file: `chmod` is for the owner and root, `chown` for
  root.
- **A change of a gate's mode or owner is recorded.** Today `chmod` is recorded only when root changes a file
  that isn't root's (`record()` in [src/files/modes.c](../../src/files/modes.c)), so root opening
  its own gate (`chmod 0755 /sys/bin/native`), the most sensitive change here, would go
  unrecorded. `record()` also records any `chmod` or `chown` under `/sys/bin`. Removing,
  renaming or overwriting a gate (which a mount then makes again with its default) is a change
  under `/sys`, and is recorded only as far as `files_note_change()` records such changes today.
- **A gate that isn't read from an adopted card refuses everyone but root**, for every
  runtime, Lua included, and says why: no card mounted (before the mount at boot, a card fault
  until the retry mounts it again, a mount that failed, a card that goes between the two
  questions), a card that isn't adopted, a gate that is *missing* (root removed it after the
  mount, or `/sys/bin` is gone; the next mount makes it again), one that is not a regular file
  (a directory put in its place: the repair says so and leaves it), or a read error (no memory
  to read it). A gate's permission depends on the card, so without one it takes its safe
  position, root's. On a board with no card only root can start Lua, `lua -e` and the prompt
  included. (As first built, Lua's default, open, held where there was no gate to read; the
  user closed that.)

### 5.1 Whose credential is tested

The starter's, not the script's. A Lua script root starts runs as "nobody" (permissions.md §8),
but it is root who starts it:

| Started by | Tested as |
|---|---|
| A user's shell, `lua -b`, a `lua` line in that user's `sh` script | the user |
| A user's scheduled entry | the user |
| Root's shell, root's schedule, the boot script | root |
| A script, starting another runtime | the script's own credential |

- **In the code:** every Lua start goes through `start_job()` ([src/script/script_host.c](../../src/script/script_host.c)):
  the `lua` command, `script_host_start_bg()` (cron and `lua -b`) and the boot script. The gate is
  tested there, before anything else and for every form, `lua -e` and the prompt included; not
  beside `may_run()`, which is only for a file.
- **Not with the script's credential.** `start_job()`'s `cred` is already the script's, root's
  turned into "nobody"; testing the gate with it would refuse root's own boot script and Lua
  tasks as soon as a gate is narrowed. The starter's is its own: the shell's credential
  when there is a shell, otherwise root's for a start whose `bg_uid` is "nobody" (root's
  schedule and the boot script, the same sign `sched_started` reads) and the user's for a
  user's: `script_gate_uid()` ([src/script/script_rights.c](../../src/script/script_rights.c)) picks the uid
  and `files_cred_of()` gives its credential, with its groups as they are now.
- **A shell with no channel** (no `sh->io`) is tested as "nobody", as
  `script_uid()` already treats it.
- **A script never gets root's.** A runtime started from inside a script (if one ever may) is
  tested as the script runs: "nobody" for root's.

### 5.2 Making, keeping and resetting gates

- **`/sys/bin`** joins the layout table (permissions.md §5) as a directory, root 0755, made and
  repaired like the others.
- **A missing gate is made, an existing one left alone.** The layout code knows only
  directories: `stage_layout_t` and `stage_put_right()` refuse a path that isn't one, and
  `repair_layout()` ([src/files/owners.c](../../src/files/owners.c)) makes missing directories.
  So gates get a step of their own, in both places that make the layout: `stage_make_layout()`
  (`sd format`) and `repair_layout()` (each mount). It makes each runtime's file with the default
  of decisions 4 and 5 if it isn't there, and **doesn't put an existing gate's owner or mode
  right**: they are root's choice, and a repair would undo it.
- **`sd adopt` resets every gate** to its default (owner and group root, Lua 0755, the others
  0700). A gate names its group by gid; after `config reset` the counter starts again at 1000,
  and a new group could get the gid an old gate names, giving its members a runtime nobody gave
  them. permissions.md §6 handles the same hazard for homes and mail. `sd format` makes the
  defaults too.
- **The policy is the card's.** Another card brings its gates, as it brings its owners: one
  from another configuration is reset by its `sd adopt`.
- **No card, or a card that isn't adopted** (permissions.md §6): there is no gate to read, and
  every runtime is root's alone (§5). On a board with no card (dev-2) users get no `lua -e` and
  no piped script; root does. A gate's default is only what the layout and `sd adopt` give it.
- **A card changed on a computer.** On a plain card, anyone holding it can open a gate (`chmod
  0755`). That gives no more than holding the card gives already: root's schedule and root's
  `sh` scripts run as root from the same card (permissions.md §12). An encrypted card can't be
  changed off the board.

The gate decides who may *start* a runtime. It doesn't make one safe: what a program can reach
is the runtime's isolation (the MPU, the `sos` calls), and a member of `native` must not be able
to get out of it any more than another user could. Otherwise membership quietly means root.

## 6. When a change counts

- **A file test:** at once. The credential is refreshed in place (§3.1), so the next open, list
  or execute check of a shell, an SFTP session or a running script uses the new groups. A file
  already open stays open, as in Unix.
- **A runtime:** at its next start. A program that is running when its starter leaves the group
  runs to its end, and `lua -b` has no time limit; `core1 stop` (or the runtime's stop) ends it
  now. `group leave` says so when the user has a script running: `alice still has a script
  running (core1 stop)`. `user del` stops the user's script as today (permissions.md §8).
- **Scheduled entries** are tested at each run: an entry of a user who left the group fails that
  run, saying so in the user's `cron.log`, and stays in the table.

## 7. Commands

```text
group                         the groups: name, gid, members (open to everyone)
group add <name>              (root) a new group, no members
group del <name>              (root) remove it; files keep its gid as a number
group join <group> <user>...  (root) add users to the group
group leave <group> <user>... (root) take users out
id [<user>]                   uid, gid and groups (the caller's, or the user's)
```

- **`chown [-R] <user>[:<group>]`** takes a group's name after the colon, or a user's (their own
  group), as now. `ls -l` shows a group's name where a gid is one. SFTP can't: its attributes
  carry the numbers only (permissions.md §10), for users as for groups.
- **Root's changes are recorded** in the auth log (users.md §8.4): every `group` command but the
  list, and every `chmod` or `chown` of a gate (§5).
- **`user`** shows each user's groups.

## 8. What this doesn't do

- **No set-gid.** `chmod` still refuses the set-uid and set-gid bits (permissions.md §3); a
  directory's new files take the maker's gid, not the directory's.
- **No group administrators, no passwords, no `newgrp`.** Root alone changes membership, and a
  user is in all their groups at once.
- **No per-group limits** (memory, core 1 time): a runtime's limits are the runtime's, as
  Lua's `-m` is today.

## 9. Tests

- **Host:**
  - the record: encode, decode, the worst case, the drops of §4, `next_uid` raised by a gid, a
    record with groups read by a reader without tag 37 (carried, written back unchanged), and
    a member that is no user dropped; `fuzz_config` on the new list;
  - the names: a group refused a user's name and the reverse, `nobody` refused for both;
  - the commands, and `chown` by a group's name;
  - the access test: owner, own gid, a group, none; root; "nobody"; a held credential seeing a
    join and a leave; `files_cred_removed()` emptying the groups;
  - the gate: each row of §5.1's table, `lua -e` tested like a file, root's boot script and Lua
    task tested as root, a missing gate made at mount and an existing one left alone, the
    defaults after `sd adopt` and `sd format`, no card or a card not adopted (root only), a
    missing gate or one that can't be read (root only), and root's `chmod` of its own gate recorded.
- **Board, once at the end:** on dev-1, a user in and out of a gate's group starting `lua`,
  over SSH and from their schedule; a join and a leave while a shell is open.

## 10. Build plan

1. **The record and the commands** (§4, §7): groups stored and listed, `id`, `chown` by group
   name, `ls -l` names, `nobody` refused. Nothing tested by the file system in this step. **Built.**
   (`config.c`'s `config_group_*()`, `ssh/group_cmd.c`; `config_group_join()` and `leave` take
   the users together and name the one a refusal is about. A group's members are users, and a
   record holds 7 users, so the limit of 7 members can't be reached; the check stays, for a
   later raise of the user limit. `group leave`'s word about a running script (§6) comes with
   the runtime gates, step 3.)
2. **The access test** (§3.1): credentials carry their groups, refreshed in place. **Built.**
   (`fs_cred_t` has `ngroups` and `groups[8]`, 24 bytes; `in_group()` in
   [src/fs/fs.c](../../src/fs/fs.c) counts only the first `ngroups` slots and never matches gid
   0; `files_cred_own()` fills a record from `files_user_groups()` (modes.c, the configuration)
   and `files_cred_groups_changed()` reads every record's groups again, called by every `group`
   change and by `user del`. `config reset` empties them through `files_cred_removed()`. No other
   code tests a group by hand: `untrusted.c`'s group-writable test looks at mode bits only, and
   chown, SFTP's and Lua's checks go through the layer.)
3. **The gates** (§5, §6): `/sys/bin` in the layout, the gate step in `stage_make_layout()` and
   `repair_layout()`, the reset in `sd adopt`, the test in `start_job()`, and gate changes
   recorded in `record()`. The WebAssembly
   and native runtimes test their own gates when they are built. **Built.**
   (`CARD_SYS_BIN`, `CARD_GATE_LUA` in `core/cardpaths.h`; `stage_gates()`, `stage_gate_put()`
   and `stage_gate_allows()` in [src/files/stage.c](../../src/files/stage.c), the table of
   gates and the one test: the starter's credential against the file's owner, group and mode by
   `fs_access_ok()`, read as the system, never mounting a card. `stage_make_layout()` makes the
   gate after the directories, `repair_gates()` in owners.c at each mount (missing: made, there:
   left), and `adopt_gates()` resets it in `sd adopt`, before the staging step and so before the
   id is written; a failure leaves the card not adopted. `start_job()` calls `gate_refusal()`
   first, before even "a script is already running", for every route (the `lua` command in all
   its forms, `script_host_start_bg()` for cron's tasks, the boot's autorun, and run-by-name, whose
   `#!/sys/bin/lua` line is the same path as `BYNAME_LUA_PATH = CARD_GATE_LUA` and runs as a
   `lua <file>` line). The starter is `script_gate_uid()` (script_rights.c): the shell's user, or
   "nobody" for a shell on no channel; with no shell the entry's user, or root for root's
   schedule and the boot. `modes.c`'s `change()` records every `chmod` or `chown` that succeeds
   on `/sys/bin` or below. `group leave` says `<user> still has a script running (core1 stop)`
   through `script_host_user_running()`; `group del` says nothing of the kind, as §6 asks only of
   leave.)

## 11. What this changes in other notes

- **users.md §4.1** ("There are no groups"): groups exist (this note); a user's gid is still
  their uid, a user's name can't be a group's, and `nobody` is refused.
- **permissions.md §2.1** (the execute flag is for scripts): it also starts a runtime (§5).
  **§3** ("There are no groups"): the group class also matches the credential's groups (§3.1).
  **§5**: the table gains `/sys/bin`, and the repair its exception for gates. **§6**: `sd adopt`
  also resets the gates.
- **config-format.md**: tag 37 in the tag table, added without a schema bump (§4).
- **docs/lua.md**: `lua` may be refused by its gate.
