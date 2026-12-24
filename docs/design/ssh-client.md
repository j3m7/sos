# SSH client: `ssh`, `sftp` and `scp` to other machines: design note

Status (2026-12-24): proposed, for #737. The decisions in §2 are recommendations for the user to
confirm; the work goes on with them meanwhile. §11 says what is built.

## 1. The problem

SOS answers SSH, but can't call out: to copy a file from the board to another machine, that
machine has to log in to the board. A board behind a NAT, or one that should send its own backups,
can't be reached that way. wolfSSH's client half is already compiled into every image (its server
and client share one source file) and nothing calls it.

## 2. Decisions

| # | Question | Recommendation |
|---|---|---|
| 1 | Names | `ssh <host>`, `scp`, `sftp`, `ssh-keygen`, as everywhere else. `ssh` alone stays the server's status |
| 2 | Known hosts | One file per user in OpenSSH's format, `~/.ssh/known_hosts`, theirs alone (§4) |
| 3 | A new host | Its fingerprint is shown and the user types `yes`; nothing else accepts it. With nobody to ask, it is refused |
| 4 | A changed host key | Refused. There is no option to go on: `ssh-keygen -R <host>` forgets the old key first |
| 5 | Logins | The user's own key, made on the board, then a password typed at the prompt. No password in an option, a file or a script |
| 6 | The private key | Sealed on the card as mail's passwords are (§5.2). It can't be exported or imported |
| 7 | Who may use it | Every user, with their own files. Cron and scripts too, as long as nothing has to be asked |
| 8 | How many at once | One outgoing SSH connection on the whole board (§6) |
| 9 | No card, or no home on it | Refused for users other than root on the console: the host key can't be checked against anything (§4.4) |
| 10 | What a remote program may send to the terminal | A command's output: text, filtered as everything is. An interactive session: the sequences a full-screen program draws with, from a fixed list, and nothing else (§8) |

## 3. The commands

```
ssh                                             the SSH server's status, as before
ssh [-p <port>] [-l <user>] [<user>@]<host>     a shell on <host>
ssh [-p <port>] [-l <user>] [<user>@]<host> <command>...
scp [-f] [-P <port>] <source>... <target>       one side is [<user>@]<host>:<path>
sftp [-P <port>] [<user>@]<host>[:<dir>]        a prompt: ls, cd, get, put, ...
ssh-keygen [-f]                                 make this user's key (-f: replace the one there)
ssh-keygen -y                                   its public line, for authorized_keys
ssh-keygen -l                                   its fingerprint
ssh-keygen -F <host>[:<port>]                   the keys known for a host
ssh-keygen -R <host>[:<port>]                   forget them
```

Without a user, the login name is the shell's own user. `<host>` is a name or an IPv4 address of
up to 63 characters, as for `fetch`.

- `ssh <host> <command>` prints the remote command's output as this command's, so it can go into a
  pipe or a file; the remote's error output goes to the messages. A status other than 0 fails the
  command. The remote command gets no input: its end of file is sent at once.
- `scp` runs over SFTP, as OpenSSH's has since 9.0; the old protocol isn't offered
  (`WOLFSSH_SCP` stays off). It copies files, not directories, one after another. Board to board
  works, both being SFTP servers. A download goes to `<file>.part` and takes its name when it is
  complete, and an existing file is replaced only with `-f`, both as `fetch` does. An upload
  writes the remote file in place, as OpenSSH's does.
- `sftp`'s prompt has `ls`, `cd`, `pwd`, `lcd`, `lpwd`, `get`, `put`, `mkdir`, `rmdir`, `rm`,
  `rename`, `help` and `bye`.

## 4. The host's key

### 4.1 The file

`~/.ssh/known_hosts` for a user with a home; `/var/conf/ssh/known_hosts` for root, whose home is
the top of the card. The directory is made 0700 and the file 0600, the user's. A file or directory
that belongs to someone else, or that others may write, isn't used and the connection is refused.
Since the format is OpenSSH's, a file copied from a computer works:

```
nas.example.org ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAA...
[nas.example.org]:2222 ecdsa-sha2-nistp256 AAAAE2VjZHNhLXNoYTIt...
```

Only plain names are looked up. A hashed name (`|1|...`) or one with a wildcard is passed over, as
are comments. A `@revoked` line whose key is offered refuses it, whatever host it names; a
`@cert-authority` line is passed over, certificates being left out.

### 4.2 The check

It runs in wolfSSH's key callback, before the server's signature is checked and long before the
user's name is sent:

| The file says | What happens |
|---|---|
| This key, for this host | Goes on |
| Other keys for this host | Refused, naming the file's line and `ssh-keygen -R` |
| Nothing | Asked (§4.3) |
| The file can't be read, or a line naming this host is broken or too long | Refused |

The key types are Ed25519 and ECDSA (P-256, P-384, P-521); the board has no RSA for SSH. When the
file has a host's key, only the types it has are offered to the server, so a server that added a
key of another type doesn't look changed. A host known only by an RSA key is refused with that
reason.

The same key must come back when the keys are exchanged again during a session.

### 4.3 The question

```
The authenticity of nas.example.org can't be established: this is the first connection.
Its ssh-ed25519 key's fingerprint is
  SHA256:jN5lYJ8sQ2d1W9m...
Compare it with the one the host shows. Type 'yes' to trust it and go on:
```

The key exchange is finished first, so the fingerprint is that of a server that holds the private
key. The connection then takes nothing more from the network until the answer, and the user's
name goes out after it. Anything but `yes` ends the connection. The key is added to the file on
`yes`, by appending one line and syncing it. If that fails, the connection is refused: a key that
can't be kept would be asked for every time, and answering without looking would become a habit.

A question needs someone at a terminal and a command that isn't in a pipeline. Cron, a Lua script, a script
file, `ssh -T` without a terminal, `| grep` and the like get the refusal and the advice to connect once by hand.

### 4.4 Without a file

On a build without files, without a card, or for a user with no home, there is nowhere to keep a
key. Everyone is refused, except on the serial console, which asks every time and says that
the key isn't kept.

## 5. The login

The server is asked which ways it takes (`none` first, as OpenSSH does). The user's key is tried
if there is one, then the password, up to three times. A key and a password both, where the server wants the
two, works.

### 5.1 The password

Asked without echo (`alice@nas.example.org's password: `), only when the server offers it and only
after the host's key is settled. It is held in RAM until it is sent, then wiped; it is never
stored, logged or taken from the command line. Keyboard-interactive isn't built: a server
that takes only that (PAM's setting on some systems) is refused with the ways it named.

### 5.2 The key

`ssh-keygen` makes an Ed25519 pair from the board's random numbers and writes one file,
`id_ed25519.sos` beside `known_hosts`, 0600:

```
SOS sealed SSH key 1
public ssh-ed25519 AAAAC3Nza... alice@sos
sealed <base64>
```

The private half is sealed the way a mail password is ([email-sync.md](email-sync.md) §2): a base
key derived from the root secret at boot for this purpose alone, combined with the owner secret into the
key-sealing key, AES-256-GCM with a random nonce. The associated data is the format's version, the user's
uid and the public key, so a file moved to another user or given another public line doesn't open.

- **On another board**, or read from the card on a computer, it is of no use: the key needs this
  board's root secret.
- **When the owner secret changes** (`config reset`, provisioning, erasing over USB) the key can't
  be opened any more, on purpose, as for mail and the encrypted card. `ssh` then says so and
  goes on to the password; `ssh-keygen -f` makes a new one, whose public line has to be put on the
  servers again.
- **No secrets yet** (a board not set up, or without a root secret): no key can be made, and the password
  still works.
- It is opened for the moment of signing in and wiped after.

A plain private key in OpenSSH's format is never read. Nor is one written: `ssh-keygen` has no
export.

### 5.3 The record

Each outgoing connection is logged once it is logged in or refused (`auth`: the shell's user,
the remote user and host, how), so root can see where the board's users connect to.

## 6. Memory and admission

An SSH connection costs about 51 KB when idle and up to 100 KB in a transfer (the server's figures),
from a heap of about 330 KB shared with up to three incoming sessions, TLS and Lua. So:

- One outgoing connection at a time on the board. A second is refused, naming the shell that has it.
  One waiting at a question for five minutes can be taken over, by the shell's usual rule
  (`shell_question_taken()`).
- It takes one of the connection slots HTTPS requests use, since it uses their transport (§7).
- It starts only if the heap has room for the whole of it above the reserve every feature leaves,
  and one block large enough for its largest buffer; otherwise `not enough free memory for an SSH
  connection` before anything is sent.
- The receive window is 16 KB for the channel and the small TCP one, so what a server can make the
  board hold is bounded whatever it sends. Packets are at most 8 KB until the login, as for the server,
  and also after it: the board never announces more than 4 KB of data in one.
- The transfer's own buffers are allocated once, at its start.

## 7. How it runs

The transport is `src/tls/tls.c`'s plain connection (`tls_open_plain()`), as for `http://`: the
name lookup, the connect, the timeouts, flow control, the tunnel and the network's wake-ups are all
there. wolfSSH reads and writes through it with `tls_read()` and `tls_write()`, which never wait.

`sshc.c` is a state machine with no shell in it: `sshc_poll()` does one bounded piece of work and
says what it needs: nothing yet, the host key's answer, a password, or that it is ready. The commands
are shell jobs that poll it, ask the questions, and sleep until the network wakes the loop
([wake-on-event.md](wake-on-event.md)). The longest single step is the key exchange, the same
arithmetic the server does.

`sftpc.c` is SOS's own SFTP version 3 client, over any stream of bytes: wolfSSH's client keeps
its state in many allocations, takes sizes from the server's answers, and moves one block per
round trip. SOS's has one buffer of a fixed size, a few requests on the way at once, and no
heap use of its own.

### 7.1 Limits on a server

| What | Limit |
|---|---|
| Connecting | 15 s |
| The key exchange, and each step of the login | 30 s, the time a question is open not counted |
| Lines before the server's version | 20, of 255 bytes |
| A packet | 8 KB |
| An SFTP answer | 5 KB; one larger, or with an id never sent, ends the connection |
| A file name from the server | 255 bytes, and never used as a local name unless `path_remote_name_check()` takes it |
| No byte during a transfer | 60 s |
| `ls` | 2,000 names |
| A download | what the card has room for; no size the server states is allocated |

An interactive session has no time limit. One whose server is gone ends when TCP gives up, or
at once with `~.`.

## 8. The terminal

[terminal-sink.md](terminal-sink.md) filters everything a command prints. `ssh <host> <command>`,
`scp` and `sftp` keep to it: names and output from the server are text.

An interactive session can't: a remote shell's line editing, `vi` and `top` need cursor movement and
colours. Three ways:

- **Raw**, as OpenSSH does: everything passes, also what a remote file shown with `cat` contains.
  It can set the clipboard (OSC 52), change the title, or ask the terminal for answers that arrive as typing
  after the session has ended, at the SOS prompt.
- **Text only**: safe and unusable for a shell with a line editor.
- **A fixed list** (recommended): text, plus the sequences programs draw with, taken apart and
  matched whole. Everything not on the list is dropped.

The list: BEL, BS, TAB, LF, CR, SO and SI; saving and restoring the cursor, index and reverse index, keypad modes, character sets
for line drawing; CSI cursor movement, erasing, inserting and deleting, scrolling, colours, tab stops; and the private
modes for cursor keys, wrapping, the cursor's visibility, the alternate screen and bracketed
paste. Left out: every string sequence (OSC, DCS, APC, PM), anything that makes the terminal answer,
window operations, mouse reporting, printing, and 8-bit controls. A program that asks what the terminal is
gets no answer and uses `TERM`, which is sent as `xterm-256color` or `vt100` on the
serial console.

At the end of the session, however it ends, the terminal is put back: main screen, cursor shown,
colours, modes, margins and character set reset.

Keys go to the remote as they were typed, Ctrl-C included. `~.` at the start of a line leaves,
`~~` sends one `~` and `~?` lists them. In a session to SOS over OpenSSH, whose own `~.` comes first, `~~.` is
the way, as with one `ssh` inside another.

## 9. Left out

Forwarding of ports, agent and X11; an agent; certificates; RSA; keyboard-interactive; `ProxyJump`;
a configuration file; `scp -r` and resuming; more than one connection; ML-KEM only as wolfSSH's
hybrid with X25519, which is on. Any of them can be added without changing a file's format.

## 10. Tests

- Known hosts, targets, the key file, admission and the terminal's list are plain C with unit
  tests.
- The client against OpenSSH's `sshd`, started by the test on a loopback port with its own keys
  and settings: a new, known, changed and revoked host key; key, password and both; a
  re-exchange of keys in the middle of a transfer; `scp` and `sftp` both ways. Skipped where there is no `sshd`.
- Against wolfSSH's server in memory, for what doesn't need another program.
- Fuzzing: what a server sends, from its first byte and after a login; SFTP answers; the
  known-hosts file; the terminal's list.

## 11. Built

Nothing yet.
