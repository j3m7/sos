# mail: what the mail program is built from

Email code that knows nothing of the board: IMAP and SMTP sessions, the files of a folder on the card, drafts,
replies and MIME. The program is [`apps/mail`](../../apps/mail/README.md) (`pmail`), which compiles these
(docs/design/mail-program.md). The firmware compiles none of them: its `mail` command, which did, is gone (#1865).
All are pure C, host tested and, where they read someone else's bytes, fuzzed.

## `folder.c`: folder names on the card (pure C, host tested, fuzzed)

`mail_folder_map()` turns a server's folder name (modified UTF-7, with its hierarchy delimiter)
into a Maildir++ directory name: `INBOX` is the Maildir itself (""), other folders `.` + levels
joined with `.`, with `%`, `.`, `/` and controls written as `%XX` (what Maildir++ and a path
need; the bytes FAT refused are a name's own since #1230), then `path_remote_name_check()`. It
knows nothing of where the Maildir is.
INBOX's children keep INBOX as their first level (`.INBOX.Sub`), apart from a top-level `Sub`;
Dovecot's default puts them at `.Sub`, so a Maildir reader set up like it shows them under
`INBOX`.
`fuzz_mail_folder` checks that the mapping can be undone (so two server names never share a
directory) and that a mapped name never holds a separator. The card compares names by their
bytes (ext4), so folders whose names differ only in case ("Work", "work") are two directories.

`mail_folder_unmap()` is the way back, for a folder the card has and no LIST names.

## `folderlist.c`, `maildir.c`, `header.c`, `limit.c`, `state.h`

The server's folders as the last LIST gave them, kept on the card (`folderlist.c`, docs/design/mail-reader-2.md §2);
message file names and flags in a Maildir (`maildir.c`); one header field of a stored message and its date
(`header.c`); the words of the reader's `l` (`limit.c`); how many messages a folder's records can hold (`state.h`).

## `summary.c`, `index.c`: a folder's summary index (#961; pure C, host tested, fuzzed)

- **`summary.c`:** what the reader's list shows of a message.
  - `mail_hdr_scan_t` is a streaming scan of the first 16 KB of a message, fed in pieces of any size
    (sync feeds it the bytes it writes). It captures Date, From and Subject exactly as `header.c`'s
    `mail_header_field()` does on the same window.
  - `mail_summary_make()` turns the captured fields into the time, the decoded sender and the
    decoded subject that the list cuts to its columns.
  - Every path makes its summary the same way, so the list can't show a message differently
    depending on which path it took.
- **`index.c`:** the `<folder>.idx` file of those summaries and the `.idx.new` side file sync
  appends to (the layout is in `index.h`).
  - Header and records are parsed strictly, and a size that doesn't match the count means no index.
    Any shell can write the file, so a record parses only as the summary writes it: a date Date can
    give, and text with no control character, valid UTF-8 and 0s after its NUL. A record that
    parses shows exactly as the message's file would.
  - The merge's UID map is sorted, keeping the later record of a UID that came twice.
- **Tests:** `test_mail_index` compares the scan with `mail_header_field()` at every cut of
  edge-case headers and on random ones. `fuzz_mail_summary` does the same on any bytes and any cuts.
  `fuzz_mail_index` checks that what parses writes back the same, and that the map comes out sorted
  and unique.

## `session.c`: one IMAP session (pure C, host tested, fuzzed)

`mail_session_append()` (4c) sends APPEND with a literal streamed from a `mail_source_t` (the
`.eml`), waiting on `+` or using LITERAL+. It sends all but the literal's last byte, then the
source must be at its end, exactly the declared size, with its check (the SHA-256 the person
confirmed) agreeing. Otherwise the session fails one byte short and the server can't complete
the command. `fuzz_mail_session` checks that a refusing source's literal never goes out whole.

Once logged in, the caller runs its own commands: `mail_session_command()` gives an
`imap_cmd_t` to add arguments to, `mail_session_send()` sends it (a synchronizing literal waits
for the server's `+`; with LITERAL+ it goes at once), and the session is READY again with
`mail_session_result()` when the command completes. Untagged data (LIST, STATUS, FETCH, ...)
goes to the handler given with `mail_session_handler()`. A refusal before a literal drops the
rest of the command; a `+` with nothing waiting fails the session.

The greeting, `CAPABILITY` unless the greeting carried it, `AUTHENTICATE PLAIN` (one line with
SASL-IR, else after the server's `+`), `CAPABILITY` again after login when the server's answer
didn't include it, then ready for the work, then `LOGOUT`. Over a transport the caller gives
(`mail_io_t`: TLS on the board, a script in `test_mail_session`), non-blocking, with time from the
caller and a 30 s limit on silence. Refused: no `AUTH=PLAIN`, `LOGINDISABLED`, not IMAP4rev1, a
`PREAUTH` greeting (nothing about the account would be checked), a second challenge (cancelled
with `*`). The encoded credentials are wiped from the session as soon as they have been handed
to the transport; `fuzz_mail_session` checks that, and that they go out at most once and only in
the AUTHENTICATE exchange, whatever the server sends. Server texts it keeps (errors, `[ALERT]`)
are printable ASCII only.

## `starttls.c`: asking for TLS in the clear (pure C, host tested, fuzzed)

The whole conversation before TLS on port 587 ([docs/design/email.md](../../docs/design/email.md)
§10): the greeting, `EHLO [127.0.0.1]`, `STARTTLS`, the server's 220. It writes those two fixed
lines and nothing else, and it isn't given the account, so it can't leak it. No `STARTTLS` offered,
any other answer, or bytes behind an answer in the same read end it, and `tls_start_tls()` refuses
what is still unread after the last one: there is no login without TLS. It has no clock; the connection's timeout covers it. `smtp_start_greeted()` then starts `smtp.c` from zero with
a new `EHLO`, inside TLS. `test_starttls`, `fuzz_starttls`.

## `smtp.c`, `smtp_reply.c`: sending (pure C, host tested, fuzzed; phase 4a)

One SMTP submission session (docs/design/email-send.md §5.1) over `mail_io_t`, TLS on the
board (from the start on 465, or after `starttls.c`'s part on 587), `tests/smtp_fake_server.c` in `test_smtp`.
- **Login:** greeting, `EHLO [127.0.0.1]` (once more with the From domain on a 501), then
  `AUTH PLAIN` with the initial response, or `AUTH LOGIN`.
- **Each message:** `MAIL FROM` (with `SIZE=` when offered), `RCPT TO` for each address, `DATA`,
  then the message from the caller's source, with CRLF line ends and dot-stuffing.
- **The final dot** is written only if the source's `check()` agrees at the end. That is where
  phase 4b compares the bytes against the hash the person confirmed.
- **Outcomes:** not sent, sent (250 after the dot) or maybe sent (the dot went out, no answer).
  A refused recipient means `RSET` and nothing goes out.
- **Limits:** 2 minutes of silence (10 after the dot), 90 s to log in, 20 recipients, addresses
  without spaces, `<`, `>` or controls whatever the caller checked.
- **Credentials:** the encoded copies are wiped once sent or when the session ends.
  `fuzz_smtp_session` checks they go out at most once and only in the AUTH exchange, that a
  refused source never gets its dot, and that "sent" needs one.
- **Replies:** `smtp_reply.c` parses them incrementally (512-byte lines, 32 lines, one code per
  reply). `fuzz_smtp_reply` checks that any split of the input gives the same replies.

## `draft.c`, `message.c`, `mime_enc.c`: drafts and the message built from them (phase 4b)

- **`draft.c`** reads a draft (docs/design/email-send.md §3): To, Cc, Bcc, Subject,
  In-Reply-To and References, each at most once. Anything else before the empty line is
  refused with its line number. Addresses follow a narrow grammar, so every one that passes goes
  into `RCPT TO:<...>` and a header unquoted. The body is UTF-8 with no control character but
  tab, and CRLF is taken as LF. Caps: 4 KB of header block, 256 KB of body, 20 recipients,
  200-byte subjects; the parser stops at the first byte past one. It is fed in pieces and hands
  the body on through a callback, so nothing large is held.
- **`message.c`** writes the message's headers itself from the parsed draft: Date in UTC, From,
  To/Cc one address per line, Subject, Message-ID from random bytes, In-Reply-To/References one
  id per line, MIME. Bcc is never written. The body is 7bit when ASCII with lines of at most 998,
  otherwise quoted-printable. `mail_draft_same()` is only used by tests.
- **`mime_enc.c`** has base64 (also the SASL credentials of both sessions), a streaming
  quoted-printable encoder (76-column lines, white space at a line end encoded, soft breaks that
  never cut an `=XX`), and RFC 2047 words (75 at most, folded within 78, whole characters).
  Display names go as atoms, quoted, or as words. Phase 3 writes the decoders, in their own
  files.
- **Tests:** `test_mail_draft`, `test_mime_enc` (which round-trips through a reference decoder)
  and `test_mail_message`, which checks the exact bytes. `fuzz_mail_draft` builds the message
  from every draft that parses and checks it for foreign header fields, a Bcc address, long
  lines and bare line ends. `fuzz_mime_enc` round-trips both encoders.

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

## `mutf7.c`: folder names (pure C, host tested, fuzzed)

Modified UTF-7 (RFC 3501 §5.1.3) both ways. The decoder is strict (no non-shortest forms, no
ASCII inside a shift, no leftover bits, no lone surrogates, no adjacent shifts), so one name has
one spelling: `fuzz_imap` checks that what decodes encodes back to the same bytes.

## `reply.c`, `reply_mark.c`, `mime*.c`

A reply's draft from a stored message, and the line that marks the message answered (docs/design/email-send.md §8);
decoding a stored message for reading (docs/design/email-mime.md).
