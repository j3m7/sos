# Email phase 3: MIME: design note

Decision: **messages stored on the card are decoded for reading, locally and as a stream.** A small MIME parser walks the stored file (the whole message, up to 1 MB: email-sync.md
P5) once, a part at a time. The text to show (the plain part, or the HTML part stripped to text)
is decoded from its transfer encoding (quoted-printable, base64) and its charset to UTF-8, and
written to a view file the pager shows. Header fields shown (`From`, `To`, `Cc`, `Subject`, and
the sender and subject in `mail list`) have their RFC 2047 encoded-words decoded. The other
parts are listed with their IMAP part numbers, names (RFC 2231 and 2047 decoded), types and
sizes. `mail save` writes one part, decoded, to a file under `/var/mail/<uid>/_saved/<account>/`
through the staging scheme (files/stage.h). Nothing is rendered, opened or run.

Status (2026-11-30): **implemented** (#374 closed), #374 item 3 (phase 3 of docs/design/email.md §7), all
three phases merged and board-tested on dev-1:
- 3a, decoders, walker, fuzz targets, fixtures: #459 (cd104ad);
- 3b, `mail read` decoded, `mail read -r`, `mail list` decoded names: #467 (e9dbcbc). The
  review added the pipeline rule: in a line with stages the text goes to the output, never the
  pager (`MIME_VIEW_OUTPUT`). A 1 MB render takes about 8.5 s;
- 3c, `mail save`: #469 (29737c8), with #453's card-change guards.

Email Support owns #374 and src/mail/; their review is folded in (§7 the render job, render and
pager apart, locking; §8 the interfaces; §3 numbering; D4). The decisions below are as made.

## 1. What there is

- **Stored messages:** each is a file in the account's Maildir++ tree (`/var/mail/<account>/`,
  docs/design/fs-layout.md), the server's bytes as sent (RFC 5322 header, then the body). A
  message over 1 MB is stored as its header only, marked `MAIL_REC_HEADER_ONLY` in the folder's
  state (email-sync.md P5).
- **`mail list`** reads the first 2 KB of each file (`mail_header_field()`, src/mail/header.c)
  and shows the sender and subject as sent, filtered for the terminal.
- **`mail read`** opens the stored file in the pager (`edit_view_file()`), as it is: encoded
  bodies show as base64 or `=XX` soup, multipart bodies with their boundaries.
- **The IMAP parser** (src/mail/imap_parse.c) parses ENVELOPE and BODYSTRUCTURE from a server.
  Phase 3 reads the stored file instead, which works offline and needs no server; BODYSTRUCTURE
  stays for fetching parts of header-only messages later (D4).
- **The terminal sink** (#267) filters every byte that reaches the terminal. The decoders here
  still never emit ESC or other control characters (§5), so a view file is clean text on its
  own.

## 2. Pieces

All pure C, no SDK, host-tested, each with a fuzz target from its first PR (§9). Every decoder is
a small state machine fed in pieces of any size, with a bounded state: none holds a whole message,
a whole part or a whole header block.

| File | What | State |
|---|---|---|
| `mime_qp.c` | quoted-printable (RFC 2045 §6.7): `=XX`, soft breaks `=` CRLF; a bad `=` sequence passes through as it is | 3 bytes |
| `mime_b64.c` | base64 (RFC 2045 §6.8): whitespace and other non-alphabet bytes skipped, `=` ends it, a short last quantum decoded as far as it goes | 4 bytes |
| `mime_cs.c` | a charset to UTF-8 (§4): tables for ISO-8859-1, ISO-8859-15, Windows-1252; UTF-8 checked and passed; US-ASCII | 4 bytes |
| `mime_hdr.c` | header values: RFC 2047 encoded-words (`=?cs?B|Q?..?=`, with the blank between adjacent words dropped), RFC 2231 parameters (`name*=cs'lang'%XX`, continuations `name*0*`, `name*1`), Content-Type and Content-Disposition parameters | per call, into the caller's buffer |
| `mime_html.c` | HTML to text for display (§6) | ~256 bytes |
| `mime_parse.c` | the part structure (§3): headers of each part, boundaries, nesting, each part's body as byte offsets in the file | ~2.5 KB |
| `mime_text.c` | a message as text: walks it with mime_parse, picks the part to show, runs it through the decoders, lists the other parts (§7). No file and no shell: `apps/mail` is built from it too | in `mime_view.c`'s |
| `mime_view.c` | the reader: a shell job that feeds a file to `mime_text.c` and writes its text into a view file (§7) | ~29 KB of HEAP_MAIL while it runs: 26 KB of its own (48 part records of 272 bytes, two FILs, six 1 KB header lines, the 4 KB read buffer) and the walker's 2.5 KB; freed on every path |

The safe-output step (§5) sits at the end of every decoder chain, in `mime_text.c`.

Stack: the states above live in the job's heap object, but the calls need stack too.
`mime_hdr_param` has an 848-byte frame (RP2350, -Os), and the deepest chain from
`mime_parse_feed` is about 1.5 KB. The render job's stack (3b) must leave room for that on top of
its own frames.

## 3. The part structure

`mime_parse` reads the stored file once, in 512-byte pieces, and reports each part: its IMAP
part number (`1`, `1.2`, `2`: the numbers BODYSTRUCTURE and `BODY[<n>]` use, D8), its
Content-Type with charset, boundary and name, Content-Transfer-Encoding, Content-Disposition
with filename, and its body's byte range in the file.
- **Headers** are read a line at a time into a 1 KB buffer, unfolded. A longer line is cut, and
  its parameters past the cut are lost (the part is still found and shown).
- **Boundaries:** a stack of up to 8 open multiparts (D9), each boundary up to 70 bytes (RFC 2046
  §5.1.1). A boundary line is recognised at a line start in the stream, with the closing `--`.
  A missing closing boundary ends the part at the end of the file.
- **Parts kept:** up to 32 part records per message (number, type, name, offsets, size), on the
  heap while the reader runs (~5 KB). More are counted and named as "and N more".
- **Not MIME:** a message with no `MIME-Version` or no Content-Type is one `text/plain` part
  with no charset declared (§4: Windows-1252, UTF-8 runs kept).
- **message/rfc822** parts are listed, not opened (D3).
- **Numbering** follows IMAP's BODYSTRUCTURE exactly (D8): a message that isn't multipart has
  one body, part `1` (`BODY[1]` is that body); the parts of a multipart are `1`, `2`, ...; nested
  ones `2.1`, `2.2`; the parts inside a `message/rfc822` part `n` are `n.1`, `n.2` (counted even
  though they're only listed), so a later fetch from the server (D4) names the same part.

## 4. Charsets

Small tables only, the user's rule (no external datasets in the firmware; CJK tables are tens of
KB each).
- **UTF-8:** checked, passed; an invalid sequence becomes U+FFFD.
- **US-ASCII**, declared: bytes over 0x7F become `?`.
- **No charset declared:** read as Windows-1252 (D5's reasoning: 8-bit text without a label is
  almost always Latin-1 or Windows-1252 in practice); a valid UTF-8 run is kept as UTF-8.
- **ISO-8859-1 (Latin-1):** every byte is its code point.
- **ISO-8859-15:** Latin-1 with 8 code points changed (€ and others).
- **Windows-1252:** Latin-1 with 0x80-0x9F mapped by a 32-entry table (curly quotes, dashes, €).
  Many messages that say ISO-8859-1 are really Windows-1252 (WHATWG treats them as one), so
  ISO-8859-1 is read as Windows-1252, as browsers do (D5). US-ASCII stays strict: a byte over
  0x7F in a part that says US-ASCII is a lie of unknown origin, shown as `?`.
- **Aliases:** `latin1`, `iso_8859-1`, `cp1252`, `ascii`, `us`, `utf8`; names compared without
  case.
- **Anything else** (ISO-2022-JP, GB2312, KOI8-R, UTF-16...): bytes under 0x80 as ASCII, the rest
  as `?`, and the view says `(charset <name> not supported: shown as '?')` once per part.

About 300 bytes of tables.

## 5. Safe output

Every decoder chain ends in one step that turns what it writes into text that shows as itself:
- ESC, the C0 controls other than LF and TAB, DEL, and the C1 controls (U+0080-U+009F) become
  `.`, as the terminal sink shows them;
- CR LF and lone CR become LF;
- an invalid UTF-8 sequence (from a charset that lies) becomes U+FFFD.

So a view file never carries a control sequence, whatever the pager or a future reader does. The
terminal sink (#267) still filters bidi and invisible characters at display, as for any text.

## 6. HTML

Text extraction for display, never rendering; nothing is refused: a broken page degrades to text.
- **Tags** are removed. `br`, `p`, `div`, `li`, `tr`, `h1`-`h6`, `blockquote`, `table` and their
  closing tags become line breaks (at most one blank line in a row); `li` starts with `- `; `td`
  and `th` with a space.
- **`script`, `style`, `head`** and comments: their content is dropped.
- **Links:** `<a href="URL">text</a>` shows as `text <URL>`, the URL cut to 200 bytes (D6).
- **Entities:** decimal and hex numeric references to UTF-8 (an invalid code point becomes
  U+FFFD); a small named table: `amp lt gt quot apos nbsp copy reg trade hellip mdash ndash
  lsquo rsquo ldquo rdquo euro` and the Latin-1 letters' names (~100 entries, ~1 KB). Others
  stay as written.
- **White space** runs collapse to one space outside `pre`.
- A part shown this way says so at its top: `(HTML, shown as text)`.

## 7. The commands

**Rendering is a stepped shell job** (Email Support's review): a 1 MB base64 or HTML message is
about 1 MB read and up to 1 MB written on an encrypted card, seconds of work, which can't be one
main-loop turn (the 8 s watchdog, SSH meanwhile). The job reads and writes a few KB per step
(`MIME_VIEW_STEP_BYTES`, 4 KB), Ctrl-C stops it (the view file is left as far as it got, and
overwritten next time), and the pager opens when it ends. 3b measures a 1 MB QP and a 1 MB base64
render on dev-1.

Render and pager are separate (`mail reply`, phase 4, quotes the decoded text without a pager):
- `mime_view_render(shell_t *sh, const char *msg_path, const char *out_path, unsigned flags,
  mime_view_done_fn done, void *arg)` starts the job; `done` runs when it ends (rendered, stopped
  or failed). `MIME_VIEW_TEXT_ONLY`: the chosen text part only, no header block, no part list.
- `mail_view_open()` is that job with the header block and the part list, and the pager in
  `done`.

**Locking:** the render and `mail save` hold the mail lock (`mail_lock_take()`) for their job,
as `mail read` does today, so a sync's reconcile or a 2d rename can't move the file under them.
The render gives it up before the pager opens: the pager reads the view file, not the Maildir.

**`mail read <account> <n> [folder]`** (changed):
1. `mail_msg_path()` (§8) finds the message's file; the folder's state is freed at once.
2. The render job parses the message, picks the part to show (D3), and writes the view file: the
   header fields (`Date`, `From`, `To`, `Cc`, `Subject`, decoded), a blank line, the decoded text,
   then the list of other parts:

   ```
   ------------------------------------------------------------
   2     report.pdf          application/pdf        83 KB
   3     photo.jpg           image/jpeg            1.2 MB
   ('mail save <account> <n> <part>' writes one to /var/mail/<uid>/_saved/<account>/)
   ```
3. The pager shows the view file (D1, D2). It opens in the render job's last step, the one that
   closes the file, so the card can't change between the write and the open (#446). A card
   swapped while the render runs ends it at its next read or write (FatFs refuses the old
   handles). A view file another shell's pager still has open can't be rewritten (FatFs says
   `FR_LOCKED`): that shows as "the message is being read in another session". The file name
   is per shell (`/var/tmp/mail-view-<n>.txt`, eight slots taken in turn), so that needs nine
   shells, or one shell's pager left open while eight others read mail.
- **A header-only message** (over 1 MB) shows its decoded header and `(stored as its header
  only: over 1 MB)`. Fetching its parts from the server is D4.
- **`mail read -r`** shows the message as stored, as today (for a message the parser gets wrong).

**`mail list`** (changed): sender and subject with RFC 2047 decoded, then filtered as now.

**`mail save <account> <n> <part> [-f] [folder]`** (new; any shell, like `mail read`):
- Decodes part `<part>` of message `<n>` (its transfer encoding only: the bytes, not a charset
  conversion) into `/var/mail/<uid>/_saved/<account>/<name>` (D7), through `stage_open()` /
  `stage_commit()` (staged in `/var/tmp`, which shares `/var/mail`'s protection).
- **A hostile filename is the classic attack here, so no path or name from the message is ever
  used as given.** The part's filename (Content-Disposition `filename`, RFC 2231-decoded, else
  RFC 2047, else Content-Type `name`) is reduced to one path component by `mime_save_name()`:
  - everything up to the last `/` or `\` dropped;
  - control characters and DEL replaced with `_` (`"*:<>?|`, which FAT refused, are kept since
    #1426), and
    so is each character the terminal shows as `.` and the line editor won't take
    (`termtext_hidden()`: bidi and zero-width controls), one `_` for the whole character, so
    `invoice<U+202E>fdp.exe` can't pass for another name and the saved name can be typed
    (#529). Folder names get the same rule: `mutf7_decode()` refuses controls, C1, U+2028,
    U+2029 and those characters, and the folder is shown by its raw mUTF-7 name instead;
  - leading dots and spaces dropped (no `.`, `..` or hidden name), trailing dots and spaces
    dropped (FAT would);
  - cut to 100 bytes on a UTF-8 boundary, keeping the extension;
  - the result checked with `path_remote_name_check()` (files/path.h) again, for every candidate name
    `mail save` tries. It is one component joined to a constant directory and an account name
    (`[a-z0-9-]`), so the destination sits directly in `/var/mail/<uid>/_saved/<account>/` by
    construction (at most 137 bytes, under the stage's 256).
  - A part that holds other parts is refused (save those one by one), and so is one past the
    walker's limits (`opaque`); a part in an unknown transfer encoding is saved as sent, and
    `mail save` says so.
  - A name that fails, or none, becomes `part-<part>.<ext>` (`<ext>` from a small type table,
    else `bin`); a `message/rfc822` part's name gets `.eml` the same way.
  - Host-tested and fuzzed with hostile names (`../../sys/x`, `C:\a\b`, `.ssh`, controls,
    `con.txt`-style, 300-byte names, invalid UTF-8).
- **An existing file:** with `-f` replaced (through the stage); without it, the name gets a
  numeric suffix before the extension (`report-2.pdf`, up to `-99`), so a message can't make a
  save overwrite anything.
- **A job:** a few KB per step, holding the mail lock; Ctrl-C stops it (the stage is aborted,
  nothing left).
- **Card writes:** the decoded bytes are gathered and written in whole 4 KB pieces, the rest at
  the end. They are gathered in the walker's memory, which the copy no longer needs; the job's
  block is about 10 KB.
- **Says** where it wrote and the size.

## 8. Interfaces with the mail code (agreed with Email Support)

- **New files, mine:** `src/mail/mime_*.c/.h` (§2), their tests and fuzz targets. Pure, no card
  access except in `mime_view.c` and `mail save` (FatFs, the stage helper). `mime_b64.c` is
  decode-only: the encoders phase 4 needs (base64 for SASL and RFC 2047, QP, RFC 2047) are Email
  Support's, in their own `mime_enc.c`, so the two never edit the same file.
- **Message lookup, in `mail_read.c`:** `bool mail_msg_path(shell_t *sh, const char *cmd,
  const char *account, const char *number, const char *folder, char *out, size_t cap,
  bool *header_only)`. It loads the folder's state, takes the n-th stored record as `mail list`
  numbers it, builds the path, frees the state at once (up to 2000 records, ~32 KB: it must not
  stay under a render and the pager), and says why on false. `load()`/`nth()` stay private.
- **`mail read`:** calls `mail_view_open()` (§7) where it calls `edit_view_file()` today (the
  pager is always built). Its lock and `\Seen` change stay where they are.
- **`mail list`:** calls `mime_hdr_decode(const char *in, char *out, size_t cap)` on the sender
  and subject it already reads.
- **`mail_cmd.c`:** dispatches `mail save` to `mail_save_cmd(shell_t *sh, const char *account,
  const char *number, const char *part, bool force, const char *folder)`.
- **Who changes which file:** I write the hooks in `mail_read.c` and `mail_cmd.c` as separate,
  small commits in my PRs; Email Support reviews them.
- **`_saved`:** account names can't be `_saved` (`[a-z0-9-]`), `mail folders` and sync never
  descend into it (they work on an account's own Maildir tree), and it is a valid 8.3 name (no
  `~N` alias, fs-layout.md §3's lesson), though it isn't a protected directory.
- **Paths under `/var/mail`:** `_saved/<account>/` (this note); Email Support's phase 4 proposes
  `_drafts/<account>/` and `_out/<account>/` in the same scheme (agreed: account names can't
  start with `_`, and all three sit outside the Maildir trees). fs-layout.md's table gets them as
  each lands.

## 9. Testing

**Degradation cases**, each with a unit test and a fuzz seed; none may crash, loop, grow without
bound, or emit a control character:
- a missing closing boundary (the part runs to the end of the file);
- a boundary that is a prefix of another's (`--a` inside `--ab`): matched only as a whole line,
  with optional trailing blanks;
- multiparts nested deeper than 8: the deeper ones are read as one opaque part, listed;
- RFC 2047 words split mid-UTF-8: adjacent encoded-words in the same charset are concatenated as
  one byte run before the charset step (RFC 2047 §6.2), so a character split across two words
  comes out whole;
- base64 with junk bytes, missing padding, and a truncated last quantum;
- quoted-printable with a soft break, or a lone `=`, at the very end of input;
- a Content-Type with no charset (§4), with an unknown charset, and with no Content-Type;
- a header line longer than 1 KB; a part with 10 000 empty header lines; a message that is only
  a header.


- **Unit tests** for each decoder: the RFC examples, pieces of every size (1 byte to whole),
  invalid input passed through as specified, every charset table against iconv's output for all
  256 bytes (generated once on the host, checked in as a fixture).
- **Fuzz targets** (libFuzzer, in `just fuzz`, the ctest corpus replay and the nightly job): the
  decoders `mime_qp`, `mime_b64`, `mime_cs`, `mime_hdr` (2047 and 2231, and `mime_save_name()`),
  `mime_html`, **and the part-structure walker `mime_parse` over a whole message**, fed whole and
  in random pieces, which must agree, as `fuzz_gz` does: depth and boundary bugs live there. Each
  checks: no crash, bounded output for bounded input, no control character in what reaches the
  view file, and for `mime_save_name()` a single valid component.
- **Fixtures:** a dozen real messages' shapes (plain, QP, base64, multipart/alternative,
  multipart/mixed with attachments, nested, HTML-only, 2231 filenames, a missing boundary), made
  with Python's `email` package by a script in tools/ (not real mail).
- **Board:** phase 3b, `mail read` of the fixtures copied into a test account's Maildir on dev-1;
  phase 3c, `mail save` of an attachment and its SHA-256 against the host's.

## 10. Phases

Each is a PR to Reviewer, and to Email Support for the hooks.
1. **3a, decoders and parser, host only:** `mime_qp`, `mime_b64`, `mime_cs`, `mime_hdr`,
   `mime_html`, `mime_parse`, tests, fuzz targets, the fixture script. No firmware change.
2. **3b, the display path:** `mime_view.c`, `mail read` through it (D1, D2), `mail read -r`,
   `mail list`'s decoded headers. A dev-1 run.
3. **3c, `mail save`:** a dev-1 run.

## 11. Decisions (recommended first)

- **D1, how the pager gets the decoded text:**
  - **(rec) a view file:** the reader writes it, then the pager opens it. No size cap, memory
    bounded (the pager reads a file a screen at a time).
  - The growing-text pager (`edit_view_growing()`): no file, but capped at 32 KB, so long mails
    are cut.
  - A decoding layer inside the pager: paging backwards through base64 isn't practical.
- **D2, where the view file lives:**
  - **(rec) `/var/tmp/mail-view-<session>.txt`:** one per shell, overwritten at each `mail
    read`, swept at mount like everything in `/var/tmp`. It is the owner's own mail: `/var/mail`
    is SSH-writable already, so the file is no new exposure.
  - In RAM (D1's second option).
- **D3, which part to show:**
  - **(rec)** `multipart/alternative`: `text/plain` if there is one, else `text/html` stripped.
    `multipart/mixed` and `multipart/related`: the first text part (by that rule), the rest
    listed. Anything else at the top: listed only.
  - `message/rfc822` parts: listed, not opened; `mail save` writes them as `.eml`.
- **D4, header-only messages (over 1 MB):**
  - **(rec, agreed with Email Support)** phase 3 shows the decoded header and says the body isn't
    stored; `mail read` stays offline. Fetching parts from the server (`BODYSTRUCTURE`, then
    `BODY.PEEK[<part>]`) is Email Support's, later, with the session code.
  - Phase 3 fetches the text part on demand (email-sync.md §4 said so). That needs network in
    `mail read`, which is offline today.
- **D5, ISO-8859-1 read as Windows-1252:**
  - **(rec) yes:** they differ only in 0x80-0x9F, which are controls in Latin-1 and never meant
    as such in mail. Browsers do the same.
  - Read strictly: those bytes become `.` (§5).
- **D6, HTML links:**
  - **(rec)** `text <URL>`, cut to 200 bytes: otherwise a mail's links are lost.
  - Text only.
- **D7, where `mail save` writes:**
  - **(rec) `/var/mail/<uid>/_saved/<account>/<name>`:** owner data, outside the Maildir tree (PC
    readers won't take it for a folder), staged; `_saved` can't be an account name (`[a-z0-9-]`).
    An explicit destination path can come later.
  - A path argument now, any directory: then outside `/var/mail` the user-file rules apply
    (`.part` beside, `files_install_part()`).
- **D8, part numbers:**
  - **(rec) IMAP's** (`1`, `1.2`, `2`): the same numbers BODYSTRUCTURE uses, so D4's later fetch
    and `mail save` agree.
  - A flat 1..N list.
- **D9, limits:**
  - **(rec)** 8 nested multiparts, 32 listed parts, 1 KB per header line, 70-byte boundaries,
    1 KB per decoded header field shown (more cut with `...`), encoded-words up to 200 bytes
    (RFC 2047 says 75; real mail exceeds it).
  - Larger: memory on a 2 MB-heap board is the reason not to.
- **D10, `mail list` decoding:** **(rec) yes, in 3b.** The 2 KB it reads already holds the
  fields; decoding costs a few microseconds per message.
