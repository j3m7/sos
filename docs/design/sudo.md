# sudo, one command as root: design note

Status (2026-12-29): **proposed, nothing is built.** The user asked for a way to act as root from
an ordinary user's SSH session with two factors, the key and the console password, and agreed to
the "may sudo" list of §4 and to the limit on wrong passwords (decision 5). The rest of §2 is recommended and open. It builds on
[users.md](users.md) and [permissions.md](permissions.md), and changes users.md §5.5's "There is no
`su`".

## 1. The problem

- **Root is another login.** To install a package for everyone, `alice` leaves her session, or
  opens a second of the board's 3, as `root`.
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
| 3 | What becomes root | *Recommended:* one command line, never the session (§5) |
| 4 | How often the password is asked | *Recommended:* every time. A grace period can come later; it would weaken §7's third point |
| 5 | Wrong passwords | **Taken:** a count of their own, kept in flash, with the console's delays; after 10 in a row `sudo` is off until someone logs in at the console (§6) |
| 6 | How the list is edited | *Recommended:* `+sudo` in the place of a user's name: `key add alice,+sudo` (§4.2) |
| 7 | Without a terminal (`ssh -T`), in scripts, in cron | *Recommended:* refused (§3) |
| 8 | What stays on the console | *Recommended:* users.md §8.2's list, unchanged. `sudo` gives root's rights, not the console's |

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
- **It is the line's first word.** `time sudo ...` and `... | sudo ...` are refused, saying so.
- **In a root shell** it runs the line and asks nothing, so written instructions work in both.
- **Refused before the password is asked,** with the reason: a key that may not, no console password
  set or none that can be checked, no terminal (the answer would be echoed at the other end), too
  many wrong answers.
- **Refused in a script, under cron and in `watch`:** nobody is there to answer.
  `sudo sh <file>` runs a script as root, and is the way to do several things.
- **Refused for what is the session's own:** `sudo`, `attach`, `fg`, `bg`, `jobs`, `logout`, `cd`.
- **Lua stays "nobody"** under `sudo`, as when root starts it (users.md decision 8).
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
- `key del <n> +sudo` takes it off. `key del <n>`, or its last user going, takes it off too.
- `key list` shows `alice,+sudo`. `provision.conf`'s `ssh_key` lines take the same word.
- Both changes are recorded as every change to a key is.

### 4.3 The record

A new field of the system record ([settings-store.md](settings-store.md)): a list, at most 8, of the
SHA-256 of a trusted key's blob. Its tag is the next free one, with `SETREC_TAG_OPTIONAL`.

- **Upgrading** changes nothing: a record without the field has nobody on the list.
- **Older firmware** ignores the field and keeps it. The keys are ordinary users' keys there, and
  there is no `sudo`: it fails closed. The two other ways don't: a mark on a root listing that older
  firmware may ignore gives that key full root there, and one it may not ignore makes the whole
  record "newer", so the board has no users, keys or Wi-Fi.
- **An entry with no such key is dropped** when the record is loaded, as a Wi-Fi network's stored key
  is. One case is left: older firmware removes a key and later trusts the same key again; after the
  upgrade it is on the list again.
- **Room:** 288 bytes at most (8 of 4 + 32). The build fails if less than 512 stay free.

In RAM it is a flag in `config_key_t`.

## 5. One line as root

### 5.1 Where the elevation lives

Not in the shell: `shell_set_user(sh, 0, "root")` would make root of its background jobs, and of
whatever is typed next. It is a flag in **`shell_job_t`**, the context a line owns while it runs.
That already moves whole when a line goes to the background, is stopped, or comes back (jobs.md
§3.1), so `sudo fetch ... &` stays root's and the line typed after it doesn't become so.

The flag has to be carried, or dropped, in these places:

| Where | What happens |
|---|---|
| A new line starts; the prompt is drawn | cleared. **At a prompt no shell is elevated** |
| `&`, Ctrl-Z, `fg`, `bg` | goes with the job, as it is |
| A script's line (`shell_sub_start()`) | copied from the script's job: the inner context starts zeroed, so forgetting it fails closed |
| A question (`shell_ask()`) | copied into `shell_question_t`, and set again around the answer's callback, a cancelled one's too |
| A job started by an answer | has it from the callback |

The question matters because a command that asks has often **ended**: `pkg key add` returns, the
prompt is the question, and the "yes" arrives as the next line. Without the copy the answer would be
refused; with the flag left on the shell, the next command would be root's.
`shell_question_taken()` asks whether the holder is root: for an open question it must ask the
question's flag.

### 5.2 Two users, and which one is meant

- **The effective user** is root while an elevated line runs. `shell_is_root()`, `shell_rights()` and
  `files_cred()` answer with it.
- **The login user** never changes. `attach`, the list of sessions, the chat, the session's slot and
  the checks of the key use it. The session still counts as an ordinary user's.

18 files outside the shell's core read `sh->uid` or `sh->user` directly today. Under `sudo` those must get the effective
one, or `sudo cron add` makes `alice`'s entry and `sudo mail` opens her accounts: cron, mail, secrets,
irc, httpd, native, script, `ssh`. The fields are **renamed**, with an accessor for each of the two
questions, so that every reader fails to compile until someone has chosen.

### 5.3 When the session changes

- **The connection drops:** an elevated line that is running goes on, as any other. One that asks a
  question, or has the screen (the editor), is cancelled. Otherwise whoever attaches next, with the
  key alone, would type into a root program. The same when a live session is taken over with
  `attach <n>`.
- **The key loses the right:** if anything in the shell is elevated, the session ends, as it does when
  a key is no longer listed for its user (users.md §5.3). A detached shell is freed. Otherwise only
  the next `sudo` is refused.

### 5.4 From the password to the line

The answer to the question overwrites `sh->line`, so the text after `sudo` is kept on the heap until
the password is right, then run as a line. It starts **after** the check's job has ended, not from
inside its step. It goes into the history once, as typed. What was typed or pasted after the `sudo`
line and before the question isn't its answer: it is thrown away.

## 6. The password

**The check is its own.** `settings.c` has one check job, and `settings_console_check_begin()` gives up
one that is running. The console's login steps that same job. If `sudo` used it too, in slices, one
could finish the other's: a right password typed at the console could elevate an SSH session. `shred`
avoids this by checking in one go, which stops the main loop for a few hundred milliseconds; that is
fine once in a board's life and not here. So `sudo` allocates a `pwv_job_t` of its own (internal RAM,
wiped) and `settings.c` gets a begin, step and abort that take it. One `sudo` check runs at a time on
the board; a second is told to try again.

**The count is its own too.** With the console's, a guesser over SSH could keep the person at the
console waiting. It is kept in flash, as the console's is, so that a crash or a power cut doesn't give
the guesses back. (`reboot` is root's, so a guesser can't simply ask for one.)

- It goes in the sixteenth page of the failcount sector ([failcount.h](../../src/core/failcount.h)
  uses 15), as two tracks of bits: checks started, and cleared. When either count needs the sector
  erased, both are written back.
- An answer is counted **before** it is checked. A reset, a Ctrl-C or a dropped connection counts as
  wrong.
- After a wrong answer, `failcount_delay_ms()`: 1 s, 2 s, 4 s ... 30 s, for the whole board. An answer
  given sooner is refused, neither checked nor counted, as `passwd` does.
- **After 10 in a row `sudo` is off** until a right password at the console. This lets someone with a
  key that may `sudo` turn it off for the others; it takes no other key's login away.
- If the count can't be written, `sudo` is refused.

**The log** (auth): each wrong answer and each refusal, with the user, key and address; each elevation,
with the start of its line. Changes made by it read `by alice as root (SHA256:... laptop) from ...`.
The password is wiped as soon as the check has started.

## 7. What this protects, and what it doesn't

- **A stolen key on the list alone:** the thief is `alice`, not root, and gets 10 guesses.
- **The console password alone:** worth nothing over SSH without such a key.
- **An open session left unattended:** `alice`'s. No password is remembered.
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
- **RAM:** a flag in each job and question, and 8 bytes in the configuration. During a check, one
  `pwv_job_t` and the kept line.

## 9. Tests

- **Host, the leak table:** for each way a line ends (done, failed, Ctrl-C, killed, a question answered,
  cancelled, dropped or taken over, a refused start), the next line is not root's. The same with a
  background job of each kind beside it, in both directions.
- **Host, the gates:** users.md §12's table of every gated command gets a fourth caller, `alice` with
  `sudo`: as root over SSH, console only still refused.
- **Host, the rest:** the check beside a console login, each order; the count across a reset and an
  erase; the record (round trip, an entry with no key, what the last release does with it); attach and
  detach (§5.3); a pasted block after `sudo`.
- **Fuzz:** `fuzz_settab` with the new field.
- **Lint:** `lint-console-only.py` and the manual's marks stay as they are: "(root)" now also means
  "with `sudo`", which `man intro` says.
- **Board:** one run at the end, on dev-1: a key on the list alone refused as root, `sudo pkg install`,
  wrong answers across a reboot.

## 10. Build plan

Each step is a PR, and only the last gives anyone new rights.

1. **The list** (§4): the field, `key`, `provision.conf`, `config`, their pages. It has no effect yet,
   and the page says so.
2. **The two users** (§5.2): the fields renamed, every reader decided. No change in behaviour.
3. **`sudo`** (§3, §5, §6), with its page, `man intro`, `commands.md`, `remote-access.md`, `SECURITY.md`,
   and users.md §5.5 and decision 3.

## 11. Left out

- A grace period (decision 4), and a root shell (`sudo -s`): both leave a session that is root with
  nobody there.
- A right for some commands only, as in `sudoers`. The board has 7 users at most.
- A password for each user. It would keep the console's off other computers (§7), and is the change to
  make if that turns out to matter.
