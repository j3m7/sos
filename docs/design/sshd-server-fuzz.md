# Fuzzing pico-sshd's server.c: design note

Status (2026-12-16): built and merged, and #296 is closed: the fake lwIP and `sshd_tcp` (PR
#322), recorded OpenSSH sessions (PR #330), and the `ssh` and `sftp` targets on the real server.c
(PR #332). The targets are `tests/fuzz/fuzz_sshd_tcp.c` and its neighbours. Where the code differs
from this note, the code is the reference.

Decision: **build a fake lwIP and fuzz the real [server.c](../../src/ssh/pico-sshd/server.c)
with it, with real wolfSSH behind it.** A new target, `sshd_tcp`, plays scripts of TCP events
(connect, data, FIN, reset, ACK, poll, time) on several connections at once, against a server
with SOS's limits (3 sessions). It covers the TCP receive path, the session state machine,
refused and half-closed connections, slot reclaim, the login grace and penalty logic, and the
SFTP and shell loops. Then the `ssh` and `sftp` targets (phase 3) move onto the same server,
and the loops `tests/fuzz/ssh_server.c` copies from server.c are deleted.

This is phase 4 of #296. The issue made it conditional: build it "if phase 3 shows it's worth
stubbing lwIP". Phase 3 showed it is:
- Phase 3's harness copies server.c's SFTP and shell loops. The copy of the SFTP loop found a
  hang the real server.c shares (fixed by #311).
- The copy then had to be patched by hand to match the fix. A copy that drifts from the code it
  stands for can miss bugs, or report bugs the real code doesn't have.
- Nothing fuzzes what only server.c does: the lwIP callbacks, the ring buffers between them and
  wolfSSH, the teardown paths and the slot logic.

## 1. What exists today

- **server.c**, 1724 lines. lwIP callbacks run in interrupt context: `ssh_server_accept`,
  `_recv`, `_sent`, `_poll`, `_err`, and the busy-refusal set `busy_recv`, `busy_poll`,
  `busy_err`. They only buffer input, set flags and count. All wolfSSH work runs in
  `ssh_server_service()`, from the main loop, under `cyw43_arch_lwip_begin()`/`_end()` where
  it touches lwIP.
- **What it uses from lwIP:**
  - calls: `tcp_new_ip_type`, `bind`, `listen_with_backlog`, `accept`, `arg`, `recv`, `sent`,
    `err`, `poll`, `write`, `output`, `sndbuf`, `sndqueuelen`, `recved`, `close`, `abort`,
    `nagle_disable`, `pbuf_free`, `pbuf_cat`, `ip_set_option`;
  - helpers: `ip_addr_set`, `ip_addr_cmp`, `ip4addr_ntoa`, `ipaddr_ntoa_r`;
  - fields: `pcb->remote_ip`, `remote_port`, `keep_idle`, `keep_intvl`, `keep_cnt`,
    `rcv_wnd`, `rcv_ann_wnd`;
  - constants: `TCP_WND`, `PICO_SSHD_TCP_WND`, `TCP_SND_QUEUELEN`, `TCP_TMR_INTERVAL`, `ERR_*`.
- **From the Pico SDK:** `time_us_64`, `get_absolute_time`, `sleep_us` (the bounded wait in
  `ssh_session_write()`), and the lwIP lock pair.
- **What the application gives it:** `auth_cb`, `log_cb` and `allow_connect_cb`. The
  application drives shells through `ssh_server_session()`, `ssh_session_read()`, `_write()`,
  `_send_output()` and `_disconnect()`.
- **Existing harnesses:**
  - `sshd_auth` (phase 1) fuzzes sshd.c's key checks behind stand-ins for pico-sshd.
  - `ssh` and `sftp` (phase 3) run real wolfSSH (`wolfssh_host`) over a socket-free server,
    `tests/fuzz/ssh_server.c`, with deterministic randomness. `ssh` replays recorded OpenSSH
    sessions. `sftp` starts logged in, with plaintext packets.
- **Stubs:** `tests/stubs/sshd/` has 14 lines of `lwip/tcp.h`, enough for sshd.c's types only.

## 2. The fake lwIP

New: `tests/fuzz/fake_lwip.c` and `.h`, with headers in `tests/stubs/lwip_fake/`: `lwip/tcp.h`,
`lwip/pbuf.h`, `pico/stdlib.h`, `pico/cyw43_arch.h`. It is a model of what server.c relies on,
not of TCP: there are no segments, no retransmission and no real windows on the wire.

- **pcbs** are `malloc`ed one at a time and freed when lwIP would free them. lwIP frees a pcb:
  - when its err callback runs (reset, or abort);
  - on `tcp_abort()`, which also calls the err callback with `ERR_ABRT` first, as lwIP does;
  - on `tcp_close()`: lwIP 2.2 frees the pcb at once in LISTEN, SYN_SENT and CLOSED, or when
    unread data remains and it sends a RST; otherwise later, once the close has finished. The
    script picks immediate or later for each close, and immediate is the default because it is
    the stricter case: a use of the pcb right after `tcp_close()` is then caught.

  `tcp_close()` can also return `ERR_MEM`, and the script can make it do so. The caller must
  then try again or call `tcp_abort()`. A server that assumes a close always works is caught.

  After that, any use is a use-after-free that ASan reports. This is the main reason for the
  fake: server.c's err callbacks say twice that "lwIP has already freed the pcb", and each
  of those is a lifetime rule the code must keep.
- **pbufs** are chains with a reference count. `pbuf_cat` takes over the reference.
  - `recv` returns `ERR_OK`: the server owns the chain and must free it exactly once.
  - `recv` returns `ERR_MEM`: lwIP keeps the chain and delivers it again later. The fake checks
    the server didn't free it, and redelivers it on the next tick.
  - Each delivery splits the data into a chain of 1 to 4 pbufs, chosen by the script.
- **Receive window:** `TCP_WND` bytes are open at the start; a window the accept callback set
  lower in `pcb->rcv_wnd` (a session's `PICO_SSHD_TCP_WND_INITIAL`, #678) is where it starts.
  Delivered bytes close it and `tcp_recved()` reopens it, and the fake keeps `pcb->rcv_wnd` equal
  to it. The fake delivers no more than is open; the rest waits. An SFTP session grows its window
  with `tcp_recved()` beyond what accept set (pico-sshd's `ssh_session_grow_windows()`), so the
  fake aborts only past `TCP_WND`; the harness checks each pass that no session's window is more
  open than the session has (`ss->tcp_wnd`), which is where a credit given twice shows. `tcp_close()` with `pcb->rcv_wnd` short of
  `TCP_WND` is recorded as a reset, as lwIP sends one (`fake_conn_closed_with_rst()`).
- **Send side:** `tcp_write` copies into a per-pcb send queue bounded like lwIP's: `TCP_SND_BUF`
  bytes and `TCP_SND_QUEUELEN` segments. `tcp_sndbuf` and `tcp_sndqueuelen` report what's left.
  An ACK event takes bytes off the queue and calls the sent callback. What the server wrote is
  the client's input when a recorded session is replayed (§4).
  - The script can also make `tcp_write()` or `tcp_output()` return `ERR_MEM` when the queue
    isn't full (out of pbufs, for instance), for a number of calls it picks. The code that
    handles `ERR_MEM` is rarely run on the board.
- **The lock and interrupt context:**
  - `cyw43_arch_lwip_begin()`/`_end()` keep a depth count.
  - Every fake `tcp_*` call from thread context aborts if the lock isn't held. A missing lock
    on the device is a race with the Wi-Fi interrupt that no host test would otherwise see.
  - Callbacks are delivered only with the lock free, at three points: between service passes,
    inside `sleep_us()`, and at the outermost `cyw43_arch_lwip_end()`. On the device, those are
    the places where the interrupt can run.
  - While a callback runs, an `in_irq` flag is set. `malloc`, `free` and `realloc` are wrapped
    (`-Wl,--wrap`) to abort under it, because server.c must not touch the heap in interrupt
    context.
  - The fake's own pcb and pbuf allocations bypass the wrap: it calls `__real_malloc` and
    `__real_free` directly. A real lwIP takes pbufs from its pools in interrupt context, so
    without this the check would fire on the model, not on server.c.
- **Time:** `time_us_64()` is a counter. The script advances it, and `sleep_us()` advances it
  too. Poll callbacks fire every `interval × 2 × TCP_TMR_INTERVAL` ms of fake time, as lwIP's
  slow timer would.

## 3. The `sshd_tcp` target

`tests/fuzz/fuzz_sshd_tcp.c`. Each input sets up a server like sshd.c's:
`ssh_server_new(3, SSHD_SHELL_IN_BUF, SSHD_SHELL_OUT_BUF)`, the fixed test host key and deterministic randomness from
phase 3. Then the input is played as a script and the server is taken down.

### 3.1 The application

A small stand-in for sshd.c:
- `auth_cb` accepts the two test user keys (`tests/fuzz/keys/`).
- `allow_connect_cb` refuses one address, 10.0.0.66.
- For each session in `CS_CONNECT` without SFTP, every pass reads what's waiting and writes it
  back. When the script asks, it writes a burst of up to 16 KB, enough to fill `rb_out` and
  reach the wait in `ssh_session_write()`. A line `exit` calls `ssh_session_disconnect()`.

The real sshd.c isn't linked. It needs the shell, the configuration and the card; `sshd_auth`
already covers its key checks.

### 3.2 The script

One byte picks the event and its connection: high 4 bits the event, low 2 bits connection 0 to
3. Four connections against three slots reach the busy refusal. Arguments follow.

| Event | Arguments | What happens |
|---|---|---|
| connect | address byte (from a table of 4, one refused) | the listening pcb's accept callback, with a new pcb |
| data | u16 length, split byte, bytes | queued for delivery to the pcb's recv callback |
| fin | | recv with a NULL pbuf: the client closed its side |
| reset | | err callback with `ERR_RST`; the pcb is freed |
| ack | u16 bytes | that much of the send queue is ACKed: sent callback |
| poll | | the pcb's poll callback now |
| time | u16, in units of 10 ms | time moves on; due poll callbacks fire |
| service | count byte | that many passes of `ssh_server_service()` and the application |
| burst | u16 length | the application writes that much on the connection's session |
| fail | call byte, count byte | that call (`tcp_write`, `tcp_output`, `tcp_close`) returns `ERR_MEM` the next count times |
| closemode | byte | the connection's next `tcp_close()` frees the pcb at once or later |

Delivery happens at the interrupt points in §2: data and fin wait until the next one. Data
events queued before the same point arrive together, as separate packets queued in lwIP at
once. That is the timing the #311 hang needs: the end of a failing request and the next
request arriving together. The board run for #311 couldn't produce it from OpenSSH's client.

`fail` and `closemode` inject the failures in §2.

### 3.3 Start states

The first input byte picks the state each connection starts in once its wolfSSH session exists.
The state is set by wrapping `wolfSSH_new()` (`-Wl,--wrap`).

- **fresh:** the normal start. Mutations rarely get past the key exchange, but recorded seeds
  (§4) do.
- **keyed:** the key exchange is skipped (`acceptState = ACCEPT_KEYED`). Keys stay "none", so
  user-auth requests are plaintext. This reaches server.c's `user_auth_cb`,
  `ssh_server_get_pubkey_hash` and `user_auth_result_cb`, the SOS code an unauthenticated
  client reaches, with any key blob and signature. Signatures can't verify, because there is no
  exchange hash, but every parse before the check runs.
- **logged in:** as phase 3's `sftp` target: user auth is done and packets are plaintext. This
  reaches the channel callbacks and the shell and SFTP loops.

In the plaintext states, the harness frames each data event's bytes as SSH packets (phase 3's
`[u16 length][message]` records), so mutations change messages rather than framing.

### 3.4 Checks (beyond ASan, UBSan and LeakSanitizer)

1. **Lifetimes:** no pcb is used after lwIP freed it (ASan, given §2). Every pbuf is freed
   exactly once, and a chain refused with `ERR_MEM` isn't freed.
2. **Discipline:** no `tcp_*` call without the lock, and no heap use in a callback (§2).
3. **Accounting:** `tcp_recved()` never reopens more than was delivered.
4. **Progress:** the script ends with a settle step. Up to 10,000 service passes with no new
   events and time stopped must reach a pass where no session has `work_pending` set and none
   changed state. A session that stays busy with nothing arriving is the #311 kind of bug.
   Work within one pass is bounded too: a pass that calls `sleep_us()` 10,000 times without
   fake time moving past the session's deadlines aborts. That catches a spin inside a single
   service call, not only one spread across passes.
5. **Nothing held:** after settling, time jumps past every timeout: login grace, drain and
   closing. Then every connection that isn't open on the client side must be back at `CS_NONE`,
   `busy_pending` must be 0, and the fake must hold no pcbs other than the listener and the
   open connections. A slot that is never given back means a remote client can lock everyone
   else out.
6. **Teardown:** `ssh_server_destroy()` leaves no pcb, pbuf or heap allocation behind.

### 3.5 Seeds

- **Recorded:** `tests/fuzz/record-ssh.sh` gets a mode that records through the fake lwIP
  (§4). Seeds cover a key login with a shell, SFTP, a refused key, and an exec request (which
  is refused).
- **Written by `tests/fuzz/seeds.py`:**
  - four connections at once (the busy refusal), one of them hanging up after the reply;
  - a connection from the refused address;
  - 30 connections from one address that close before logging in (`SSH_PENALTY_FAILS`), then
    one more, which the penalty refuses;
  - a reset during the key exchange;
  - FIN with output still queued (the drain);
  - a client that never ACKs while a burst is written (the stall);
  - a full slot reclaimed from a closing session;
  - keyed-state user auth with malformed key blobs;
  - logged-in shell and SFTP sessions.
- `seed-*` names say what each must reach, and a ctest checks they still do, as `ssh_seeds`
  does for phase 3.

## 4. Recording through server.c

Phase 3's recordings were made against `ssh_server.c`. server.c sends different bytes: its own
version string, banner and auth types. So the recorded client input no longer fits, and the
`ssh` seeds have to be recorded again.

`ssh_record` gets a server.c mode. It listens on a local socket and runs one connection
through the fake lwIP:
- what the socket receives becomes data events;
- what server.c writes goes to the socket and is ACKed at once;
- the client's input is saved as a script: connect, data and service events, then fin.

Randomness and the host key are the deterministic ones from phase 3, so the server's half of
the session comes out the same on replay, and the client's recorded keys and signature still
fit.

## 5. Phase 3's targets on server.c

Once `sshd_tcp` works, `ssh` and `sftp` run their single connection through server.c and the
fake lwIP instead of `ssh_server.c`'s copied loops:
- their input formats don't change (a byte stream; logged-in records);
- their seeds are recorded again (§4);
- `ssh_server.c` shrinks to the setup shared by the three targets.

The fix from #311 is then fuzzed where it lives, and no hand copy is left to drift. This is a
separate PR after `sshd_tcp`'s (§7).

## 6. Cost

- **Code:** fake lwIP about 450 lines; `fuzz_sshd_tcp.c` with its application about 400; the
  recorder mode about 150; `seeds.py` additions about 150. server.c itself doesn't change.
- **If a check finds a real bug,** the fix is a normal server.c PR with a board run, as #311.
- **Speed:** a fresh-state input pays for a key exchange (about 25 ms under ASan, measured in
  phase 3). Keyed and logged-in inputs skip it. Expect several hundred inputs a second, as the
  `sftp` target.
- **Limits:** the model can be wrong where lwIP is subtle, such as when a closed pcb is really
  freed. Where the fake has to choose, it takes lwIP 2.2's behaviour (the Pico SDK's), with a
  comment naming the lwIP function it copies.

## 7. Phases

1. **Fake lwIP and `sshd_tcp`** with written seeds, the checks in §3.4, a ctest replay and a
   long run noted on #296.
2. **The recorder mode and recorded seeds** for `sshd_tcp`.
3. **`ssh` and `sftp` on server.c** (§5): seeds recorded again, copied loops deleted.

Phase 1 is useful alone. Phases 2 and 3 are what retire the copies.

## 8. Settled in review

- Detach (#297) stays out. It sits above server.c and needs the shell. If it is ever fuzzed,
  that's a harness at sshd.c's level, not this one.
- 4 connections (2 bits) are enough. The busy refusal is reached, and the 30-connections seed
  covers the penalty.
- Phase 1 is host-only and merges on review. If it finds a bug in server.c, the fix gets its own
  PR and board run, as #311 did.

## 9. As built (phase 1)

Phase 1 is `tests/fuzz/fake_lwip.c`, `tests/fuzz/fuzz_sshd_tcp.c`, the headers in
`tests/stubs/lwip_fake/` and 16 seeds from `seeds.py`. Where it differs from the sections above:

- **Release (§3.4 check 5)** closes and ACKs every connection the fake knows, not only the ones
  the script still has a handle to. A script that connects twice on one handle leaves the first
  connection open on the client side, and its slot is rightly held until it closes. The step
  ends as soon as every slot and pcb is free; 70 seconds of fake time cover the longest timeout
  (30 s login grace).
- **Logged-in start (§3.3)** also sets a user name, as user auth would. wolfSSH refuses an empty
  name, so a real login always has one, and `server.c` copies it with `strncpy()`.
- **The window (§2)** closes as data arrives, before the recv callback runs. The busy-refusal
  callback reopens it from inside.
- **Speed:** about 100 inputs a second, not several hundred (§6). Most of each input is setting
  up and taking down a server and its wolfSSH context.
- `memcard.c` leaves out its `time_us_64()` when built with `MEMCARD_NO_TIME`, since the fake
  keeps the clock.

## 10. As built (phase 2)

The recorder is `fuzz_sshd_tcp.c` built with `SSHD_TCP_RECORD` (the `sshd_tcp_record` tool),
driven by `tests/fuzz/record-sshd.sh`, not a mode of phase 3's `ssh_record`. It writes every
event (the client's bytes, the service passes and ACKs that sent the replies back, FIN) and runs
it through the same `run_event()` the target uses, so a replay is the recording. Seeds are
`seed-rec-none|login|sftp-<name>`, and `sshd_tcp_record --check` (ctest `sshd_tcp_seeds`)
checks each still gets that far. A session counts as logged in once `server.c` has counted the
login, even if the application ends it in the same pass.

Recordings were kept under 8400 bytes, the `-max_len` `just fuzz` passed until #547, so there is
no rekey session here: its second key exchange makes it 13 KB. The `ssh` target's rekey seed is
14474 bytes; `just fuzz` now lets libFuzzer take its length cap from the corpus (the longest
seed), so that seed is mutated whole. With these seeds the
target starts at coverage 1216 and passes phase 1's 20-minute figure (1287) within 3 minutes.

## 11. As built (phase 3)

`ssh` and `sftp` run on the real `server.c`. The guts of `fuzz_sshd_tcp.c` moved into
`tests/fuzz/sshd_harness.c` (`sh_begin()`, `sh_event()`, `sh_end()`), which all three targets
and the recorder use. `tests/fuzz/ssh_server.c` now only turns `ssh_replay.h`'s two inputs into
scripts on connection 0: the raw client stream in 4 KB data events, or the logged-in records in
whole-record data events, each followed by service passes and an ACK. The copied worker and
SFTP loops, the copied callbacks, `ssh_server.h` and `ssh_record.c` are gone, and the harness's
checks now apply to `ssh` and `sftp` too.

- The 23 `ssh` seeds recorded against the old copied server replayed through `server.c` to the
  same states before anything was recorded again. The host key, the randomness and the bytes
  the server sends up to login are the same. `record-ssh.sh` now records with
  `sshd_tcp_record --raw` (the client's bytes only), and re-recording gives the same states.
- With #311's two lines taken out of `server.c`, `fuzz_sftp` catches that hang on its inputs
  in `server.c` itself (the harness's "stays busy" check). The bug is now fuzzed where it
  lives.
- The recorder and the harness count a fourth state, `auth` (a key accepted and verified, from
  `server.c`'s `auth_key`, but no session), as `sshd_tcp`'s exec recording was until SOS ran
  commands.
- `server.c`'s host-only warning flags are per compiler (`-Wtype-limits` and `-Wconversion` are
  gcc's names for what clang calls range and 64-to-32).

