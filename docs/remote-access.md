# Remote access

## SSH

Once the device has a Wi-Fi network and at least one trusted key, it starts an SSH server on
port 22. The log shows the IP address and the host key fingerprint:

```
wifi: connected, ip 192.168.1.89
sshd: listening on port 22 (up to 3 sessions), host key ssh-ed25519 SHA256:...
```

Check that fingerprint (also shown by the `ssh` shell command over USB) against the one your
client prints on first connection, then log in:

```sh
ssh <device-ip>
```

- Only public-key login is accepted, with one of the trusted keys, and **the login name selects
  the user**: `ssh alice@<device-ip>` logs in as alice if alice is `root` or a user (`user`
  lists them, `user add` makes one) and the key is listed for her. Each key is listed for one
  or more users (`key list` shows them; `key add <users>` trusts a key for them, `key del <n>
  <user>` stops listing it for one). A name that is no user and a key that is not listed for
  the name are refused with the same `Permission denied`, so a client learns nothing about
  which users exist; the auth log says which it was. `ssh` with no name uses your local
  account's, so the board needs a user of that name (or a `User` line in your ssh config).
  The greeting says who you are (`logged in as alice (key laptop)`). The user decides who a
  session is, and what it is called (`alice/2` in `who`, `wall`, `chat`, `ssh` and the log); it
  also decides what the session may do: root over SSH has root's rights, with the prompt
  `root@sos# ` (user and hostname; another user has `alice@sos> `), and the few things only
  someone at the device may do stay on the serial console ([design/users.md](design/users.md) §8).
  An ordinary user whose key is marked `+sudo` (`key add alice,+sudo`) runs one line as root with
  `sudo <line>` and the console password, asked again after a minute without `sudo`
  ([man/sudo.txt](../man/sudo.txt)).
  A session ends at once when its key is no longer listed for its user (`key del`, `key del <n>
  <user>`, `user del`, `config reset`).
- The Ed25519 host key is generated on the device when it is first set up and stored sealed,
  in two copies: in the last 4 KB flash sector (the key sector) and in a sector of its own, so
  a power cut while it's written leaves one whole copy. It survives reflashing. The private
  key never leaves the device.
- **The host key belongs to the board's owner.** It is sealed under a key that depends on the
  board and on the owner secret in its configuration. Erasing the configuration (`config
  reset`, provisioning it again, or erasing it over USB) therefore makes the host key
  unreadable, and the next setup makes a new one: SSH clients see a changed host key and warn.
  That is intended. Someone who wipes a board and sets it up as theirs is a new SSH identity,
  not the old board.
- Up to 3 concurrent sessions on a Pico 2 W, shells and SFTP together, and up to 6 on a Pico Plus 2
  W: 4 shells and 2 SFTP sessions (`src/ssh/ssh_limits.h`). While all are in use, further
  connections are refused with an SSH disconnect message the client displays ("Too many connections:
  all 3 SSH sessions are in use, try again later"). The last place, on a Plus 2 W the last shell's,
  is kept for root: ordinary users hold at most 2 sessions on a Pico 2 W, and 3 shells and 2 SFTP
  sessions on a Plus 2 W. There, a shell too many is told so and closed, and for a third SFTP
  session the client says "subsystem request failed". With work in all six at once memory gets
  short: `gzip` and Lua scripts may be refused, and a TLS connection (a program's, `https`) can
  be too. Each session gets its own shell, separate from the others and from the USB console.
- Connections that don't log in can't hold the server. A connection has 30 s to log in, but
  only 5 s once another connection has been refused while it is still logging in (someone is
  waiting for its slot). An address whose connections end without a login 30 times within a
  minute is refused (its connections are reset) until it has stayed away for a minute;
  successful logins don't count. Up to 16 addresses are tracked, and an address that has been
  refused keeps its place, so rotating through addresses doesn't free one. `ssh` shows how
  often either happened.
- Keys and nonces come from wolfCrypt's Hash-DRBG. Each one is seeded from a master DRBG,
  which is seeded from the RP2350's hardware random number generator (its raw samples, the ones
  the boot's `trng` check tests) and reseeded from it hourly and before every long-term key
  (docs/design/health.md §9.11). So do the other random values the board sends: NTS requests'
  fields, and lwIP's DNS and DHCP ids and its ports (a keystream keyed from a DRBG).
- `help` lists commands; `ssh` shows the active sessions (yours marked `*`) and `who` who is
  logged in; `logout` or Ctrl-D ends the session. Root ends another one with `logout <n>`, or
  `logout d<n>` for a detached one, by the numbers `ssh` lists: shell or SFTP, with its jobs and
  without keeping it for `attach`. The user can log in again.

### A message at login

Root can leave a message for whoever logs in, in `/var/conf/motd` on the card
(`edit /var/conf/motd`; `rm` it to stop). It is shown after the greeting of an SSH login with a
terminal and of a console login with its password, not to `scp`, `sftp` or piped commands
(`ssh -T`). It is plain text: escape sequences don't pass, so no colours. At most 1024 bytes are
shown; a longer file is cut after its last whole line, with a note. Without a mounted card there
is no message, and a file made unreadable for others (`chmod 0600`) is shown to root alone.

Nothing is sent before the login: SOS has no SSH banner, which clients would also print for
every `scp`.

### Running commands without logging in

```sh
ssh <device-ip> version
ssh <device-ip> cat /sys/log/daemon.log > daemon.log
ssh <device-ip> 'df -h | head -n 2' && echo fine
```

The line runs as if typed at the prompt, without a prompt or a greeting, and its output comes
byte for byte. Error messages come in the same stream, so check the status of a file fetched
so. Quote what the PC's shell shouldn't touch (`*`, `|`, `>`). `ssh` ends with the line's
status:

| Status | Meaning |
|---|---|
| 0 | it worked |
| 1 | it failed, or was stopped |
| 2 | an option or a word SOS doesn't have |
| 127 | no such command |
| 255 | `ssh`'s own: no connection, or it broke. Also when the board restarts, so for `reboot` |

A command that asks a question or needs the whole screen (`edit`, `sudo` when it wants the
password) says that it needs a terminal and fails: `ssh -t` gives it one, as in
`ssh -t <device-ip> edit notes.txt` or `ssh -t <device-ip> sudo reboot`. With `-t` the output is
made for a terminal, so leave it out to fetch a file. Without it the command gets no input: what
is piped into `ssh` is dropped.
It takes one line of at most 256 bytes; put more in a file and run `ssh <device-ip> sh <file>`.
When `ssh` ends early (Ctrl-C, a lost connection), the command ends with it, and `&` and Ctrl-Z are refused:
only a login's shell is kept for `attach`.

Lines can also be piped in, without their status:

```sh
printf 'version\nuptime\n' | ssh -T <device-ip>
```

Each line runs as if typed at the prompt, in order. The session ends when the input does, so
no `logout` is needed. Without a terminal (`-T`) the line editor takes only typing, Backspace and
Tab: arrow keys, Ctrl-L, Ctrl-T and Ctrl-R do nothing.

### File transfer

SFTP is served on the same port with the same login, rooted at the card:

```sh
sftp <device-ip>
scp r.bin <device-ip>:/review/
scp <device-ip>:/review/r.bin .
```

`scp` works because OpenSSH 9.0 and later copy over SFTP. `scp -O` (the old protocol) doesn't:
it runs `scp -t` on the device, and SOS's own `scp` has no such option. `scp -p` keeps the modification time. See
[Files: file transfer](files.md#file-transfer-sftp) for speeds and what can be written.

## Detached sessions

When an SSH connection drops (you kill the client, Wi-Fi is lost, you type ssh's `~.`) while its
shell has a running command (in the foreground or in the background, `&`), commands typed ahead,
an open question (`cp`'s overwrite question, the `lua` prompt), or a background job's notice
not yet shown, the shell is not ended. It is **detached**: the command keeps
running and the newest 4 KB of its output is kept. A shell at an idle prompt is ended as before.
Being in the chat room alone doesn't keep a shell; a detached shell leaves the room.

Full-screen programs (`edit`, `more`, `<command> | more`) are kept too: the editor keeps its
unsaved changes, and a command under `more` keeps running. They draw nothing while detached. When you
attach, a full-screen program redraws whole for your terminal, at its size, even if that differs from
the old one; `more` goes on below what is there.

```
detached: d1  fetch https://example.org/big.tar.gz   12m ago, running
detached: d2  lua                                    40m ago, question open
attach with 'attach d<n>'
```

At login, the greeting lists the detached shells that belong to you (your user, your key), as above. `attach`
gets one back:

- `attach` alone lists your detached shells (`d1`, `d2`) and your other live sessions that are
  worth keeping, by session number as `ssh` shows them. With only one, it still just lists it.
- `attach d1` ends your current shell and puts you in the detached one. It prints `attached to
  d1 (detached 12m ago)`, then `[... <n> bytes not shown ...]` if output was dropped, then the
  kept output, then the prompt or the open question again. The history, the running command and
  an open question all carry over. Background jobs carry over too: they ran on while detached,
  holding their output as always ([man jobs](../man/jobs.txt)), and at the prompt each is shown
  in job order, a finished one's notice with its output (`[1] done: ...`) and a running one's
  output so far (`[2] running: ...`). A stopped job keeps its output for `fg`.
- `attach 2` takes over live session 2 when it is yours and worth keeping. Use it after Wi-Fi
  drops: the board notices a vanished client only after about 2 minutes (TCP keepalive). The old
  connection gets `[taken over by a new login from <ip>]` and is closed. You aren't asked to
  confirm.

`attach` works over SSH only; on the console it says `attach: SSH sessions only`.

Rules:

- Only a login of **the same user with the same key** that started a shell can see it or attach
  to it. Another key, or another user logging in with the same key, sees nothing at login, and
  its `attach` lists nothing of yours.
- At most 2 detached shells. If both hold shells that are still running, a third drop ends its
  shell as before and the log says so. An idle detached shell is freed to make room.
- A detached shell is freed when it has been idle (nothing running; a background job paused
  for room to hold its output counts as idle) for 30 minutes, when it runs
  `exit` or `logout` that you typed ahead before the drop, when its key is no longer listed for
  its user (`key del`, `key del <n> <user>`, `user del`, `config reset`), when the SSH server
  stops, and at reboot. Nothing survives a reboot.
- Taking a key away from a user also ends that user's live sessions on it, shells and SFTP, at
  once (`key del <n>`: every user's on that key; `key del <n> <user>` and `user del <name>`: that
  user's, and the other users of the same key go on): their clients are disconnected and their
  shells ended, not detached (`sshd: key no longer listed for its user, ending <name>` in the
  log).
- `ssh` lists detached shells under the sessions (`  d1 alice (laptop)  detached  12m
  running  fetch https://...`, the command only to the console and to the same user with the same
  key), and `who` shows them as `  d1 <user>  (detached 12m)`. In Lua,
  `sos.ssh.status()` has a `detached` field with their number.
- Each login's shell takes about 3.5 KB of heap, shown as the `shell` line of `mem`, and each of
  its background jobs about 0.4 KB more while it is there. A detached shell adds its 4 KB of kept
  output.

Example: start a download, close the laptop, and pick it up again later.

```
alice@sos> fetch https://example.org/big.tar.gz /big.tar.gz
[the terminal is closed here; later, log in again with the same key]
detached: d1  fetch https://example.org/big.tar.gz /big.tar.gz   25m ago, running
attach with 'attach d<n>'
alice@sos> attach d1
attached to d1 (detached 25m ago)
saved /big.tar.gz: 48211968 bytes in 1714.2 s (27 KB/s)
sha256: 3f1c...
alice@sos>
```

If Wi-Fi dropped instead, the board only notices after about 2 minutes. Log in again before that,
and the greeting lists nothing yet: `attach` shows the old session by its number, and `attach
<n>` takes it over.

See [man/attach.txt](../man/attach.txt) and the [design note](design/ssh-detach.md).

## Messages between sessions

The people logged in (the console and each SSH shell) can message each other:

- `wall <message>` shows a message in every other shell at once.
- `chat` joins a chat room: each line typed at the `chat> ` prompt goes to everyone else in it.
  `/who` lists the room; `/quit`, Ctrl-C, or Ctrl-D on an empty line leaves.
- `who` lists each shell: slot, name, where it's connected from, whether it's in the chat.

Each person is named after the user they logged in as (`alice`), the console is `console`, and
messages add the slot (`alice/2`), so two logins of one user are told apart. The key's comment is
the key's label (`key list`), not a name. A message arrives between keystrokes: the line being typed is
redrawn after it, and a full-screen `edit` holds messages until it quits. Messages are kept only
in memory (the last 16), never in the log or on the card. A client that stops reading holds
a sender up for at most 2 seconds; after that it misses messages, and is told how many. See
[man/wall.txt](../man/wall.txt), [man/chat.txt](../man/chat.txt) and [`src/chat/`](../src/chat/README.md).
