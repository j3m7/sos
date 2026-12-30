# irc: an IRC client

A small IRC client as a program ([program-net.md](../../docs/design/program-net.md)), in C, for a Pico Plus 2 W. It is connected
only while it runs, and keeps nothing.

```
irc [-p] [-u <account> -s <secret>] -n <nickname> <server>[:<port>]
```

The connection uses TLS, on port 6697 unless another is given, and the server's certificate is checked. `-p` connects without TLS
(port 6667): everybody on the way can read along. `-n` is the name others see; if it is taken, `_` is added to it. `-u` logs in to
that account (SASL) with your stored secret named by `-s`: make it first with `secret add` (`man secret`). The firmware sends the
password, the program never has it, and it goes over TLS only.

## Building it

There is no package yet. On a PC, at the repository's top, with the compiler made (`just test-sdk` makes it in `build-tcc`):

```
sdk/tools/libc.sh build-tcc
apps/irc/build.sh build-tcc -O2 irc
```

Copy `irc` to `~/bin` on the board. The tests (`tests/test.sh`, part of `just test-sdk`) run it in the emulator against a small
server; the parts below also have host tests (`tests/test_irc_*.c`) and fuzzers (`tests/fuzz/fuzz_irc_*.c`).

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

Ctrl-N and Ctrl-P go to the next conversation and the one before, PgUp and PgDn scroll, Ctrl-U empties the line up to the cursor.
Ctrl-C ends the program. The conversation at the bottom changes only when you change it, or when you get into the channel you
asked for. It never changes under a line you are typing for another one.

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
