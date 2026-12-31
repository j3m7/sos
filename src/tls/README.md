# tls: TLS client and trusted roots

A small, non-blocking TLS client over lwIP's raw TCP API, built on wolfSSL. Its users are NTS
key exchange (`time/nts.c`) and the HTTP client (`net/http.c`), which also opens plain TCP
connections through it for plain http (`tls_open_plain()`, below). The wolfSSL build options are in
`config/user_settings.h`.

## `tls_admit.c`: how many connections (pure C, host tested)

Up to four connections can be open at once (`TLS_MAX_CONNS`). `tls_open()` says whose each one
is: what ordinary users start (`http`, `sos.http`, `fetch`, a program, `ssh`) is `TLS_USER` and may hold two
of them (`TLS_MAX_USER_CONNS`); root's (`TLS_ROOT`, the same in all else) may take a third, so users who
hold theirs don't keep root from the network; the last is kept for the firmware's own (`TLS_SYSTEM`, NTS). So
four shells running `http` at once can't make time sync fail. Whose it is comes from core 0's record of who
started the script or program, never from its request. A connection also needs
`TLS_HEAP_NEEDED` of free heap to start, about what one takes at the peak of its handshake (the
11.7 KB receive buffer plus wolfSSL); with less, it's refused with "not enough free memory"
rather than failing halfway, or making SSH sessions, Lua or the editor fail to allocate. A
refused connection fails at once (`tls_poll()` returns `TLS_FAILED`, `tls_error()` says why); there
is no queue, so the caller reports it and the person tries again. Plain connections take the same
slots; they need only `TLS_PLAIN_HEAP_NEEDED` (32 KB) and don't count as handshakes to come.

## `tls_errtext.c`: what a failed handshake says (pure C, host tested)

`tls_error_format()` turns a wolfSSL error into the connection's error text (`tls_error()`):
words for the errors a person meets, the number for the rest. When the server ended the
handshake with a fatal alert, `tls.c` passes the alert wolfSSL kept
(`wolfSSL_get_alert_history()`): `protocol_version` is a server with neither TLS 1.3 nor 1.2
(for a connection opened with `tls13_only`: without TLS 1.3) and says so, `handshake_failure`
and `unrecognized_name` have words too, and any other alert is shown by its number. wolfSSL's
own refusals of a TLS 1.2 server have words as well: no extended master secret, no
`renegotiation_info` answer, a version not offered or a downgrade. The text must fit
`TLS_ERROR_MAX`; `tests/test_tls_yield.c` checks that, and the errors real OpenSSL servers of
each kind give.

## `tls_versions.c`: which TLS versions (host tested)

`tls_versions_ctx_new(tls13_only)` makes a connection's wolfSSL context: TLS 1.3, and TLS 1.2
for a server that has no 1.3 (#1326), with the extended master secret required; or, for
`tls_opts_t.tls13_only`, TLS 1.3 alone with only TLS 1.3 suites in the hello. NTS-KE sets
`tls13_only` (RFC 8915, section 3); nothing else does. What TLS 1.2 may use is the build's
(`config/user_settings.h`), and [docs/tls.md](../../docs/tls.md#tls-versions) has the whole of
it beside RFC 9325. It's apart from `tls.c` so that `tests/test_tls_yield.c` makes its
handshakes with the context the firmware uses: against OpenSSL servers with TLS 1.3 only, 1.2
only, both, 1.1 only, 1.2 without the extended master secret, with a forged downgrade, a
forged TLS 1.1 answer and a key exchange on a curve not offered
(`patches/wolfssl-internal-tls12-curve.patch`); it also reads both hellos and holds them to exact lists of suites, groups, signature algorithms
and extensions.

## `tls.c`: connections

`tls_open(host, port, alpn, timeout_ms)` returns at once. `tls_poll()` then moves the
connection through:

```
TLS_RESOLVING (DNS) → TLS_CONNECTING (TCP) → TLS_HANDSHAKE → TLS_READY → TLS_CLOSED
                                                    any step can end in TLS_FAILED
```

The timeout covers DNS, connect and handshake together. When ready, `tls_read()` and
`tls_write()` never block.

`tls_open_ex(host, port, opts, timeout_ms, use)` takes options (`tls_opts_t`): the ALPN, one extra
trust anchor for this connection only (copied; `trust.c`), and a callback that gets the chain
the server sent, once, from the verify callback before wolfSSL's verdict. `tls roots add` uses
the last two (docs/design/tls-roots-add.md §4.1, §4.3).

With `opts.clear_first` the connection stops in `TLS_CLEAR` between `TLS_CONNECTING` and
`TLS_HANDSHAKE`, for a protocol that asks for TLS in the clear (STARTTLS,
[docs/design/email.md](../../docs/design/email.md) §10; a program's connections, `src/net/progconn.c`). `tls_clear_read()` and
`tls_clear_write()` work in that state only, `tls_read()` and `tls_write()` don't, so nothing meant
for TLS can go out before it. `tls_start_tls()` begins the handshake, and refuses if the server has
sent anything that wasn't read; `tls_clear_fail()` ends the connection with the caller's reason. The
timeout and the memory kept for the handshake cover this state too. `tests/test_tls_conn.c` runs
`tls.c` itself against an OpenSSL server, over a TCP connection made up in the test.

`tls_open_plain(host, port, timeout_ms, use)` is the same connection without wolfSSL: it goes from
`TLS_CONNECTING` straight to `TLS_READY`, and `tls_read()`/`tls_write()` move the TCP payload as
it is, with the same ring buffer and window (`tcp_recved()` only as the caller reads). With the
buffer empty, a FIN gives `TLS_CLOSED` and a reset or TCP error `TLS_FAILED`. It's here, not in a
module of its own, so DNS, connect, timeouts, flow control and the connection slots are shared. `tls_error()` says why a connection failed, and `tls_stats()` gives
timings and heap use.

When wolfSSL reports an error, `tls_error()` gives SOS's own wording for the ones a person
meets and can act on (an untrusted or expired certificate, a wrong host name, a fatal alert from
the server, a failed or closed connection, no TLS version in common, no memory), followed by wolfSSL's number; any other error is
"wolfSSL error N". wolfSSL's own table of error texts is not built (`NO_ERROR_STRINGS`),
which saves about 20 KB of flash. A build with `SOS_WOLF_DEBUG` keeps it.

- **I/O:** the lwIP callbacks (interrupt context) only queue received data in a ring buffer
  and set flags. They don't log: a close or a TCP error is logged from the main loop, by `io_recv`
  when it next reads or in the warning when wolfSSL next fails.
  wolfSSL's custom I/O callbacks (`io_recv`, `io_send`) read and write it from the main loop.
- **Handshake:**
  - TLS 1.3, or TLS 1.2 with a server that has no 1.3 (`tls_versions.c`), with SNI, ALPN when
    given, and host-name verification. `stats.tls12` says which, and each TLS 1.2 connection
    is logged at info.
  - Key exchange groups are restricted to X25519 and P-256, with an X25519 key share. P-521
    took about 1.4 s per operation on the RP2350, long enough for Cloudflare to close the
    connection.
  - The handshake keys are kept (`wolfSSL_KeepArrays`) so `time/nts.c` can use the keying
    material exporter.
  - Each `tls_poll()` makes one `wolfSSL_connect()` call, which returns after each certificate
    of the server's chain (`WOLFSSL_ASYNC_CERT_YIELD`, `config/user_settings.h`; #219): one
    signature check per main-loop pass rather than the whole chain (~350 ms for
    letsencrypt.org) in one. The yield is `WC_PENDING_E` with nothing pending; the next call
    carries on. What is checked, and the verdict, are wolfSSL's as before
    (`tests/test_tls_yield.c`).
  - In one pass of the main loop the calls into wolfSSL that read (`tls_read()`, and `tls_poll()`
    in the handshake) take `TLS_PASS_TAKES` pieces from the receive buffer at most, two for a record
    that has arrived whole; records that bring the caller data get `TLS_PASS_DATA_TAKES` more, so 32
    whole records in all at most, and never more than `TLS_PASS_BYTES` (64 KB). Then `io_recv()`
    says "nothing yet", wolfSSL keeps what it has, and the call wakes the main loop for the next
    pass.
- **KeyUpdate:** it must be the last message of its record, as RFC 8446, section 5.1, has it
  (`patches/wolfssl-internal-key-update.patch`).
- **Server time limits:** servers drop clients that stall; `time.cloudflare.com` closes a key
  exchange after 2 s without progress. So:
  - The session and its roots (including the SD card read) are set up before the TCP connect,
    and the ClientHello follows the connect at once.
  - `LWIP_TCP_RTO_TIME` is 1 s (`config/lwipopts.h`), so a packet lost early in a connection
    is resent in time. With lwIP's default of 3 s, about 3% of key exchanges failed.
  - Nagle is off, so a record never waits for the previous one to be acknowledged.
  - When a server closes during the handshake or a read, the log says how long after
    accepting the connection it did so.
- **Certificate checks:** the chain must end at a trusted root (below), and match the host
  name. A CA certificate in the chain that nothing trusted signs is skipped, not fatal
  (`WOLFSSL_ALT_CERT_CHAINS`), and never trusted: a server that sends a root cross-signed by an
  older one (imap.gmail.com: GTS Root R4 issued by GlobalSign Root CA) verifies with either
  root. `note_untrusted()` names the root to add from the highest certificate sent.
- **Clock not set:** a `TLS_USER` or `TLS_ROOT` connection isn't started (`tls_admit_clock()`: "the clock
  isn't set, so certificates can't be checked; run 'timectl sync'"). The `TLS_SYSTEM` one, NTS-KE,
  which sets the clock, goes ahead: `verify_cb()` accepts a chain whose only fault is its dates
  (`tls_dates_waived()`), roots load without checking their own dates (`tls_load_root()`), and
  `stats.dates_unchecked` is set, even if the dates fit the clock; NTS logs `certificate dates not
  checked` and drops those keys after the sync that sets the clock (#487).
- **Dates relaxed on request:** a `TLS_SYSTEM` connection opened with `tls_opts_t.relax_dates`
  gets the same waiver on a set clock (`tls_dates_waived(use, clock_set, relax)`; the roots load
  with `WOLFSSL_LOAD_FLAG_DATE_ERR_OKAY` through `tls_trust_load(..., dates_ok, ...)`). A
  `TLS_USER` connection never does. `verify_cb()` sets `stats.dates_refused` when it refused a
  chain on dates alone: NTS's one relaxed retry with the clock unverified (#488). A root whose own
  dates don't fit the clock isn't loaded, so its servers are refused for want of a root. While one is left out so, a
  `TLS_SYSTEM` connection counts any refusal for want of a root as one on dates (`roots_undated`),
  and so does a build without a card when all its roots are out of their dates.
- **Heap accounting:** `core/cryptoheap.c` installs wolfSSL allocators that track the heap in
  use by every wolfSSL user, SSH and the core's own crypto included (`cryptoheap_init()`, in
  every build); `tls_init()` registers TLS as its watcher. Each open connection records its own
  peak, counted from
  its `tls_open()`, so two connections at once don't disturb each other's figure (it still
  includes whatever other wolfSSL users allocated meanwhile). The NTS key-exchange log line and
  the `http` command show it.

## Trusted roots

Each connection's context loads the approved roots of the card's file, and nothing else. With none,
the handshake refuses every server and reports it as `untrusted`, so `tls roots add` can add the
first one (#1185).

- **Without a card (`SOS_CARRIER=none`): `tls_roots.c`,** built in only there (`TLS_BUILTIN_ROOTS`),
  as such a build has nowhere to keep a file. DER copies of SSL.com Root Certification Authority ECC
  (Cloudflare's NTS chain) and ISRG Root X1 (Let's Encrypt, used by most other NTS servers).
  Each comes with its SHA-256 fingerprint, to check before changing it.
- **From the SD card: `certstore.c`,** only while the file is exactly the one approved on the
  console.
  - **Pin:** the SHA-256 of `/var/conf/tls/roots.pem` is pinned in the configuration
    (`certs_hash`).
  - **`certstore_load()`:** with nothing approved it doesn't touch the card. Otherwise it reads
    the file (up to 64 KB), compares its hash with the pin, and loads each certificate. A file
    that's missing, changed or unreadable means no trusted roots; the change of state is
    logged once, not per connection. The connection keeps the reason (`tls_stats_t.roots_unused`), and if it
    fails for want of a root `tls_error()` says that the list wasn't used and why, so that nobody is told
    to add a root that may be in it (#1831).
  - **Memory:** `certchain.c`'s DER, `certbundle.c`'s base64, and `certadd.c`'s job and
    question are `HEAP_BULK` (docs/design/psram.md §5): in the PSRAM pool on a Plus 2 W. The
    file's buffer, and `tls roots add`'s stage and new file, are too: the card layer sends a PSRAM
    buffer through SRAM (`fs/fs.h`, `FS_HEAP_FILES`; docs/design/ext4.md §5.3). A file in
    the pool isn't counted against SRAM by the connection's admission (`certstore_setup_cost()`).
  - **`tls roots approve`** (console) lists each certificate (name, key, CA flag, expiry,
    fingerprint) and test-loads it. After `yes` it pins the hash of exactly the bytes it listed.
    `tls roots forget` clears the pin.
  - **Root-only directory:** only root can write `/var/conf`, which holds `tls/` (root's by its
    owner and mode: the file layer's test). The path is `CARD_ROOTS_FILE` in `core/cardpaths.h`.
- **`certbundle.c`** (pure C, host tested) turns a PEM bundle, or concatenated DER
  certificates, into DER for wolfSSL. Comment text between PEM blocks is allowed. Any other
  PEM block (a private key, say), a malformed block, or more than 32 certificates makes the
  file invalid.
- **`trust.c`** loads one connection's trust anchors into its own `WOLFSSL_CTX` (wolfSSL keeps
  CAs per context): the approved card file (or the built-in roots), and, through `tls_open_ex()`,
  one extra root for that connection only. `tls.c` frees them all when the handshake is done or
  has failed (`wolfSSL_CTX_UnloadCAs()`): nothing checks a certificate after it. A failed allocation
  while they load fails the connection (`MEMORY_E`), and a handshake that fails after one is told
  as out of memory. wolfSSL returns other errors for some of those, so `cryptoheap_refused()` is
  compared before and after. Any other root that fails to load (expired, with
  the clock set) is skipped and logged once (#487). `tls_root_error()` names a load failure for people. `tls_load_root()` lives here: it refuses a
  certificate that isn't a CA (CA:TRUE, keyCertSign if it has a key usage), which wolfSSL
  doesn't check for loaded roots (#489). Host tested (test_certchain, test_certstore).
- **`certcheck.c`** (wolfSSL, host tested, fuzzed) and **`certchain.c`** (pure C, host tested,
  fuzzed) are `tls roots add`'s building blocks (docs/design/tls-roots-add.md): what a
  certificate says and whether one issued another (signature, dates, path length), and the new
  `/var/conf/tls/roots.pem` with one more root, read back before it's used.
- **`certadd.c`** is the command, `tls roots add <host>[:port] [<root-url>]` (root,
  docs/design/tls-roots-add.md). It refuses to start while the clock isn't set
  (the checks compare dates), or when the card file can't be built on (there but not approved,
  changed since, or no card: `certstore_add_base()`). Then a shell job, a step per pass:
  - **capture:** a connection with the roots trusted now, keeping the chain the server sends
    (`tls_open_ex()`'s chain callback). It must fail for want of a trusted root; a host that
    already verifies is reported and nothing is added. Port 4460 gets the NTS-KE ALPN.
  - **fetch:** from the highest certificate sent, up through issuer certificates (each one's AIA
    caIssuers URL, or `<root-url>` for the first), each checked as a link (`certcheck_link()`),
    until a self-signed root; at most 3 fetches. A root from `<root-url>` may instead issue a
    lower certificate the server sent: the self-signed twin of a cross-signed certificate at the
    top (imap.gmail.com sends GTS Root R4 issued by GlobalSign Root CA; `http://i.pki.goog/r4.crt`
    is the self-signed one). The certificates above it are left out. Since the URL may hold
    either, the command says `fetching the certificate at <url>` rather than naming an issuer.
  - **prove:** a second connection with that root added for it alone (`tls_open_ex()`) must
    verify fully.
  - **twin hint:** when the root came from above a top certificate that is a CA but not
    self-signed, the AIA URL of the certificate below it is fetched once more. A self-signed
    root found there that issues it is shown as the alternative, with the exact
    `tls roots add <host>[:port] <url>` command that adds it instead. This never fails the job.

  The root is then shown (name, key, expiry, SHA-256, and a note if it came over plain http)
  with a request to compare the fingerprint with a source of the person's own, and a question.
  Only `yes` writes: the file is read and checked against its approval again, the root appended
  (`certchain_append()`, with a comment naming the host and date), staged in `/var/conf/tmp`
  and moved into place (`files/stage.h`), and the hash of exactly those bytes pinned. Nothing
  in the command makes a root trusted by itself; the person's comparison does.

## `tls_profile.c`: handshake profiling (`SOS_TLS_PROFILE` builds only)

Configured with `-DSOS_TLS_PROFILE=ON` (off by default; #219), the
linker's `--wrap` sends wolfCrypt's slow entry points (X25519 and P-256 key shares and shared
secrets, ECDSA, RSA and RSA-PSS verification, certificate parsing; the list is in
`CMakeLists.txt`) to wrappers here. Each adds its call's time to the table `tls_prof_current`
points to; `tls.c` sets it to the handshaking connection's table for one `wolfSSL_connect()` call
at a time. When the handshake ends it logs (at debug level) each step's time, the time per
operation, the longest step's operations and the chain's keys and signatures. With it NULL (SSH
key exchange, self-tests) a wrapper only passes the call on. `--wrap` only catches calls
between object files, so a call inside one wolfCrypt file isn't counted. How to run it is in
docs/development.md, "Profiling the TLS handshake".

## Commands

`tls_cmd.c` holds the `tls` command (`tls_command()`, and its Tab words), which hands
`tls roots` to `certstore_command()`. `shell/shell.c` lists it in its command table
(docs/design/build-features.md §4.1).
