# irc: the IRC client

The `irc` command (`man irc`, #949): connected only while it runs. Its decisions are in
[docs/design/irc.md](../../docs/design/irc.md).

## `irc_msg.c`: messages (pure C, host tested, fuzzed)

- **The stream's lines** (`irc_reader_feed()`): CR, LF or both end one. A line is kept up to IRC's
  510 bytes; what is over is dropped up to its end. IRCv3 tags in front of a message are skipped
  as they arrive, so their length costs nothing.
- **A line taken apart** (`irc_parse()`): source, command or numeric, up to 15 arguments, in place.
- **A line put together** (`irc_build()`): refused, never cut, if it can't be one line: too long,
  a CR or LF in an argument, or an argument that would read as two.
- **Text made plain** (`irc_plain()`): the formatting codes (colours, bold) left out, the rest
  through `termtext_filter()`, on one line; in a name every space is a '.' (`irc_plain_name()`).
  Whatever came from a server is shown only after it.

## `irc_session.c`: one session (pure C over a transport, host tested, fuzzed)

`irc_session_step()` reads and writes a bounded amount and returns the state: logging in, ready,
leaving, done or failed.

- **Login:** NICK and USER (the name given there is the nickname, nothing of the board or its
  user). A nickname that is taken is tried again with `_` added, three times. With a password:
  CAP LS, CAP REQ, SASL PLAIN, CAP END; a server that doesn't take it fails the login, so a
  session with a password never goes on without its account. The password is encoded at the
  start, sent once, and wiped as soon as that line is out or the session ends.
- **Sending:** lines wait in a queue of 1 KB and go out five at once, then one every 2 s, the rate
  RFC 2812 has servers allow. What doesn't fit is refused, for the caller to say. A PING's answer
  goes ahead of the queue, and so does a PING of the client's own: neither needs room in it.
- **Reading:** 1 KB and 32 lines a step at most; the rest waits.
- **Time limits:** 60 s for the login; after 2 minutes without a line the server is sent a PING,
  and 60 s later the session fails. QUIT is the last line that goes out, and waits 2 s for the
  server to close.
- **What it keeps** of the server's is fixed: a line, the answer to the newest PING, the nickname.

## `irc_client.c`: what the client knows (pure C, host tested, fuzzed with the screen)

- **The log:** the lines shown, plain text one after another in one buffer; the oldest go, a
  quarter of the buffer at once, when a new one needs room. A position counts every byte ever
  added, so the screen's place stays good.
- **The conversations:** 16 at most. Messages from strangers open one only while there are fewer
  than 8, so they can't take the user's places. The current one, where a typed line goes, changes
  only with the user's commands and keys, and when the server lets them into the channel they asked
  for last, but not under a line being typed for another (`irc_client.h`).
- **Typed lines:** `/join`, `/part`, `/msg`, `/query`, `/me`, `/nick`, `/channels`, `/quit`,
  `/help`; anything else goes to the current conversation. A line that can't go now stays with
  the user. CTCP questions are shown and not answered.

## `irc_view.c`: the screen (pure C, host tested on a terminal emulator)

The log wrapped at words, a status row and the typed line (the shell's `lineedit.c`), drawn with
`edit/screen.c`. It finds its rows in the log again for each frame and keeps no text of its own.
New lines wait until the frame under way is out, so a busy channel can't hold up the typed line.
It isn't an `edit/list.c`, which cuts rows at the edge and takes letters as keys; the list of
conversations is one.

## `irc_conf.c`, `irc_cmd.c`: the command

`irc_cmd.c` joins these to the board: `tls/tls.h` for the connection, the full-screen host
(`edit/fshost.h`) for the terminal. The view's step drives the connection; the list of
conversations on top steps it too. One `irc` at a time on the board. It closes when the command
ends, however that is: leaving, an SSH session that drops (a detached shell keeps no
connection), `kill`.

`/quit` leaves in every state: it waits for the server (2 s at most) only when there is one.

What the command asks for, and the password's question, are in a block of their own until the
connection starts: nothing static is kept. Memory while it runs: one block for the session, the
password until it is sent, and the screen (internal RAM, zeroed when given back), 8 KB of lines
(bulk: PSRAM where there is some), the host's 4 KB, and the connection's. All of its own is under
`irc` in `mem`.

## `irc_setup.c`, `irc_store.c`, `irc_secret.c`: the saved settings (host tested, the file fuzzed)

`irc setup`, `show` and `forget`. The settings are a small text file of the user's
(`irc_conf.c` reads and writes it), with the password sealed under a key from
`mail/mailkey.h`, bound to the settings it is for. Only in images with a card; the password only
in those with `MAIL`, whose key it is.
