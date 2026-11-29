# Email on the board: feasibility study

Status (2026-11-29): feasibility only; nothing is built. The user made the five decisions in
§8 on 2026-11-29: no Microsoft, usable from SSH, copies on the card in Maildir, several
accounts, new mail only when asked. Goal: read, compose and send email from an SOS shell, with IMAP preferred and
TLS required.

**Verdict: feasible on the current firmware, with one exception.** IMAP and SMTP over
implicit TLS (ports 993 and 465) fit the TLS client SOS already has, unchanged. Every major
provider probed accepts its TLS profile (§2). Mail is text, the card holds anything large, and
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
| Untrusted text on the terminal | terminal sink, filtered at `term_out()` (#267) | Mail bodies and headers are attacker-controlled: must go through it |
| Store on the card | FatFs, `files_write_allowed()`, once-a-second sync, encrypted cards | Mailbox cache, drafts, attachments |
| Base64, SHA-256, random | wolfCrypt (`NO_CODING` is off), `core/random.c` | AUTH PLAIN, MIME base64, Message-ID |
| Local time for `Date:` | `time/`: RTC, NTS, time zones (#240) | `Date:` header with the right offset |
| Secrets | sealed config, console-only changes (#64) | Account password, like the Wi-Fi password |
| Lua | `sos.http` over a core-0 mailbox | `sos.mail` later, same pattern |

## 2. Provider probe (host, 2026-11-29)

From the host, `openssl s_client -tls1_3 -groups X25519:P-256` (the board's key groups) to each
server, then `CAPABILITY` (IMAP) or `EHLO` (SMTP) to list login methods:

| Provider | IMAP 993 | SMTP | Root the chain ends at | Password login (app password) |
|---|---|---|---|---|
| Gmail | TLS 1.3, X25519 | 465, TLS 1.3 | GlobalSign Root CA | yes: `AUTH=PLAIN` (needs 2-step verification + app password) |
| Fastmail | TLS 1.3, X25519 | 465, TLS 1.3 | ISRG Root X1 (**built in**) | yes |
| iCloud | TLS 1.3, X25519 | 465 and 587 | USERTrust RSA | yes: app-specific password |
| Yahoo | TLS 1.3, X25519 | 465, TLS 1.3 | DigiCert Global Root G2 | yes: app password |
| Zoho, GMX, Posteo | TLS 1.3, X25519 | (not probed) | DigiCert G2 / USERTrust | yes (not checked per provider) |
| **Microsoft 365 / Outlook.com** | TLS 1.3, P-256 | **587 only (STARTTLS)**; 465 doesn't answer | DigiCert Global Root G2 | **no**: `LOGINDISABLED`, only `AUTH=XOAUTH2` |

So:
- **The TLS 1.3-only rule (`WOLFSSL_NO_TLS12`) isn't a blocker.** Every server probed
  negotiated TLS 1.3 with X25519 or P-256 and AES-GCM, which the board offers.
- **Roots:** only Fastmail works with the built-in roots. For the others the person runs
  `tls roots add imap.gmail.com:993` once on the console. That's the existing workflow; nothing
  new to build. (Each provider's IMAP and SMTP hosts end at the same root.)
- **Self-hosted servers** (Dovecot, Postfix) do whatever they're set up to do; TLS 1.3 is the
  default in current builds.
- These are host-side probes. Phase 0 (§7) repeats them from the board.

## 3. Protocols, sized for the board

### 3.1 IMAP (reading)

IMAP4rev1 (RFC 3501), the subset a single-user client needs. Everything below is in rev1 and
in every server probed; IMAP4rev2 (RFC 9051) isn't needed.

| Command | Used for |
|---|---|
| `AUTHENTICATE PLAIN` (with `SASL-IR`) / `LOGIN` | login with an app password |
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
| Heap, while connected | 64 KB free needed to start a handshake; less once connected (11.7 KB receive ring + wolfSSL session + ~8 KB client state) | `tls_admit.h`, `http.c` (~6 KB per request) |
| Heap, idle | 0: connect for each `sync`/`send`, close after | |
| Message bodies in RAM | none beyond a few KB of buffers: bodies stream to the pager's buffer (capped, like `more`'s 32 KB) or to the card | |
| Static RAM | under 1 KB | |
| Flash | ~40-60 KB (IMAP + parser ~25, SMTP ~5, MIME + charsets ~10, commands/UI ~10) | comparable subsystems; 4 MB flash, size isn't pressing (build-features.md) |
| Main loop | non-blocking state machine, like `http.c`; long fetches are shell jobs with Ctrl-C | the 8 s watchdog |
| Connection slots | IMAP + SMTP at once take both user slots, so `fetch`/`http` are refused meanwhile | `TLS_MAX_USER_CONNS 2` |

Main risk: holding an IMAP connection open (for `IDLE`, or a long reading session) keeps one
slot and its heap all the time, while SSH sessions, Lua and the editor also need heap. The
design connects per command and keeps no connection open (§8 D5).

Phase 0 measures the real heap figures.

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

- **Untrusted input everywhere.** Server responses, headers, bodies and attachment names are
  attacker-controlled (anyone can send mail). Parsers are bounded, pure C, fuzzed; terminal
  output goes through the `term_out()` filter so escape sequences in a message can't drive
  the terminal; attachment names go through `path_name_check()` before they become file
  names.
- **TLS required, no fallback.** Implicit TLS only; no plain IMAP/SMTP and no "accept any
  certificate" switch. If STARTTLS is ever added, any failure to upgrade is a hard failure (no
  STARTTLS-stripping).
- **Credentials:** app password in the sealed config, set on the console only (like
  `wifi_password`), never shown again, never written to the card or the log. AUTH happens only
  after the certificate and host name check.
- **Mail on the card:** the Maildir copies and drafts are as private as the card. An encrypted
  card covers that; on a plain card, anyone holding the card can read the mail. `mail add`
  should warn on a plain card.
- **Who may use it:** any shell, SSH included (D2); setting up accounts and passwords is
  console-only.
- **Sending is outward-facing:** `send` shows the envelope (from, to, subject, size) and asks
  for `yes`, like `tls roots add`.

## 7. Phases (if it goes ahead)

0. **Spike (one slot on dev-1):** a test-only `imap` command that connects to one provider,
   logs in, `LIST`s and fetches one ENVELOPE. Records TLS handshake time, heap peak and free
   heap with an SSH session open. Confirms the §2 probes from the board. Throw-away code.
1. **IMAP parser** (pure C, host tests, fuzz target): responses, literals, ENVELOPE,
   BODYSTRUCTURE.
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

## 9. Maildir on the card

Each folder is a Maildir: `tmp/`, `new/`, `cur/`, one file per message, the raw RFC 5322 bytes
as the server sent them. Messages are written to `tmp/` and renamed into place (FatFs
`f_rename`, the same pattern as `fetch`'s `.part`), so a reset never leaves half a message in
`cur/`. Other tools can read the card as it is: mutt/neomutt, Dovecot, `mblaze`, Python's
`mailbox`.

### 9.1 The FAT problem: `:` in file names

Maildir names end in `:2,<flags>` (e.g. `1764400000.M12P0.sos:2,RS`), and `:` isn't allowed in
FAT or exFAT file names. Maildir-on-Windows tools face the same problem, and the usual fix is a
different separator: Dovecot has `maildir_info_separator`, and `!` or `;` are common choices.
Proposal: **`!`** (`...sos!2,RS`). Readers on a computer need the same setting, e.g. mutt's
`maildir_field_delimiter = "!"` (neomutt 2023+) or Dovecot's setting. That's the one departure
from the standard; it's forced by the file system.

### 9.2 Layout and sync

```
/mail/<account>/            one directory per account (§9.3)
    account                 server, user, From address (no secret)
    INBOX/{tmp,new,cur}/
    Sent/{tmp,new,cur}/     folder names as the server lists them; "/" in a name becomes a
    ...                     subdirectory, other characters FAT refuses are escaped
    .sos/<folder>.state     UIDVALIDITY, the highest UID seen, UID -> file name map
```

- **Names carry the IMAP UID** (`<time>.U<uid>.sos!2,<flags>`), so a sync matches local files
  to server messages without opening them. If `UIDVALIDITY` changes, the folder is
  re-downloaded.
- **`mail sync [folder]`** (a shell job, Ctrl-C safe): fetch messages with UIDs above the last
  one seen, update flags for the rest (`UID FETCH 1:* (FLAGS)`, or `CONDSTORE` where offered),
  remove local files for messages expunged on the server. Local flag changes and deletes are
  sent first.
- **Size limit per message** (setting, default e.g. 1 MB): larger messages are stored as
  headers and text part only, with the attachment parts fetched by `mail save` on demand.
- **Reading is offline:** `mail list` and `mail read` work from the card; only `sync`, `send`
  and changes on the server need the network.
- **Drafts** are files in `Drafts/` (also a Maildir), edited with the editor.

Risks for phase 0 to measure: FatFs directory scans are linear, so a `cur/` with thousands of
files is slow to list and to search for a free short name. The `.state` index avoids scanning
for a sync. Inboxes with many messages may need a limit (only the last N, or the last N days)
on the first sync.

### 9.3 Several accounts

- Each account has a short name (`mail add work`), its own directory and its own TLS
  connection (one at a time).
- **Secrets:** app passwords go in the sealed config, not on the card. The config record is
  fixed-size (2184 B today), so storing several passwords there raises its size; a cap of 4
  accounts × ~128 B of password is about 0.5 KB. Alternative: one card file per account,
  encrypted with a key derived from the root secret (as the sealed config is), which leaves the
  config record alone. To decide in the design, after phase 0.
- `mail` commands take `-a <account>`; the first account added is the default.

