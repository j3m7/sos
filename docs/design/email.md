# Email on the board: feasibility study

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
| Lua | `sos.http` over a core-0 mailbox | `sos.mail` later, same pattern |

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
| iCloud | TLS 1.3, X25519 | 587 (`AUTH PLAIN` listed); 465 handshake only | USERTrust RSA | yes: app-specific password |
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

**STARTTLS** (587) would need `tls.c` to start a connection plain and then begin the
handshake on the same TCP connection: a new `tls_upgrade()` on top of `tls_open_plain()`.
Only Microsoft needs it among the servers probed (iCloud has 465 too). Keep it out unless
Microsoft is in (§5).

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
| Big-job slot | `mail sync`, `send` and `save` take the one big-job slot (`files/bigjob.h`), so a sync and a `fetch` or `tar` don't starve the heap together; the API gains an owner in #320 phase 1 | `bigjob_try_begin()` |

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
5. **Later:** a periodic check (D5), `sos.mail` for Lua, outgoing attachments.

Each phase is a PR with Reviewer's review and a dev-1 board run, as usual. Phase 0 answers
the remaining unknowns before anything is designed in detail.

## 8. Decisions (the user's, 2026-11-29)

- **D1 Providers: no Microsoft.** App-password providers only (Gmail, Fastmail, iCloud,
  Yahoo, Zoho, GMX, Posteo, self-hosted). §5 (OAuth2) and STARTTLS (§3.2) are out of scope.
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
/mail/<account>.sos/        SOS's own files, outside the Maildir++ tree
    account                 server, user, From address (no secret)
    <folder>.state          UIDVALIDITY, the highest UID seen, UID -> file name map
```

Readers: NeoMutt opens each directory as a mailbox (`mailboxes` per folder); Dovecot (if the
separator problem were solved) uses its default `maildir:` location.

- **Names carry the IMAP UID** (`<time>.U<uid>.sos;2,<flags>`), so a sync matches local files
  to server messages without opening them. If `UIDVALIDITY` changes, the folder is
  re-downloaded.
- **`mail sync [folder]`** (a shell job, Ctrl-C safe, big-job slot): fetch messages with UIDs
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
