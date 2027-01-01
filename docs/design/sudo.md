# sudo, one command as root: design note

Status (2026-12-29): **decided and built;** §10 lists the steps. The user asked for a way to act as
root from an ordinary user's SSH session with two factors, the key and the console password, and has
agreed to every answer in §2. Changed on 2026-12-30: the password is remembered for a minute (§5.5). One independent review of the text against the code is folded in. It builds on
[users.md](users.md) and [permissions.md](permissions.md), and changes users.md §5.5's "There is no
`su`".

## 1. The problem

- **Root is another login.** To install a package for everyone, `alice` leaves her session, or
  opens another one, of the few the board has, as `root`.
- **Root over SSH has one factor.** Whoever holds a key listed for root is root. users.md decision 3
  says so: one key for `root` and `alice` "protects against accidents, not against a stolen key".

The goal: `alice` runs one command as root, from her session, with her key and the console password.
And a key can be allowed that without being able to log in as root, so that the key alone, stolen,
isn't enough.

## 2. Decisions

| # | Question | Answer |
|---|---|---|
| 1 | The factors | **Taken:** the key this session logged in with, and the console password |
| 2 | Which keys may | **Taken:** one listed for root, or one on a new "may sudo" list, which gives no root login (§4) |
| 3 | What becomes root | **Taken:** one command line, never the session (§5) |
| 4 | How often the password is asked | **Taken 2026-12-30:** not again for a minute, which each `sudo` begins again, as on Linux (§5.5). It was every time until then. It weakens §7's third point |
| 5 | Wrong passwords | **Taken:** a count of their own, kept in flash, with the console's delays; after 10 in a row `sudo` is off until someone logs in at the console (§6) |
| 6 | How the list is edited | **Taken:** `+sudo` in the place of a user's name: `key add alice,+sudo` (§4.2) |
| 7 | Without a terminal (`ssh -T`), in scripts, in cron | **Taken:** refused (§3) |
| 8 | What stays on the console | **Taken:** users.md §8.2's list, unchanged. `sudo` gives root's rights, not the console's |

## 3. The command

```text
sudo <command line>
```

```text
alice@sos> pkg install foil             in alice's home, as today
alice@sos> sudo pkg install foil        for everyone
Console password:
```

- **The whole line is root's:** its pipeline, its redirect, `&` and `time` too (`sudo time ...`).
  This differs from Unix, where `sudo a > f` opens `f` as the user. Here the line is one job with
  one identity, and `sudo log > /var/conf/x` does what it says.
- **A `~` in it is the home of whoever typed it** (the user, 2026-12-30, #1771), as on Linux, and as a
  relative path starts in their directory: `sudo cp ~/app.conf /var/conf/` copies `alice`'s file. In a
  script run with `sudo sh <file>` a `~` is root's home, since the script runs as root.
- **It is the line's first word.** `time sudo ...` and `... | sudo ...` are refused, saying so.
- **At the prompt of a root shell** it runs the line and asks nothing, so written instructions work in
  both.
- **Refused before the password is asked,** with the reason: a key that may not, no console password
  set or none that can be checked, no terminal (the answer would be echoed at the other end), too
  many wrong answers.
- **Refused in a script, under cron and in `watch`,** root's too: nobody is there to answer.
  `sudo sh <file>` runs a script as root, and is the way to do several things.
- **Refused for what is the session's own:** `sudo`, `attach`, `fg`, `bg`, `jobs`, `kill %<n>`, `cd`, `exit`,
  and `logout` without a number. `sudo logout <n>` ends another session, which is root's to do.
- **A native program and a script have root's rights** under `sudo`, as when root starts them (`program_uid()`; "nobody" until
  2026-12-31). What a script loads must then be root's alone ([permissions.md](permissions.md) §8).
- **`sudo lua` without a file opens a prompt that is root's** until Ctrl-D or the session's end, and shows `# ` (the user,
  2026-12-31). It is the one way in which `sudo` leaves something of root's open. A root shell (`sudo -s`, §11) stays left
  out all the same: the prompt is one program the person asked for by name, it says what it is at each line, and
  the shell around it stays the user's. A dropped connection ends it. The console's idle lock doesn't: it goes on
  behind the lock. The rule holds for a prompt of any language.
- **Commands are looked up as root's:** a name that isn't built in is looked for in root's
  directories, never in `alice`'s. Built-in commands win over any file, so no file can stand in for
  `sudo`.
- **`needs root` says what would work:** in a session that may, "sudo <command>" comes first.
- **`pkg` doesn't change.** It installs for everyone in a root shell and in the home otherwise, and
  asks the shell which it is.

## 4. Which keys may

### 4.1 The rule

A session may use `sudo` if its key, **now**, is listed for root or is on the "may sudo" list. It is
asked when the command is typed and again when the password was right.

A key on the list alone is not a root key: `ssh root@`, `scp root@` and SFTP as root are refused by
the login check as it is, with nothing added to it. This is what makes two factors of it. **A key
listed for root gains no protection from `sudo`:** it logs in as root without the password. For the
second factor to mean something:

```text
root@sos# key add alice,+sudo ssh-ed25519 AAAA... laptop
root@sos# key del 1 root                if the key was root's before
```

`tools/man-install.sh` and `tools/tz-install.sh` log in as `root@` and still need a root key. One
kept offline or on one machine is enough. With none, the console remains the way back.

### 4.2 The commands

- `key add alice,+sudo [<line>]` puts the key on the list; for a key already trusted it adds only
  what is new. `+sudo` can't be a user's name. A key needs a user other than root beside it.
- `key del <n> +sudo` takes it off. `key del <n>`, or its last user other than root
  going, takes it off too.
- `key list` shows `alice,+sudo`. `provision.conf`'s `ssh_key` lines take the same word.
- Both changes are recorded as every change to a key is.

### 4.3 The record

A trusted key is stored with the uids it is listed for ([settings-store.md](settings-store.md), the
system record's tag 4). "May sudo" is one more entry in that list, **65535**, which is no user's: uids
end at 65533, and 65534 is "nobody". There is no new field.

- **Room:** none is taken. A key has 8 places, for root and 7 users. A key listed for root needs no
  mark, so 7 users and the mark fit. Only a key listed for root and all 7 users has no place for it:
  `key add` says so, and `key del <n> root` makes one.
- **It goes where the key goes:** nothing else refers to it, so no mark is left behind.
- **It is no login.** A login looks up a name, and no name gives 65535. `config_user_name()` goes on
  answering that there is no such user. What handles the list knows the entry by itself: the check of
  a loaded record (`users_valid_keys()`), `config_key_add()`, removing a user from a key, and the
  names `key list` and the log show. An entry alone, with no user other than root, isn't accepted.
- **Upgrading** changes nothing: no key has the entry.
- **Going back to firmware from before `sudo`** works while no key has it. With one, the older firmware
  finds a user that doesn't exist and refuses the whole system record as "newer": no users, keys or
  Wi-Fi, so the board is off the network. It fails closed, and nothing is erased or written over.

> **Before going back to older firmware,** take `+sudo` off every key: `key del <n> +sudo`. If it was
> forgotten, flash the newer firmware again over USB and everything is back. **Don't run
> `config reset`,** though the older firmware's message offers it: it erases the settings for good,
> with the secret that opens an encrypted card.

`man key` says the same. An update that goes back by itself isn't affected: no setting can be saved
while new firmware is on trial, so no key gets the entry then.

Two other ways were weighed. A field of its own that older firmware ignores keeps the board on the
network after going back, but takes 68 of the 109 bytes the record has left (a mark for each key), or
13 (a bit for each key, and a check value over all of them, or a bit could come to mean another key).
Both need code to match marks with keys. The user chose the entry (2026-12-29).

## 5. One line as root

### 5.1 Where the elevation lives

Not in the shell: `shell_set_user(sh, 0, "root")` would make root of its background jobs, and of
whatever is typed next. It is a flag in **`shell_job_t`**, the context a line owns while it runs.
That already moves whole when a line goes to the background, is stopped, or comes back (jobs.md
§3.1), so `sudo fetch ... &` stays root's and the line typed after it doesn't become so.

The flag has to be carried, or cleared, in these places (`shell_core.c`):

| Where | What happens |
|---|---|
| A new line starts, the prompt is drawn, `shell_bind()` | cleared in the **foreground's** context. **At a prompt no shell is elevated.** A log message can draw the prompt while a background job is being stepped; `sh->job` is then that job's, which keeps its flag. A prompt that is only drawn again (around a message, after Ctrl-L or a new width) clears nothing: a message can come while a line's command starts |
| `sudo ... &` | `run_background()` starts from an empty context, so it sets the flag there, as it does for `time`, and the foreground's is cleared. The line's patterns are expanded before that, and as root |
| Ctrl-Z, `fg`, `bg` | goes with the job, as it is |
| A script's line (`shell_sub_start()`) | copied from the script's job: the inner context starts zeroed, so forgetting it fails closed |
| A question (`shell_ask()`) | copied into `shell_question_t` from the context that asks, which isn't always the one `sh->job` holds (`msg_aside`) |
| An answer, or a cancelled question's NULL | the question's flag is set for the callback, and the one before is **put back** after it. `shell_question_cancel()` runs a background job's callback while `sh->job` is the foreground's: without that, the line `alice` is running would become root's. A job the callback starts in that context keeps the question's flag |
| `unask_aside()`, `host_aside()` | they save named fields of the job: the flag is added |

Pipelines, the pager and `watch`'s capture stay in one context and need nothing more. The pager of a
root line is root's until it quits.

The question matters because a command that asks has often **ended**: `pkg key add` returns, the
prompt is the question, and the "yes" arrives as the next line. Without the copy the answer would be
refused; with the flag left on the shell, the next command would be root's.

**State kept for each shell, outside the core,** outlives the line, and would be found again by a line of
another user: the built-in mail's view files and question state were such, until it left the firmware.
So every table keyed by a `shell_t` stores the user it was made for, and state made by a line of one
user is never used by a line of the other.

**The line's name** starts with `sudo`. The record of file commands, and Ctrl-Z's look for commands that
can't be stopped, take its first word. Both skip `sudo`, as the second skips `time`.

### 5.2 Two users, and which one is meant

- **The effective user** is root while an elevated line runs. `shell_is_root()`, `shell_rights()` and
  `files_cred()` answer with it.
- **The login user** never changes. `attach`, the list of sessions, the chat, the session's slot and
  the checks of the key use it. The session still counts as an ordinary user's.

19 files outside the shell's core read the shell's `uid` or `user` directly today. Under `sudo` most
must get the effective one, or `sudo cron add` makes `alice`'s entry and `sudo secret list`
shows her names: cron, secrets, httpd, native, script, `ssh`. The fields are **renamed**, with an accessor for each of the two
questions, so that every reader fails to compile until someone has chosen.

**The effective user is asked only from inside the shell's own running line.** For another shell the
answer would depend on which of its jobs is in place at that moment. What is asked later, or by another
shell, is stored when it starts: whose an outgoing `ssh` connection is (`sshc_run.c`), and whether a
question is root's (`shell_question_taken()` asks the question's flag, not the holder's shell).

Step 2 found these askers outside the running line. Each has its stored answer since step 4's first part: `shell_question_taken()`
as above; and `users_line()` (`record.c`), which
`sshc_run.c` reaches from the main loop when an idle or ended connection is logged, and which would charge
the line to the wrong user's share of the log (`shell_log_change_as()`).

### 5.3 When the session changes

- **The connection drops, or the session is taken over with `attach <n>`:** nobody who has only the key
  may type into a root program.
  - Every elevated question and full-screen program of the shell is cancelled, those of stopped jobs
    too. A password check under way is ended, and stays counted.
  - An elevated job that runs goes on, but is marked: from then on, if it asks or wants the screen, it
    is cancelled instead, attached again or not.
  - Whoever attaches can read what it prints, and can stop it.
  - A root login's own `sudo` is left alone: its key is root without it.
- **The key loses the right:** if anything in the shell is elevated, the session ends, as it does when
  a key is no longer listed for its user (users.md §5.3). A detached shell is freed. Otherwise only
  the next `sudo` is refused.

### 5.4 From the password to the line

The answer to the question overwrites `sh->line`, so the text after `sudo` is kept on the heap until
the password is right, then run as a line. It starts **after** the check's job has ended, not from
inside its step. It goes into the history once, as typed.

**The check runs in raw mode,** as the console's does (`login.c`). Keys typed during it are dropped, and
Ctrl-C ends it, counted. As an ordinary job it could be stopped with Ctrl-Z and would hold the board's
one place for a check, or be sent to the background and start the root line there.

**What came with the `sudo` line isn't its answer.** The rest of a pasted block is still in
`process_input()`'s own buffer when the question is asked, and would be taken as the password. No call
drops it today, so this one is new. It covers what has arrived; a later packet can't be told from
typing.

An answer of nothing cancels, uncounted.

### 5.5 The password, remembered for a minute

After a right password, `sudo` in the same session asks nothing for 60 seconds. Each line it accepts
begins the minute again, from the line's **start**: after an hour in `sudo edit` the next one asks,
so closing an editor somebody left open gives nothing. A line that then fails has begun it too; one
that is refused hasn't.

**It is kept in the shell** (`shell_t`: until when, and `sudocheck_stamp()` then), in no job and no
question, so nothing that runs can inherit it. Only `sudo_typed()` reads it, for a line at a prompt.
At a prompt the shell is still not elevated. What §3 refuses is refused as before, and the key's
right is asked at every line.

| What ends it | Where |
|---|---|
| the minute is over, by the time since the board started; no change of the date touches it | `sudo.c` |
| `sudo -k`, and any other line of `sudo` that begins with `-`, though it is refused | `sudo.c` |
| logout, for what was typed ahead too; the connection drops, another session begins or another user is set | `shell_logout()`, `end_session()`, `shell_left()`, `shell_set_user()` |
| the session is detached, attached or taken over | `shell_rebind()` |
| the key may no longer `sudo`: at the SSH server's next pass, so giving the right back doesn't revive it | `sshd_poll()`, `sudo_typed()` |
| the console password is set, removed or reset: the stamp is made from its salt, new each time | `sudocheck_stamp()` |
| 10 wrong passwords turn `sudo` off, for every session, also once the console has turned it on again | `sudocheck_stamp()`, `sudocheck_off()` |

A remembered password isn't checked again, so it neither adds to the count of wrong ones nor clears
it, and doesn't wait after someone else's (§6). The log line of the elevation ends in
`(password remembered)`.

`sudo -k <command>` is refused: on Linux it asks for that one line, and nobody needs it here.
In a root shell nothing is asked and nothing remembered.

## 6. The password

**The check is its own.** `settings.c` has one check job, and `settings_console_check_begin()` gives up
one that is running. The console's login steps that same job. If `sudo` used it too, in slices, one
could finish the other's: a right password typed at the console could elevate an SSH session. `shred`
avoids this by checking in one go, which stops the main loop for a few hundred milliseconds; that is
fine once in a board's life and not here. So `sudo` allocates a `pwv_job_t` of its own (internal RAM,
wiped) and `settings.c` gets a begin, step and abort that take it. One `sudo` check runs at a time on
the board; a second is told to try again. The answer is compared with the verifier in use when the
check ends, so a password changed meanwhile no longer works.

**The count is its own too.** With the console's, a guesser over SSH could keep the person at the
console waiting. It is kept in flash, as the console's is, so that a crash or a power cut doesn't give
the guesses back. (`reboot` is root's, so a guesser can't simply ask for one.)

- It goes in the sixteenth page of the failcount sector ([failcount.h](../../src/core/failcount.h)
  uses 15), as two tracks of bits: checks started, and cleared. When either count needs the sector
  erased, both are written back. The console's first check on a board without the sector's marker
  erases it too, and carries nothing today.
- An answer is counted **before** it is checked. A reset, a Ctrl-C or a dropped connection counts as
  wrong.
- After a wrong answer, `failcount_delay_ms()`: 1 s, 2 s, 4 s ... 30 s, for the whole board. An answer
  given sooner is refused, neither checked nor counted, as `passwd` does. After a restart the wait
  starts again, as `shred`'s does.
- **The wait and the limit are checked again when the answer comes:** several sessions may have had the
  question open before the last wrong one.
- A right answer clears the count.
- **After 10 wrong in a row `sudo` is off** until a right password at the console. This lets someone with a
  key that may `sudo` turn it off for the others; it takes no other key's login away.
- If the count can't be written, `sudo` is refused.

**The log** (auth): each wrong answer and each refusal, with the user, key and address; each elevation,
with the first two words of its line (what follows could be a password). Changes made by it read `by alice as root (SHA256:... laptop) from ...`.
The password is wiped as soon as the check has started.

## 7. What this protects, and what it doesn't

- **A stolen key on the list alone:** the thief is `alice`, not root, and gets 10 guesses, then
  as many again each time someone else's right answer clears the count.
- **The console password alone:** worth nothing over SSH without such a key.
- **Not an open session left unattended within a minute of its last `sudo`:** whoever sits down at it
  is root without the password, can keep that up by using it, and can make it last with `sudo key add
  root ...`. After the minute it is `alice`'s, unless a root program or question is open in it (the
  editor, a stopped job). `sudo -k` or logging out ends it at once.
- **Not what is pasted within that minute:** pasted text can't be told from typing, so each `sudo` line
  in it runs without a question. When the password is asked, the rest of a pasted block is dropped
  (§5.4).
- **Not a stolen root key** (§4.1).
- **Not a computer someone else controls:** it sees the password typed. The console password is then
  known to them too. Today it is typed at the console, and elsewhere only for `shred` (special builds)
  or in `provision.conf`. That is the price of using it here.
- **Not a program that imitates the question.** Someone with `alice`'s key can leave one in her home
  that prints `Console password:`. The question comes only after a line that starts with `sudo`.
- **Not what `alice` runs with it.** `sudo sh ~/x` runs a file that her key alone can change. The
  warning root gets for such a file (`files_warn_untrusted()`) is shown.
- **Whoever may `sudo` can become root for good:** `sudo key add root ...`. It is root's right, after
  both factors, and it is recorded.

## 8. Cost

- **Flash:** an estimate, 300 to 400 lines. Not measured.
- **RAM:** a flag in each job and question, 16 bytes in each shell (§5.5), and nothing more in the configuration. During a check, one
  `pwv_job_t` and the kept line.

## 9. Tests

- **Host, the leak table:** for each way a line ends (done, failed, Ctrl-C, killed, a question answered,
  cancelled, dropped or taken over, a refused start), the next line is not root's. The same with a
  background job of each kind beside it, in both directions.
- **Host, the remembered minute:** a row for each way it ends (§5.5), after which `sudo` asks and nothing
  has run; just before and just after the minute; and that a second session of the same user, a script,
  a background job and a refused line don't have it.
- **Host, the gates:** users.md §12's table of every gated command gets a fourth caller, `alice` with
  `sudo`: as root over SSH, console only still refused.
- **Host, the rest:** the check beside a console login, each order; the count across a reset and an
  erase, and the limit with several questions open; the record (round trip, the entry
  with and without a user, a full list, what the last release does with it), and no login as 65535; attach and
  detach (§5.3), with a job that asks only afterwards; a pasted block after `sudo`.
- **Fuzz:** `fuzz_settab` with the entry.
- **Lint:** `lint-console-only.py` and the manual's marks stay as they are: "(root)" now also means
  "with `sudo`", which `man intro` says.
- **Board:** one run at the end, on dev-1: a key on the list alone refused as root, `sudo pkg install`,
  wrong answers across a reboot.

## 10. Build plan

Each step is a PR, and only the last gives anyone new rights. Steps 1 to 3 don't depend on each other.
All four are in. No release came between step 1 and step 4: going back to older firmware (§4.3) is a trap from step 1 on, and
`sudo` is there only from step 4.

1. **The list** (§4; built): the entry, `key`, `provision.conf`, `config`, their pages. It has no effect yet,
   and the page says so.
2. **The two users** (§5.2; built): the fields renamed, every reader decided. No change in behaviour.
3. **The password** (§6; built): the check with a job of its own, and the count, with host tests. Nothing calls
   them yet. The `failcount` health check looks at the new page too.
4. **`sudo`** (§3, §5; built), Tab offering root's words after it, with its page, `man intro`, `commands.md`, `remote-access.md`, `SECURITY.md`,
   and users.md §5.5 and decision 3.

## 11. Left out

- A root shell (`sudo -s`): it leaves a session that is root with nobody there. A grace period was left
  out for the same reason until 2026-12-30, when the user chose Linux's way (§5.5): it ends by itself.
- A right for some commands only, as in `sudoers`. The board has 7 users at most.
- A password for each user. It would keep the console's off other computers (§7), and is the change to
  make if that turns out to matter.
