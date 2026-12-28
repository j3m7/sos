# Connections, secrets and limits for programs: design note

Status (2026-12-27): **a proposal, nothing is built.** It gives native programs
([native.md](native.md)) what a network client needs, with no call that knows a protocol. The first
users are a small IRC client and the mail program ([mail-program.md](mail-program.md)). §11 has the
questions for the user, §12 what is not verified.

## 1. Goal

- **A client is a program on the card**, not firmware: IRC, mail, a web client. It is updated without
  flashing, and what it parses is parsed in the box (native.md §4).
- **Generic calls only.** Core 0 knows connections, secrets and limits. IMAP, SMTP, HTTP and IRC are
  libraries in `sdk/`.
- **As few as will do**, since a call's number is a promise for good (native.md §5).

**Not in it:** listening, UDP, raw sockets, a lookup without a connection, more than one program at a
time (§9 keeps the way open), Lua (it has `sos.http`; the core 0 side here could serve it later).

**What stays on core 0:** TCP, TLS, the certificate check and the card. A program saves core 0 the
parsing and the logic, and costs it a pass of its loop for each call. The balance is measured (§10,
step 2), not assumed.

## 2. The calls

| Number | Call | Words | Answer |
|---|---|---|---|
| 41 | `CONNECT` | `sos_connect_t`, its bytes | a handle, at once; the opening goes on |
| 42 | `START_TLS` | handle | 0; the handshake goes on |
| 43 | `CONN_INFO` | handle, to, bytes | how many bytes |
| 44 | `POLL` | list, how many, ms | how many are ready, 0 when the time is over |
| 45 | `SECRET_SEND` | `sos_secret_send_t`, its bytes | 0 once it is taken; `POLL` says when it is out |
| 46 | `RANDOM` | to, bytes (256 at most) | how many |
| 47 | `RESTRICT` | text, its bytes | 0 |

`READ`, `WRITE` and `CLOSE` are the ones there are. The numbers follow the screen's (37 to 40) and are
**provisional**: they are in test builds only until two different programs have used each call
(§10). Structures begin with their size and grow at the end, as `sos_stat_t` does.

### 2.1 Connections

```c
typedef struct {
    uint32_t bytes;
    uint16_t port;
    uint16_t flags;         // SOS_CONN_TLS, SOS_CONN_CLEAR_FIRST, SOS_CONN_PLAIN: one of them
    uint32_t timeout_ms;    // lookup, connect and handshake together
    char host[64];
} sos_connect_t;
```

- **One set of numbers.** A connection's handle is never a file's number, so `read()` and `close()` need
  no second form. Programs take it as it is and calculate nothing from it.
- **Two connections at most** for a program. That is also all that users have on the whole board
  (`TLS_MAX_USER_CONNS`), whoever holds them.
- **It is `tls_open_ex()` underneath**, with its admission (64 KB free for TLS), its check of the
  host name, roots and dates, and the routes of every other client. A program can't turn a check off.
- **The three kinds:** TLS from the start; in the clear until `START_TLS`; plain for good.
- **`START_TLS`** is `tls_start_tls()`: it fails the connection if the server sent anything that
  wasn't read. The dialogue before it is the program's (today `starttls.c`, which becomes a library).

**Reading and writing** don't wait on a connection:

| Answer | Meaning |
|---|---|
| > 0 | bytes moved, 4096 at most |
| 0 from a read | the server ended it cleanly |
| `-SOS_EAGAIN` | nothing yet, or no room: `POLL` |
| `-SOS_EIO` | failed or cut short; `CONN_INFO` has the words |

A cut connection and a clean end are told apart, as a client must not take half an answer for a whole
one. Calls that wait are the library's, made of these and `POLL`.

**`CONN_INFO`** gives the state (opening, clear, handshake, ready, ended, failed), `tls_error()`'s text,
whether it is TLS 1.2, whether the dates went unchecked, and the server certificate's names. These
are texts from outside, already made one line by `tls_name_text()`; a program filters what it shows as
it does the server's.

### 2.2 Waiting

```c
typedef struct { int32_t handle; uint16_t want, got; } sos_poll_t;   // 8 at most
```

`want` is readable, writable or both; `got` adds failed. Two handles are not connections: file 0 and
`SOS_POLL_KEYS`, the open screen's keys. So a full-screen client waits for a key, the server and a time
in one call. A stop (Ctrl-C, `core1 stop`) ends the wait as it does every other.

Core 0 sleeps meanwhile: the wait takes the wake events that jobs have now
([wake-on-event.md](wake-on-event.md)).

### 2.3 What is not a new call

| Wanted | Why there is none |
|---|---|
| A lock | A file open for writing can't be opened for writing again: `EBUSY` ([ext4.md](ext4.md) §4.3). It is freed when the program ends, however it ends, since core 0 closes its files. The file keeps `sd unmount` waiting meanwhile |
| An HTTP request | a library over `CONNECT` |
| The password's prompt | the firmware's own, §3: what a program asks is shown as it is typed |
| An editor, a list, a pager | libraries over the screen's calls |

## 3. Secrets

A password belongs to a user, has a name, and **goes to the servers it was made for and nowhere else**.

    secret add <name> <host>:<port> [<host>:<port>...]     asks for it, never shown
    secret list                                            names and servers, never the secret
    secret remove <name>

- **On the card:** `/var/conf/secrets/<uid>/<name>`, the directory root's, 0700, as the mail
  accounts' is. A program can't read it: no program runs as root.
- **Sealed** as those are: AES-256-GCM, a key from the same base with a use of its own
  (`mailkey_derive()`), bound to the owner, the name and the servers. A file that is edited, renamed or
  moved to another user no longer opens. `config reset` ends all of them.
- **Up to four servers**, since a mail account's IMAP and SMTP servers take one password.
- **Programs only send it.** There is no call that gives it, lists the names or adds one.

```c
typedef struct {
    uint32_t bytes;
    int32_t handle;
    uint32_t form;              // SOS_SECRET_RAW, SOS_SECRET_BASE64
    char name[32];
    uint16_t before, after;     // bytes of each in `text`, one behind the other
    uint8_t text[512];
} sos_secret_send_t;
```

Core 0 puts `before`, the secret and `after` together, encodes that if asked, and writes it. So:

| Protocol | The program writes | then sends the secret with | then writes |
|---|---|---|---|
| IMAP and SMTP, SASL PLAIN | `AUTHENTICATE PLAIN ` or `AUTH PLAIN ` | base64, before = `\0user\0` | CRLF |
| SMTP `AUTH LOGIN` | its lines | base64 | CRLF |
| IRC, SASL PLAIN | `AUTHENTICATE ` | base64, before = `user\0user\0` | CRLF |
| HTTP Basic | `Authorization: Basic ` | base64, before = `user:` | CRLF |
| HTTP Bearer | `Authorization: Bearer ` | raw | CRLF |

**The rules,** all tested on core 0:

- The connection is TLS, its handshake is over, and its certificate was accepted.
- The host and port it was opened to are among the secret's.
- **Once for a connection.** Otherwise a program that was taken over could log in, then send the
  secret again as the text of a message and read it back. An HTTP client that logs in at every
  request opens a connection for each.
- The secret's bytes go out in order with the program's own writes. Core 0's copy is wiped once
  they are taken, and when the connection ends.

**What is left:** a program that was taken over can still spend its one use badly: send the secret where
the server passes it on, instead of logging in. An IRC server takes a message from someone who has not
logged in; a mail server normally doesn't. Use app passwords, as today.

## 4. Limits a program puts on itself

A generic `CONNECT` may go anywhere, and a program reads all its user can read. A program that parses
what strangers send needs neither. So it says once what it needs, before it reads any of it, and
core 0 refuses the rest until it ends. OpenBSD's `pledge` and `unveil` are the model.

    connect imap.example.com:993
    connect smtp.example.com:465
    secret work
    write /var/mail/1000
    read /sys/tz

- **Once, and for good:** a second `RESTRICT` is `EPERM`. No call lifts it.
- **What isn't named is refused**, with `EACCES`: another server, another secret, any other path.
  An empty text takes away all three kinds. What is open stays open.
- **A path stands for itself and all below it.** That is safe to test as text: the paths are made
  absolute first, and the file layer follows no link (ext4.md §4.7).
- **It only takes away.** The user's own rights are tested as before.
- 16 lines and 2 KB at most. A line that isn't understood refuses the whole call, so a program
  never runs with less protection than it asked for. A program that gets `ENOSYS` from an older
  firmware must stop.

It protects against a program that goes wrong, not against one that was written to do harm: that one
doesn't ask for limits. For that there are the gates (§5).

## 5. Who may

| | Gate | Default |
|---|---|---|
| Start a program | `/sys/bin/native`, as now | root only |
| `CONNECT` from a program | `/sys/bin/native-net`, new | root only |
| `secret` | the user, for their own | everyone |

- **The starter's credential is tested**, at the start, as for `/sys/bin/native`
  ([groups.md](groups.md) §5.1), and kept with the program. Without it `CONNECT` is `EACCES` and all else works.
- This stretches what a gate is, from starting a runtime to a right within one. The alternative is
  none: whoever may start a program may connect. Scripts have it so, for HTTPS (`sos.http`).
- **Root's programs run as "nobody"** and so have no secrets. That stays.
- **No address is refused**, the local network's neither: `http` and `ssh` have it so. The filter of
  [firewall.md](firewall.md) is for what comes in.

## 6. Programs from the schedule

`native` refuses on cron's runner, "since a schedule can hold any command line" (native.md §12.4).
Since then an entry has its user (permissions.md §8.1), so the reason is weaker, and a mail sync needs it:

- An entry of a user's may start a program, as that user, by the same gates.
- Root's entry starts it as "nobody", as root's shell does. The boot script stays refused.
- **Core 1 is taken:** the run is skipped and logged, as for an entry that comes due while another runs.
- The entry's time limit stops it as `core1 stop` does. It has no terminal, and its input is at its end.

## 7. On core 0

- **`src/net/progconn.c`**, new, is to connections what `files/openfiles.c` is to files: it takes a
  request and gives an answer or "not yet", knows no mailbox and no core, and is tested on the host.
  Its table belongs to one program and is passed in; there is nothing static in it.
- **`src/core/secrets.c`**, new: the store and the `secret` command.
- **The runner** checks every span before core 0 sees the request, as it does now (`native_look()`).
- **At a program's end**, however it came, its connections are closed and its waiting secret is wiped,
  in the step that closes its files. The next program starts after that.
- **SRAM:** the connection as for any client; the table and one line for the secret, under 2 KB
  (estimated). Only while a program runs.

## 8. Errors

New numbers: `SOS_EPERM` (1). The rest exist: `EAGAIN` not now, `EACCES` the gate, a limit or a server
that isn't the secret's, `ENOENT` no such secret, `EBUSY` the secret was sent on this connection already,
`ENOMEM` not admitted, `EINVAL` the wrong kind or state, `EFAULT` a span outside the program.

## 9. Several programs later

Core 1 runs one task. Several native programs would need a scheduler and a mailbox for each; the box
already keeps a program's registers whole between two calls. That is not planned here. This note only
takes care not to stand in its way:

- handles, limits, gates and waits belong to a program, never to "the" program;
- a call that waits says so by not being answered, so another program could run meanwhile;
- the lock of §2.3 works between programs.

## 10. Steps

| # | What | Judged by |
|---|---|---|
| 1 | `progconn.c`, calls 41 to 44 and 46, the gate; test builds only | Host tests with a scripted server. Hostile programs, one per call: spans outside, handles of others and closed ones, a connection left open, no pause |
| 2 | **A board run:** a program that fetches a file over TLS and drops it | Its rate, and core 0's time in `load`, against `fetch`. *Stop if* core 0 works over 1.5 times as long as for `fetch`, and find out why |
| 3 | `secret`, call 45 | Host tests: each rule of §3 broken once; a file edited, renamed, moved |
| 4 | `RESTRICT` | Host tests and a fuzzer for the text; each kind refused after it |
| 5 | **A small IRC client** in `apps/`, over the calls, with SASL | The interface: whatever it needs and can't have changes the calls now |
| 6 | Cron (§6) | Host tests of the skip, the limit, the user |
| 7 | The mail program's sync ([mail-program.md](mail-program.md)) uses the calls | Then the numbers are final and go into normal builds |

Every board run is asked for before, as [testing.md](../testing.md) has it.

## 11. Questions for the user

1. **A gate of its own for the network** (§5)? *Recommended: yes.* It lets root open programs to a
   group without opening the network to them.
2. **Programs from cron** (§6)? *Recommended: yes*, users' and root's entries; not the boot script.
3. **Plain connections** at all? *Recommended: yes*, for servers on the local network. No secret ever
   goes over one.
4. **The IRC client:** a test of the interface only, or meant to replace the firmware's `irc` on the Plus
   2 W? *Recommended:* decide after step 5.

## 12. Not verified

- What a call costs with TLS data behind it, and so whether core 0 gains (step 2).
- That 4 KB a call is enough for a fast download. Mail doesn't need it: Gmail sent about 100 KB/s
  (email-sync.md §5).
- That one `POLL` for keys and network can share the screen's wait without a change to
  `taskscreen.c`.
- The structures' sizes, and that 512 bytes of text around a secret are enough.
