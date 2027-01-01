# irc: an IRC client

A small IRC client as a program ([program-net.md](../../docs/design/program-net.md)), in C, for a Pico Plus 2 W. It is connected
only while it runs, and keeps nothing of what is said. When its SSH session drops it stays connected, until `attach` picks it up.

```
irc
irc setup | show | forget
irc [-p] [-u <account> [-s <secret>]] -n <nickname> <server>[:<port>]
```

`irc setup` asks for the server, the nickname and the account and saves them; then `irc` alone connects. The manual page is
[man/irc.txt](man/irc.txt): `man irc` has it where root installed the package.

The connection uses TLS, on port 6697 unless another is given, and the server's certificate is checked. `-p` connects without TLS
(port 6667): everybody on the way can read along. `-n` is the name others see; if it is taken, `_` is added to it. `-u` logs in to
that account (SASL) with your stored secret named `irc`, or by `-s`: make it first with `secret add` (`man secret`); `irc setup`, and a login
that finds none, say the line to type. The program never asks for a password (the owner, 2026-12-30). The firmware sends the
password, the program never has it, and it goes over TLS only.

## Installing

It is the package `irc` ([SOS's files.md](../../docs/files.md#packages)): once it is published, `pkg install irc`, as root
for everyone. It needs a firmware with the command `secret` and without the built-in `irc` (with it, `pkg`
refuses the package). Everybody may start it then; installed by a user at home, it also needs root to open `/sys/bin/native` (`man native`).

**Memory:** it takes 220 KB, always the same: the last 24 to 32 KB of what was said, for all conversations together, are kept,
and older lines go.

## Building it on the board

With the package `cc`, 1.0.1 or later. On a PC, `just packages` makes `apps/out/irc-<version>-source.tgz`; copy it to the
board, and there:

```
tar xf irc-1.1.0-source.tgz
cd irc-1.1.0-source/apps/irc
make
./irc
```

After a change `make` compiles only what the change touches. `make clean` removes what it made.

## Building it on a Linux PC

This is how the package's own program is made: with the compiler and the C library built as cc's README
(`apps/cc/README.md`) says (its first two steps), from the top of the repository, or of cc's source package with this one's
files put into it:

```
apps/irc/build.sh ../sos-cc -O2 sdk/out/irc
```

The licences of the C library and of the compiler's runtime, parts of which are in the program, are in `sdk/LICENCES.md`.
irc's own is the GNU GPL, version 3 or later. The tests (`tests/test.sh`, part of `just test-sdk`) run it in the emulator
against a small server; the parts below also have host tests (`tests/test_irc_*.c`) and fuzzers (`tests/fuzz/fuzz_irc_*.c`).

## What you type

A line goes to the conversation named at the bottom. A line that begins with `/` is a command:

| | |
|---|---|
| `/join #channel [key]` | go into a channel |
| `/part [#channel [why]]` | leave it, or close a conversation |
| `/msg nick text` | write to somebody |
| `/query nick [text]` | ... and stay in that conversation |
| `/me text` | say what you do |
| `/nick name` | take another name |
| `/channels` | the conversations you are in (also Ctrl-O) |
| `/quit [why]` | leave (also Ctrl-Q) |
| `/help` | this list |
| `//text` | send a line that begins with `/` |

Ctrl-N and Ctrl-P go to the next conversation and the one before; Ctrl-O lists them all to choose from. PgUp, PgDn and the arrows
scroll, Ctrl-End goes back to the newest line, and the line is edited as at the prompt. Ctrl-C ends the program. The conversation at the bottom changes only when you change it, or when you get into the channel you
asked for. It never changes under a line you are typing for another one.

## `irc_conf.c` and `setup.c`: the saved settings

`~/irc.conf`, mode 0600: a few lines in a fixed order, each with one spelling (`irc_conf.h`), so a file that reads is one the program
could have written; any other is refused. It is written beside the old one and renamed over it. It names the stored secret and has no
password. The built-in client's file (until 2026-12-29) had a sealed one, which no program can open: that is left out and said, the
rest is used (but a server name of over 63 characters, which no program can connect to, is refused). Root has no secrets, so root can save the settings but no password.

A server whose root isn't trusted: a program is told so only by the words of the error, which `irc.c` looks for to name
the `tls roots add` command. `tests/test.sh` compares them with the firmware's.

## `irc_view.c`: the screen

The lines wrapped, the newest at the bottom, a status row, and the typed line: the built-in client's, over the full-screen toolkit
(`src/edit/screen.h`), which `sdk/view` shows. The typed line is the shell's (`src/shell/lineedit.h`), 510 bytes long here
(`IRC_VIEW_LINE`; `LINEEDIT_MAX` in `compile.opts` is the room for it). The list of conversations is `src/edit/list.h`, shown over it by `irc.c` while the connection goes on. Host tests
(`tests/test_irc_view.c`) run it on a terminal emulator.

## `irc_msg.c`: messages

- **The stream's lines** (`irc_reader_feed()`): CR, LF or both end one. A line is kept up to IRC's 510 bytes; what is over is
  dropped up to its end. IRCv3 tags in front of a message are skipped as they arrive, so their length costs nothing.
- **A line taken apart** (`irc_parse()`): source, command or numeric, up to 15 arguments, in place.
- **A line put together** (`irc_build()`): refused, never cut, if it can't be one line: too long, a CR or LF in an argument, or
  an argument that would read as two.
- **Text made plain** (`irc_plain()`): the formatting codes (colours, bold) left out, the rest through `termtext_filter()`, on
  one line; in a name every space is a '.' (`irc_plain_name()`). Whatever came from a server is shown only after it.

## `irc_session.c`: one session, over a transport

`irc_session_step()` reads and writes a bounded amount and returns the state: logging in, ready, leaving, done or failed.

- **Login:** NICK and USER (the name given there is the nickname, nothing of the board or its user). A nickname that is taken is
  tried again with `_` added, three times. With a password: CAP LS, CAP REQ, SASL PLAIN, CAP END; a server that doesn't take it
  fails the login, so a session with a password never goes on without its account. `irc.c` gives the session a hook that has
  the firmware send the stored secret.
- **Sending:** lines wait in a queue of 1 KB and go out five at once, then one every 2 s, the rate RFC 2812 has servers allow.
  What doesn't fit is refused, for the caller to say. A PING's answer goes ahead of the queue, and so does a PING of the client's
  own: neither needs room in it.
- **Reading:** 1 KB and 32 lines a step at most; the rest waits.
- **Time limits:** 60 s for the login; after 2 minutes without a line the server is sent a PING, and 60 s later the session
  fails. QUIT is the last line that goes out, and waits 2 s for the server to close.
- **What it keeps** of the server's is fixed: a line, the answer to the newest PING, the nickname.

## `irc_client.c`: what the client knows

- **The log:** the lines shown, plain text one after another in one buffer; the oldest go, a quarter of the buffer at once, when
  a new one needs room. A position counts every byte ever added, so the screen's place stays good.
- **The conversations:** 16 at most. Messages from strangers open one only while there are fewer than 8, so they can't take the
  user's places. The current one, where a typed line goes, changes only with the user's commands and keys, and when the server
  lets them into the channel they asked for last, but not under a line being typed for another (`irc_client.h`).
- **Typed lines:** the commands above; anything else goes to the current conversation. A line that can't go now stays with the
  user. CTCP questions are shown and not answered.
