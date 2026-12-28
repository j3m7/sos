# Email on the board: feasibility study

> **Since 2026-12-27 (#1185)** a build with a card has no built-in roots: only the approved file on
> the card is trusted, and a board without one trusts no server. Where this note speaks of built-in
> roots it describes the time before; [tls.md](../tls.md) is current.

> **Since [users.md](users.md) step 5:** "console only" in this note means *root's*: the
> serial console, or an SSH login as root. Only the six things of users.md §8.2 (`setup`,
> `config reset`, `passwd`, `rootsecret forget` and `burn`, `poweroff --halt`) are the serial
> console's alone. Where this note gives a reason that needed the console ("SSH can't
> ..."), read it for an ordinary user's SSH session.

Status (2026-12-16): phases 1 to 4 of §7 are built, and #374 is closed. Phase 1, the IMAP
parser and command builder (#375, #379); phase 2, the IMAP client, Maildir sync and accounts,
designed in [email-sync.md](email-sync.md) (2a #400 and #407, 2b #419, 2c #427, #436 and #438,
2d #441 and #444); phase 3, MIME, in [email-mime.md](email-mime.md); phase 4, sending, in
[email-send.md](email-send.md). Phase 5 (a periodic check, `sos.mail`, outgoing attachments)
comes only if asked. Each of those notes has its own status and pull requests.
The user made the five decisions in §8 on 2026-11-29: no Microsoft, usable from SSH, copies on
the card in Maildir, several accounts, new mail only when asked. Goal: read, compose and send
email from an SOS shell, with IMAP preferred and TLS required. Reviewer's review of #341 is
folded in.

**Verdict: feasible on the current firmware, with one exception.** IMAP and SMTP over
implicit TLS (ports 993 and 465) fit the TLS client SOS already has, unchanged: every server
probed negotiated TLS 1.3 with X25519/P-256 from the host (§2; the board repeats the check in
phase 0). Mail is text, the card holds anything large, and
the editor and pager already exist. The exception is **Microsoft (Outlook.com / Microsoft
365)**: its servers turn password login off and need OAuth2, and its SMTP is on STARTTLS only.
That is a separate, larger piece of work (§5). The user's decision: Microsoft is out (D1).
iCloud's SMTP is on STARTTLS only as well, which wasn't seen at first (§10).

## 1. What SOS already has

| Need | Existing piece | Fit |
|---|---|---|
| TLS connection | `tls/tls.c`: non-blocking TLS 1.3, SNI, host-name check, `tls_read`/`tls_write` | Direct: IMAP/SMTP on 993/465 is TLS from the first byte, like HTTPS |
| Trusted roots | 2 built-in roots + `/certs/roots.pem`, `tls roots add <host>:<port>` | Works for any port; most providers need one root added once (§2) |
| Connection slots, heap gate | `tls_admit.c`: 2 user connections, 64 KB free heap per handshake | Mail uses `TLS_USER` slots like `fetch` |
| Incremental, fuzzed parser pattern | `net/http_msg.c` + `fuzz_http` | Template for IMAP response and MIME parsers |
| Compose | `edit/` full-screen editor | Edit a draft file on the card |
| Read | pager (`edit_view`, `more`, search) | Show a decoded message |
| Untrusted text on the terminal | `termtext_filter()` / the terminal sink at `term_out()` (#267); the pager's `screen.c` applies the same rules per cell (`termtext_hidden()`) | Mail bodies and headers are attacker-controlled: shell output and the pager both neutralise control characters |
| Store on the card | FatFs, `files_write_allowed()`, once-a-second sync, encrypted cards | Mailbox cache, drafts, attachments |
| Base64, SHA-256, random | wolfCrypt (`NO_CODING` is off), `core/random.c` | AUTH PLAIN, MIME base64, Message-ID |
| Local time for `Date:` | `time/`: RTC, NTS, time zones (#240) | `Date:` header with the right offset |
| Secrets | sealed config, console-only changes (#64) | Account password, like the Wi-Fi password |
| Lua | `sos.http` over a core-0 mailbox | `sos.mail`: list a folder, move messages ([lua.md](../lua.md#mail)) |

## 2. Provider probe (host, 2026-11-29)

From the host, `openssl s_client -tls1_3 -groups X25519:P-256` (the board's key groups) to 13
servers: `imap.gmail.com:993`, `smtp.gmail.com:465`, `outlook.office365.com:993`,
`smtp.office365.com:587` (STARTTLS), `imap.fastmail.com:993`, `smtp.fastmail.com:465`,
`imap.mail.me.com:993`, `smtp.mail.me.com:587` (STARTTLS), `imap.mail.yahoo.com:993`,
`smtp.mail.yahoo.com:465`, `imap.zoho.com:993`, `imap.gmx.com:993`, `posteo.de:993`. Then, on
some, `CAPABILITY` (IMAP) or `EHLO` (SMTP) to list login methods; the table says which.

| Provider | IMAP 993 | SMTP | Root the chain ends at | Password login (app password) |
|---|---|---|---|---|
| Gmail | TLS 1.3, X25519 | 465, TLS 1.3 | GlobalSign Root CA | yes: `AUTH=PLAIN` (needs 2-step verification + app password) |
| Fastmail | TLS 1.3, X25519 | 465, TLS 1.3 | ISRG Root X1 (**built in**) | yes |
| iCloud | TLS 1.3, X25519 | 587 only (STARTTLS; `AUTH PLAIN` listed). 465 took a handshake that day, but no longer answers (§10.1) | USERTrust RSA | yes: app-specific password |
| Yahoo | TLS 1.3, X25519 | 465, TLS 1.3 | DigiCert Global Root G2 | yes: app password |
| Zoho, GMX, Posteo | TLS 1.3, X25519 | not probed | DigiCert G2 / USERTrust | not checked (TLS handshake only) |
| **Microsoft 365 / Outlook.com** | TLS 1.3, P-256 | **587 only (STARTTLS)**; 465 doesn't answer | DigiCert Global Root G2 | **no**: `LOGINDISABLED`, only `AUTH=XOAUTH2` |

So:
- **The TLS 1.3-only rule (`WOLFSSL_NO_TLS12`) isn't a blocker** as far as a host can tell:
  every server probed negotiated TLS 1.3 with X25519 or P-256 and AES-GCM, which the board
  offers. (The rule went on 2026-12-16: mail falls back to TLS 1.2 with a server that has no
  1.3, like every connection but NTS; [docs/tls.md](../tls.md#tls-versions).) Password login was confirmed for Gmail, Fastmail, iCloud and Yahoo only.
- **Roots:** only Fastmail chains to a built-in root. For the others the person runs
  `tls roots add <host>:993` once on the console: the existing workflow, nothing new to
  build. But AIA found the root for only about half of sites in #304; where it doesn't, the
  command needs the root's `<root-url>` too. (Each provider's IMAP and SMTP hosts end at the
  same root.)
- **Self-hosted servers** (Dovecot, Postfix) do whatever they're set up to do; TLS 1.3 is the
  default in current builds.
- **What a host probe can't show**, each a phase 0 check from the board (§7):
  - whether the board's wolfSSL accepts each chain: signature algorithms, key types and sizes
    (RSA-4096, P-384), chain length;
  - whether `tls roots add <host>:993` finds each root by AIA or needs `<root-url>`;
  - handshake time against each server's patience, and heap peak.

## 3. Protocols, sized for the board

### 3.1 IMAP (reading)

IMAP4rev1 (RFC 3501), the subset a single-user client needs. Everything below is in rev1 and
in every server probed; IMAP4rev2 (RFC 9051) isn't needed.

| Command | Used for |
|---|---|
| `AUTHENTICATE PLAIN` (with `SASL-IR` when offered) | login with an app password; a server without `AUTH=PLAIN` is refused (see the limits in §6) |
| `LIST "" "*"` (+ `SPECIAL-USE` when offered) | folders; finding Sent/Drafts/Trash |
| `SELECT` / `EXAMINE`, `STATUS` | open a folder, count unread |
| `UID SEARCH` | unread, since a date, from someone |
| `UID FETCH (FLAGS ENVELOPE BODYSTRUCTURE RFC822.SIZE)` | the message list, without bodies |
| `UID FETCH BODY.PEEK[n]` / `<partial>` | one part (the text/plain part), streamed |
| `UID STORE +FLAGS (\Seen \Deleted)`, `UID MOVE` or `COPY` + `EXPUNGE` | mark, delete, move |
| `APPEND` | keep a copy of sent mail in Sent |
| `IDLE` | not used: new mail only when asked (§8 D5) |

**Parser.** IMAP responses are line-based with *literals* (`{1234}\r\n` then 1234 raw bytes)
nested inside parenthesised lists. That's the one hard part. Build it like `http_msg.c`:
incremental (any split of the input gives the same result), bounded (fixed caps on nesting
depth, line length and literal size, the literal itself streamed rather than buffered), pure C,
host-tested and fuzzed. ENVELOPE and BODYSTRUCTURE are the deepest structures; with caps on
depth and part count they parse into a fixed-size struct.

### 3.2 SMTP (sending)

Submission over implicit TLS on 465 (RFC 8314 prefers it to STARTTLS): `EHLO`,
`AUTH PLAIN`, `MAIL FROM`, `RCPT TO` (one per recipient), `DATA` with dot-stuffing, `QUIT`.
About as small as protocols get. Pipelining and 8BITMIME aren't needed. Send UTF-8 bodies as
quoted-printable so any server takes them.

**STARTTLS** (587) would need `tls.c` to begin the handshake on a TCP connection that has
already carried a few lines in the clear (how: §10.2).
This section first said that only Microsoft needs it. iCloud does too: it takes mail only on 587
(§10, the study of 2026-12-24).

### 3.3 MIME (both directions)

- **Reading:** pick the `text/plain` part from BODYSTRUCTURE and fetch only that. Decode
  base64 and quoted-printable while streaming. Charsets: UTF-8 and US-ASCII as they are,
  ISO-8859-1 and Windows-1252 by table, anything else shown raw with a note. Decode RFC 2047
  encoded words in headers (`=?UTF-8?B?...?=`). For HTML-only mail, crudely strip tags and
  decode entities, labelled as such; no renderer.
- **Attachments:** list them (name, type, size from BODYSTRUCTURE); `save` streams one part to
  the card through the base64 decoder and `files_write_allowed()`. Never opened or run.
- **Writing:** plain text, UTF-8, `Content-Transfer-Encoding: quoted-printable`. Headers
  `From`, `To`, `Cc`, `Subject` (RFC 2047 encoded when not ASCII), `Date`, `Message-ID`
  (random + host name), `MIME-Version`. Attachments outgoing (multipart/mixed, base64 from a
  card file) come later; they're small to add.

## 4. Resources

| Resource | Estimate | Basis |
|---|---|---|
| Heap, while connected | 64 KB free needed to start a handshake; less once connected (11.7 KB receive ring, 8 segments as on every connection but fetch's + wolfSSL session + ~8 KB client state) | `tls_admit.h`, `http.c` (~6 KB per request) |
| Heap, idle | 0: connect for each `sync`/`send`, close after | |
| Message bodies in RAM | none beyond a few KB of buffers: bodies stream to the pager's buffer (capped, like `more`'s 32 KB) or to the card | |
| Static RAM | under 1 KB | |
| Flash | ~40-60 KB (IMAP + parser ~25, SMTP ~5, MIME + charsets ~10, commands/UI ~10) | comparable subsystems; 4 MB flash, size isn't pressing (build-features.md) |
| Main loop | non-blocking state machine, like `http.c`; long fetches are shell jobs with Ctrl-C | the 8 s watchdog |
| Connection slots | IMAP + SMTP at once take both user slots, so `fetch`/`http` are refused meanwhile | `TLS_MAX_USER_CONNS 2` |
| Big-job slot | only `mail send` takes the one big-job slot (`files/bigjob.h`). `mail sync` runs for minutes and would hold up `fetch` and `tar`, so it checks its memory instead (email-sync.md §3) | `bigjob_try_begin()` |

Main risk: holding an IMAP connection open (for `IDLE`, or a long reading session) keeps one
slot and its heap all the time, while SSH sessions, Lua and the editor also need heap. The
design connects per command and keeps no connection open (§8 D5).

Phase 0 measures the real heap figures.

### 4.1 Measured baseline (F030, 2026-12-01)

The heap while the mail commands run, measured on dev-1 for the audit's question F030 (is the
64 KB handshake reserve enough?). The user's decision: no change, the reserve stays, and these
numbers are the baseline to compare later changes with.

Setup: image c1222aa1 (PR #599, on main 1d1a8e1), a fresh boot (the peaks count from it), three
SSH sessions open, and a `fetch https://letsencrypt.org/` started just before each command.
`mem` was sampled from another session about 3 s into each command. The heap is 349,896 bytes.

| Moment | Heap in use | Heap peak so far |
|---|---|---|
| 3 SSH sessions, idle | 164,136 | 181,960 |
| `mail list`, with the fetch | 164,136 (it ended before the sample) | 255,688 |
| `mail read`, pager open, with the fetch | 178,888 | 255,688 |
| `mail reply`, editor open on the draft, with the fetch | 211,768 (~138 KB left) | 255,688 |

Per feature: `ssh/tls` 144,844 bytes in use (peak 182,728); `editor` 14,744 with the pager and
47,624 with the reply draft open; `mail` peak 59,648 (during `mail sync`, before these
commands). The 255,688 peak (73% of the heap) is the fetch's TLS handshake overlapping
`mail list` with three sessions open.

Caveat: three SSH sessions alone hold about 145 KB (`ssh/tls`), so most of the heap in use
above is the sessions, not mail. With fewer sessions the same commands leave far more room.

To repeat it: `SOS_CONSOLE_PASSWORD=... tools/board/mail-test.py --who <name> --heap` (on a
fresh boot, with the test account file; read-only on the mail, and `mail reply`'s draft is
removed). It prints the same table.

## 5. Microsoft: OAuth2

Outlook.com and Microsoft 365 accept only OAuth2 (`XOAUTH2`) on IMAP and SMTP. On the board
that means:

1. An app registration in Microsoft Entra ID (a client ID; the person or the project owns it).
2. The OAuth 2.0 **device authorization flow** (RFC 8628): the board shows a code and a URL,
   the person approves on a phone, and the board polls the token endpoint over HTTPS
   (`http.c`, JSON parsing). Microsoft's identity platform supports this flow for the
   `IMAP.AccessAsUser.All` and `SMTP.Send` scopes (to verify in phase 0).
3. Store a refresh token (sealed, like a password); get a fresh access token (~1 h) before each
   session.
4. STARTTLS for SMTP (§3.2).

Roughly as much work again as the rest. **Gmail doesn't need it:** app passwords work (§2).
Google's device flow doesn't allow the Gmail scope anyway, so OAuth for Gmail would need a
redirect through a browser on another machine.

## 6. Security

- **Untrusted input everywhere.** Server responses, headers, bodies, folder names and
  attachment names are attacker-controlled (anyone can send mail). Parsers are bounded, pure
  C, fuzzed.
- **The terminal:** shell output of mail text goes through `termtext_filter()` (`term_out()`);
  the pager doesn't pass through `term_out()`, but `screen.c` draws each cell under the same
  rules (`termtext_hidden()`, C0/C1/DEL/invalid UTF-8 not drawn as such). Phase 2 adds a test
  that a message with escape sequences reaches neither path raw.
- **SMTP and header injection:** every header value and envelope address that comes from a
  draft is refused if it holds CR, LF or NUL (`To: a@b\r\nBcc: ...`,
  `RCPT TO:<a>\r\nRCPT ...`). Header folding is done by the encoder, never taken from the
  draft. Dot-stuffing on `DATA`.
- **IMAP command injection:** user-supplied strings (folder names, search terms) go out as
  quoted strings with `\` and `"` escaped, or as literals when they hold anything else (8-bit,
  CR/LF), never spliced in raw. The command builder is pure C and fuzzed with the parser.
- **Hostile names onto the card:** folder names (after modified UTF-7 decoding) become
  directories, and attachment names (after RFC 2047/2231 decoding) become files. Both go
  through `path_name_check()` and an escape to one path component, so a folder called `..`,
  `certs` or `a/../../x` can't leave `/mail/<account>`. Saving goes through
  `files_write_allowed()` and doesn't overwrite without `-f` (the house rule).
- **Size:** each message has a cap (§9.2), one sync has a cap on total bytes, and a full card
  is a clean stop: the message in `tmp/` is removed, the `.state` file isn't advanced past
  what was stored, and the next sync carries on.
- **TLS required, no fallback.** Implicit TLS only; no plain IMAP/SMTP and no "accept any
  certificate" switch. If STARTTLS is ever added, any failure to upgrade is a hard failure (no
  STARTTLS-stripping).
- **Credentials:** app password stored as §9.3 decides, set on the console only (like
  `wifi_password`), never shown again, never in the log. AUTH happens only
  after the certificate and host name check.
- **Mail on the card:** the Maildir copies and drafts are as private as the card. An encrypted
  card covers that; on a plain card, anyone holding the card can read the mail. `mail add`
  should warn on a plain card.
- **Who may use it:** any shell, SSH included (D2); setting up accounts and passwords is
  console-only.
- **Limits:** host names (IMAP and SMTP) are at most 63 bytes (`MAIL_HOST_MAX`,
  `src/mail/account.h`). IMAP logs in with `AUTHENTICATE PLAIN` only (a server without
  `AUTH=PLAIN`, or with `LOGINDISABLED`, is refused); SMTP with `AUTH PLAIN` or, failing that,
  `AUTH LOGIN`.
- **Sending is outward-facing:** `send` shows the envelope (from, to, subject, size) and asks
  for `yes`, like `tls roots add`.

## 7. Phases (if it goes ahead)

0. **Spike (dev-1 slots):** throw-away code, two parts.
   - A test-only `imap` command that connects, logs in, `LIST`s and fetches one ENVELOPE.
     Records TLS handshake time, heap peak and free heap with an SSH session open. Run against
     each provider in §2, with `tls roots add <host>:993` for each (AIA or `<root-url>`),
     to check that the board's wolfSSL accepts the chain. Login needs a real account (D6).
   - A FatFs test: create, then rename (a flag change), about 5000 message-sized files in one
     directory, on FAT32 and on exFAT; time each, and a full listing. The answer may be
     "recommend exFAT" or a first-sync limit (§9.2). (Measured in #342, results in #357;
     since [exfat-only.md](exfat-only.md) SOS mounts exFAT only.)
1. **IMAP parser** (pure C, host tests, fuzz target), in two parts (#374): **1a** the lexer,
   status/continuation/CAPABILITY/EXISTS/LIST/SEARCH/STATUS responses, the command builder and
   modified UTF-7 (src/mail/, #375, merged); **1b** FETCH: FLAGS, UID, ENVELOPE, BODYSTRUCTURE
   (leaf parts reported one by one), and body sections streamed to the caller.
2. **IMAP client + Maildir sync** (state machine over `tls_conn_t`; §9), accounts (`mail add`
   on the console; §9.3), `mail sync`, `mail list [folder]`, `mail read <n>` (pager),
   `mail folders`, `mail delete|move <n>`.
3. **MIME decoding:** QP, base64, charsets, RFC 2047, HTML stripping, `mail save <n> <part>`.
4. **SMTP + compose:** `mail compose` / `mail reply <n>` (editor on a draft with headers at
   the top), `mail send <draft>` with confirmation, `APPEND` to Sent.
5. **Later:** a periodic check (D5), outgoing attachments.

Each phase is a PR with Reviewer's review and a dev-1 board run, as usual. Phase 0 answers
the remaining unknowns before anything is designed in detail.

## 8. Decisions (the user's, 2026-11-29)

- **D1 Providers: no Microsoft.** App-password providers only (Gmail, Fastmail, iCloud,
  Yahoo, Zoho, GMX, Posteo, self-hosted). §5 (OAuth2) and STARTTLS (§3.2) are out of scope.
  STARTTLS is open again since 2026-12-24 (§10); OAuth2 is not.
- **D2 Access: usable from SSH.** Reading, composing and sending work from any shell. Account
  setup (server, user, app password) stays console-only, like every other config change, since
  it stores a secret. `send` asks for `yes` in every shell.
- **D3 Storage: copies on the card, in a standard format, preferably Maildir.** See §9.
- **D4 Accounts: several.** See §9.3.
- **D5 New mail: only when asked** (`mail list`, `mail sync`). A periodic check may come later
  as its own feature; no `IDLE`, no connection kept open.
- **D6 Test account (open):** phase 0 needs a real account and app password on dev-1. Whose
  account, and how the password gets onto the board (on the console only; never in the repo or
  a local file) is the user's decision.

## 9. Maildir on the card

Each folder is a Maildir: `tmp/`, `new/`, `cur/`, one file per message, the raw RFC 5322 bytes
as the server sent them. Messages are written to `tmp/` and renamed into place (FatFs
`f_rename`, the same pattern as `fetch`'s `.part`), so a reset never leaves half a message in
`cur/`.

### 9.1 The FAT problem: `:` in file names

Maildir names end in `:2,<flags>` (e.g. `1764400000.M12P0.sos:2,RS`), and `:` isn't allowed in
FAT or exFAT file names. So the card needs another separator. Proposal: **`;`**, the
alternative NeoMutt's documentation recommends (`...sos;2,RS`).

Which readers on a computer can use the card as it is:

| Reader | `;` separator |
|---|---|
| NeoMutt | yes: `set maildir_field_delimiter = ";"` ([docs](https://docs.neomutt.org/reference/config/maildir.html)) |
| Python `mailbox.Maildir` | yes: its `colon` attribute |
| Dovecot | no setting for it found in its documentation: not as is |
| mblaze, mbsync, others | not checked |

For the others, a small host-side script can copy the card's Maildir and rename `;2,` to `:2,`.
That's the one departure from the standard; it's forced by the file system.

**Since the card is ext4 (#1230) this section is history.** ext4 allows `:` (ext4.md, decision
25), so the names are Maildir's own: `<uid>.<uidvalidity>.sos:2,<flags>`, the flags current
(a flag change renames the file; email-sync.md §4, §6a, P2). A Maildir reader on a computer
that mounts the card needs no setting for the separator. Folder names escape only `%`, `.`,
`/` and controls. Mail stored with `;2,` names isn't converted: it is removed and fetched again
(`man mail`, "Updating").

### 9.2 Layout and sync

Maildir++, the layout Dovecot uses by default and mbsync and NeoMutt read: the account's
directory is INBOX, and each other folder is a subdirectory named `.` + the folder name, with
`.` as the hierarchy separator (`Archive/2025` → `.Archive.2025`).

```
/mail/<account>/            Maildir++ root = INBOX (§9.3)
    {tmp,new,cur}/          INBOX
    .Sent/{tmp,new,cur}/
    .Archive.2025/...       folder names after modified UTF-7 decoding; "." in a name and
                            characters FAT refuses are escaped; path_name_check() (§6)
                            (since #1230 only "%", ".", "/" and controls: §9.1)
/mail/<account>.sos/        SOS's own files, outside the Maildir++ tree
    account                 server, user, From address (no secret)
    <folder>.state          UIDVALIDITY, the highest UID seen, UID -> file name map
```

Readers: NeoMutt opens each directory as a mailbox (`mailboxes` per folder); Dovecot (if the
separator problem were solved) uses its default `maildir:` location.

- **Names carry the IMAP UID** (`<time>.U<uid>.sos;2,<flags>`; as built
  `<uid>.<uidvalidity>.sos:2,<flags>`), so a sync matches local files
  to server messages without opening them. If `UIDVALIDITY` changes, the folder is
  re-downloaded.
- **`mail sync [folder]`** (a shell job, Ctrl-C safe): fetch messages with UIDs
  above the last one seen, update flags for the rest (`UID FETCH 1:* (FLAGS)`, or `CONDSTORE`
  where offered), remove local files for messages expunged on the server. Local flag changes
  and deletes are sent first.
- **Size caps:** per message (setting, default e.g. 1 MB): larger messages are stored as
  headers and text part only, with the attachment parts fetched by `mail save` on demand. Per
  sync: a cap on total bytes (§6).
- **Reading is offline:** `mail list` and `mail read` work from the card; only `sync`, `send`
  and changes on the server need the network.
- **Drafts** are files in `.Drafts/` (also a Maildir), edited with the editor.

**FatFs cost, the main storage risk:**
- On FAT32, each long file name needs a generated 8.3 short name. FatFs finds a free one by
  scanning the directory (`~1`, `~2`, ...; after a few tries a hash-based name). So every create
  and every rename pays a full directory scan, and flag changes are renames. With thousands of
  files in `cur/` that adds up.
- exFAT has no short names, so it pays only the lookup scan.
- The `.state` file avoids listing the directory during a sync.

Phase 0 measures create and rename of about 5000 messages in one directory on both (§7). The
answer may be to recommend exFAT for mail, or a limit on the first sync (only the last N
messages, or the last N days). Since [exfat-only.md](exfat-only.md) SOS mounts exFAT only, so
only the lookup scan is left (#357).

### 9.3 Several accounts

- Each account has a short name (`mail add work`), its own directory and its own TLS
  connection (one at a time).
- **Secrets**, to decide in the design after phase 0. An option must work on every kind of
  board:
  - The board's root secret comes from OTP, else (open board) from a flash record made at
    first boot; a console-only board without an OTP secret has none (`core/rootsource.h`).
    The config record is always sealed (AES-256-GCM, `seal.c`, key from the key provider):
    an open board seals a plain record it finds at once, and a console-only board refuses
    plain records (`core/settings.c`). So every board that has a configuration (and so Wi-Fi)
    has a root secret and a sealing key, and both options below work on all of them.
  - **In the config record:** the same protection as the Wi-Fi password, with no new
    mechanism. The record is fixed-size (2184 B), so a cap of 4 accounts × ~128 B grows it by
    about 0.5 KB. That makes the record unreadable to older firmware. There's no
    backward-compatibility rule now, but it's the #85-style downgrade hazard: merge main before
    flashing, back up the config sectors.
  - **A card file per account, sealed** with a new key-provider purpose: leaves the config
    record alone, but keys are derived only at boot, before `keyprov_lock()`
    (`core/keyprov.h`), so the mail key would be derived then and held in RAM. And it adds a
    second place secrets live, with its own rules (console-only writes, approval like
    `/certs/roots.pem`?).
  - Leaning: the config record.
- `mail` commands take `-a <account>`; the first account added is the default.

## 10. STARTTLS: study (2026-12-24)

Status: approved 2026-12-24, both steps (§10.7). Both are written; the board runs of step 2 passed the same day, but not yet one against another provider than Gmail.

**In short:** worth doing for sending (SMTP, port 587), not for reading (IMAP, port 143). The
reason is iCloud, which D1 lists as supported: its server takes mail only on 587, so an iCloud
account can't send from SOS, and `mail add`, which checks both logins before it saves, can't
even add one for reading. It doesn't bring Microsoft in. About two PRs.

### 10.1 Who gains

Probed from the host on 2026-12-24, no login: 26 mail services, each on 465, 587, 993 and 143.

| Port | Answered | Didn't |
|---|---|---|
| 465 (SMTP, TLS from the start) | 23 | **iCloud**, Microsoft 365, Outlook.com |
| 587 (SMTP, STARTTLS) | 25 | Mailfence (has 465) |
| 993 (IMAP, TLS from the start) | 26 | none |
| 143 (IMAP, STARTTLS) | 16 | 10, all of which have 993 |

- **iCloud** gains: Apple's [settings page](https://support.apple.com/en-us/102525) lists 587 and
  no other port, and offers app-specific passwords. After the upgrade the server lists
  `AUTH PLAIN`.
- **Self-hosted servers** may gain: many have only 587 set up. Not measured; the workaround today
  is to turn on 465 on the server.
- **Microsoft doesn't gain.** Its IMAP still refuses passwords (`LOGINDISABLED`, only
  `XOAUTH2`), and it is [ending password login for SMTP](https://techcommunity.microsoft.com/blog/exchange/updated-exchange-online-smtp-auth-basic-authentication-deprecation-timeline/4489835)
  as well: off by default around the turn of the year. It needs OAuth2 (§5), which D1 keeps out.
  STARTTLS would be one of the four parts of that work.
- **Everyone else** should stay on 465. RFC 8314 prefers it, and says a correct STARTTLS client
  is as secure. The difference is in how much can go wrong (§10.4).

**IMAP on 143: no.** Every service probed has 993, and 143 has a trap of its own: a server may
greet with `PREAUTH`, after which STARTTLS isn't allowed.

### 10.2 The design: no password until TLS is up

The usual STARTTLS bugs come from one client that speaks first in the clear and then over TLS, and
carries something across. So they are two separate things here:

1. **`tls.c` gets a new state, `TLS_CLEAR`,** between `TLS_CONNECTING` and `TLS_HANDSHAKE`, for a
   connection opened with a new option in `tls_opts_t`. It is a TLS connection from the start (not
   `tls_open_plain()` upgraded later): the memory check, the clock check, the refusal of IP
   addresses and the loading of the roots all happen before the connect, as today. `tls_read()` and
   `tls_write()` work only in `TLS_READY`, so no caller can use the connection in the clear by
   mistake. Three new calls work in `TLS_CLEAR` and nowhere else: one reads, one writes, and
   `tls_start_tls()` refuses if anything is left in the receive buffer (looked at under the lwIP
   lock), else begins the handshake. The state counts as opening (`still_opening()`), so the
   handshake's memory stays reserved and the 20 s limit fires on time, and it gets its own text
   for that limit (the table in `tls_poll()` is indexed by state).
2. **A small module, `src/mail/starttls.c`,** runs in that state and holds the whole conversation in
   the clear: wait for `220`, send `EHLO [127.0.0.1]`, look for `STARTTLS`, send `STARTTLS`, wait
   for `220`. Pure C over two callbacks, using the existing reply parser (`smtp_reply.c`). It never
   gets the account, so it has no password, user name or address to leak. The two places that
   wait for the SMTP connection (`smtp_phase()` in `mail_cmd.c`, and `mail_send.c`) step it while
   the state is `TLS_CLEAR`, through one shared function.
3. **`smtp.c` starts only once TLS is ready,** as today, and with it the unsealing of the password.
   One change: after an upgrade the server doesn't greet again, so it starts by sending `EHLO`.
   It starts from zero, so nothing the server said in the clear is known to it.

### 10.3 What changes, and what it costs

| Part | Change |
|---|---|
| `tls.c`, `tls.h` | the option, the state, the three calls (`plain_read()` and `plain_write()` do the work already), the error texts |
| `mail_cmd.c`, `mail_send.c` | step the clear part before the login |
| `src/mail/starttls.c` | new, about 150 lines |
| `smtp.c` | start at `EHLO` when the greeting has been had |
| Account file | a new line `smtp_tls=starttls`, bound to the sealed password like the port. The file's version goes to 4 only for these accounts; a version 3 file stays valid and means TLS from the start, so nobody adds an account again |
| `mail add` | one more question after the SMTP port: `SMTP security, tls or starttls [tls]:`. For port 587 the default shown is `starttls`; the answer is saved, never worked out later |
| `mail accounts`, `mail add`'s and `mail send`'s login | show and use the setting. `mail send` also compares it when it checks that the account hasn't changed since the question |
| IMAP code | none |
| Provisioning | none: mail accounts aren't in the provisioning file |
| `tls roots add` | none, but it speaks TLS from the start, so it can't fetch the root of a server on 587. The message after an untrusted root must not suggest it with that port. It doesn't name the IMAP server either: `mail add` has logged in there by then, so that root is trusted already (for iCloud both servers end at the same one). It names `tls roots approve`, with the root added to the file on the card |
| Documents | `man mail` (the new question, iCloud's settings), `man tls`, `README.md` (lists STARTTLS as not offered), `src/mail/README.md`, the port question's error text |

Estimates, not measured: about 400 lines with the settings, 2-3 KB of flash, no static RAM. Heap:
about 1 KB for the clear part (the reply parser's 512-byte line is most of it), freed before the
handshake starts. The peak is therefore the same as on 465, on the Pico 2 W too.

Time: two or three more round trips. From the host, the clear part took 0.1-0.7 s at nine services
(iCloud 0.2 s, three tries each). It counts toward the 20 s the connection has for DNS, connect
and handshake, so a server that stalls or sends a byte at a time in the clear is cut off by the
limit that exists.

### 10.4 Security rules

Each one is a test (§10.5).

1. **No fallback.** No `STARTTLS` in the answer, or any reply but `220` to it: the connection is
   closed and the error says so. There is no "try TLS if available" setting and no switch that
   allows a login without TLS.
2. **Nothing of the user's in the clear.** `EHLO` sends the fixed literal. On 465 a server that
   refuses the literal gets a second `EHLO` with the From address's domain; in the clear there is
   no second try, so such a server isn't supported on 587 and the error gives the server's answer. (The nine
   services timed in §10.3 took the literal; the others weren't asked with it.)
3. **What the server sent early is refused.** After the `220` to `STARTTLS` a correct server sends
   nothing until our first TLS message. Any byte left over, in the module's buffer or in the
   connection's receive buffer, ends the connection. Bytes that come a moment later go into the TLS
   handshake and fail it. Known mail programs kept such bytes and later took them for
   the encrypted server's words (for instance CVE-2020-15953 and CVE-2020-14928).
4. **Everything is asked again.** The login methods and the size limit come from the `EHLO` after
   TLS only (RFC 3207 §4.2 demands it).
5. **The certificate and host name** are checked as on 465, by the same code.
6. **The setting can't be changed in the file.** It is bound to the sealed password: with the line
   edited or removed, the password doesn't open.

What stays: someone on the network path can still *prevent* sending by removing `STARTTLS` from the
answer. That gives an error, as blocking the port would.

### 10.5 Testing

- **Unit tests** for `starttls.c` with a scripted server, and for `smtp.c` with the one the SMTP tests
  have (`tests/smtp_fake_server.c`): `STARTTLS` missing; refused with 454, 500 and 502; extra bytes
  behind the `220`, in the same packet and in the next; a reply cut at every byte; a line without
  an end; a stall in each state. After each failure: no byte of the user name or password was
  written.
- **A real TLS server on the host** for `tls.c`'s part: `tests/test_tls_conn.c` runs `tls.c` itself,
  with the firmware's wolfSSL, over a TCP connection made up in the test, against OpenSSL.
- **Fuzzing:** a new fuzzer for the clear conversation; `fuzz_smtp_session` also starts at `EHLO`;
  `fuzz_mail_account` gets the new line.
- **Board runs, both boards:** `smtp.gmail.com:587` with the test account that exists: the same
  password as on 465. The relay built for the slow-server tests can remove `STARTTLS`, add bytes
  and stall, against a real board.
- **iCloud itself** can only be tried with someone's iCloud account and an app-specific password.
  Without one, the PR says it wasn't tried.

### 10.6 Steps

1. `tls.c`'s state, `starttls.c`, `smtp.c`'s start, the tests and the fuzzer. Nothing uses it yet.
2. The account setting, `mail add`, the manual, the board runs. `src/mail/smtp_conn.c` is the one
   shared function of §10.2.

Independent of these, and small: `mail add` could offer to save an account whose SMTP login fails
for reading only. Not proposed here; with step 2 iCloud no longer needs it.

### 10.7 Decided

The user agreed with the recommendations on 2026-12-24: yes to 1, no to 2. For the board runs there
is a private server with STARTTLS besides Gmail; 3 is open.

1. Build STARTTLS for SMTP as above? Recommended: yes, both steps. The alternative is to take
   iCloud out of D1 and the manual.
2. IMAP on 143? Recommended: no.
3. Is there an iCloud account for one test send?
