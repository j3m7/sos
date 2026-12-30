# Adding a TLS root from the board: design note

> **Since 2026-12-27 (#1185)** a build with a card has no built-in roots: only the approved file on
> the card is trusted, and a board without one trusts no server. Where this note speaks of built-in
> roots it describes the time before; [tls.md](../tls.md) is current.

> **Since [users.md](users.md) step 5:** "console only" in this note means *root's*: the
> serial console, or an SSH login as root. Only the six things of users.md §8.2 (`setup`,
> `config reset`, `passwd`, `rootsecret forget` and `burn`, `poweroff --halt`) are the serial
> console's alone. Where this note gives a reason that needed the console ("SSH can't
> ..."), read it for an ordinary user's SSH session.

Decision (the user's, 2026-11-28): **`tls roots add <host>[:port] [<root-url>]` on the console
finds the root certificate a server chains to, proves that this root makes the server verify,
shows you its identity, and on `yes` adds it to `/certs/roots.pem` and approves the new file.**
You stay the identity check: the board proves that the root is the one the server uses, and you
compare its fingerprint with an independent source before trusting it. No list of trusted roots
is compiled into the firmware (the user's rule: no external data baked in).

Status (2026-11-29): built and merged. Design agreed on #304 (Reviewer's points folded in:
§4.2, §4.3, §4.5, §5.3, §5.4, §7, §10.1, §11); phase 1 (#315), with two corrections in §1, §4.2
and §7 (no `WOLFSSL_ASN_CA_ISSUER`; the path-length check needs `CHAIN_CERT_TYPE`); phase 2, the
command in src/tls/certadd.c (#323); cross-signed roots and `<root-url>` naming a lower
certificate's issuer (#349, #356). Where the code differs in detail from this note, the code and
its comments are the reference (one such: an `.old` left by an earlier replacement is removed
before writing when the file is in place, and refused when the file is missing, since it then
holds the only copy of the old file).

Hosts (the user's decision on #490, 2026-12-01): `<host>` is a DNS name. An IP address is
refused at once ("TLS needs a host name: an IP address can't be checked against the server's
certificate"), here and in every TLS connection (`tls_open()`): wolfSSL checks the host against
the certificate's DNS names only, so an address could never verify. IP-SAN matching could be
added later if someone needs it. Single-label names (`nas`) still fail in wolfSSL's name check;
whether to accept them is a separate policy question (audit F154), unchanged.

The workflow it replaces is upload over SFTP, `mv` into `/certs`, then `tls roots approve`, after
finding the right root on another machine. The new one:

```
sos> fetch https://github.com/robots.txt
fetch: no trusted root for /C=US/ST=New Jersey/L=Jersey City/O=The USERTRUST Network/CN=USERTrust ECC Certification Authority
fetch: this board has 2 built-in roots; to trust another, run `tls roots add github.com` on the console (man tls)
sos> tls roots add github.com http://crt.usertrust.com/USERTrustECCCertificationAuthority.crt
...
Root: USERTrust ECC Certification Authority
  ECC P-384, CA, self-signed, expires 2038-01-18
  SHA-256 4F:F4:60:D5:4B:9C:86:DA:BF:BC:FC:57:12:E0:40:0D:2B:ED:3F:BC:4D:4F:BD:AA:86:E0:6A:DC:D2:A9:AD:7A
  a second connection to github.com verified with it added to the trusted roots
Compare the fingerprint with a source you trust, for example on your computer:
  tools/root-lookup.sh 4FF460D54B9C86DABFBCFC5712E0400D2BED3FBC4D4FBDAA86E06ADCD2A9AD7A
Add it to /certs/roots.pem and trust the file? Type 'yes':
```

For servers whose chain names a URL for its issuer (most do), `<root-url>` isn't needed.

## 1. What exists today

- **`tls roots [approve | forget]`** ([src/tls/certstore.c](../../src/tls/certstore.c)):
  `approve` reads `/certs/roots.pem` (PEM bundle or back-to-back DER, ≤ 64 KB, ≤ 32
  certificates; [certbundle.c](../../src/tls/certbundle.c)), lists each certificate (CN, key
  type, CA, expiry, SHA-256), checks that wolfSSL can load it, prints the file's SHA-256, asks
  `yes`, and stores the hash in the config (`certs_hash`). Only CA certificates can be anchors
  (#489, audit F124): wolfSSL adds a loaded root as `WOLFSSL_USER_CA` without checking CA:TRUE
  or keyCertSign, and never looks at a signer's basicConstraints when it builds a path, so a
  device's own CA:FALSE certificate would vouch for any host name. `tls_load_root()` (trust.c)
  refuses a certificate that isn't CA:TRUE, or whose key usage lacks keyCertSign; `approve`
  then refuses the file, and TLS skips such a certificate in a file approved before (logged
  once). Trusting one server's own certificate would need pinning to that host, which SOS
  doesn't offer. TLS uses the file only while its hash
  matches. Approving and forgetting need `sh->io->console` (the console).
- **Writes to `/certs`** are console-only through `files_write_allowed()` and
  `path_is_protected()`. #299, a backslash `..` that reached `/certs` on exFAT cards from SSH, was
  open when this note was written and is fixed by #312. Even then it gave no trust (the hash must
  still match); it could only break the file.
- **Failure reporting:** `verify_cb` in [src/tls/tls.c](../../src/tls/tls.c) records the issuer
  of the highest certificate that has no trusted signer (`tls_stats_t.untrusted_issuer`); `fetch`
  prints it. The certificates themselves aren't kept.
- **HTTP:** `http_start()` takes plain `http://` for callers that ask (`allow_plain`, as
  `fetch` does), follows redirects, and enforces timeouts (`HTTP_DEFAULT_TIMEOUT` 30 s).
- **wolfSSL:** `WOLFSSL_ALWAYS_VERIFY_CB` is on, so `verify_cb` sees every certificate, with the
  whole received chain in `store->certs`. `WOLFSSL_ALT_CERT_CHAINS` is off. wolfSSL already
  parses every certificate's AIA extension into `DecodedCert.extAuthInfoList` (method and URI,
  up to 8 entries); `WOLFSSL_ASN_CA_ISSUER` would only add a pointer to the first caIssuers
  entry, so it isn't needed (phase 1 found this).
- **Lua** can't write `/certs` or approve, on purpose (`req_may_write()` in
  [script_host.c](../../src/script/script_host.c)), and `sos.http` is https-only. That's why this is a
  native console command and not a script (§9).

## 2. What servers actually send

Measured from a workstation on 2026-11-28 (TLS 1.3, X25519/P-256, as SOS offers). "AIA" is the
caIssuers URL in the highest certificate the server sends:

| Host | Highest certificate sent | AIA | Where AIA leads |
|---|---|---|---|
| www.google.com, www.cloudflare.com | GTS Root R4, cross-signed by GlobalSign Root CA | `http://i.pki.goog/gsr1.crt` | GlobalSign Root CA, self-signed |
| www.microsoft.com | Microsoft TLS RSA Root G2 | `http://cacerts.digicert.com/DigiCertGlobalRootG2.crt` | DigiCert Global Root G2, self-signed |
| www.python.org | GlobalSign Atlas R3 DV TLS CA 2025 Q4 | `http://secure.globalsign.com/cacert/root-r3.crt` | GlobalSign Root R3, self-signed |
| github.com | Sectigo E46, cross-signed by USERTrust ECC | none | — |
| example.com | SSL.com TLS ECC Root CA 2022, cross-signed by AAA Certificate Services | none | — |
| www.apple.com | Apple Public EV Server RSA CA 1 - G1 | none | — |
| www.amazon.com | Amazon Root CA 1, cross-signed by Starfield G2 | `http://crt.rootg2.amazontrust.com/rootg2.cer` | Starfield G2, cross-signed again; its AIA host doesn't answer |

So following AIA reaches a self-signed root for about half of them. For the rest, the root has to
come from somewhere else: a URL you give (§4.2), or anchoring on a certificate the server sent
(§10, open question).

The servers' own chains end in cross-signatures because they serve old clients. Following them
leads to the older root (GlobalSign Root CA rather than GTS Root R4). That's fine: the older root
works, and it is the one that makes this server verify.

## 3. The command

```
tls roots add <host>[:port] [<root-url>]     (console only)
```

- `<host>`: a name or address; `:port` defaults to 443. For port 4460 the ALPN is `ntske/1`
  (NTS-KE servers require it); otherwise none.
- `<root-url>`: an `http://` or `https://` URL of the root certificate, for chains without an
  AIA (§2). Over https, that server must verify with the roots trusted now.
- Available only with `SOS_FEATURE_HTTP` (it fetches). Without it, `tls roots add` says so.
- Not on SSH: refused as `approve` is ("trusted certificates can only be changed on the serial
  console"). Not from Lua or a script.
- Runs as a shell job: Ctrl-C stops it at any point, and nothing is written before the final
  `yes`.

## 4. How it works

### 4.1 Capture the chain

1. Open a TLS connection to `<host>` as `fetch` does, with the roots trusted now.
2. In `verify_cb`, copy the received chain (`store->certs[0..totalCerts)`, DER) into a buffer the
   command owns. Limits: at most 6 certificates and 16 KB in all; more is refused ("chain too
   long").
3. Close the connection without sending anything.

If the handshake **succeeds**, the server already verifies: the command says which root it
chains to (built-in or the file) and stops. If it fails for another reason than a missing signer
(name mismatch, expired, unsupported key), it says so and stops: adding a root wouldn't help.

### 4.2 Find the root

Start from the highest certificate received.

1. If it is **self-signed** (subject = issuer and its own signature verifies), that's the
   candidate. A server that sends its root gets no extra trust for it: the same checks follow.
2. Otherwise, take the issuer from `<root-url>` if given, else from the certificate's AIA
   caIssuers URL (`extAuthInfoList`, §1).
3. Fetch it with `http_start()`: plain http allowed, redirects followed (at most 5), a 10 s
   timeout, and a body of at most 4 KB. The body must be one certificate, DER or PEM. PKCS#7
   bundles (`.p7c`) are refused ("not supported").
4. **Check the link:** the fetched certificate must be a CA (basicConstraints CA:TRUE), its
   subject must equal the lower certificate's issuer, and its key must verify the lower
   certificate's signature. The check uses a throwaway `WOLFSSL_CERT_MANAGER` holding only the
   fetched certificate, and parses the lower one against it with `VERIFY`, as
   `wolfSSL_CertManagerVerifyBuffer()` does. That checks more than the signature: it also
   enforces the lower certificate's validity dates and, when the lower certificate is a CA, the
   issuer's path-length limit. The path-length check runs only when a CA is parsed as a chain
   CA (`CHAIN_CERT_TYPE`). VerifyBuffer always parses as `CERT_TYPE` and lets a CA below a
   pathlen:0 CA through, so `certcheck_link()` doesn't use it (phase 1 found this; host-tested).
   So an expired intermediate
   that the server still sends stops the walk. The message names the certificate that failed
   and why, for example `Sectigo ECC Domain Validation Secure Server CA: expired 2025-...`, so
   it isn't mistaken for a bad root.
5. If the fetched certificate is self-signed, it's the candidate. Otherwise repeat from step 2
   with it. At most 3 fetches. A `<root-url>` is used only for the first one: if what it gives
   isn't self-signed, the command follows that certificate's AIA from there.

If no self-signed root is reached (no AIA, a dead URL, or too many hops), the command stops. It
names the issuer it was looking for, and the URL that failed if there was one, and suggests
running it again with `<root-url>`.

#### 4.2.1 Cross-signed roots

Some servers send a root as cross-signed by an older root, so that clients that only know the
older one can still verify. imap.gmail.com (2026-11-29) sends its certificate, `WE2`, and
`GTS Root R4` *issued by GlobalSign Root CA*; the self-signed GTS Root R4 is published at
`http://i.pki.goog/r4.crt` (WE2's own AIA URL). Step 2 walks from the highest certificate and
so reaches GlobalSign Root CA, which some trust stores no longer carry. To trust GTS Root R4:

- **`<root-url>` may name a root that issues a lower certificate the server sent.** If the
  certificate from `<root-url>` doesn't issue the highest one, but is self-signed and passes
  the step 4 link check against a lower certificate the server sent, it becomes the candidate,
  and the certificates above the one it issues are left out. The proof (§4.3) is unchanged:
  the site must verify with that root alone.
- **The TLS client skips CA certificates it can't verify** (`WOLFSSL_ALT_CERT_CHAINS`,
  config/user_settings.h): without it, the cross-signed copy fails with "no signer" and ends
  the handshake even with GTS Root R4 trusted. wolfSSL never adds such a certificate as a
  signer; the server's own certificate must still verify to a trusted root through the others,
  as in OpenSSL and browsers. `tls.c` then names the root to add from the highest certificate
  sent (`tls_stats_t.untrusted_issuer`), since the failure comes at the leaf.
- **The command points it out.** After the proof, when the root was fetched from above a
  top certificate that is a CA but not self-signed, the AIA URL of the certificate below the
  top is fetched once more. A self-signed root there that issues that certificate, other than
  the root just proven, is shown with the command that adds it instead:

```
Also: GTS Root R4, the highest certificate imap.gmail.com sent, is a root of its own (SHA-256
349DFA40...), sent as issued by GlobalSign Root CA. To trust GTS Root R4 instead, answer no and run
  tls roots add imap.gmail.com:993 http://i.pki.goog/r4.crt
```

  A failed or unusable download there just leaves the line out.

### 4.3 Prove the candidate

Open a **second** TLS connection to `<host>` with the roots trusted now **plus the candidate**.
wolfSSL keeps CAs per `WOLFSSL_CTX`, not per `WOLFSSL` object, so this connection gets a
**temporary CTX** of its own: the built-in roots, the approved file, and the candidate. It is
freed when the handshake ends, whatever the result. It is never the context another connection
uses. (Today `tls.c` already builds a new CTX per connection, but the design relies on this, so
a later shared CTX must not pick the candidate up.) It must complete the handshake with the usual full
checks: chain signatures, host name, dates, key usage, ALPN for NTS.

**The clock must be set.** Dates are part of that check, and with no time (RTC lost, NTS not
yet run) TLS lets dates through, so the proof would be weaker. Worse, the walk in §4.2 could
report a date error that looks like a bad root. So `add` checks `timesync_clock_set()` first.
If the clock isn't set, it stops before connecting: `the clock isn't set: run time sync first`. This is the same
verification TLS will do once the root is trusted, so "the command found a root" and "the root
fixes this server" can't disagree. If it fails, the command prints wolfSSL's error and offers
nothing.

### 4.4 Show and ask

Print the path from the server's certificate up to the candidate, one line per certificate
(subject CN, issuer CN, where it came from: "sent" or the URL). Then print the candidate as
`approve` does:

- subject, key type and size, CA, self-signed, expiry;
- full SHA-256 fingerprint, and the command to look it up with the whole fingerprint (§8);
- "a second connection to `<host>` verified with it added to the trusted roots" (what §4.3
  checks: the candidate on top of the built-in and approved roots; #534);

Add a warning line when:
- the root expires within 1 year;
- a link was fetched over plain http (§5.2 says why that's still safe, but you should know);
- it is already in the file or built in (then stop instead: nothing to add).

Then ask: `Add it to /certs/roots.pem and trust the file? Type 'yes':`.

### 4.5 Write and approve

Only after `yes`:

1. Read `/certs/roots.pem` again into memory and check it against the approved hash (§6). Keep
   this buffer: it is what gets written, not a later re-read.
2. Build the new contents: the existing bytes, then a comment line
   (`# <subject CN>, added for <host> on <UTC date>`) and the candidate as PEM. If the existing
   file is DER (no PEM blocks), convert its certificates to PEM first. The file stays one format.
3. Refuse if the result would exceed 64 KB or 32 certificates.
4. `mkdir /certs` if missing. Remove any stale `roots.pem.part` (see "Leftovers" below), write
   `roots.pem.part` from the buffer, then put it in place with
   `files_install_part()` (the old file goes to `roots.pem.old` until the rename succeeds).
5. Hash the buffer that was written and save it as `certs_hash` (`certstore_pin()`). If that
   fails, say why, and that `tls roots approve` tries again.
6. Log `config: /certs/roots.pem: added <subject CN> for <host>` (AUTH, NOTICE) and print
   `added: TLS uses it from the next connection`.

If the board resets between steps 4 and 5, the file no longer matches the stored hash: TLS logs
"changed since approval" and uses the built-in roots, as for any changed file. Approval fails
closed. `tls roots approve` recovers, and it lists every certificate again before `yes`, so the
person is still the one who decides. No state is trusted that wasn't approved.

**Leftovers.** A reset during step 4 can leave `roots.pem.part` (written, not yet renamed) or
`roots.pem.old` (the previous file, kept until the rename succeeds):

- `roots.pem.part`: `add` removes it before writing its own (step 4). It never renames a part
  file it didn't write in this run, so a stale one can't be installed. TLS and `approve` never
  read it.
- `roots.pem.old`: ignored while `add` runs. After a successful approve (step 5), `add` removes
  it. TLS and `approve` never read it.

## 5. Security

### 5.1 Nothing is trusted without you

The first handshake is unverified by definition: the root it needs isn't trusted yet. So anyone
on the network path can serve a complete fake chain: their own self-signed root, intermediates,
and AIA URLs pointing at their server. The command will find that root, and the second handshake
will succeed against it. **Nothing the board checks can tell a fake root from a real one. That's
what the fingerprint comparison is for.** Hence:

- The command never adds or trusts anything without `yes` on the console, after the full
  fingerprint is shown.
- The prompt tells you to compare the fingerprint, and names `tools/root-lookup.sh` (§8).
- The command does not say "verified" or "trusted" about the root, only "`<host>` verifies with
  it".

### 5.2 Tampered AIA downloads

AIA URLs are plain http, so the bytes can be changed in transit. A swapped certificate either:

- doesn't verify the signature of the certificate below it, so the link check (§4.2 step 4)
  fails and the command stops; or
- does verify it, which needs the private key of a CA in the server's chain. Then the attacker
  can already serve that chain directly, which is the §5.1 case: the fingerprint check catches
  it.

The chain of signatures from the server's certificate up to a self-signed root, plus the second
handshake, means the root shown is exactly the one this server chains to. Whether you should
trust that root is your decision.

### 5.3 The file

- **Only verified bytes are written.** Step 4.5.1 checks the existing file against the approved
  hash and writes from that same buffer. A file changed by someone else, for example through
  #299, is never carried into a new approval.
- **A stale part file is never installed.** `add` removes `/certs/roots.pem.part` before it
  writes, and renames only the part file it has just written from the verified buffer (§4.5).
- **The file must be approved or absent.** If `/certs/roots.pem` exists but isn't approved, or
  has changed since approval, `add` refuses: "review it with `tls roots approve` or remove it
  first". Otherwise an unreviewed file would be approved along with the new root.
- **#299 doesn't change this.** `add` writes a fixed path (`CERTSTORE_FILE`), not a
  user-supplied one, so it doesn't go through `path_resolve()`. And trust never depended on the
  write protection: an SSH user who rewrites the file through #299 only makes it "changed"
  (built-in roots only), as today. #312 has since fixed #299, so SSH can't break the file either.
- **`add` is console-only**, like `approve`. A script, Lua or SSH can't run it.

### 5.4 Limits and timeouts

| What | Limit |
|---|---|
| Received chain kept | 6 certificates, 16 KB |
| AIA / root-url fetches | 3, each ≤ 4 KB, 10 s, ≤ 5 redirects |
| Handshakes | 2, each with the existing TLS timeouts (30 s); the clock must be set (§4.3) |
| Second handshake's CTX | a temporary `WOLFSSL_CTX` plus its CA set: built-in roots, the file (≤ 32), the candidate; each CA becomes a wolfSSL `Signer` (its public key and name hashes, estimated ≤ 1 KB; phase 1 measures it), so a few KB up to ~35 KB with a full file. This is the same cost as any TLS connection today, which already builds a CTX with these roots. Freed after |
| Result file | 64 KB, 32 certificates (certstore's limits) |
| Whole command | about 70 s worst case; Ctrl-C at any point |

It counts as one HTTP request at a time (the handshakes and fetches run one after the other), so
NTS keeps its reserved connection. It's refused below the usual ~64 KB heap floor.

## 6. File states

| `/certs/roots.pem` | `add` does |
|---|---|
| no file (approved or not) | creates `/certs` and the file with just the new root, approves it |
| matches the approved hash | appends, approves the new file |
| exists, never approved | refuses: review with `approve`, or remove it |
| changed since approval | refuses: same |
| unreadable or too big | refuses, with the reason |
| already holds this root | stops: "already trusted" |

## 7. Code

- **tls.c:** an option on `tls_open()` for (a) a callback receiving the chain from `verify_cb`
  (the copy, §4.1), and (b) one extra DER root, loaded into the temporary CTX that this
  connection alone uses (§4.3). The cost is a CTX plus its CA set (§5.4), freed with the
  connection. Nothing else in TLS changes.
- **certstore.c:** the `add` subcommand: the job's steps (capture, fetch, prove, ask, write),
  sharing `describe()` and the hash and save code with `approve`.
- **certcheck.c** (new, wolfSSL, host-tested and fuzzed): what one certificate says (names,
  CA, self-signed, dates, key, AIA caIssuers URL from `extAuthInfoList`, fingerprint), and the
  link check (§4.2 step 4).
- **certchain.c** (new, pure C, host-tested and fuzzed): PEM encoding, the comment line, and
  building the new file contents from the old (PEM, DER, limits, read back before use).
- **trust.c** (new, host-tested): a connection's trust anchors, moved out of `tls.c`
  (`tls_load_root()`, the built-in roots, the card file, the extra root).
- **user_settings.h:** no change. The design first planned `WOLFSSL_ASN_CA_ISSUER`, but wolfSSL
  already parses the AIA list of every certificate the board receives (§1), so nothing new is
  parsed. That parsing, and certcheck.c's use of it, is fuzzed (`fuzz_certchain`).
- Estimated flash: 3-5 KB of code. RAM: the chain buffer (≤ 16 KB) and one fetch buffer
  (4 KB), only while the command runs, inside the TLS heap budget.

## 8. Host tool: `tools/root-lookup.sh`

```
host$ tools/root-lookup.sh 4FF460D54B9C86DABFBCFC5712E0400D2BED3FBC4D4FBDAA86E06ADCD2A9AD7A
USERTrust ECC Certification Authority  (/etc/ssl/certs/04f60c28.0, expires 2038-01-18)
```

It matches a fingerprint prefix (≥ 16 hex digits, colons optional) against the certificates in
the workstation's trust store (`/etc/ssl/certs`, or a directory given with `-d`). It prints the
match or `not in your trust store`; a root that p11-kit trusts for another purpose only is named as that, and is still
not found (exit status 1, #1100). It runs on your computer and reads your OS's CA package, so
it's a source independent of the board's network path. It's a convenience only: crt.sh or the
CA's own site work too. It's checked by `just lint` (shellcheck).

The prefix was 8 hex digits at first, and the board printed 8. That is 32 bits: someone who can
serve the board a fake chain also picks its name, and finding a key whose root fingerprint
starts with the 8 digits of a real root's takes about 2^32 SHA-256 tries, minutes on a PC. So
a person who stops at "the name matches, the prefix matches" could be fooled (audit F126,
#489). The board now prints the whole fingerprint in the command, and the tool refuses fewer
than 16 digits (2^64 tries).

## 9. Why not Lua

A Lua `roots.lua` was considered (the user's question). It can't do the steps that matter:

- writing `/certs` and approving are console-only on purpose, and scripts get SFTP's rights even
  when started on the console;
- `sos.http` gives only the leaf's names, after a successful handshake: no chain, no AIA URL;
- `sos.http` is https-only, and AIA URLs are http.

Opening any of these to scripts would let code on the card add trust anchors. The command keeps
"a person at the console decides" as the only way in.

## 10. Open questions

1. **Anchoring on a sent certificate when no root is reachable** (GitHub, example.com, Apple
   without `<root-url>`). The highest certificate sent is a CA, and for cross-signed roots its
   public key equals a self-signed root in your OS store (Sectigo E46, SSL.com TLS ECC Root CA
   2022: checked). Trusting it would make `add github.com` work with no URL. The board would show
   the key's SHA-256 (SPKI) as well, for `root-lookup.sh` to match. But wolfSSL then needs
   `WOLFSSL_ALT_CERT_CHAINS`: without it, a chain whose highest certificate has no trusted signer
   fails even when a lower one is trusted. That option changes path building for every
   connection, fetch and NTS included. **Decided (review of #304): not enabled.** `<root-url>`
   covers the gap with no global change. Revisit only with evidence that it's a real nuisance.
2. **`tls roots remove <n>`** to take one root out (today: edit the file, then `approve`). Not
   needed for the first version.
3. **Several roots per file entry for one host** (a server reachable through two roots): no, one
   root per `add`.

## 11. Phases

Each phase is reviewed by Reviewer, and phases 1-2 get a dev-1 slot.

1. **Chain helpers and capture.** `certcheck.c` and `certchain.c` with host tests:
   self-signed detection, link check (signature, dates, path length), AIA extraction, PEM
   encoding, new-file building from no file, PEM and DER files, limits. The `tls_open()`
   options (chain callback, extra root), with the trust anchors moved to `trust.c` and a host
   test that the candidate exists only in the context it was given to: another context opened
   at the same time, or afterwards, without it, must reject the same certificate. Fuzzing: a new
   `certchain` target over certcheck.c (wolfSSL's AIA parsing included) and certchain.c, with
   a corpus replayed in ctest. No command yet.
   Board: build size, and `fetch` and NTS unchanged.
2. **The command.** `tls roots add` as in §3-§6, `man/tls.txt`, `docs/tls.md`,
   `tools/root-lookup.sh`, `fetch`'s untrusted-root hint naming `tls roots add <host>` (and
  `http`'s, if it has one), a `docs/feature-review.md` entry, and `just features` with
   `SOS_FEATURE_HTTP=OFF`. Board test on dev-1:
   - `www.python.org`: found through AIA, then added; `fetch` works.
   - `github.com` with the USERTrust URL: added; `fetch https://github.com/robots.txt` works.
   - `github.com` without a URL: stops, naming USERTrust ECC.
   - Already trusted: `letsencrypt.org` says it chains to ISRG Root X1 and stops.
   - Refusals: SSH, a changed file, an unapproved file, a full file (32 certificates).
   - Ctrl-C at each step writes nothing.
   - A stale `roots.pem.part` is removed, never installed.
   - The clock isn't set: refused up front. Test this only outside the drift window, or on a
     board where losing the time is allowed.
   - A `<root-url>` with the wrong root: the link check fails.
