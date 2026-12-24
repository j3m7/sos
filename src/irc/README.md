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
