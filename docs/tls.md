# TLS: trusted roots and the HTTPS client

## Trusted root certificates

TLS (used by NTS and the HTTPS client) trusts the roots in one file on the card,
`/var/conf/tls/roots.pem`, and no others: the firmware brings none (since 2026-12-27, #1185). Until
root has approved a file, every HTTPS connection, every connection of a program and every time sync is refused; see
[A new board](#a-new-board-has-no-roots). The file is a PEM bundle (text between the certificates, as in system
CA files, is fine) or DER certificates, up to 64 KB and 32 certificates. The file is used only
while it's exactly the file approved by root.

Once the clock is set, a root that has expired (or isn't valid yet) is skipped and logged once,
and the other roots still work: ISRG Root X1 expires on 2035-06-04, the SSL.com root
time.cloudflare.com needs on 2041-02-12. `tls roots approve` names why a certificate can't be used (expired, not a CA...).

A build without a card (`SOS_CARRIER=none`) has nowhere to keep such a file. It alone has two
roots built in, `src/tls/tls_roots.c`: SSL.com Root Certification Authority ECC and ISRG Root X1.

### A new board has no roots

Either give it a file when you provision it: `just bundle-root-certs` makes one, `roots_file =
roots.pem` in the provisioning file approves it, and `just provision-all` also puts it on the card
([configuration.md](configuration.md)). Or by hand, as root, one root at a time:

```
timectl set 2026-12-28 02:30                 the time in UTC, whatever the board's zone
tls roots add time.cloudflare.com:4460       shows the root and asks
timectl sync
```

`tls roots add` needs the clock set, to check the certificates' dates; a clock kept by the RTC's
coin cell will do. Compare the root's fingerprint as described below before you type `yes`. The
clock set by hand is replaced by the first sync.

### Adding a site's root: `tls roots add`

A site that fails with "the server accepts neither TLS 1.3 nor TLS 1.2", "found no cipher
suite, group or signature in common with SOS" or "the server's TLS 1.2 lacks..." can't be
reached at all: no root helps ([TLS versions](#tls-versions) below, and `man tls`). When a
site fails with "no trusted root", run this as root (the console, or `ssh root@<host>`):

```
root@sos# tls roots add www.python.org
connecting to www.python.org:443
www.python.org sent 2 certificate(s):
  1. www.python.org, issued by GlobalSign Atlas R3 DV TLS CA 2025 Q4
  2. GlobalSign Atlas R3 DV TLS CA 2025 Q4, issued by GlobalSign
fetching GlobalSign from http://secure.globalsign.com/cacert/root-r3.crt
  got GlobalSign, issued by GlobalSign
checking that www.python.org verifies with GlobalSign

Root: GlobalSign
  RSA 2048, CA, self-signed, valid until 2029-03-18
  SHA-256 CB:B5:22:D7:B7:F1:27:AD:6A:01:13:86:5B:DF:1C:D4:10:2E:7D:07:59:AF:63:5A:7C:F4:72:0D:C9:63:C5:3B
  a second connection to www.python.org verified with it added to the trusted roots
  note: fetched over plain http; the signature checks above are what make that safe
Compare the fingerprint with a source you trust, for example on your computer:
  tools/root-lookup.sh CBB522D7B7F127AD6A0113865BDF1CD4102E7D0759AF635A7CF4720DC963C53B
Add it to /var/conf/tls/roots.pem and trust the file? Type 'yes':
```

- **How it finds the root:** from the highest certificate the server sends, it downloads each
  issuer's certificate from the URL inside the certificate (the AIA "CA Issuers" URL, usually
  plain http), up to 3, until a self-signed root. Each must have signed the one below it (dates
  and path length limits included), so a certificate changed on the way is refused. Then a
  second connection, with that root trusted for it alone, must verify the site fully.
- **You decide whether to trust it.** The board proves that this is the root the site chains
  to; anyone on the network path could have served a whole fake chain, so compare the
  fingerprint with a source of your own. `tools/root-lookup.sh <fingerprint>` on a computer
  looks it up in that computer's trusted roots (at least the first 16 hex digits; paste the
  whole one the board prints):
  ```
  $ tools/root-lookup.sh CBB522D7B7F127AD6A0113865BDF1CD4102E7D0759AF635A7CF4720DC963C53B
  GlobalSign  (/etc/ssl/certs/062cdee6.0, expires 2029-03-18)
  ```
  A root that the computer trusts for another purpose only is not found, and the tool says why (where p11-kit's
  `trust` is installed): `GlobalSign Root CA: trusted for email only, not server auth`. Don't add it; if
  `tls roots add` names another root for the server, look that one up.
- **Host names only:** `<host>` must be a DNS name. TLS to an IP address (here, or `https://`
  in `http`, `fetch` and Lua) is refused at once: an address can't be checked against a
  certificate's names. Plain `http://<address>` still works.
- **No URL in the certificate:** some sites (github.com, example.com) don't name their
  issuer's URL. The command stops and names the issuer: find that root's certificate (the CA
  publishes it) and give its URL, e.g.
  `tls roots add github.com http://crt.usertrust.com/USERTrustECCCertificationAuthority.crt`.
- **Cross-signed roots:** some servers send a root as issued by an older one. imap.gmail.com
  sends GTS Root R4 issued by GlobalSign Root CA, so the walk ends at GlobalSign Root CA. The
  command then says so and prints the command for the newer root, e.g.
  `tls roots add imap.gmail.com:993 http://i.pki.goog/r4.crt`: a `<root-url>` may name a root
  that issues a lower certificate the server sent, and the copy above it is ignored. TLS skips
  a certificate in a chain that it can't verify, as long as the server's own certificate
  verifies to a trusted root (design: [tls-roots-add.md §4.2.1](design/tls-roots-add.md)).
- **Rules:** root only; the clock must be set; port 4460 uses NTS-KE's ALPN. An existing
  `/var/conf/tls/roots.pem` must be approved: one that isn't, or has changed, is refused until you've
  reviewed it with `tls roots approve` or removed it. After `yes` the root is appended (with a
  `# <name>, added for <host> on <date>` line) and the new file approved. A missing file is
  made, with `/var/conf/tls` and the directories above it. Nothing is written before `yes`.
- Design: [docs/design/tls-roots-add.md](design/tls-roots-add.md).

### A starter bundle from your computer's roots

`just bundle-root-certs` (`tools/root-bundle.sh`) on a computer makes a `roots.pem` with the
roots of the largest public CAs (Let's Encrypt, Google, DigiCert, Sectigo, GlobalSign, Amazon,
GoDaddy, Microsoft, SSL.com: 24 certificates, about 33 KB), so that time sync and most public sites
work without a `tls roots add` each:

```
$ tools/root-bundle.sh
roots.pem: 24 certificate(s), 33306 bytes (the board takes up to 32 and 64 KB):
 1. SSL.com Root Certification Authority ECC: ECDSA 384, CA, valid until 2041-02-12
    SHA-256 34:17:BB:06:CC:60:07:DA:1B:96:1C:92:0B:8A:B4:CE:3F:AD:82:0E:4A:A3:0B:9A:CB:C4:A7:4E:BD:CE:BC:65
...
File SHA-256: 15:71:A0:3B:4B:28:5E:28:10:62:93:CD:24:14:B2:18:72:4C:9C:68:DA:87:E5:A2:F5:FA:3D:E2:97:EE:E1:B1
```

- **Where the certificates come from:** your computer's CA package (`/etc/ssl/certs`; Mozilla's
  list on Linux distributions), never the network and never the firmware. `-s` names another
  directory, or one PEM bundle such as curl's `cacert.pem`. Use a store of roots trusted for
  servers: some systems keep roots trusted only for email in other files.
- **Which ones:** those in `tools/root-bundle.list`, by SHA-256 fingerprint, in that order. A
  listed root your computer doesn't have (its CA package dropped it, or is older than the
  list) is skipped and named, as is one that has expired, isn't valid yet, or is of a kind the
  board's TLS refuses (not a CA, no certificate signing in its key usage, a key too small).
  The file is read back before it is written out: each certificate in it must be a listed one.
  For other roots, copy the list, add each one's fingerprint and name (`openssl x509 -in <file>
  -noout -fingerprint -sha256`), and pass the copy with `-l`. More than 32 certificates or
  64 KB is refused; the list leaves `tls roots add` about eight places.
- **Putting it on the board:** the three steps below. `tls roots approve` prints `File
  SHA-256:` before it asks: type `yes` only if it's the line the tool printed. That one
  comparison covers every certificate in the file.
- **Or approve it when you provision.** `roots_file = roots.pem` in `provision.conf` puts the
  file's SHA-256 in the board's configuration, so step 3 below goes: the board uses the file as
  soon as it is in place. The tool prints the same `File SHA-256:` line. It refuses a file the
  board couldn't read, but it doesn't list the certificates or say which ones TLS can't use:
  read what `tools/root-bundle.sh` printed, or run `root_bundle_check` (below). The board skips
  those it can't use, a certificate that isn't a CA among them.
- **A bundle made before 2026-12-27** lacks the two roots that were built in then, so a board with it
  loses time sync and Let's Encrypt sites when it gets newer firmware. Make a new one and put it on
  the board (`just provision-files <host> --replace-roots`, then `tls roots approve` as root), or run
  `tls roots add` for each.
- **It replaces the board's file.** `mv` takes the place of a `/var/conf/tls/roots.pem` that is
  there, and roots added there with `tls roots add` go with it, unless your list names them.
- The same computer, CA package and list give the same file and hash each time. After an
  update of the CA package, run it again to see whether a listed root has gone.
- **Checked against the board's TLS code.** The host tests (`just test -R root_bundle`) load
  what the tool writes from `tools/root-bundle.list` with the firmware's own parser, root check
  and wolfSSL build, and fail if a board would skip any of it. For a list of your own, the same
  check is `build-tests/root_bundle_check roots.pem` after a `just test`: a line per
  certificate, `usable` or `REFUSED` with the reason. It fails on any refused certificate,
  where `tls roots approve` marks one TLS can't use (an expired one, say) and offers the
  usable ones; only a certificate that isn't a CA makes the board refuse the whole file.

### A bundle made elsewhere

1. Upload it with SFTP: `mkdir incoming` (once; a new card has no `/incoming`), then
   `put roots.pem incoming/roots.pem`. (As root, SFTP may put it straight into
   `/var/conf/tls/roots.pem`, and step 2 goes.)
2. As root: `mv /incoming/roots.pem /var/conf/tls/roots.pem`. (`sd format` makes
   `/var/conf/tls`; on a card formatted before that, first `mkdir /var`, `mkdir /var/conf` and
   `mkdir /var/conf/tls`, those that are missing.)
3. As root: `tls roots approve`. It lists each certificate (common name, key type, whether
   it's a CA, expiry, SHA-256 fingerprint) and checks TLS can use it; type `yes` to trust them.
   It prints the file's SHA-256 before it asks, and saves it with the configuration. Only CA
   certificates can be roots: a file holding a server's or device's own certificate (CA:FALSE,
   or a key usage without certificate signing) is refused, because as a root it would vouch
   for any host name, not just its own. SOS can't pin one server's certificate; add the CA
   that issued it instead.

- **Only root can change `/var/conf`**, which holds the settings kept on the card (the
  roots file, saved secrets). Other users' shells and SFTP, Lua and cron can read it but not
  write, delete or rename anything in it, under any spelling the card accepts (`/var//conf`,
  `/x/../var/conf`; `/VAR/Conf` is another directory).
- **A changed file isn't used** until it's approved again: TLS then logs a warning once and
  trusts no server. The same happens if the file or the card is missing: HTTPS and
  programs' connections stop at once. Time sync goes on with the keys it has from its last exchange, until the board
  restarts; then the RTC alone keeps the time until the file is back.
- `tls roots` shows the file's state; `tls roots forget` (console) stops
  trusting it. A private key, or any PEM block other than a certificate, makes the file invalid.

## What TLS checks, and what it doesn't

Decisions recorded on 2026-12-01 (#499), answering the external audit's questions:

- **Key sizes (F132):** a certificate's key must be at least RSA 2048 or ECC 256 bits (P-256,
  P-384, P-521). Smaller curves aren't built at all, and a root with a smaller key is refused
  by `tls roots approve` and `tls roots add` with the reason. wolfSSL's defaults were RSA 1024
  and ECC 224. SHA-1 stays compiled: `sha1sum` and Lua's `sos.hash` use it. Public CAs haven't
  issued SHA-1-signed certificates for years, and TLS 1.3 never signs a handshake with it.
  Since 2026-12-16 the same holds over TLS 1.2: SHA-1 signatures are neither offered nor
  accepted there ([TLS versions](#tls-versions)).
- **Serial number 0 is accepted (#1145):** RFC 5280 has CAs issue positive serial numbers,
  and wolfSSL refuses a certificate whose serial is 0 unless told otherwise. Roots in use have
  it (Go Daddy Root Certificate Authority - G2 and Starfield's two G2 roots, among others), so
  SOS sets `WOLFSSL_ASN_ALLOW_0_SERIAL`: such a root can be approved, added and used, also
  when a server sends it along with its chain. A serial of 0 below a root passes too, as in
  OpenSSL. Nothing rests on the serial number here, since revocation, its one use, isn't
  checked.
- **No revocation checking (F131):** SOS builds no OCSP, CRL or OCSP stapling, so a revoked
  certificate that still chains to a trusted root is accepted. If a root you trust is
  compromised, take it out of `/var/conf/tls/roots.pem` and approve the file again, or `tls
  roots forget`. OCSP stapling would be the option if
  this changes.
- **Where `tls roots add` downloads from (F128):** it follows the certificates' "CA Issuers"
  URLs, or the `<root-url>` you give, usually over plain http, with up to 5 redirects to any
  host, a LAN address included. It's root only, GET only, at most 3 downloads of at most
  4 KB each, and nothing is trusted until you've seen the root and typed `yes`.
- **Where redirects go (F129):** `fetch` follows up to 5 redirects to any host. TLS to an IP
  address is refused (#490), so only plain-http hops can reach a LAN address by number. Lua's
  `sos.http` can be pointed at any host directly; that's by design, and its scripts run with
  SFTP's rights.

## TLS versions

Decided on 2026-12-16 (#1326). Until then SOS spoke TLS 1.3 only, and a server without it
(cdn.kernel.org, for one) couldn't be reached at all.

- **TLS 1.3, and TLS 1.2 for a server that has no 1.3.** `http`, `fetch`, programs' connections,
  Lua's `sos.http` and `tls roots add` all fall back. Nothing older than 1.2 is built.
  There is no setting to turn TLS 1.2 off.
- **Time sync (NTS) stays on TLS 1.3 alone.** Its standard requires it (RFC 8915, section 3:
  "Implementations MUST NOT negotiate TLS versions earlier than 1.3"). Its hello offers
  nothing a TLS 1.2 server could accept, and a server without TLS 1.3 gets "the server
  doesn't accept TLS 1.3, which this connection requires".
- **You can tell when TLS 1.2 was used:** the log has `tls: <host> has no TLS 1.3: connected
  with TLS 1.2` each time (info), `http` names the version in its last line, and a script
  reads `tls.version` in the response.
- **TLS 1.2 as RFC 9325 has it,** and no more of it than that:

  | | SOS | RFC 9325 |
  |---|---|---|
  | Cipher suites | ECDHE (X25519 or P-256; a server's answer on any other curve is refused, which takes a patch to wolfSSL) with AES-GCM or ChaCha20-Poly1305, ECDSA or RSA certificates: six suites. No CBC, no RSA key exchange, no finite-field Diffie-Hellman, no ChaCha20 suite numbers of before RFC 7905 | §4.1, §4.2: forward secrecy, AEAD |
  | Extended master secret (RFC 7627) | offered, and a server that doesn't take it is refused | §3.5: must be supported. Refusing is RFC 7627 §5.2's advice for a client that needn't reach legacy servers |
  | `renegotiation_info` (RFC 5746) | sent, and a server that doesn't acknowledge it is refused. SOS never renegotiates | §3.5: required of clients |
  | Handshake signatures | SHA-256, 384, 512 with ECDSA, RSA-PSS or RSA PKCS #1, and Ed25519. No SHA-1, SHA-224 or MD5, offered or accepted. (Certificates are another matter: the 2026-12-01 decision above) | §4.5 |
  | Downgrade | a TLS 1.3 server made to look like a TLS 1.2 one is refused (the mark in its hello, RFC 8446 §4.1.3) | §3.1.3 |
  | Compression, session tickets, resumption, truncated HMAC | not built | §3.3, §3.4, §4.6 |

  One departure, of order only: wolfSSL lists the ECDSA and AES-256 suites first, where §4.2.1
  would have ECDHE-RSA with AES-128-GCM first. The server chooses.
- **What that refuses:** a TLS 1.2 server on a library too old for the extended master secret
  (OpenSSL before 1.1.0) or with only CBC or RSA-key-exchange suites. Measured from a
  workstation on 2026-12-16 with the firmware's wolfSSL build: cdn.kernel.org connects over
  TLS 1.2; twelve other sites and mail servers (Gmail, Fastmail, Yahoo, Microsoft 365
  among them) still get TLS 1.3; badssl.com's own TLS 1.2 test server is refused for the
  extended master secret. One more, from wolfSSL: a TLS 1.2 server that sends a warning alert
  before its hello (an old one that doesn't know the host name, say) is refused as if the
  alert were fatal.
- **Cost:** 29.6 KB of flash (Pico 2 W, release build). On the Plus 2 W a TLS 1.3 handshake
  now peaks at 21.8 KB of wolfSSL heap, 0.9 KB more than before; a TLS 1.2 one peaks lower,
  at 20.0 KB, uses less stack (3.7 KB against 4.0 KB) and holds the main loop no longer in
  any one step (27 to 28 ms either way). #1326 has the first measurements.

`tests/test_tls_yield.c` makes these handshakes against OpenSSL servers of each kind and
reads the two hellos byte by byte; `config/user_settings.h` and `src/tls/tls_versions.c` are
where it is set.

## HTTPS client

The device can make HTTPS requests: from Lua scripts with `sos.http` (see [Lua scripts](lua.md#https)), and on a Pico Plus 2 W
with the program `http` ([package](files.md#commands-that-are-programs)): `http get|head <url>` and `http post <url> <text>`, mostly for testing. Every request uses
TLS 1.3, or TLS 1.2 when the server has no 1.3 ([TLS versions](#tls-versions)), with the server
certificate checked against the trusted roots ([above](#trusted-root-certificates)), and redirects aren't followed (`fetch` follows them). The program `http`
filters what the server sends before it reaches the terminal (no escape sequences, invisible or
bidi characters); `sos.http` gives a script the bytes as they are.

- Two connections (`http`, `sos.http`, `fetch` over https or plain http, a program's, `ssh` to another
  host) can be open at once for all users together; a third is refused ("too many HTTP requests at
  once") until one ends. Root may open one more, and another is always kept free for time sync (NTS).
- Only `fetch` takes plain `http://` URLs; `http` and `sos.http` refuse them.
- A request is refused while the heap is too low for a TLS handshake (about 64 KB free), and
  when that much is free but in pieces: the connection's receive buffer (11.4 KB, 22.8 KB for
  `fetch`) and wolfSSL's 18 KB for a whole record must fit together in the largest free block
  (#687; `mem` shows it), 29.4 KB for most connections, 40.8 KB for an https `fetch`, the
  buffer alone for plain http. The message then says "in one piece". See also
  [what runs together in the heap](system.md#what-runs-together-in-the-heap).
- The trusted roots are loaded for each connection and held until its handshake is done, about a
  third of the file's size: 11 KB for the [starter bundle](#a-starter-bundle-from-your-computers-roots)'s
  24, 22 KB for a file of 64 KB. A connection that is open and carrying data holds none of them. If
  memory runs out while they load, the connection fails with "out of memory".
- While a TLS connection is opening (DNS lookup, connect, handshake, up to its time limit),
  what the shell's buffers and Lua scripts must leave free grows by 64 KB for it, on top of
  the usual 64 KB reserve (#763): a capture or a script growing meanwhile can't take the room
  the connection was let in on, so a script or a capture near the memory limit may be refused for
  that moment. The same holds for starting things (#914): a Lua script, gzip, gunzip, zcat and
  tar keep the raised reserve, and the RAM test (`health full`) keeps
  64 KB more on top of their own margin for each connection opening. Free memory that is all there but in pieces can still make a connection fail halfway,
  with "out of memory" for that connection alone.
- **Long response headers (#1146):** 4 KB of a response's headers are kept. A header line that
  doesn't fit, by itself or after the ones before it, is read and left out, and the response
  goes on: sites send lines of 4 KB and more (github.com's `Content-Security-Policy`) that
  nothing here uses. `http head` says how many were left out, a script sees the count in
  `headers_left_out`, and `fetch` follows a redirect whatever else came with it. A
  `Content-Length` or `Transfer-Encoding` line is acted on even when it isn't kept. What
  still fails the request with "response headers too long": one of those two too long to
  read whole, a line cut before the end of its name, and more than 32 KB of headers in all.
  A redirect follows the first `Location` sent: if that one had no room, the request fails
  with "redirect refused: Location left out (response headers too long)".
- A response has 30 s to start and then 30 s of silence at most between pieces of its body;
  a body that trickles in at under 4 KB a minute is given up as well, so a server (or whoever
  sits on a plain-http path) can't hold a request with a byte every few seconds. That ends a
  live feed (an event stream that sends a line now and then) too, after a minute: "the server is
  too slow: under 4 KB in 60 s".

See [man/http.txt](../man/http.txt) and [`src/net/`](../src/net/README.md).

## Downloading files

`fetch [-f] [-k] <url> [<file>]` saves a URL's body to a file on the card, from any shell:

```
alice@sos> fetch https://example.org/pkg-1.2.tar.gz /apps
-> https://cdn.example.org/pkg-1.2.tar.gz
saved /apps/pkg-1.2.tar.gz: 183204 bytes in 2.4 s (74 KB/s)
sha256: 9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08
```

- **Name:** without `<file>`, the last part of the URL's path, percent-decoded; a directory as
  `<file>` keeps that name inside it. An existing file isn't replaced without `-f`.
- **Never half a file:** the body goes to `<file>.part` and is renamed only when complete (the
  announced length, the last chunk, or a clean TLS close; on plain http, the TCP close). A
  failure or Ctrl-C deletes it. A `<file>.part` already there is refused (`exists (move or
  remove it)`) and left as it was.
- **Only `200` or `203` is saved** (the whole representation); another status, `206 Partial
  Content` or `204 No Content` included, prints its line and the first 256 bytes of the body
  (filtered), and saves nothing.
- **Redirects** are followed (at most 5, each hop printed as `-> <url>`, each with its own
  certificate check); https to plain http only with `-k`, http to https always.
- **Plain http** works, unprotected: `fetch` prints `http: not encrypted; check its hash` for
  an `http://` URL or hop, so compare the SHA-256 with one published over https. A body without
  a length ends at the TCP close, which a cut connection also gives: the file is kept and the
  summary adds `size not known: check its hash`. A reset connection fails as usual.
- **The SHA-256** of what was written is printed at the end, to compare with a published hash
  without reading the file again. A status line (status, size, type) comes before the body on
  any shell (#677). On a terminal (the console, or an SSH session with a pty) a progress line
  shows the bytes, percent, recent rate, elapsed time and time left; with `-`, into a pipe or a
  file, over `ssh -T` and while detached only the summary.
- **Roots:** many download hosts chain to roots the board doesn't have yet. The request then
  fails at the handshake and `fetch` names the issuer it couldn't verify: `tls roots add <host>`
  as root adds that root ([above](#adding-a-sites-root-tls-roots-add)). When the approved file itself couldn't be
  used (no card, changed since its approval), the message says that and why instead: `tls roots` shows its state.
- One `fetch` runs at a time across all shells; it counts as one of the two requests.

See [man/fetch.txt](../man/fetch.txt).
