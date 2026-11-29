# mail: email (IMAP, later SMTP)

Email on the board: reading, composing and sending mail over TLS, with copies kept on the card
in Maildir++ (docs/design/email.md; tracking issue #374). It is built in phases, and there is
no `mail` command yet. The account and password-sealing code (`account.c`, `mailseal.c`,
`mailkey.c`) is linked into the firmware under the `MAIL` build feature. The IMAP parser, the
command builder and the folder-name code are host-only for now (unit tests and the fuzzer); the
client that uses them comes with phase 2a part 2. What exists now:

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
- **FETCH** (phase 1b): UID, FLAGS (system flags as bits, keywords counted), RFC822.SIZE,
  INTERNALDATE, MODSEQ and ENVELOPE (date, subject, the first From and To with recipient counts,
  Message-ID, In-Reply-To; strings as sent, RFC 2047 left for phase 3) come in one `fetch()`
  call when the response ends. BODYSTRUCTURE is read as it arrives: each leaf part goes to
  `part()` with its section (`1`, `2.1`), type, charset, encoding, size, file name and
  disposition, so no array of parts is kept (multipart containers and the parts inside a
  message/rfc822 aren't reported; sections longer than `IMAP_SECTION_MAX` aren't either). A body
  section's value (`BODY[...]`, `BINARY[...]`, `RFC822...`, literal or quoted) goes to `body()` in
  pieces as it arrives, never into a token: a 20 MB attachment costs nothing here.
- **`[` opens a section only after BODY, BODY.PEEK, BINARY, BINARY.PEEK or BINARY.SIZE.** In any
  other atom (a keyword, a Gmail label, a mailbox name) it is an ordinary character, and inside a
  section a `{` still starts a literal: otherwise a keyword like `$x[` would let a following
  literal (message content, which anyone can send) be read as protocol (#375 review).
- **Skipped whole:** every other response (FLAGS, ID, NAMESPACE, ...), literals included, so a
  literal's bytes (CR LF, parentheses, quotes) never look like the next response.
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

## `account.c`: account files (pure C, host tested, fuzzed)

One file per account, `/var/conf/mail/<name>`, in a strict `key=value` layout (account.h has it
line by line): every value has one spelling, so what parses formats back to the same bytes and
the lines the password is bound to are exactly what the file says. `/var/conf` is a protected
path (files/path.h): only the console changes it, so a session that gets in over SSH can't
point an account at another server. The mail, in `/var/mail/<account>/`, and its sync state, in
`/var/mail/_state/<account>/`, aren't protected (docs/design/fs-layout.md §2).

## `mailseal.c`, `mailkey.c`: the sealed password

The app password is kept on the card sealed (AES-256-GCM, core/seal.h) under the account key (one per board and owner):
HKDF-SHA256 of the mail seal base (`KEYPROV_MAIL_SEAL_BASE`, from the root secret, derived at
boot before the key provider locks) salted with the owner secret. The associated data is the
account's `v`, `name`, `host`, `port` and `user` lines, so an edited or renamed file doesn't open,
a card read elsewhere gives nothing, and `config reset` (which erases the owner secret) makes
every stored password unopenable. `mailseal.c` is the pure part (host tested); `mailkey.c` holds
the base key and refuses while the board has no owner secret.

## `mutf7.c`: folder names (pure C, host tested, fuzzed)

Modified UTF-7 (RFC 3501 §5.1.3) both ways. The decoder is strict (no non-shortest forms, no
ASCII inside a shift, no leftover bits, no lone surrogates, no adjacent shifts), so one name has
one spelling: `fuzz_imap` checks that what decodes encodes back to the same bytes.
