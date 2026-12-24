# Email phase 4: sending mail (SMTP, drafts, compose, reply) (design note)

Status (2026-11-30): **implemented**; #374 closed. The user decided D-4-1 to D-4-4 (§10). All
merged and board-tested on dev-1: 4a #457 (6369049) and #460 (a188ce1); 4b #461 (17cc11c) and
#463 (31572ee); 4c #465 (b8c480c), #466 (2948dcc), #468 (2de9886) and #470 (4ef49ba). Later, only
if asked: outgoing attachments, `sos.mail` for Lua. Part of #374. Builds on [email.md](email.md) (the study: §3.2
SMTP, §3.3 MIME writing, §6 security, §8 decisions D1-D5) and
[email-sync.md](email-sync.md) (accounts, the IMAP session, Maildir on the card). Phase 3
(MIME decoding, FS Layout, [email-mime.md](email-mime.md) in #454) runs in parallel; §8 says
where the two meet.

The goal is that a person at the console or over SSH (D2) can write a message in the editor,
see exactly what will go out, type `yes`, and have it sent through their provider's submission
server, with a copy in their Sent folder. Nothing goes out without that `yes`.

## 1. Commands

| Command | What it does | Network |
|---|---|---|
| `mail compose <account> [<draft>]` | Makes a draft from a template and opens it in the editor. With an existing draft, opens that one | no |
| `mail reply [-a] <account> <n> [<folder>]` | A draft answering message `n` of `mail list` (`-a`: everyone it went to), opened in the editor | no |
| `mail drafts <account>` | Lists the account's drafts: name, To, Subject, size | no |
| `mail send <account> <draft>` | Checks the draft, shows the envelope and asks for `yes`. Then sends it over SMTP and saves a copy in Sent (§5) | SMTP, then IMAP |

`compose` and `reply` only write a file and start the editor. Sending is always a separate
command, so quitting the editor never sends anything. All four work in any shell (D2); `send`
asks in every shell, SSH included. The editor needs a full-screen shell, the same as `edit`.

Draft names are 1-32 of `a-z`, `0-9`, `-` and `_` (default `draft-1`, `draft-2`, ...). They are
never paths, so a name can't reach outside the account's drafts directory.

## 2. Where things live on the card

These paths are proposed and need FS Layout's agreement ([fs-layout.md](fs-layout.md) owns the
layout). They follow `_state`: a leading `_` can't collide with an account name (`a-z`, `0-9`,
`-`).

| Path | What |
|---|---|
| `/var/mail/<uid>/_drafts/<account>/<draft>` | Drafts: plain UTF-8 text that people edit (§3) |
| `/var/mail/<uid>/_out/<account>/<message-id>.eml` | The message exactly as it goes out, built by `send` before connecting (§4). Removed once it is in Sent, or kept when the copy fails (§5) |

(`<uid>` is the account's owner: permissions.md §9, from step 6.) Drafts are as private as the rest of `/var/mail`: on an encrypted card they are encrypted.
SFTP, `edit` and Lua scripts can change them like any other file under `/var/mail`. `send`
therefore treats a draft as input to check, not as trusted text (§3, §7).

`_out` is a record, not a mailbox. Nothing ever scans it or sends what it finds there: `send`
transmits only the file it built in the same command, and only if that file still has the hash
it had when built (§7). A file planted in `_out` is never sent.

## 3. The draft

A draft is a short header block, an empty line and the body:

```
To: Ana <ana@example.com>, bo@example.org
Cc:
Bcc:
Subject: Lunch on Friday?

Hi Ana,
...
```

- **Fields:** only `To`, `Cc`, `Bcc` and `Subject`, plus `In-Reply-To` and `References`, which
  `reply` writes. Each appears at most once. Any other field, or a line before the empty line
  that isn't a field, makes `send` refuse with the line number. Empty `Cc:`/`Bcc:` are allowed.
  At least one recipient is required.
- **Addresses:** `local@domain` or `Display Name <local@domain>`, separated by commas.
  - The local part is a dot-atom; quoted local parts are refused.
  - The domain uses letters, digits, `-` and `.` with at least one dot; address literals are
    refused.
  - A display name is printable UTF-8 without `<`, `>`, `"`, `,`, `;` or `\`.
  - At most 20 recipients in all, each address at most 254 bytes.
  - These rules turn away some valid but rare addresses. In exchange, every address that passes
    can go into `RCPT TO:<...>` and a header without quoting or escaping.
- **Subject:** printable UTF-8, at most 200 bytes. The encoder folds it, never the draft.
- **Body:** valid UTF-8, with no NUL and no C0 controls other than tab, at most 256 KB. Lines
  end in LF (the editor's), or CRLF, which is taken as LF.
- **Header continuation lines** (a line starting with a space) are refused. There's no need
  for them, and refusing them leaves one way to read each field.

The draft parser is pure C, host-tested and fuzzed (`fuzz_mail_draft`). It hands the builder
parsed addresses and text, never raw header lines. It reads the draft in 512-byte pieces and
stops at the cap: a header block over 4 KB or a body over 256 KB is refused as soon as the
parser reaches that point. A huge draft file is never read to its end.

## 4. The message `send` builds

Before connecting, `send` writes the outgoing message to `/var/mail/<uid>/_out/<account>/` through
`files/stage.h`. SMTP sends that file, and IMAP `APPEND` copies it. The person's confirmation,
the server and the Sent copy therefore all see the same bytes, and the size shown is the real
size.

- `From:` comes from the account's `from=`.
- `To:`/`Cc:` are rebuilt from the parsed addresses. A display name that isn't plain ASCII is an
  RFC 2047 encoded word (`=?UTF-8?B?...?=`); an ASCII display name with RFC 5322 specials is
  quoted. `Bcc:` is never written; its addresses only become `RCPT TO`.
- `Subject:` is ASCII as it is, otherwise RFC 2047 encoded words, folded at 76 columns. ASCII
  that holds `=?` is encoded too: the recipient's reader would otherwise decode a lookalike word
  into text the person confirming never saw (RFC 2047 §5). The same goes for display names.
- `Date:` is the board's clock in UTC (`+0000`). `send` refuses when the clock isn't synced
  (TLS needs it anyway). The display zone isn't used, so a message doesn't reveal the board's
  zone.
- `Message-ID:` is `<` 32 random hex digits `@` the domain of `from=` `>`, from the same random
  source the board uses for keys. It also names the `.eml` file.
- `In-Reply-To:`/`References:` come from the draft as checked message-id lists (each id at most
  985 bytes, the list at most 998). They are written one id per line, folded with CRLF SP, so
  every line stays under 998 bytes with nothing dropped. (This note first said `References`
  would drop ids from the middle; folding replaced that in 4b.)
- `MIME-Version: 1.0`, `Content-Type: text/plain; charset=UTF-8`.
- Body encoding: `7bit` when the body is ASCII with every line at most 998 bytes, otherwise
  `quoted-printable` (email.md §3.3). There's no `format=flowed` and no reflowing.
- Line ends are CRLF throughout. Dot-stuffing isn't in the file: the SMTP engine does it while
  sending (§5), so the `.eml` is a normal message and the Sent copy is right.

The builder is pure C: draft fields in, message bytes out to a writer callback. It is
host-tested, including that a draft with `\r`, `\n` or NUL in any field can't produce an extra
header line or SMTP command, and it is fuzzed together with the draft parser.

## 5. Sending

### 5.1 The SMTP engine

`src/mail/smtp.c` is a non-blocking state machine over `mail_io_t`, like `session.c`. It
connects to the account's SMTP server over TLS (from the start on port 465, or after STARTTLS on 587: email.md §10):

```
220 greeting -> EHLO -> AUTH -> MAIL FROM:<from> -> RCPT TO:<a> (each) -> DATA -> 354
  -> the .eml, dot-stuffed -> CRLF.CRLF -> 250 -> QUIT
```

- **Replies:** a bounded parser, pure C and fuzzed (`fuzz_smtp_reply`).
  - Lines are at most 512 bytes (RFC 5321 §4.5.3.1.5); longer ones are an error.
  - Multi-line replies (`250-...`) have at most 32 lines.
  - The 3-digit code must be the same on every line.
  - Text is kept filtered, for messages.
- **EHLO name:** a constant `[127.0.0.1]` address literal. That keeps the board's LAN address
  and name out of the `Received:` header of every message. Some servers refuse a loopback
  literal with `501`. Then the engine sends `EHLO` once more with the domain of `from=`, which
  reveals nothing new because the From header already has it. Any other refusal ends the send.
- **AUTH:** `PLAIN` when EHLO offers it, otherwise `LOGIN`, otherwise the send fails ("the server
  offers no password login").
  - The password is opened from the sealed secret only after the certificate and host-name check
    (email.md §6).
  - It is base64-encoded into a buffer that is wiped once sent, the same way the IMAP session
    handles `sasl[]`.
  - A `535` is reported as "login refused (the app password may have been revoked)", and the
    send doesn't retry.
- **SIZE:** when EHLO advertises `SIZE n` and the `.eml` is larger, the send stops before
  `MAIL FROM`.
- **Recipients:** if the server refuses any `RCPT TO`, the engine sends `RSET` and nothing goes
  out. The session is ready again, and `send` then quits. The report names the refused address
  and the server's code. There is no partial delivery: a
  message the person confirmed for five recipients doesn't quietly reach three.
- **Timeouts:** 2 minutes for each reply, and 10 minutes after the final dot (RFC 5321
  §4.5.3.2).
- **Time limit (#941):** the `.eml` is read for at most 10 minutes per transfer
  (`MAIL_SEND_TIME_LIMIT_MS`): over SMTP from its opening before `MAIL FROM` to its last byte,
  and again for the `APPEND` (§5.3). The open file holds the card (`sd unmount` waits, #849), and
  every write the server accepts resets the silence limits above, so a server that reads a
  chunk just inside them could keep it open for most of a day. The largest message (a 256 KB
  body in quoted-printable, about 830 KB) takes seconds at the board's 250-300 KB/s; 10 minutes
  allows 1.4 KB/s. The file is closed as soon as its last byte is read, before the dot or the
  literal's end is written, so the wait for the server's answer holds nothing, and the limit
  never falls after the dot: a send it stops is **not sent**, and a copy it stops isn't in Sent.
  A test build can shorten it: `-DSOS_TEST_MAIL_SEND_LIMIT_S=<s>` (with `SOS_TEST_COMMANDS`).

### 5.2 Sent, not sent, maybe sent

What the person is told depends only on where the engine was:

| Where it ended | Result | The draft |
|---|---|---|
| Before the final `.` was written (refused, Ctrl-C, connection lost) | **not sent** | kept |
| `250` after the final `.` | **sent** (the server's queue id shown) | removed |
| The final `.` written, then no reply (connection lost, timeout) | **may have been sent: check Sent before sending again** | kept, and `mail drafts` marks it `may have been sent` |

Ctrl-C works up to the final dot: the engine closes the connection without the dot, and the
server drops the message. Once the dot is written, the server's reply can take minutes. Ctrl-C
then stops the wait, and the result is "may have been sent".

The mark (`<draft>.maybe`) is written, and synced to the card, before the message goes out, not
when the result is known (#526, #1578): a reset while the server's answer is awaited leaves the
warning, where it used to leave the draft unmarked and a second `mail send` would send it
again. "Not sent" removes the mark this attempt made (one from an earlier attempt stays),
"sent" removes it after the draft (a draft open in another shell keeps both), and "maybe sent"
keeps it. The build records the draft's size and time: a draft edited in another shell before
the result is kept after a send (what went out is the version shown), not deleted.

### 5.3 The copy in Sent

Some providers already put mail sent through their SMTP server into Sent (Gmail does). An
`APPEND` there would make a second copy. Each account therefore has a `sent=` setting (§6):

- `sent=server`: nothing to do. The next `mail sync` brings the server's copy down.
- `sent=append`: after a `250`, the SMTP connection is closed. A new IMAP session logs in, finds
  the folder LIST marks `\Sent` (as P8 does), and sends `APPEND <Sent> (\Seen) {n}` with the
  `.eml` as the literal.
  - On `OK`, the `.eml` is removed.
  - On failure the message is still sent. The report says so, and the `.eml` stays in
    `/var/mail/<uid>/_out/<account>/` as the copy.

The two connections never overlap, so a send holds one TLS slot (`TLS_MAX_USER_CONNS` 2) and
heap for one handshake at a time.

`APPEND` needs something the session can't do yet: stream a literal of `n` bytes from a file
after the server's `+`. Today it only sends literals that fit its 1600-byte output buffer. The
new API is `mail_session_append(s, folder, flags, n, read_fn, ctx)`; the session pulls the
literal through `read_fn` in pieces, waiting on `+` (or no wait with `LITERAL+`).

After a sent reply, the original message gets `\Answered` through `mail/change.h`, pushed at
the next sync like any other flag change. `mail reply` leaves a mark beside the draft,
`<draft>.re` (`mail/reply.h`): the folder's mapped name, the UID, the UIDVALIDITY and the
original's Message-ID. `mail send` applies it only if it parses, its Message-ID is the draft's
`In-Reply-To`, and the folder's UIDVALIDITY is still the mark's (`mail_change_t.uidvalidity`).
The mark is removed with the draft. `_drafts` is writable over SFTP, so a forged mark can at
most set `\Answered` on one message of the same account. A new draft from `mail compose` removes
a stale mark left under its name.

The mark is applied once the SMTP connection is closed and its blocks freed, so loading the
folder's state (16 KB for 500 messages, 64 KB for 2,000) has their room (#915). When it still
can't be applied for memory or a card error, the mark is kept rather than removed (the user's
decision D6, 2026-12-05). It moves to `<state>/<account>/answered/<uidvalidity>-<uid>-<folder
hash>.re` (`mail/answered.h`), whose name is numbers only. The account's next `mail sync`
applies up to 4 kept marks before it logs in, into the folders' pending changes that its push
then sends. A final reason (the folder reset since, the message gone, the folder never synced)
removes a mark, with a log line. At most 2,000 are kept per account; past that, and when even
the rename fails, the mark is lost and the log says so. `mail add` finding another mailbox's
state removes the kept marks with it.

### 5.4 Resources

- **Heap:** the build takes 28.5 KB, given back before the question but for the 8 KB of the
  message waiting for its answer. The send takes one TLS connection (64 KB free to start a
  handshake, as for `mail sync`), its job (4 KB) and 3.3 KB of SMTP state, and for a copy that
  SOS adds itself an IMAP session (7 KB) once SMTP's is closed. Building the `.eml` streams from
  the draft to the file in small pieces, so a 256 KB body never sits in RAM. Each of the two is
  admitted first, in words with figures (#1373): the build before the lock, the send when the
  question is answered yes.
- **Big-job slot:** `send` takes it for the whole job, build included (email.md §4).
- **The mail lock:** `send` takes `mail_lock_take()` like `sync`, so a send and a sync of the
  same board don't interleave on the card.
- **Flash:** about 10 KB, comparable to the IMAP session.

## 6. The account: SMTP server and `sent=`

The account file (src/mail/account.h) knows only the IMAP server. Phase 4 adds three lines
and moves the format to `v=2`:

```
smtp=smtp.gmail.com     the submission server, same rules as host=
smtp_port=465           1-65535
sent=server             server | append (§5.3)
```

- **`smtp`, `smtp_port` and `from` go into the sealed password's associated data**, like `host`
  and `port`. Without the server fields, whoever changes the file could send the app password to
  a server of their choice. `from` sets `MAIL FROM` and the From header. Unbound, an edit to the
  file could send mail under another identity through the account, on servers that don't
  rewrite From. v=2 changes the associated data anyway, so binding it costs nothing now.
  Changing `from` means adding the account again. `sent` isn't bound: changing it sends
  nothing anywhere.
- **`mail add`** asks for the SMTP server after the IMAP one. When the IMAP host starts with
  `imap.`, the default is the same host with `smtp.` and port 465, accepted with Enter. `sent`
  defaults to `server` for `imap.gmail.com` and to `append` otherwise.
- `mail accounts` shows both servers and `sent=`.
- `mail check` also logs in to SMTP (EHLO, AUTH, QUIT), so the login is tested without sending
  anything.
- **v=1 files:** only v=2 parses. A v=1 file is refused everywhere ("made before sending
  existed: remove the account and add it again"). There's no in-place upgrade, because the
  associated data changes and the password must be sealed again, and keeping a second format
  alive buys nothing: no backward compatibility is owed for now, and the only account on any
  board is the test account, which mail-test.py adds and removes on every run. (This note
  first said a v=1 account would keep syncing. Part 2 of 4a dropped that.)

## 7. Security (additions to email.md §6)

- **Header and SMTP injection:** the draft parser accepts only the fields in §3 and validates
  every address against a grammar that has no CR, LF, NUL, `<`, `>` or spaces in the
  addr-spec. The builder writes every header itself, and folding is the encoder's alone.
  - Host tests feed drafts with `\r`/`\n`/NUL in every field and check that no extra header
    line and no extra SMTP command can come out.
  - `fuzz_mail_draft` checks the same invariants on random drafts: one header line per field,
    and the `RCPT` count equal to the address count.
- **Only what this command built goes out.** Anything that can write `/var/mail` can write
  `_out` too: SFTP, any SSH shell, and Lua scripts, whose file access isn't refused there (#415).
  So the send is bound to the confirmed bytes, not to the file. The builder hashes the `.eml`
  with SHA-256 as it writes it (the SHA-256 block from #265), and the confirmation is bound to
  that hash. The SMTP engine hashes the bytes again as it streams them into `DATA`, and writes
  the final `.` only if the hash matches. `MAIL FROM` and the `RCPT TO` list come from the
  parsed draft kept in RAM since the confirmation. They are never read from the card again. Otherwise it
  closes the connection without the dot: **not sent**, "the message changed on the card after it
  was built", and that is logged. The `APPEND` (§5.3) is hashed the same way. A mismatch there
  can't be taken back once the literal has gone out, but the message is already sent and the
  copy only goes to the account's own Sent folder. The send then reports the copy as bad.
  Nothing in `_out` is ever sent by a later command. A draft planted by a script is still only
  sent after a person reads its envelope and types `yes`.
- **The confirmation shows everything that goes out:**
  - From, every To/Cc/Bcc address (Bcc marked), the Subject (shown through the terminal filter),
    the size, and the SMTP server;
  - the first lines of the body;
  - then `Send? Type yes:`.
  Anything else cancels. It is asked in every shell. The answer is bound to the hash of the
  `.eml` just built and to the envelope in RAM, the way `mail delete`'s is bound to UID and
  UIDVALIDITY. A change to the draft or the `.eml` after the question can't go out under that
  `yes`.
- **TLS:** implicit TLS only, the certificate and host checked before AUTH, no fallback.
- **The password:** it is opened only for the AUTH step and wiped from the SASL buffer once
  sent. It is never logged and never in the `.eml`.
- **The log:** a send is logged as `mail: <account> sent <message-id> to N recipients`. The log
  holds no addresses or subjects, which are personal; the `.eml` (while it exists) and the
  Sent copy hold them.
- **Lua:** no `sos.mail.send` in phase 4. A script that sends mail is phase 5, and only if
  asked, because it would need its own answer to "who confirms".

## 8. Where phase 3 meets phase 4

Agreed with FS Layout on #454:

- **Encoders are phase 4, decoders phase 3, in separate files.** Phase 4 writes
  `src/mail/mime_enc.c`: base64 encoding, the quoted-printable encoder and the RFC 2047
  encoder (B or Q words, folding). The IMAP session's private SASL base64 moves onto it.
  Phase 3's `mime_b64.c`, `mime_qp.c` and `mime_hdr.c` stay decode-only, so the two phases never
  edit the same file.
- **`mail reply` quotes the original's text** (`> ` before each line, after an
  `On <date>, <from> wrote:` line). It uses phase 3's render job in its text-only mode: the
  chosen text part, decoded to UTF-8 and made safe, with no header block and no part list,
  written to a file. Reply quotes from that file. `mail read` uses the same job and opens the
  pager after it. Phase 4c (§9) waits for phase 3, so `reply` never ships without quoting.
- **Message lookup:** phase 3 adds `mail_msg_path()` to `mail_read.c` (the n-th stored message
  of `mail list`, its path, whether it is header-only; the folder's state freed before it
  returns). `reply` uses it too.
- `reply` reads `Message-ID`, `References`, `Reply-To`, `From`, `To` and `Cc` from the stored
  header with `mail_header_field()`, and display names through phase 3's `mime_hdr_decode()`.
- **The draft `reply` writes** (`mail/reply.c`): every address passes the draft's grammar and
  every id `draft_ids_ok()`. Names and the subject are decoded and kept to what the draft takes.
  Whatever doesn't fit is left out and counted (`mail reply` says how many and the first one),
  so the draft always parses (`fuzz_mail_reply` checks this). To is Reply-To, else From, and for
  a message the account sent itself, its To. `-a` puts the original's To and Cc in Cc, without
  the account's own addresses. References keeps the first and the latest ids within 998 bytes.
  The quote is `> ` per line, cut with a note at 96 KB, so the draft (at most ~101 KB before
  the answer) opens in the editor (128 KB, and the file's size plus 64 KB of heap free).
- **`mail reply` (the command):** the header fields are read and the head built under the mail
  lock. The lock then goes to the text-only render. Its `done` reserves the draft's name with an
  empty file (FA_CREATE_NEW, so another shell's `mail compose` can't pick the same name), then
  stages the head. A stepped job quotes 4 KB of the view file per step, commits the stage over
  the placeholder, writes the mark and opens the editor. Ctrl-C or an error removes the stage
  and the placeholder, so there is no draft. The view file is `mime_view_path()`'s, one of 8
  slots chosen round-robin by shell: a ninth live shell would share one and could overwrite it
  during the quote. The shell pool is 6, so that can't happen today; a larger pool needs a
  per-shell file.
- **Paths:** `_drafts` and `_out` (§2) follow phase 3's `_saved`.

## 9. Phases

Each is a PR with Reviewer's review and a dev-1 run, as usual.

- **4a: SMTP engine and the account.**
  - `smtp.c` with the reply parser, a fake SMTP server for host tests (`tests/smtp_fake_server.c`,
    the same shape as the IMAP one), and `fuzz_smtp_reply`.
  - Account `v=2` with `smtp`, `smtp_port`, `sent`; `mail add` asks for them; `mail check` logs
    in to SMTP.
  - Board run: mail-test.py checks the SMTP login and that no password piece appears anywhere.
    Nothing is sent.
- **4b: drafts and `send`.**
  - The draft parser and message builder (pure C, `fuzz_mail_draft`).
  - The RFC 2047 and QP encoders.
  - `mail compose`, `mail drafts`, `mail send` with the confirmation, the `_out` file, and §5.2's
    outcomes; `sent=server` only.
  - Board run: needs D-4-2.
- **4c: the Sent copy and `reply`.**
  - `mail_session_append()` and `sent=append`.
  - `mail reply [-a]` with quoting through phase 3's decoder, and `\Answered`.
  - Waits for phase 3's text reader.

## 10. Decisions (the user's, 2026-11-30)

- **D-4-1 SMTP server in the account: yes.** The account format moves to v=2 with `smtp`,
  `smtp_port` and `from` bound into the sealed password (§6). Accounts are added again.
- **D-4-2 The board test sends real mail: approved, as a narrow exception.** mail-test.py may
  send one message from the test account to its own address. It deletes exactly that message
  from INBOX and from Sent, matched by the run id's Message-ID and re-checked before each
  STORE. Nothing else in INBOX is ever touched. The other sos-test rules stand, and the sos-test
  folder stays until #374 is done.
- **D-4-3 The Sent copy is an account setting, on for Gmail.** In the user's words: "Make it an
  account setting, turn it on for gmail." `sent=` stays per account (§5.3, §6). For Gmail the
  server's own copy is used (`sent=server`, no `APPEND`); elsewhere the board appends
  (`sent=append`). The user approved on 2026-11-30 a console-only `mail sent <name>
  server|append` to change it, and one board run of the Gmail test account set to `append`.
- **D-4-4 Limits: accepted.** 20 recipients, a 256 KB body, a 200-byte subject (§3).
