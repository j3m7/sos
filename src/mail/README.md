# mail: email (IMAP, later SMTP)

Email on the board: reading, composing and sending mail over TLS, with copies kept on the card
in Maildir++ (docs/design/email.md; tracking issue #374). Built in phases; what exists now:

## `imap_parse.c`: IMAP responses (pure C, host tested, fuzzed)

`imap_feed()` takes what the server sends in whatever pieces TLS delivers and calls the
`imap_handler_t` as responses complete. No line is buffered: the lexer goes one byte at a time
(atoms, `BODY[...]` items whole with the spaces and parentheses inside their brackets, quoted
strings, literals `{n}` and `~{n}`, parentheses, line ends, a status response's `[code]` and
text), and the grammar gets whole tokens and knows which response it is in from its first
words.

- **Read:** tagged and untagged status responses (code and text kept up to `IMAP_TEXT_MAX`),
  continuations, CAPABILITY, EXISTS/EXPUNGE/RECENT, LIST/LSUB (attributes as a bit mask,
  SPECIAL-USE included), SEARCH, STATUS. `imap_code_is()` and `imap_code_number()` take a code
  apart (`UIDVALIDITY 626565732`).
- **Skipped whole:** every other response (FLAGS, ID, NAMESPACE; FETCH until phase 1b),
  literals included, so a literal's bytes (CR LF, parentheses, quotes) never look like the next
  response.
- **Bounds:** tokens kept up to `IMAP_TOKEN_MAX` bytes and marked cut beyond, lists nested at most
  `IMAP_DEPTH_MAX` deep, literals at most `IMAP_LITERAL_MAX` and never buffered whole.
- **Errors:** a response that can't be read is reported (`handler.error`) and skipped to its end.
  Only input after which the next response can't be found (an oversized or broken literal, a CR
  without LF) stops the parser (`imap_failed()`); the client then drops the connection.
- **Any split of the input gives the same calls**, checked by `fuzz_imap` against byte-uneven
  pieces.

## `imap_cmd.c`: IMAP commands (pure C, host tested, fuzzed)

`imap_cmd_start()` ... `imap_cmd_end()` build `tag NAME args CRLF` into a caller's buffer.
Arguments from elsewhere (folder names, search terms, user names) only go in through
`imap_cmd_string()`: a quoted string when they are printable ASCII (`\` and `"` escaped), else a
literal, so no argument can end the command or start another (design §6). A NUL is refused.
Without LITERAL+ a literal is synchronizing: `wait_at[]` says where the client stops and waits
for the server's `+`. The client's own fixed text (`imap_cmd_raw()`) must be printable ASCII.

## `mutf7.c`: folder names (pure C, host tested, fuzzed)

Modified UTF-7 (RFC 3501 §5.1.3) both ways. The decoder is strict (no non-shortest forms, no
ASCII inside a shift, no leftover bits, no lone surrogates, no adjacent shifts), so one name has
one spelling: `fuzz_imap` checks that what decodes encodes back to the same bytes.
