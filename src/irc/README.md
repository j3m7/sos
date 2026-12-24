# irc: the IRC client

What is here so far (#949):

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
