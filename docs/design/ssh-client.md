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

`~/.ssh/known_hosts` for a user with a home; `/var/conf/ssh/known_hosts` for root, whose
settings are the board's. The directory is made 0700 and the file 0600, the user's. A file or directory
that belongs to someone else, or that others may write, isn't used and the connection is refused.
So is one larger than 128 KB (about a thousand hosts).
Since the format is OpenSSH's, a file copied from a computer works:

```
nas.example.org ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAA...
[nas.example.org]:2222 ecdsa-sha2-nistp256 AAAAE2VjZHNhLXNoYTIt...
```

Names are compared as OpenSSH does: a list of patterns with `*`, `?` and `!`, or a hashed name
(`|1|...`, HMAC-SHA1). A dot at a name's end makes no difference. A `@revoked` line whose key is
offered refuses it, whatever host it names; one that can't be read refuses every host. Certificates being left out, a `@cert-authority` line
isn't used; the question about a new host says how many such lines name the host, or have a name that
can't be read. `ssh-keygen -R` leaves marked lines alone.

The file is as safe as the card: on one that isn't encrypted, whoever can write the card in a
computer can replace it, and with it what the user trusts.

### 4.2 The check

wolfSSH's key callback keeps the key and stops the connection there: the key exchange is
finished, so the server has proved that it holds the key, and nothing more is read or sent. The key
is then looked up, before the user's name has gone out:

| The file says | What happens |
|---|---|
| This key, for this host | Goes on |
| Other keys for this host | Refused, naming the file's line and `ssh-keygen -R` |
| Nothing | Asked (§4.3) |
| The file can't be read, or a line naming this host is too long or has a damaged key | Refused |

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

The connection takes nothing more from the network until the answer, and the user's name goes out
after it. Anything but `yes` ends the connection. The key is added to the file on
`yes`, by appending one line and syncing it. If that fails, the connection is refused: a key that
can't be kept would be asked for every time, and answering without looking would become a habit.

A question needs someone at a terminal and a command that isn't in a pipeline. Cron, a Lua script, a script
file, `ssh -T` without a terminal, `| grep` and the like get the refusal and the advice to connect once by hand.

### 4.4 Without a file

On a build without files, without a card, or for a user with no home, there is nowhere to keep a
key. Everyone is refused, except root on the serial console, who is asked every time and told that
the key isn't kept.

## 5. The login

The server is asked which ways it takes (`none` first, as OpenSSH does). The user's key is tried
if there is one, then the password, up to three times. A key and a password both, where the server wants the
two, works.

### 5.1 The password

Asked without echo (`alice@nas.example.org's password: `), only when the server offers it and only
after the host's key is settled. It is held in RAM until it is sent, then wiped, in the shell's line too; it is never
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

The private half is sealed the way a mail password is ([email-sync.md](email-sync.md) §2): the base
key mail's sealing derives from the root secret at boot, combined with the owner secret into a key for
this use alone (`mailkey_derive()`), AES-256-GCM with a random nonce. The associated data is the format's version, the user's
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
the remote user and host, how, or why not), so root can see where the board's users connect to. A
login where nobody could be asked says `unattended`; a scheduled task's refusal for an unknown host
is logged like any other. So is one that came to nothing before the connection: known hosts that can't be read,
no card or home, too little memory, or another connection at that moment. What the user stops, with Ctrl-C or with
"no" to the question about the host's key, isn't logged.

### 5.4 Scripts

Whatever runs commands as a user can use that user's key: a cron line, or a script the user starts
(`sh <file>`). Nothing asks before it does. So can root, who can run commands as anyone. The log says which logins
nobody was asked about.

## 6. Memory and admission

An SSH connection needs about 40 KB when idle and about 55 KB in the first key exchange (calculated
from the sizes of what it allocates; not measured on a board), and is admitted with room for 100 KB,
from a heap of about 330 KB shared with up to three incoming sessions, TLS and Lua. So:

- One outgoing connection at a time on the board. A second is refused, naming the user and shell that
  have it and the command, not the host. One nobody uses ends after 30 minutes (§7.2).
  One waiting at a question for five minutes can be taken over, by the shell's usual rule
  (`shell_question_taken()`).
- It takes one of the connection slots HTTPS requests use, since it uses their transport (§7).
- It starts only if the heap has room for the whole of it (100 KB) above the reserve every
  feature leaves (64 KB), and one block large enough for its largest buffer; otherwise
  `not enough free memory for an SSH connection` before anything is sent.
- The receive window is 16 KB for the channel and the small TCP one, so what a server can make the
  board hold is bounded whatever it sends. Packets are at most 8 KB until the login, as for the server,
  and also after it: the board never announces more than 4 KB of data in one.
- What waits to be sent is bounded too. With more than 6 KB of it nothing is taken from the network,
  and nothing new is sent before what waits has gone. Up to 6 KB, reading goes on, so two sides that
  each wait for the other to read don't stop for good. Above 24 KB, or when the server has taken
  nothing for 60 s, the connection ends.
- `scp`'s and `sftp`'s own buffers, about 16 KB, are allocated once, at their start.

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
| An SFTP answer | 4.5 KB, a listing 256 KB, taken a few names at a time; one larger, or not to the oldest request, ends the connection |
| A file name from the server | 255 bytes, and never used as a local name unless `path_remote_name_check()` takes it |
| No byte during a transfer | 60 s |
| It takes nothing while more than 6 KB wait | 60 s |
| A command (`ssh <host> <command>`) | no limit |
| `ls` | 2,000 entries, those it doesn't show counted |
| Text of the server's in a message | 99 bytes, control characters replaced |
| A download shorter than the size the server gave | kept, said, and the command has failed. With `-f` and a file already there: that one stays as it is, and what came is deleted |
| A download | what the card has room for; no size the server states is allocated |

A command and an interactive session have no time limit while they are used (§7.2). After a minute in which nothing was sent, a
message that asks for no answer goes out, so that TCP finds out when the server is gone; `~.` ends a
session at once.

### 7.2 A connection nobody uses

It would keep the board's only one, so it ends after 30 minutes (`SSHC_IDLE_MIN`), with a note on the
terminal and a line in the log:

- **At a question or `sftp`'s prompt:** nothing was typed there for so long (`sshc_run_poll()`, once a
  pass of the main loop: no job runs while a question is open), also behind the console's lock. Attaching
  a detached shell starts the time anew.
- **An interactive session in a detached shell:** nothing of the session's data came or went for so long,
  counted from when the shell was detached at the earliest. Messages that only keep the connection alive
  don't count.

What the remote shell is doing isn't guessed. A program that prints is in use, and so is one that
waits because the 16 KB window is full, however long: a forgotten `top` holds the connection
until someone attaches or the server goes. A command that prints nothing can't be told from a prompt and
is cut off with a detached session; `man ssh` says so. Once logged in, a session that isn't detached (behind
the console's lock too), `ssh <host> <command>` and a transfer never end this way.

### 7.3 Ending it from another shell

`ssh -O exit`, OpenSSH's own form, ends the board's connection for its user and for root
(`sshc_run_end()`). `ssh stop` couldn't be the command: it connects to a host of that name. `ssh` alone
lists the connection: everyone sees the command, the user and the shell, as in the refusal when it is
busy; only its user and root see where it goes to.

The command only marks the connection; `sshc_run_poll()` closes it, in the same pass of the main loop or
the next. It doesn't wait for the connection's job, which may take no step for a long time: stopped with
Ctrl-Z, behind a pager that waits for a key, or with a client that doesn't read. So the board's one
connection is free at once. A question that is open is cancelled. Otherwise the job finds the connection
gone at its next step, gives its terminal back, frees what else it holds (up to 16 KB of `scp`'s) and
tells its user who ended it. In a detached shell that line waits for `attach`. The log names both.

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
for line drawing; CSI cursor movement, erasing, inserting and deleting, scrolling, colours; and the private
modes for cursor keys, wrapping, reverse screen, the cursor's visibility, the alternate screen and
bracketed paste. A number above 9999 drops its sequence. Text goes through the same filter as a command's. Left out: every string sequence (OSC, DCS, APC, PM), anything that makes the terminal answer,
window operations, mouse reporting, printing, clearing the lines above the screen (`CSI 3 J`: they
are from before the session), setting tab stops, and 8-bit controls. A program that asks what the terminal is
gets no answer and uses `TERM`, which is sent as `xterm-256color` or `vt100` on the
serial console.

At the end of the session, however it ends, the terminal is put back: main screen, margins, cursor
shown, modes, and then the character sets and colours, which leaving the alternate screen may bring
back. The console's lock does the same before it asks for the password; after it, and in a shell
taken up with `attach`, the modes the program there had set are set again, and it is made to draw by
a size that changes. Nothing is drawn while the console is locked.

Keys go to the remote as they were typed, Ctrl-C included. `~.` at the start of a line leaves,
`~~` sends one `~` and `~?` lists them. In a session to SOS over OpenSSH, whose own `~.` comes first, `~~.` is
the way, as with one `ssh` inside another. When the server takes no more, about 400 typed bytes are
kept for it and the rest waits in the terminal's connection. After two seconds of that everything is
read, so that `~.` is seen, and from the first byte that has no place everything is dropped, Enter included,
until the server takes input again and nothing was typed for a second: the pieces of a paste are never joined
to one line. A note says so. What had been typed before is there, and its last line may be cut, so the next
Enter isn't sent: a note says why, Ctrl-C or Ctrl-U clears the line there, and a second Enter after a second's
pause sends it as it is. What follows the held-back Enter without a pause is dropped as well, so a second
paste doesn't run the cut line either. If the end of a bracketed paste was dropped, it is sent after the
pause. What is left unread when the
session ends by itself is dropped too: it was meant for the other machine's shell, not for SOS's.

A program there may ask the terminal for the window's size, as SOS's own full-screen programs do: the
cursor goes to the far corner (row and column 999 or more) and `CSI 6 n` asks where it is. The question is
left out like the others, and the client answers it with the size it has told the server. It answers no other
question about the cursor, and not when the size isn't known or is a single row (that answer is also a
key's). The answer is never put inside a paste or behind keys the server doesn't take, and is given up
after two seconds.

The size comes from the SSH client that shows the session, and changes with its window. The serial
console's terminal is asked, by where its cursor stops in the far corner,
and again after the console's lock if it hadn't answered; the answer is recognised however late it comes, and
never sent on. A size that changes while new
keys are agreed is sent after it.

While nobody can see the session (its shell is detached, or the console locked) the board goes on
taking what the server sends, up to the 16 KB window, and so sees when it ends. With a terminal
connected that has taken nothing for a minute it does the same.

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

- The connection, known hosts, `ssh-keygen`, both logins and `ssh <host> <command>`:
  `src/ssh/sshc.c` (the connection), `sshc_run.c` (what the commands share: the questions),
  `sshc_cmd.c`, `sshc_known.c`, `sshc_key.c`, `sshc_keybase.c`, `sshc_files.c`, `sshc_target.c`.
  wolfSSH has two patches for it (`src/ssh/patches/`). `wolfssh-client.patch`: the login can wait for a
  password, a client limits a packet's size, and two functions keep their large buffers on the heap,
  the stack being 8 KB. `wolfssh-rekey-no-memory.patch`: with no memory for a new exchange of keys
  the session ends.

- `scp` and `sftp`: `sftpc.c` (the protocol), `sftpc_cmd.c` (the commands). Ctrl-C during a copy
  ends the connection, not only the copy: a shell job that is stopped can't go back to a prompt.

- The interactive session: `sshc_shell.c` (the job) and `sshc_term.c` (the list, the escapes; plain C).
  The shell gives such a job its input as bytes (`shell_run_bytes()`). A third change in wolfSSH's
  patch gives the terminal's type and size. A server that refuses a terminal ends the login:
  `the host refused to open a session`; a command still runs there.
