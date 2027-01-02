# Connections and secrets for programs: design note

Status (2026-12-28): **all the steps of §10 are done; the calls are in every image for the Pico Plus 2 W** (`net/progconn.c`, `core/secrets.c`; the
structures are in `net/progconn_abi.h`; the clients are `apps/irc` and `apps/mail`). It gives native programs
([native.md](native.md)) what a network client needs, with no call that knows a protocol. The first
users are a small IRC client and the mail program ([mail-program.md](mail-program.md)). §11 has the
user's answers, §12 what is not verified.

## 1. Goal

- **A client is a program on the card**, not firmware: IRC, mail, a web client. It is updated without
  flashing, and what it parses is parsed in the box (native.md §4).
- **Generic calls only.** Core 0 knows connections and secrets. IMAP, SMTP, HTTP and IRC are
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
| 42 | `START_TLS` | handle, 0, 0 | 0; the handshake goes on |
| 43 | `CONN_INFO` | handle, to, bytes | how many bytes |
| 44 | `POLL` | list, how many, ms | how many are ready, 0 when the time is over |
| 45 | `SECRET_SEND` | `sos_secret_send_t`, its bytes | 0 once it is taken; `POLL` says when it is out |
| 46 | `RANDOM` | to, bytes (256 at most) | how many |
| 52 | `RANDOM_KEY` | to, bytes (256 at most) | how many: for a key that is to last. `-SOS_EIO`, and no bytes, when a health check of the random numbers or ciphers failed; `RANDOM` doesn't look |

`READ`, `WRITE` and `CLOSE` are the ones there are. The numbers follow the screen's (37 to 40). They were
provisional, in test builds only, until the IRC client and the mail program were written over them (`START_TLS` only the
latter); now they are a promise. Structures begin with their size and grow at the end, as `sos_stat_t` does.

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
- **Two connections at most** for a program. That is also all that ordinary users have on the whole
  board (`TLS_MAX_USER_CONNS`), whoever holds them; root may open one more.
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

**A write is taken whole**, into a copy core 0 sends from (4 KB for a connection); the next is `-SOS_EAGAIN` until
that is out. TLS wants a write that didn't fit again with the same bytes, which a program can't be relied on for. So
a write's answer says that it was taken, not that it was sent. `CLOSE` waits up to 2 s for the rest; a program's end
doesn't.

**`CONN_INFO`** gives the state (opening, clear, handshake, ready, ended, failed), `tls_error()`'s text,
whether it is TLS 1.2, whether the dates went unchecked, and the server certificate's names. Since 2027-01 also until
when that is valid, how long the handshake took, and, when it failed for want of a trusted root, whose (a new bit in `flags`, which a
program that asks for the old size sees too: a program ignores the bits it doesn't know). These
are texts from outside, already made one line by `tls_name_text()`; a program filters what it shows as
it does the server's.

### 2.2 Waiting

```c
typedef struct { int32_t handle; uint16_t want, got; } sos_poll_t;   // 8 at most
```

`want` is readable, writable or both; `got` adds failed. To know that something is readable, core 0 reads up to 512 bytes
ahead: TLS can't say it otherwise. `SOS_POLL_INPUT` stands for the pipe on the program's input, and `SOS_POLL_KEYS` stands
for the open screen's keys, which `SCREEN_KEY` then gives: so a full-screen client waits for a key, the server and a time
in one call. File 0 is taken only with a pipe; a line from the person isn't waited for. A stop (Ctrl-C, `core1 stop`) ends the wait as it does every other.

Core 0 sleeps meanwhile: the wait takes the wake events that jobs have now
([wake-on-event.md](wake-on-event.md)).

### 2.3 What is not a new call

| Wanted | Why there is none |
|---|---|
| A lock | A file open for writing can't be opened for writing again: `EBUSY` ([ext4.md](ext4.md) §4.3). It is freed when the program ends, however it ends, since core 0 closes its files. Meanwhile `sd unmount` is refused |
| An HTTP request | a library over `CONNECT` |
| The password's prompt | the firmware's own, §3, so that no program is given it. A program could ask unseen on its own screen (calls 37 to 40), but would then have it |
| An editor, a list, a pager | libraries over the screen's calls |

## 3. Secrets

A password belongs to a user, has a name, and **core 0 sends it only to the servers it was made for**. A program
isn't given it, but a hostile one can still get it from the server: see "What is left".

    secret add <name> <host>:<port> [<host>:<port>...]     asks for it, never shown
    secret list                                            names and servers, never the secret
    secret remove <name>

- **On the card:** `/var/conf/secrets/<uid>/<name>`, the directory root's, 0700, as the mail
  accounts' is. No program but one that root starts can read the files, and what is in them is sealed.
- **Sealed** as those are: AES-256-GCM, a key from the same base with a use of its own
  (`mailkey_derive()`), bound to the owner, the name and the servers. A file that is edited, renamed or
  moved to another user no longer opens. `config reset` ends all of them; the files stay, as mail's do, and
  `secret list` says that they don't open: to whoever has the number then, with their names and servers.
- **Up to four servers**, since a mail account's IMAP and SMTP servers take one password. A secret has up to 255
  bytes, a user up to 32 of them.
- **Root has none** (§5): `secret` says so.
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

- The connection is TLS, its handshake is over, and its certificate was accepted, dates included: while the
  clock isn't set, a program's TLS connection fails at once, and `CONN_INFO` says why. (`dates_unchecked`,
  `tls/tls.h`, is tested all the same.) A schedule's first run after a start may meet that.
- The host and port it was opened to are among the secret's.
- **Once for a connection.** Otherwise a program that was taken over could log in, then send the
  secret again as the text of a message and read it back. An HTTP client that logs in at every
  request opens a connection for each.
- The secret's bytes go out in order with the program's own writes. Core 0's copy is wiped once
  they are taken, and when the connection ends.
- A refusal doesn't count as the once.

**What is left: a hostile program can learn the secret.** One send is enough, if the server repeats what it
was sent. IMAP answers a command with the command's own tag, so a secret sent as the tag comes back; IRC's
`PING` answers with its argument; a message's text can be read again. A fixed form around the secret isn't
enough by itself, since the program chooses what the server is waiting for: a login line inside a message
is text. So these rules keep the secret from a program that goes wrong, from other servers and from the card, not
from a program that was taken over or written to steal it: that one can get the secrets of the user who started it,
from the servers they are for. **The user accepts this for now** (2026-12-27): the store stays generic, and which
program may use which secret, and when, comes with the capabilities (§4). Use app passwords, which can be withdrawn one
by one. Turned down: a login done by the firmware, which would have put three protocols' logins into the calls.

## 4. Limits of one program: later

A program can do all its user can: read each of their files, connect anywhere, send their secrets to the
servers those are for, and so learn them (§3). Holding one program to less (its servers, its secrets, its directories) is left to a
**capabilities system for apps**, which the user plans for later (2026-12-27). It isn't designed here, and no call
is set aside for it. Files, connections and secrets each have one place on core 0 where such a test fits.

## 5. Who may

| | Who |
|---|---|
| Start a program | everybody what root installed in `/var/bin`, by name ([native.md](native.md) §8); anything else whom the gate `/sys/bin/native` lets, root only by default ([groups.md](groups.md) §5) |
| `CONNECT` from a program | whoever may start one. A right of its own comes with the capabilities |
| `secret` | every user, for their own |

- **Root has no secrets,** though its programs have root's rights since 2026-12-31 (native.md §10). Any program can learn the secrets of who
  starts it ([secret](../../man/secret.txt)), so logging in elsewhere is for ordinary users.
- **No address is refused**, the local network's neither: `http` and `ssh` have it so. The filter of
  [firewall.md](firewall.md) is for what comes in.

## 6. Programs from the schedule

`native` used to refuse on cron's runner, since a schedule can hold any command line. Since then an entry has its user
(permissions.md §8.1), and a mail sync needs it. Built as follows (`cron.c`):

- An entry of a user's may start a program, as that user, if the gate lets them.
- Root's entry starts it as root, as root's shell does ("nobody" until 2026-12-31). The boot script stays refused.
- **Core 1 is taken:** the run is skipped and logged, as for an entry that comes due while another runs.
  Only for a line that starts the program itself: inside an `sh` script `native` fails with its reason. A program that
  was just stopped is waited for.
- The entry's time limit stops it as `core1 stop` does. It has no terminal, and its input is at its end.

## 7. On core 0

- **`src/net/progconn.c`**, new, is to connections what `files/openfiles.c` is to files: it takes a
  request and gives an answer or "not yet", knows no mailbox and no core, and is tested on the host.
  Its table belongs to one program and is passed in; there is nothing static in it.
- **`src/core/secrets.c`**, new: the store and the `secret` command.
- **The runner** checks every span before core 0 sees the request, as it does now (`native_look()`).
- **At a program's end**, however it came, its connections are closed and its waiting secret is wiped,
  in the step that closes its files. The next program starts after that.
- **Memory:** the connection as for any client, in SRAM. The table with its buffers is 9.3 KB, in PSRAM, from a
  program's first `CONNECT` to its end. The secret's line, 1.8 KB, is in SRAM until TLS has taken it.

## 8. Errors

No new numbers. `EAGAIN` not now, `EACCES` a server that isn't the secret's or a connection without TLS,
`ENOENT` no such secret, `EIO` one that doesn't open any more, `EBUSY` the secret was sent on this connection already, `ENOMEM` no memory for the connection, `EINVAL`
the wrong kind or state, or a flag or word that isn't known, `EFAULT` a span outside the program, `EBADF` a handle that is closed or never was,
`EMFILE` a third connection of one program. A connection that isn't admitted (memory, the board's two) is opened and has failed
at once, so that `CONN_INFO` can say why.

## 9. Several programs later

Core 1 runs one task. Several native programs would need a scheduler and a mailbox for each; the box
already keeps a program's registers whole between two calls. That is not planned here. This note only
takes care not to stand in its way:

- handles and waits belong to a program, never to "the" program;
- a call that waits says so by not being answered, so another program could run meanwhile;
- the lock of §2.3 works between programs.

## 10. Steps

| # | What | Judged by |
|---|---|---|
| 1 | `progconn.c`, calls 41 to 44 and 46 | Host tests with a scripted server. Hostile programs, one per call: spans outside, handles of others and closed ones, a connection left open, no pause |
| 2 | **A board run:** a program that fetches a file over TLS and drops it | Its rate, and core 0's time in `load`, against `fetch`. *Stop if* core 0 works over 1.5 times as long as for `fetch`, and find out why |
| 3 | `secret`, call 45 | Host tests: each rule of §3 broken once; a file edited, renamed, moved |
| 4 | **A small IRC client** in `apps/`, over the calls, with SASL | The interface: whatever it needs and can't have changes the calls now |
| 5 | Cron (§6): done | Host tests of the skip, the limit, the user |
| 6 | The mail program's sync ([mail-program.md](mail-program.md)) uses the calls | Done. The numbers are final and in normal builds |

Every board run is asked for before, as [testing.md](../testing.md) has it.

**Step 4, as written:** the session and conversations of the firmware's client of the time (now in `apps/irc`) with a loop and a screen of 450 lines; 69 KB, and
122 KB of memory while it runs. What it asked of the interface:

- `SOS_POLL_KEYS`, as planned: a question to `taskscreen.c`, and a full-screen host whose view can wait for core 1's next call
  (`fshost_wake_on()`), so that core 0 sleeps while the program waits.
- The session got a hook for a login that somebody else sends (`irc_io_t.login`). The mail program's needs the same.
- While a connection opens, `POLL` for writing says when it is open or has failed. That is enough.
- **Missing** then: the board's time zone (the program shows UTC), and, for a certificate without a trusted root, whose it is (there since 2027-01):
  the built-in `irc` named it and said how to trust it, while `CONN_INFO` had only the error's words.

**On a board** (dev-3, 2026-12-27, commit eb7340137, against a test server with a Let's Encrypt certificate; single runs): logged in with a stored
secret 1 s after the start. A wrong password, no secret, another server's secret, and `-p` with an account are each
refused with their reason. Chat, accents, scrolling back, a server that goes away, Ctrl-Q and Ctrl-C work; no memory is left behind.
Core 0 for start, login and 8 s: 0.56 s, the built-in `irc` 0.45 s. For 30 idle seconds more: 0.09 s and 0.08 s. So IRC gains
nothing on core 0. `secret list` of 32 takes 0.1 s.

**Step 2, as measured** (Pico Plus 2 W, 2026-12-27, Release with the test commands, commit 9cd11388c341; KB of 1,000 bytes): a file of 2,214,421 bytes
from ftp.gnu.org over TLS, by `sdk/tests/net/get.c`, which drops it, and by `fetch <url> - | wc`, in turn, three times each.

| | Core 0 (`time`'s `cpu`) | Core 1 | Speed |
|---|---|---|---|
| the program | 2.19, 2.23, 2.20 s | 0.33 to 0.43 s | 97 to 103 KB/s |
| `fetch` | 2.01, 2.02, 2.00 s | | 193 to 214 KB/s |

- **Core 0 works 1.1 times as long as for `fetch`:** go on. The two don't do quite the same: `fetch` also hashes the file
  and its `wc` counts it, on core 0, while the program does nothing with the bytes. About 1,300 calls moved the file.
- So nearly all of core 0's time is the connection and the calls for it, about 1 s for a megabyte; the calls' part wasn't measured
  alone. **What a program takes off core 0 is what it does with
  the bytes**, not the download.
- **Half the speed:** most likely the receive window, 8 segments as for most connections, where `fetch` asks for more. Not tried with
  a larger one. Enough for mail (§12); a downloader would want a field for it in `sos_connect_t`, which can grow.
- `sdk/tests/hostile/bad_net.c`: the wrong calls it had then were refused (those added since too, on 2026-12-31), Ctrl-C ends a wait
  without end (with its server changed to one that leaves a silent client alone), and `mem` shows no memory left behind.

## 11. The user's answers, 2026-12-27

1. **A right of its own for the network:** yes, but as part of the later capabilities system, not now (§4, §5).
2. **A program that limits itself** (a call like `pledge`): not now, for the same reason.
3. **Programs from cron:** yes, users' and root's entries; not the boot script (§6).
4. **Plain connections:** yes. No stored secret ever goes over one.
5. **The IRC client:** the firmware's `irc` was removed on 2026-12-29, once two programs could run at once (#1886);
   the program is `irc` now. Before that: the firmware's `irc` stays for now (decided after step 4, 2026-12-27). To be looked at again when mail uses
   the same calls and they are in normal images.

6. **A hostile program can learn a secret** (§3, "What is left"): accepted. A generic store now; what a program may do
   with it, and when, is restricted later.

## 12. Not verified

- How much core 0 gains with a real client, whose work on the bytes moves to core 1 (steps 4 and 6).
- That 4 KB a call is enough for a fast download. Mail doesn't need it: Gmail sent about 100 KB/s
  (email-sync.md §5).
- How long `secret list` holds core 0 with 32 of them: a file read and a key derived for each, in one go.
- The structures' sizes, and that 512 bytes of text around a secret are enough.
